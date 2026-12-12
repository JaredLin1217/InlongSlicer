#include "../ClipperUtils.hpp"
#include "../ExPolygon.hpp"
#include "../Surface.hpp"
#include "../Tesselate.hpp"
#include "../VariableWidth.hpp"
#include "Algorithm/LineSplit.hpp"
#include "Arachne/WallToolPaths.hpp"

#include "FillConcentric.hpp"
#include "libslic3r/Fill/FillBase.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Arachne/utils/ExtrusionLine.hpp"
#include "FillCornerSmoothing.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Polygon.hpp"
#include <algorithm>
#include "libslic3r/PrintConfig.hpp"
#include <cstddef>
#include <cassert>
#include <limits>
#include <libslic3r/ShortestPath.hpp>
#include <utility>
#include <vector>
#include "libslic3r/ExtrusionEntity.hpp"

namespace Slic3r {

namespace {

Point interior_point(const ExPolygon &expolygon)
{
    const std::vector<Vec2d> triangles = triangulate_expolygon_2d(expolygon);
    double                   largest_area = 0.;
    Point                    result;

    for (size_t i = 0; i + 2 < triangles.size(); i += 3) {
        const double area = std::abs(cross2(triangles[i + 1] - triangles[i], triangles[i + 2] - triangles[i]));
        if (area > largest_area) {
            largest_area = area;
            const Vec2d centroid = (triangles[i] + triangles[i + 1] + triangles[i + 2]) / 3.;
            result = Point::new_scale(centroid);
        }
    }

    return result;
}

void append_concentric_center_paths(
    const ExPolygons &collapsed_regions,
    coord_t           line_width,
    size_t            first_path,
    Polylines        &polylines_out,
    bool              preserve_compact_regions)
{
    if (line_width <= 0 || first_path > polylines_out.size() || collapsed_regions.empty())
        return;

    ExPolygons center_candidates;
    for (const ExPolygon &region : collapsed_regions)
        expolygons_append(center_candidates, preserve_compact_regions ?
            ExPolygons{ region } : offset_ex(region, -0.25f * float(line_width)));
    center_candidates = union_ex(center_candidates);
    if (center_candidates.empty())
        return;

    Polylines generated_paths(polylines_out.begin() + first_path, polylines_out.end());
    generated_paths = intersection_pl(
        generated_paths,
        offset_ex(center_candidates, 1.5f * float(line_width)));
    const ExPolygons center_regions = diff_ex(
        center_candidates,
        union_ex(offset(generated_paths, 0.5f * float(line_width))));

    for (const ExPolygon &region : center_regions) {
        const BoundingBox bbox = region.contour.bounding_box();
        if (!bbox.defined)
            continue;

        const Point size = bbox.size();
        const bool horizontal = size.x() >= size.y();
        const coord_t minor_span = horizontal ? size.y() : size.x();
        const coord_t major_span = horizontal ? size.x() : size.y();
        const size_t line_count = std::max<size_t>(1, size_t(std::ceil(double(minor_span) / line_width)));
        const double step = double(minor_span) / line_count;
        const coord_t margin = std::max(line_width, major_span);

        Polylines probes;
        probes.reserve(line_count);
        for (size_t line_idx = 0; line_idx < line_count; ++line_idx) {
            const coord_t minor = coord_t(std::llround(
                double(horizontal ? bbox.min.y() : bbox.min.x()) + (line_idx + 0.5) * step));
            probes.emplace_back(horizontal ?
                Polyline(Point(bbox.min.x() - margin, minor), Point(bbox.max.x() + margin, minor)) :
                Polyline(Point(minor, bbox.min.y() - margin), Point(minor, bbox.max.y() + margin)));
        }

        // Organic contact remainders follow the concentric center, including
        // after rotation. Axis-aligned probes otherwise turn a narrow diagonal
        // remainder into a ladder and can pack parallel beads too closely.
        Polylines centerlines = preserve_compact_regions ? Polylines{} : intersection_pl(probes, region);
        centerlines.erase(
            std::remove_if(centerlines.begin(), centerlines.end(), [](const Polyline &polyline) {
                return !polyline.is_valid() || polyline.length() <= SCALED_EPSILON;
            }),
            centerlines.end());
        if (!centerlines.empty()) {
            append(polylines_out, std::move(centerlines));
            continue;
        }

        // A narrow diagonal region may miss the axis-aligned probes.
        Polylines medial_lines;
        const double minimum_width = std::max<double>(SCALED_EPSILON, 0.05 * line_width);
        // Subtracting loop coverage may leave near-coincident vertices and
        // unprintably thin slivers. Remove those before building a Voronoi
        // diagram; an opening stays inside the original center candidate.
        for (const ExPolygon &medial_region : opening_ex({region}, 0.5f * float(minimum_width)))
            medial_region.medial_axis(minimum_width, 2. * line_width, &medial_lines);
        medial_lines.erase(
            std::remove_if(medial_lines.begin(), medial_lines.end(), [](const Polyline &polyline) {
                return !polyline.is_valid() || polyline.length() <= SCALED_EPSILON;
            }),
            medial_lines.end());

        if (preserve_compact_regions && medial_lines.size() > 1) {
            const auto longest = std::max_element(medial_lines.begin(), medial_lines.end(),
                [](const Polyline &a, const Polyline &b) { return a.length() < b.length(); });
            if (longest->length() > line_width)
                medial_lines.erase(std::remove_if(medial_lines.begin(), medial_lines.end(),
                    [line_width](const Polyline &line) { return line.length() < line_width; }), medial_lines.end());
        }

        if (!medial_lines.empty()) {
            append(polylines_out, std::move(medial_lines));
            continue;
        }

        // Compact regions may collapse to a medial-axis point. Clip a short path
        // through a guaranteed interior point so the center still gets material.
        const Point center = interior_point(region);
        if (!region.contains(center))
            continue;

        const Polyline probe = size.x() >= size.y() ?
            Polyline(Point(bbox.min.x() - margin, center.y()), Point(bbox.max.x() + margin, center.y())) :
            Polyline(Point(center.x(), bbox.min.y() - margin), Point(center.x(), bbox.max.y() + margin));
        Polylines clipped = intersection_pl(probe, region);
        auto longest = std::max_element(clipped.begin(), clipped.end(), [](const Polyline &lhs, const Polyline &rhs) {
            return lhs.length() < rhs.length();
        });
        if (longest != clipped.end() && longest->is_valid() && longest->length() > SCALED_EPSILON)
            polylines_out.emplace_back(std::move(*longest));
    }
}

// Keep concentric support-contact rings as separate paths by default. Organic
// contact footprints can, however, leave two neighbouring rings less than one
// bead apart after sharp-corner clipping. In that narrow case, join the rings
// with one short in-footprint bridge. The bridge is deliberately constrained to
// this one ExPolygon, so it cannot cross a hole, jump to another support island,
// or alter ordinary model concentric infill.
void connect_nearby_concentric_loops(
    const ExPolygon &footprint,
    coord_t          max_gap,
    size_t           first_path,
    Polylines       &polylines_out)
{
    if (max_gap <= 0 || first_path >= polylines_out.size() || polylines_out.size() - first_path < 2)
        return;

    Polylines connected;
    connected.reserve(polylines_out.size() - first_path);
    connected.emplace_back(std::move(polylines_out[first_path]));

    for (size_t i = first_path + 1; i < polylines_out.size(); ++i) {
        Polyline &previous = connected.back();
        Polyline &current  = polylines_out[i];
        const bool valid_paths = previous.size() >= 2 && current.size() >= 2;
        const Point from = valid_paths ? previous.last_point() : Point(0, 0);
        const Point to   = valid_paths ? current.first_point() : Point(0, 0);
        const bool short_bridge = valid_paths && from.distance_to(to) <= double(max_gap) &&
            footprint.contains(Line(from, to));

        if (!short_bridge) {
            connected.emplace_back(std::move(current));
            continue;
        }

        // The previous ring is already a complete path. Append the bridge and
        // then the next ring without duplicating its first point.
        previous.append(to);
        previous.append(current.points.begin() + 1, current.points.end());
    }

    polylines_out.erase(polylines_out.begin() + first_path, polylines_out.end());
    polylines_out.insert(polylines_out.end(),
        std::make_move_iterator(connected.begin()), std::make_move_iterator(connected.end()));
}

} // namespace

void FillConcentric::_fill_surface_single(
    const FillParams                &params, 
    unsigned int                     thickness_layers,
    const std::pair<float, Point>   &direction, 
    ExPolygon                        expolygon,
    Polylines                       &polylines_out)
{
    // no rotation is supported for this infill pattern
    BoundingBox bounding_box = expolygon.contour.bounding_box();
    
    coord_t min_spacing = scale_(this->spacing) * params.multiline;
    coord_t distance = coord_t(min_spacing / params.density);
    // A non-positive step never shrinks the region, so the inset loop below would not end.
    if (min_spacing <= 0 || distance <= 0)
        return;
    
    if (params.density > 0.9999f && !params.dont_adjust) {
        distance = this->_adjust_solid_spacing(bounding_box.size()(0), distance);
        this->spacing = unscale<double>(distance);
    }

    // Contract surface polygon by half line width to avoid excesive overlap with perimeter
    ExPolygons contracted = offset_ex(expolygon, -float(scale_(0.5 * (params.multiline - 1) * this->spacing )));

    Polygons loops = to_polygons(contracted);

    ExPolygons collapsed_regions;
    ExPolygons last { contracted };
    while (! last.empty()) {
        ExPolygons next = offset2_ex(last, -(distance + min_spacing/2), +min_spacing/2);
        if (params.fill_concentric_gaps) {
            // Re-expanding the next inset reconstructs the parts of the current
            // contour that keep producing concentric loops. Any remainder has
            // collapsed at this step, including a narrow branch of a contour
            // whose wider part continues inward.
            if (next.empty())
                expolygons_append(collapsed_regions, last);
            else
                expolygons_append(collapsed_regions, diff_ex(last, offset_ex(next, float(distance))));
        }
        append(loops, to_polygons(next));
        last = std::move(next);
    }

    // Orca: round the corners of the loops. Unlike the other patterns these are never clipped to the
    // fill region - they are its offsets - so a corner may only be rounded where the curve replacing it
    // stays inside. Rounding cuts toward the inside of the turn, which around a hole, at a concave
    // feature or across a thin region is outside the fill and would put the extrusion over a wall.
    // The reach is capped at half the distance between two loops as well: a loop is as long as the
    // object, and a corner cut by half of its side would swallow the neighbouring loops.
    auto corner_stays_inside = [&contracted](const Vec2d &from, const Vec2d &to) {
        // The straight chord between the ends of the curve is the deepest the curve can cut.
        for (const double t : { 0.25, 0.5, 0.75 }) {
            const Vec2d  sample = from + t * (to - from);
            const Point  point(coord_t(sample.x()), coord_t(sample.y()));
            if (std::none_of(contracted.begin(), contracted.end(),
                             [&point](const ExPolygon &region) { return region.contains(point); }))
                return false;
        }
        return true;
    };
    smooth_polygons_corners(loops, params.corner_smoothing(), 0.5 * distance, corner_stays_inside);

    // generate paths from the outermost to the innermost, to avoid
    // adhesion problems of the first central tiny loops
    loops = union_pt_chained_outside_in(loops);

    // Orca: an outward fill order prints the innermost loops first instead.
    if (params.fill_order == SurfaceFillOrder::Outward)
        std::reverse(loops.begin(), loops.end());
    
    // split paths using a nearest neighbor search
    size_t iPathFirst = polylines_out.size();
    Point last_pos(0, 0);
    for (const Polygon &loop : loops) {
        polylines_out.emplace_back(loop.split_at_index(last_pos.nearest_point_index(loop.points)));
        last_pos = polylines_out.back().last_point();
    }

    // Apply multiline offset if needed
    multiline_fill(polylines_out, params, spacing);

    // clip the paths to prevent the extruder from getting exactly on the first point of the loop
    // Keep valid paths only.
    size_t j = iPathFirst;
    for (size_t i = iPathFirst; i < polylines_out.size(); ++ i) {
        polylines_out[i].clip_end(this->loop_clipping);
        if (polylines_out[i].is_valid()) {
            if (j < i)
                polylines_out[j] = std::move(polylines_out[i]);
            ++ j;
        }
    }
    if (j < polylines_out.size())
        polylines_out.erase(polylines_out.begin() + j, polylines_out.end());

    if (params.connect_concentric_loops) {
        const coord_t line_width = params.flow.scaled_width() > 0 ?
            params.flow.scaled_width() : min_spacing;
        connect_nearby_concentric_loops(expolygon, line_width, iPathFirst, polylines_out);
    }

    if (params.fill_concentric_gaps) {
        const coord_t line_width = params.flow.scaled_width() > 0 ? params.flow.scaled_width() : min_spacing;
        append_concentric_center_paths(
            collapsed_regions, line_width, iPathFirst, polylines_out,
            params.preserve_short_paths);
    }
    //TODO: return ExtrusionLoop objects to get better chained paths,
    // otherwise the outermost loop starts at the closest point to (0, 0).
    // We want the loops to be split inside the G-code generator to get optimum path planning.
}

void FillConcentric::_fill_surface_single(const FillParams& params,
    unsigned int                   thickness_layers,
    const std::pair<float, Point>& direction,
    ExPolygon                      expolygon,
    ThickPolylines& thick_polylines_out)
{
    assert(params.use_arachne);
    assert(this->print_config != nullptr && this->print_object_config != nullptr);

    // no rotation is supported for this infill pattern
    Point   bbox_size = expolygon.contour.bounding_box().size();
    coord_t min_spacing = scaled<coord_t>(this->spacing);
    if (min_spacing <= 0)
        return;

    if (params.density > 0.9999f && !params.dont_adjust) {
        coord_t                loops_count = std::max(bbox_size.x(), bbox_size.y()) / min_spacing + 1;
        Polygons               polygons = offset(expolygon, float(min_spacing) / 2.f);

        double min_nozzle_diameter = *std::min_element(print_config->nozzle_diameter.values.begin(), print_config->nozzle_diameter.values.end());
        Arachne::WallToolPathsParams input_params;
        input_params.min_bead_width = 0.85 * min_nozzle_diameter;
        input_params.min_feature_size = 0.25 * min_nozzle_diameter;
        input_params.wall_transition_length = 1.0 * min_nozzle_diameter;
        input_params.wall_transition_angle = 10;
        input_params.wall_transition_filter_deviation = 0.25 * min_nozzle_diameter;
        input_params.wall_distribution_count = 1;

        Arachne::WallToolPaths wallToolPaths(polygons, min_spacing, min_spacing, loops_count, 0, params.layer_height, input_params);

        std::vector<Arachne::VariableWidthLines>    loops = wallToolPaths.getToolPaths();
        std::vector<const Arachne::ExtrusionLine*> all_extrusions;
        for (Arachne::VariableWidthLines& loop : loops) {
            if (loop.empty())
                continue;
            for (const Arachne::ExtrusionLine& wall : loop)
                all_extrusions.emplace_back(&wall);
        }

        // Orca: a forced fill order prints the loops in strictly monotonic depth order so
        // that surfaces broken up by holes or slots cannot hop outward and back inward.
        const bool forced_fill_order = params.fill_order != SurfaceFillOrder::Default;
        if (forced_fill_order) {
            const bool outward = params.fill_order == SurfaceFillOrder::Outward;
            std::stable_sort(all_extrusions.begin(), all_extrusions.end(),
                             [outward](const Arachne::ExtrusionLine *a, const Arachne::ExtrusionLine *b) {
                                 return outward ? a->inset_idx > b->inset_idx : a->inset_idx < b->inset_idx;
                             });
        }

        // Split paths using a nearest neighbor search.
        size_t firts_poly_idx = thick_polylines_out.size();
        Point  last_pos(0, 0);
        for (const Arachne::ExtrusionLine* extrusion : all_extrusions) {
            if (extrusion->empty())
                continue;

            ThickPolyline thick_polyline = Arachne::to_thick_polyline(*extrusion);
            if (extrusion->is_closed)
                thick_polyline.start_at_index(last_pos.nearest_point_index(thick_polyline.points));
            thick_polylines_out.emplace_back(std::move(thick_polyline));
            last_pos = thick_polylines_out.back().last_point();
        }

        // clip the paths to prevent the extruder from getting exactly on the first point of the loop
        // Keep valid paths only.
        size_t j = firts_poly_idx;
        for (size_t i = firts_poly_idx; i < thick_polylines_out.size(); ++i) {
            thick_polylines_out[i].clip_end(this->loop_clipping);
            if (thick_polylines_out[i].is_valid()) {
                if (j < i)
                    thick_polylines_out[j] = std::move(thick_polylines_out[i]);
                ++j;
            }
        }
        if (j < thick_polylines_out.size())
            thick_polylines_out.erase(thick_polylines_out.begin() + int(j), thick_polylines_out.end());

        if (!forced_fill_order)
            reorder_by_shortest_traverse(thick_polylines_out);
    }
    else {
        Polylines polylines;
        this->_fill_surface_single(params, thickness_layers, direction, expolygon, polylines);
        append(thick_polylines_out, to_thick_polylines(std::move(polylines), min_spacing));
    }
}

// The pieces of the loop outside of the holes, lengthened where it was cut. With ends at most max_gap apart it is closed.
static ThickPolylines cut_loop(const ThickPolyline &loop, const ExPolygons &holes, double lengthen, double max_gap)
{
    const Algorithm::SplittedLine split = Algorithm::split_line(loop.points, holes, false);
    if (split.empty())
        return { loop };

    auto width_at = [&loop](const Point &point, size_t segment) {
        const Point &a      = loop.points[segment];
        const double length = (loop.points[segment + 1] - a).cast<double>().norm();
        const double t      = std::min(1., (point - a).cast<double>().norm() / std::max(1., length));
        return loop.width[2 * segment] + t * (loop.width[2 * segment + 1] - loop.width[2 * segment]);
    };
    ThickPolylines pieces;
    bool           in_hole = true;
    for (size_t i = 0; i + 1 < split.size(); ++ i) {
        const Point &from = split[i].p;
        const Point &to   = split[i + 1].p;
        if (split[i].clipped)
            in_hole = true;
        else if (from != to) {
            if (in_hole) {
                pieces.emplace_back();
                pieces.back().points.emplace_back(from);
                in_hole = false;
            }
            const size_t segment = std::min(split[i].get_src_index(), loop.points.size() - 2);
            pieces.back().points.emplace_back(to);
            pieces.back().width.emplace_back(width_at(from, segment));
            pieces.back().width.emplace_back(width_at(to, segment));
        }
    }

    const Point &start = loop.first_point();
    const Point &end   = loop.last_point();
    // The start of a closed loop is no reason to cut it there too.
    if (pieces.size() > 1 && pieces.front().first_point() == start && pieces.back().last_point() == end &&
        (end - start).cast<double>().norm() <= max_gap) {
        ThickPolyline &last  = pieces.back();
        ThickPolyline &first = pieces.front();
        if (start == end)
            last.points.pop_back();
        else {
            last.width.emplace_back(last.width.back());
            last.width.emplace_back(first.width.front());
        }
        append(last.points, first.points);
        append(last.width, first.width);
        pieces.erase(pieces.begin());
    }

    for (ThickPolyline &piece : pieces) {
        if (piece.first_point() != start) {
            piece.extend_start(lengthen);
            piece.width.insert(piece.width.begin(), 2, piece.width.front());
        }
        if (piece.last_point() != end) {
            piece.extend_end(lengthen);
            piece.width.insert(piece.width.end(), 2, piece.width.back());
        }
    }
    return pieces;
}

// Orders the pieces of a loop along it, starting from the end of a piece nearest to the point.
static void start_nearest_to(ThickPolylines &pieces, const Point &point)
{
    size_t nearest  = 0;
    bool   from_end = false;
    double best     = std::numeric_limits<double>::max();
    for (size_t i = 0; i < pieces.size(); ++ i)
        for (const bool end : { false, true })
            if (const double d = ((end ? pieces[i].last_point() : pieces[i].first_point()) - point).cast<double>().squaredNorm(); d < best) {
                best     = d;
                nearest  = i;
                from_end = end;
            }
    if (from_end) {
        std::reverse(pieces.begin(), pieces.end());
        for (ThickPolyline &piece : pieces)
            piece.reverse();
        nearest = pieces.size() - 1 - nearest;
    }
    std::rotate(pieces.begin(), pieces.begin() + nearest, pieces.end());
}

// Orders the lines by the shortest path.
static ThickPolylines chain_lines(ThickPolylines &&lines)
{
    ExtrusionPaths paths;
    paths.reserve(lines.size());
    for (const ThickPolyline &line : lines) {
        paths.emplace_back(erNone);
        paths.back().polyline.append(Point3(line.first_point()));
        paths.back().polyline.append(Point3(line.last_point()));
    }
    ThickPolylines out;
    out.reserve(lines.size());
    for (const auto &[idx, reversed] : chain_extrusion_paths(paths)) {
        out.emplace_back(std::move(lines[idx]));
        if (reversed)
            out.back().reverse();
    }
    return out;
}

ThickPolylines FillContourConcentric::cut_at_holes(ThickPolylines &&loops, const ExPolygon &region, SurfaceFillOrder fill_order) const
{
    Polygons holes = region.holes;
    polygons_reverse(holes);
    const ExPolygons grown = offset_ex(holes, float(scale_(0.5 * this->spacing - this->overlap)));
    if (grown.empty())
        return std::move(loops);

    ThickPolylines out;
    for (const ThickPolyline &loop : loops) {
        // The pieces end as close to the hole as rectilinear lines do.
        ThickPolylines pieces = cut_loop(loop, grown, scale_(0.45 * this->spacing), this->loop_clipping + SCALED_EPSILON);
        const bool     whole  = pieces.size() == 1 && pieces.front().points == loop.points;
        if (fill_order != SurfaceFillOrder::Default && ! whole && ! out.empty())
            start_nearest_to(pieces, out.back().last_point());
        append(out, std::move(pieces));
    }
    return fill_order == SurfaceFillOrder::Default ? chain_lines(std::move(out)) : out;
}

Polylines FillContourConcentric::fill_surface(const Surface *surface, const FillParams &params)
{
    const Surface        contour(*surface, ExPolygon(surface->expolygon.contour));
    Polylines            loops = FillConcentric::fill_surface(&contour, params);
    const ThickPolylines cut   = this->cut_at_holes(to_thick_polylines(std::move(loops), scale_(this->spacing)), surface->expolygon, params.fill_order);
    return Polylines(cut.begin(), cut.end());
}

ThickPolylines FillContourConcentric::fill_surface_arachne(const Surface *surface, const FillParams &params)
{
    const Surface contour(*surface, ExPolygon(surface->expolygon.contour));
    return this->cut_at_holes(FillConcentric::fill_surface_arachne(&contour, params), surface->expolygon, params.fill_order);
}

} // namespace Slic3r
