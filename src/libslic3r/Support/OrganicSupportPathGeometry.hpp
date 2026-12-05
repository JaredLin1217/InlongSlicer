#ifndef slic3r_OrganicSupportPathGeometry_hpp_
#define slic3r_OrganicSupportPathGeometry_hpp_

#include "../ExtrusionEntity.hpp"
#include "../GCodeWriter.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace Slic3r::TreeSupport3D {

inline constexpr double organic_support_fitted_body_marker = -997.;
inline constexpr double organic_support_bridge_height_marker = -998.;
inline constexpr double organic_support_template_marker = -999.;

class OrganicSupportWallPath final : public ExtrusionPathOriented
{
public:
    OrganicSupportWallPath(const Polyline &contour, double mm3_per_mm, float width, float height, double seam_gap)
        : ExtrusionPathOriented(erSupportMaterial, mm3_per_mm, width, height), m_seam_gap(seam_gap)
    {
        polyline = Polyline3(contour);
    }

    ExtrusionEntity *clone() const override { return new OrganicSupportWallPath(*this); }
    ExtrusionEntity *clone_move() override { return new OrganicSupportWallPath(std::move(*this)); }

    void finish_seam();

private:
    double m_seam_gap;
};

inline void finish_organic_support_wall_seam(ExtrusionPath &path)
{
    if (auto *wall = dynamic_cast<OrganicSupportWallPath *>(&path))
        wall->finish_seam();
}

// Deposited slabs must use the same Z lattice as the machine writer. A
// nominal touching pair can otherwise overlap by one export quantum.
inline double organic_support_emitted_z(double z)
{
    return GCodeFormatter::quantize_xyz(z, false);
}

// Query immutable source records in the same coordinate frame as their
// consumer. Raw source order is also monotone on the writer lattice. Several
// records may own one physical cap; none may disappear because its raw Z is
// farther than EPSILON from the canonical output owner's raw Z.
template<class Layers>
inline auto organic_support_source_plane_range(const Layers &layers, double bottom, double top, bool emitted)
{
    auto cap = [emitted](const auto *layer) {
        return emitted ? organic_support_emitted_z(layer->print_z) : layer->print_z;
    };
    auto first = std::lower_bound(layers.begin(), layers.end(), bottom - EPSILON,
        [&](const auto *layer, double z) { return cap(layer) < z; });
    auto last = std::upper_bound(first, layers.end(), top + EPSILON,
        [&](double z, const auto *layer) { return z < cap(layer); });
    return std::make_pair(first, last);
}

// The ordinary contact owns an EPS-equivalent output slot. Resolve that
// identity before writing either body roads or their physical certificates;
// an incidental float topology cap must not choose the other rounding tie.
inline double organic_support_canonical_contact_z(double z, const std::vector<double> &contacts)
{
    auto contact = std::lower_bound(contacts.begin(), contacts.end(), z - EPSILON);
    return contact != contacts.end() && std::abs(*contact - z) < EPSILON ? *contact : z;
}

inline double organic_support_emitted_body_height(double top, double parent_top)
{
    // Use the genuine parent's cap, not top minus a nominal float height:
    // nearby nominal coordinates may straddle opposite rounding ties.
    // Original process limits and collision checks still govern admission.
    return organic_support_emitted_z(top) - organic_support_emitted_z(parent_top);
}

template<class Layers>
inline float organic_support_native_body_height(const Layers &layers, double top,
    float nominal_height, double minimum, double maximum)
{
    // The nominal bottom identifies an existing predecessor; it is never a
    // substitute for that predecessor's genuine emitted cap at a rounding tie.
    const double nominal_bottom = top - double(nominal_height);
    double parent = 0.;
    if (std::abs(nominal_bottom) > EPSILON) {
        const auto found = std::lower_bound(layers.begin(), layers.end(), nominal_bottom - EPSILON,
            [](const auto *layer, double z) { return layer->print_z < z; });
        if (found == layers.end() || std::abs((*found)->print_z - nominal_bottom) > EPSILON ||
            (*found)->print_z >= top - EPSILON)
            return nominal_height;
        parent = (*found)->print_z;
    }
    const double height = organic_support_emitted_body_height(top, parent);
    // In particular, rounding cannot turn a maximum-height model landing
    // into an oversized slab. Its original process-bounded height remains.
    return height >= minimum - EPSILON && height <= maximum + EPSILON ? float(height) : nominal_height;
}

