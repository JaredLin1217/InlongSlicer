#ifndef slic3r_OrganicSupportRoadIntervals_hpp_
#define slic3r_OrganicSupportRoadIntervals_hpp_

#include "OrganicSupportPathBearing.hpp"
#include <boost/container/small_vector.hpp>
#include <clipper2/clipper.core.h>
#include <cmath>
#include <limits>
#include <optional>

namespace Slic3r::TreeSupport3D {

inline constexpr double organic_support_interval_guard_mm = 0.01;
inline constexpr double organic_support_overlap_area_mm2 = 0.1;

// A proof on the candidate centerline. Original rings and their edge indexes
// are borrowed from the same deposited operands used by the exact mask.
class OrganicSupportRoadIntervals {
    using Interval = std::pair<double, double>;
    using Intervals = boost::container::small_vector<Interval, 32>;
    using Neighbours = boost::container::small_vector<const OrganicSupportPolygonGeometry *, 4>;
    struct Segment {
        Vec2d origin, direction;
        double length_squared;
        BoundingBox bounds;
    };
    boost::container::small_vector<Segment, 8> m_segments;
    BoundingBox m_bounds;

    static bool clip_interval(Interval &range, double value, double delta, double low, double high)
    {
        if (delta == 0.) return low <= value && value <= high;
        const double a = (low - value) / delta, b = (high - value) / delta;
        range.first = std::max(range.first, std::min(a, b));
        range.second = std::min(range.second, std::max(a, b));
        return range.first <= range.second;
    }

    static std::optional<Interval> strip_interval(const Segment &segment, const Vec2d &start,
        const Vec2d &edge, double radius)
    {
        const Vec2d normal(-edge.y(), edge.x());
        const Vec2d relative = segment.origin - start;
        const double length_squared = edge.squaredNorm();
        const double band = radius * std::sqrt(length_squared);
        Interval interval{0., 1.};
        if (clip_interval(interval, relative.dot(edge), segment.direction.dot(edge), 0., length_squared) &&
            clip_interval(interval, relative.dot(normal), segment.direction.dot(normal), -band, band))
            return interval;
        return std::nullopt;
    }

    static std::optional<Interval> disk_interval(const Segment &segment, const Vec2d &center, double radius_squared)
    {
        const Vec2d relative = center - segment.origin;
        const double along = relative.dot(segment.direction) / segment.length_squared;
        const double cross = relative.x() * segment.direction.y() - relative.y() * segment.direction.x();
        const double remaining = radius_squared - cross * cross / segment.length_squared;
        if (remaining < 0.) return std::nullopt;
        const double extent = std::sqrt(remaining / segment.length_squared);
        if (along + extent < 0. || along - extent > 1.) return std::nullopt;
        return Interval{std::max(0., along - extent), std::min(1., along + extent)};
    }

    static bool inside_capsule(const Vec2d &relative, const Vec2d &edge, double edge_squared, double radius_squared)
    {
        const double projection = relative.dot(edge);
        if (projection <= 0.) return relative.squaredNorm() <= radius_squared;
        if (projection >= edge_squared) return (relative - edge).squaredNorm() <= radius_squared;
        const double cross = relative.x() * edge.y() - relative.y() * edge.x();
        return cross * cross <= radius_squared * edge_squared;
    }

    static bool intersects_box(const Segment &segment, const BoundingBox &box)
    {
        Interval interval{0., 1.};
        return clip_interval(interval, segment.origin.x(), segment.direction.x(), box.min.x(), box.max.x()) &&
               clip_interval(interval, segment.origin.y(), segment.direction.y(), box.min.y(), box.max.y());
    }

    static bool bounded(const OrganicSupportPolygonGeometry &geometry)
    {
        return geometry.bounds.defined && (geometry.bounds.min.array() >= -coordinate_limit).all() &&
            (geometry.bounds.max.array() <= coordinate_limit).all();
    }