inline double organic_support_flow_height_roundoff(float height)
{
    return height > 0.f ? 0.5 * std::max(
        double(std::nextafter(height, std::numeric_limits<float>::infinity())) - double(height),
        double(height) - double(std::nextafter(height, -std::numeric_limits<float>::infinity()))) : 0.;
}

// Choose the body head's machine plane before routing its branch. A nearest
// rounded nominal bottom may rise into the immutable interface by half a
// writer quantum. Enclose float-height representation only, then choose the
// highest legal plane on the writer lattice; source IFC Z/height stay intact.
inline double organic_support_contact_bearing_cap(double interface_top, float interface_height)
{
    const double quantum = GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)];
    const double top_units = std::round(organic_support_emitted_z(interface_top) / quantum);
    const double height_units = std::ceil((double(interface_height) -
        organic_support_flow_height_roundoff(interface_height)) / quantum);
    return (top_units - height_units) * quantum;
}

inline bool organic_support_emitted_cap_bears(double cap, double bottom, float flow_height = 0.f)
{
    // Immutable interface flow heights retain the process value. Two rounded
    // real caps can therefore leave up to one writer quantum between them.
    // This is the existing exported-slab bearing tolerance, not permission
    // for a positive volume intersection (collision checks remain separate).
    // Flow stores height as float. Enclose its original rounding interval,
    // too: .45f otherwise makes an exact 1 um gap larger by 0.000012 um.
    // This sub-grid representation error is not additional physical reach.
    const double height_roundoff = organic_support_flow_height_roundoff(flow_height);
    const double threshold = bottom - GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)] - height_roundoff;
    // Preserve that exact bound across the two floating subtractions forming
    // bottom and threshold; an equality at one quantum must remain equality.
    const double lower_bound = std::nextafter(std::nextafter(threshold,
        -std::numeric_limits<double>::infinity()), -std::numeric_limits<double>::infinity());
    return organic_support_emitted_z(cap) >= lower_bound;
}

inline bool organic_support_export_has_arc(const Polyline3 &source)
{
    return std::any_of(source.fitting_result.begin(), source.fitting_result.end(), [](const auto &fit) {
        return fit.path_type == EMovePathType::Arc_move_cw || fit.path_type == EMovePathType::Arc_move_ccw;
    });
}

// A sub-grid road can lose every XY move on the writer lattice. Its residual
// E-only command is not a line-width bearing footprint. Decide this before
// a candidate can consume coverage or become another road's foundation.
// Origins include the actual copy shift and nozzle offset in millimetres.
inline bool organic_support_has_emitted_xy(const Polyline &line, const std::vector<Vec2d> &origins)
{
    if (line.size() < 2 || origins.empty()) return false;
    const coord_t guaranteed_motion = coord_t(std::ceil(scale_(
        2. * GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)])));
    const Point &first = line.first_point();
    for (const Point &point : line.points)
        if (std::abs(point.x() - first.x()) >= guaranteed_motion ||
            std::abs(point.y() - first.y()) >= guaranteed_motion) return true;
    for (const Vec2d &origin : origins) {
        const auto quantized = [&](const Point &point) {
            const Vec2d world = unscale(point) + origin;
            return Vec2d(GCodeFormatter::quantize_xyz(world.x(), false), GCodeFormatter::quantize_xyz(world.y(), false));
        };
        const Vec2d start = quantized(first);
        if (std::none_of(line.points.begin() + 1, line.points.end(),
                [&](const Point &point) { return quantized(point) != start; })) return false;
    }
    return !origins.empty();
}

template<class Layers, class Consume>
inline void organic_support_for_model_landing(const Layers &layers, double bottom,
    double gap, double minimum_height, bool emitted, Consume &&consume)
{
    const double tolerance = emitted ? GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)] : EPSILON;
    const double landing = bottom - gap;
    const double first_z = landing - minimum_height - tolerance;
    const double last_z = landing + tolerance;
    // A raw model cap can lie on either side of its emitted rounding tie.
    // The halo is only an index query; every returned cap passes the original
    // model-gap interval in the actual output frame below.
    const double halo = emitted ? tolerance : 0.;
    auto first = std::lower_bound(layers.begin(), layers.end(), first_z - halo,
        [](const auto *layer, double z) { return layer->print_z < z; });
    for (; first != layers.end() && (*first)->print_z <= last_z + halo; ++first) {
        const double cap = emitted ? organic_support_emitted_z((*first)->print_z) : (*first)->print_z;
        if (cap >= first_z && cap <= last_z) consume(*first);
    }
}

inline void freeze_organic_support_linear_geometry(ExtrusionPath &path)
{
    path.polyline.fitting_result.clear();
    if (path.polyline.points.size() >= 2)
        path.polyline.fitting_result.push_back({0, path.polyline.points.size() - 1,
            EMovePathType::Linear_move, ArcSegment{}});
    if (is_support(path.role()) && path.overhang_degree != organic_support_template_marker &&
        path.overhang_degree != organic_support_bridge_height_marker)
        path.overhang_degree = organic_support_fitted_body_marker;
}

// Bearing and clearance concern the deposited curve, not the DP chords kept
// for wiping. The ordinary template already contains its final G2/G3 fits.
// Sample each such primitive once, with a bounded chord error, for the local
// polygon kernels. Linear source geometry and the published arc stay intact.
inline Polyline organic_support_deposited_polyline(const Polyline3 &source,
    double chord_error = scale_(0.001))
{
    if (source.fitting_result.empty()) return source.to_polyline();
    Polyline result;
    auto append = [&](const Point &point) {
        if (result.points.empty() || result.points.back() != point) result.points.push_back(point);
    };
    for (const auto &fit : source.fitting_result) {
        if (fit.start_point_index >= source.points.size() || fit.end_point_index >= source.points.size() ||
            fit.end_point_index < fit.start_point_index) continue;
        const Point start = source.points[fit.start_point_index].to_point();
        const Point end = source.points[fit.end_point_index].to_point();
        append(start);
        if ((fit.path_type != EMovePathType::Arc_move_cw && fit.path_type != EMovePathType::Arc_move_ccw) ||
            !fit.arc_data.is_valid()) {
            for (size_t i = fit.start_point_index + 1; i <= fit.end_point_index; ++i)
                append(source.points[i].to_point());
            continue;
        }
        const Vec2d center = fit.arc_data.center.cast<double>();
        const Vec2d a = start.cast<double>() - center, b = end.cast<double>() - center;
        const double radius = a.norm();
        if (!(radius > 0.) || !std::isfinite(radius)) { append(end); continue; }
        const double begin = std::atan2(a.y(), a.x());
        constexpr double tau = 6.283185307179586476925286766559;
        double sweep = std::atan2(b.y(), b.x()) - begin;
        if (fit.path_type == EMovePathType::Arc_move_ccw) {
            while (sweep <= 0.) sweep += tau;
        } else {
            while (sweep >= 0.) sweep -= tau;
        }
        const double step = 2. * std::acos(std::clamp(1. - chord_error / radius, -1., 1.));
        const size_t count = std::max<size_t>(1, size_t(std::ceil(std::abs(sweep) / std::max(step, 1e-6))));
        for (size_t i = 1; i < count; ++i) {
            const double angle = begin + sweep * double(i) / double(count);
            append(Point(coord_t(std::llround(center.x() + radius * std::cos(angle))),
                coord_t(std::llround(center.y() + radius * std::sin(angle)))));
        }
        append(end);
    }
    return result;
}

inline void prepare_organic_support_path_geometry(ExtrusionPath &path, bool fit_arcs, double resolution)
{
    if (path.polyline.points.size() < 2) return;
    if (path.polyline.fitting_result.empty()) {
        if (fit_arcs) path.simplify_by_fitting_arc(resolution);
        else path.simplify(resolution);
    }
    // A linear result is final too. Subsequent generic optimization must not
    // create a new curve after this road's generation constraints were proved.
    if (path.polyline.fitting_result.empty() && path.polyline.points.size() >= 2)
        freeze_organic_support_linear_geometry(path);
    if (is_support(path.role()) && path.overhang_degree != organic_support_template_marker &&
        path.overhang_degree != organic_support_bridge_height_marker)
        path.overhang_degree = organic_support_fitted_body_marker;
}

} // namespace Slic3r::TreeSupport3D
#endif