    // Nonzero winding of the original rings at a witness point. Use a
    // horizontal query on the existing edge index, including both hole and
    // outer rings. Exhausting the budget leaves an unresolved result.
    static std::optional<bool> contains_raw(const OrganicSupportPolygonGeometry &geometry, size_t first_polygon,
        const Point &point, size_t &remaining)
    {
        using Clipper2Lib::Point64;
        BoundingBox point_box(point, point);
        point_box.defined = true;
        int64_t winding = 0;
        const bool known = geometry.visit_window(point_box, first_polygon, [&](size_t index) {
            BoundingBox ray(Point(geometry.polygon_bounds[index].min.x(), point.y()), point);
            ray.defined = true;
            const Point64 p(point.x(), point.y());
            return geometry.clipping_indexes[index].visit_edges(geometry.polygons[index].points, ray,
                [&](const Point &a, const Point &b) {
                    if (remaining == 0) return false;
                    --remaining;
                    if (a.y() == point.y() && b.y() == point.y())
                        return point.x() < std::min(a.x(), b.x()) || point.x() > std::max(a.x(), b.x());
                    if ((a.y() <= point.y()) == (b.y() <= point.y())) return true;
                    const int side = Clipper2Lib::CrossProductSign(Point64(a.x(), a.y()), Point64(b.x(), b.y()), p);
                    if (side == 0) return false;
                    if (a.y() < b.y() && side < 0) --winding;
                    if (a.y() > b.y() && side > 0) ++winding;
                    return true;
                });
        });
        return known ? std::optional<bool>(winding != 0) : std::nullopt;
    }

    static std::optional<Intervals> project_segment(const Segment &segment, const Neighbours &providers,
        double radius, size_t &remaining, bool require_complete)
    {
        const BoundingBox window = segment.bounds.inflated(coord_t(std::ceil(radius)));
        const double radius_squared = radius * radius;
        Intervals spans;
        bool complete = false;
        auto add = [&](const std::optional<Interval> &interval) {
            if (!interval) return;
            if (interval->first == 0. && interval->second == 1.) complete = true;
            else spans.push_back(*interval);
        };
        bool scanned = true;
        for (const auto *provider : providers) {
            scanned = provider->visit_window(window, 0, [&](size_t index) {
                return provider->clipping_indexes[index].visit_edges(provider->polygons[index].points, window,
                    [&](const Point &from, const Point &to) {
                        if (remaining == 0 || spans.size() >= 128) return false;
                        --remaining;
                        const Vec2d start = from.cast<double>(), edge = to.cast<double>() - start;
                        const Vec2d relative = segment.origin - start;
                        const double edge_squared = edge.squaredNorm();
                        if (inside_capsule(relative, edge, edge_squared, radius_squared) &&
                            inside_capsule(relative + segment.direction, edge, edge_squared, radius_squared)) {
                            complete = true;
                            return false;
                        }
                        add(strip_interval(segment, start, edge, radius));
                        if (!complete) add(disk_interval(segment, start, radius_squared));
                        return !complete && remaining > 0 && spans.size() < 128;
                    });
            });
            if (!scanned) break;
        }
        if (complete) return Intervals{{0., 1.}};
        if (!scanned && !require_complete) return std::nullopt;
        std::sort(spans.begin(), spans.end());
        Intervals result;
        auto merge = [&](const Interval &span) {
            if (result.empty() || span.first > result.back().second) result.push_back(span);
            else result.back().second = std::max(result.back().second, span.second);
        };
        auto close_gap = [&](double from, double to) {
            if (from >= to) return true;
            if (!scanned) return false;
            // A boundary crossing is inside one of the projected capsules.
            // Winding at a midpoint classifies the entire intervening span.
            const Vec2d middle = segment.origin + .5 * (from + to) * segment.direction;
            const Point point(coord_t(std::llround(middle.x())), coord_t(std::llround(middle.y())));
            bool unresolved = false;
            for (const auto *provider : providers) {
                const auto inside = contains_raw(*provider, 0, point, remaining);
                if (inside.value_or(false)) { merge({from, to}); return true; }
                unresolved |= !inside.has_value();
            }
            return !require_complete && !unresolved;
        };
        double end = 0.;
        for (const Interval &span : spans) {
            if (!close_gap(end, span.first)) return std::nullopt;
            merge(span);
            end = std::max(end, span.second);
        }
        return close_gap(end, 1.) ? std::optional<Intervals>(std::move(result)) : std::nullopt;
    }

public:
    struct DepositedRoad {
        const Points &points;
        const OrganicSupportPolygonClipIndex &index;
        const BoundingBox &bounds;
        double reach;
    };

    // A deposited road is the union of capsules along its extrusion
    // centerline. Project their strips and caps directly onto each new edge.
    // A complete result retains the original extrusion, including fitted arcs.
    template<class Roads>
    static std::optional<Polylines> clip_to_deposited_roads(const Polyline &line, const Roads &roads, bool gaps = false)
    {
        Polylines parts;
        bool changed = false;
        bool joins_previous = false;
        for (size_t i = 1; i < line.size(); ++i) {
            const Point &a = line[i - 1], &b = line[i];
            if (a == b)
                continue;
            const Vec2d direction = (b - a).cast<double>();
            BoundingBox bounds(a.cwiseMin(b), a.cwiseMax(b));
            bounds.defined = true;
            const Segment segment{Vec2d::Zero(), direction, direction.squaredNorm(), bounds};
            Intervals intervals;
            bool complete = false;
            for (const DepositedRoad &road : roads) {
                const BoundingBox window = bounds.inflated(std::ceil(road.reach));
                if (!window.overlap(road.bounds))
                    continue;
                const double radius_squared = sqr(road.reach);
                const auto add = [&](const std::optional<Interval> &span) {
                    if (span)
                        intervals.push_back(*span);
                };
                // Use a frame relative to this edge, preserving precision
                // for small contacts anywhere on a large build plate.
                road.index.visit_edges(road.points, window, [&](const Point &from, const Point &to) {
                    const Vec2d start = (from - a).cast<double>(), edge = (to - from).cast<double>();
                    const double length_squared = edge.squaredNorm();
                    complete = inside_capsule(-start, edge, length_squared, radius_squared) &&
                        inside_capsule(direction - start, edge, length_squared, radius_squared);
                    if (complete)
                        return false;
                    add(strip_interval(segment, start, edge, road.reach));
                    add(disk_interval(segment, start, radius_squared));
                    add(disk_interval(segment, start + edge, radius_squared));
                    return true;
                }, false);
                if (complete)
                    break;
            }
            if (!complete) {
                std::sort(intervals.begin(), intervals.end());
                size_t count = 0;
                for (const Interval span : intervals)
                    if (count > 0 && span.first <= intervals[count - 1].second)
                        intervals[count - 1].second = std::max(span.second, intervals[count - 1].second);
                    else
                        intervals[count++] = span;
                intervals.resize(count);
                complete = count == 1 && intervals.front() == Interval{0., 1.};
            }
            if (gaps) {
                if (complete) {
                    joins_previous = false;
                    continue;
                }
                // A hole in the union is a local load on a lower road.
                double last = 0.;
                size_t n = 0;
                for (const auto [lo, hi] : intervals) {
                    if (last < lo)
                        intervals[n++] = {last, lo};
                    last = hi;
                }
                intervals.resize(n);
                if (last < 1.)
                    intervals.emplace_back(last, 1.);
            }
            if (!changed) {
                if (complete)
                    continue;
                changed = true;
                if (!gaps && i > 1)
                    parts.emplace_back(Points(line.points.begin(), line.points.begin() + i));
                joins_previous = !parts.empty();
            }
            if (complete) {
                intervals.clear();
                intervals.emplace_back(0., 1.);
            }
            const auto point_at = [&](double fraction) {
                const Vec2d delta = fraction * direction;
                return Point(a.x() + coord_t(std::llround(delta.x())), a.y() + coord_t(std::llround(delta.y())));
            };
            for (const auto [start, end] : intervals) {
                const Point from = point_at(start), to = point_at(end);
                if (from == to)
                    continue;
                if (joins_previous && start == 0. && parts.back().back() == from)
                    parts.back().points.push_back(to);
                else
                    parts.emplace_back(from, to);
            }
            joins_previous = !parts.empty() && !intervals.empty() && intervals.back().second == 1.;
        }
        if (!changed)
            return std::nullopt;
        return parts;
    }

    // Keep arithmetic relative to the candidate and keep the speculative work
    // bounded. Unusual coordinate ranges or long contours use the exact mask.
    static constexpr coord_t coordinate_limit =
        coord_t(std::min(int64_t(1) << 39, int64_t(std::numeric_limits<coord_t>::max()) / 8));

    explicit OrganicSupportRoadIntervals(const Polyline &line)
    {
        if (line.size() < 2 || line.size() > 97) return;
        for (const Point &point : line.points)
            if ((point.array() < -coordinate_limit).any() ||
                (point.array() > coordinate_limit).any())
                return;
        for (size_t i = 1; i < line.size(); ++i) {
            const Point &a = line[i - 1], &b = line[i];
            if (a == b) continue;
            const Vec2d direction = b.cast<double>() - a.cast<double>();
            BoundingBox bounds(a.cwiseMin(b), a.cwiseMax(b));
            bounds.defined = true;
            m_bounds.merge(bounds);
            m_segments.push_back({a.cast<double>(), direction, direction.squaredNorm(), bounds});
        }
    }

    bool usable() const { return !m_segments.empty(); }

    bool clear_of(const OrganicSupportPolygonGeometry &geometry, size_t first_polygon, coord_t halo) const
    {
        if (!usable() || halo < 0 || halo > coordinate_limit) return false;
        if (first_polygon >= geometry.polygons.size()) return true;
        if (!bounded(geometry)) return false;
        if (!geometry.bounds.overlap(m_bounds.inflated(halo))) return true;
        size_t remaining_edges = 256;
        // The integer window is the broad phase. A diagonal edge can cross
        // that window without its rounded clearance reaching the centerline.
        const double radius = double(halo) + 2. * SCALED_EPSILON;
        const double radius_squared = radius * radius;
        return std::all_of(m_segments.begin(), m_segments.end(), [&](const Segment &segment) {
            const BoundingBox window = segment.bounds.inflated(halo);
            bool nearby = false;
            const bool far_from_edges = geometry.visit_window(window, first_polygon, [&](size_t index) {
                if (!intersects_box(segment, geometry.polygon_bounds[index].inflated(halo))) return true;
                nearby = true;
                return geometry.clipping_indexes[index].visit_edges(geometry.polygons[index].points, window,
                    [&](const Point &a, const Point &b) {
                        if (remaining_edges == 0) return false;
                        --remaining_edges;
                        const BoundingBox edge(a.cwiseMin(b), a.cwiseMax(b));
                        if (!intersects_box(segment, edge.inflated(halo))) return true;
                        const Vec2d start = a.cast<double>(), end = b.cast<double>();
                        return !strip_interval(segment, start, end - start, radius) &&
                            !disk_interval(segment, start, radius_squared) &&
                            !disk_interval(segment, end, radius_squared);
                    });
            });
            if (!far_from_edges) return false;
            if (!nearby) return true;
            const Point start(coord_t(segment.origin.x()), coord_t(segment.origin.y()));
            const auto inside = contains_raw(geometry, first_polygon, start, remaining_edges);
            return inside && !*inside;
        });
    }

    // Each provider is a complete, already printed floor with its hole rings.
    // Its boundary is real material. Shrink the round reach by the coordinate
    // guard before projecting edge strips and endpoint disks onto the road.
    // Gaps outside all edge bands can also be covered by the raw interior.
    // Only complete coverage is published; unresolved spans use exact clips.
    template<class Providers>
    bool covered_by(const Providers &providers, double reach) const
    {
        const double radius = reach - scale_(organic_support_interval_guard_mm);
        if (!usable() || !(radius > 0.) || radius >= coordinate_limit || providers.empty()) return false;
        const auto halo = coord_t(std::ceil(radius));
        Neighbours nearby;
        const BoundingBox road_window = m_bounds.inflated(halo);
        for (const OrganicSupportPolygonGeometry *provider : providers)
            if (bounded(*provider) && provider->bounds.overlap(road_window))
                nearby.push_back(provider);
        if (nearby.empty()) return false;
        size_t remaining_edges = 768;
        return std::all_of(m_segments.begin(), m_segments.end(), [&](const Segment &segment) {
            return project_segment(segment, nearby, radius, remaining_edges, true).has_value();
        });
    }

    // Construct only support backed by the inner band. Callers that retain
    // existing path endpoints can require the outer band to agree as well.
    template<class Providers>
    std::optional<Polylines> clip_supported(const Providers &providers, double reach, bool match_endpoints = true) const
    {
        return clip_projected(providers, reach, match_endpoints, false);
    }

    // Emit the gaps outside an outer bound on the material and its clearance.
    // Incomplete edge traversal never yields a clearance certificate.
    template<class Providers>
    std::optional<Polylines> clip_clear(const Providers &providers, double clearance) const
    {
        return clip_projected(providers, clearance, false, true);
    }

private:
    template<class Providers>
    std::optional<Polylines> clip_projected(const Providers &providers, double reach, bool match_endpoints, bool clearance) const
    {
        const double guard = scale_(.002) + 4. * SCALED_EPSILON;
        const double inner = reach - guard, outer = reach + guard;
        if (!usable() || (match_endpoints && m_segments.size() > 32) || !(inner > 0.) || outer >= coordinate_limit)
            return std::nullopt;
        const BoundingBox window = m_bounds.inflated(coord_t(std::ceil(outer)));
        Neighbours nearby;
        for (const OrganicSupportPolygonGeometry *provider : providers) {
            if (provider->polygons.empty()) continue;
            if (!bounded(*provider)) return std::nullopt;
            if (provider->bounds.overlap(window)) nearby.push_back(provider);
        }
        Polylines pieces;
        if (nearby.empty() && !clearance) return pieces;
        size_t remaining_edges = 768;
        bool joins_previous = false;
        for (const Segment &segment : m_segments) {
            auto intervals = project_segment(segment, nearby, clearance ? outer : inner, remaining_edges, false);
            if (!intervals) return std::nullopt;
            if (match_endpoints) {
                const auto upper = project_segment(segment, nearby, outer, remaining_edges, false);
                if (!upper || intervals->size() != upper->size()) return std::nullopt;
                const double margin = (scale_(.0065) - 2. * SCALED_EPSILON) / std::sqrt(segment.length_squared);
                for (size_t i = 0; i < intervals->size(); ++i)
                    if (std::abs((*intervals)[i].first - (*upper)[i].first) > margin ||
                        std::abs((*intervals)[i].second - (*upper)[i].second) > margin) return std::nullopt;
            }
            if (clearance) {
                Intervals outside;
                double end = 0.;
                for (const auto &[first, last] : *intervals) {
                    if (first > end) outside.emplace_back(end, first);
                    end = last;
                }
                if (end < 1.) outside.emplace_back(end, 1.);
                intervals = std::move(outside);
            }
            auto point_at = [&](double fraction) {
                const Vec2d at = segment.origin + fraction * segment.direction;
                return Point(coord_t(std::llround(at.x())), coord_t(std::llround(at.y())));
            };
            for (size_t i = 0; i < intervals->size(); ++i) {
                const auto &[start, end] = (*intervals)[i];
                const Point a = point_at(start), b = point_at(end);
                if (a == b) return std::nullopt;
                if (i == 0 && start == 0. && joins_previous && pieces.back().back() == a) pieces.back().points.push_back(b);
                else pieces.emplace_back(a, b);
            }
            joins_previous = !intervals->empty() && intervals->back().second == 1.;
        }
        return pieces;
    }
};

inline double organic_support_overlap_area_limit()
{
    return organic_support_overlap_area_mm2 * sqr(scale_(1.));
}

// Upper bound before any winding union or intersection. Summing outward
// rounded boxes also bounds an operand with disjoint islands or holes.
inline bool organic_support_overlap_may_exceed(const BoundingBox &bead, const OrganicSupportPolygonGeometry &material)
{
    if (material.polygons.empty()) return false;
    if (!bead.defined || !material.bounds.defined) return true;
    const auto upper_area = [&](const BoundingBox &box) {
        const Point lo = bead.min.cwiseMax(box.min), hi = bead.max.cwiseMin(box.max);
        if (hi.x() < lo.x() || hi.y() < lo.y()) return 0.;
        const double guard = 4. * SCALED_EPSILON;
        return (double(hi.x()) - double(lo.x()) + guard) * (double(hi.y()) - double(lo.y()) + guard);
    };
    const double limit = organic_support_overlap_area_limit();
    if (upper_area(material.bounds) <= limit) return false;
    double bound = 0.;
    return !material.visit_window(bead, 0, [&](size_t index) {
        bound += upper_area(material.polygon_bounds[index]);
        return bound <= limit;
    });
}

inline bool organic_support_overlap_exceeds(const Polygons &bead, const Polygons &local, coord_t erosion)
{
    const Polygons overlap = intersection(bead, local);
    return area(overlap) > organic_support_overlap_area_limit() && !offset(overlap, -double(erosion)).empty();
}

} // namespace Slic3r::TreeSupport3D
#endif
