#ifndef slic3r_OrganicSupportStraightSegment_hpp_
#define slic3r_OrganicSupportStraightSegment_hpp_

#include <clipper2/clipper.core.h>

#include <algorithm>
#include <cstdint>

namespace Slic3r::TreeSupport3D {

enum class StraightSegmentRegion { Boundary, Inside, Outside };

// Classify the full parameter interval [0, 1] of a straight road. A boundary
// can affect the answer only if its guarded box meets that interval. In that
// case retain the original integer clip, including its open-boundary rules.
// When there is no boundary event, the signed winding at the start holds for
// the entire road, including when the enclosing component has holes.
template<class Point, class Polygons>
StraightSegmentRegion organic_support_straight_segment_region(
    const Point &first, const Point &last, const Polygons &polygons, int64_t guard)
{
    using Clipper2Lib::Point64;
    constexpr int64_t limit = int64_t(1) << 40;
    const auto bounded = [limit](const Point &point) {
        return point.x() >= -limit && point.x() <= limit && point.y() >= -limit && point.y() <= limit;
    };
    if (!bounded(first) || !bounded(last) || guard < 4 || guard > (limit >> 2) ||
        (first.x() == last.x() && first.y() == last.y()))
        return StraightSegmentRegion::Boundary;
    const Point64 start(first.x(), first.y());
    const int64_t dx = int64_t(last.x()) - start.x, dy = int64_t(last.y()) - start.y;
    const int64_t min_x = std::min<int64_t>(start.x, last.x()), max_x = std::max<int64_t>(start.x, last.x());
    const int64_t min_y = std::min<int64_t>(start.y, last.y()), max_y = std::max<int64_t>(start.y, last.y());
    const double inverse_x = dx ? 1.0 / double(dx) : 0.0;
    const double inverse_y = dy ? 1.0 / double(dy) : 0.0;
    int64_t winding = 0;
    for (const auto &polygon : polygons) {
        if (polygon.points.size() < 3) continue;
        const auto *previous = &polygon.points.back();
        if (!bounded(*previous)) return StraightSegmentRegion::Boundary;
        for (const auto &current : polygon.points) {
            if (!bounded(current)) return StraightSegmentRegion::Boundary;
            const Point64 a(previous->x(), previous->y()), b(current.x(), current.y());
            previous = &current;
            if (a == b) continue;
            const int64_t left = std::min(a.x, b.x) - guard, right = std::max(a.x, b.x) + guard;
            const int64_t bottom = std::min(a.y, b.y) - guard, top = std::max(a.y, b.y) + guard;
            if (left <= max_x && right >= min_x && bottom <= max_y && top >= min_y) {
                double enter = 0.0, leave = 1.0;
                if (dx) {
                    enter = std::max(enter, double((dx > 0 ? left : right) - start.x) * inverse_x);
                    leave = std::min(leave, double((dx > 0 ? right : left) - start.x) * inverse_x);
                }
                if (dy) {
                    enter = std::max(enter, double((dy > 0 ? bottom : top) - start.y) * inverse_y);
                    leave = std::min(leave, double((dy > 0 ? top : bottom) - start.y) * inverse_y);
                }
                // Treat a one-ulp interval separation as a possible touch.
                if (enter <= leave + 1e-12) return StraightSegmentRegion::Boundary;
            }
            if ((a.y <= start.y) != (b.y <= start.y)) {
                const int side = Clipper2Lib::CrossProductSign(a, b, start);
                if (a.y < b.y && side > 0) ++winding;
                if (b.y < a.y && side < 0) --winding;
            }
        }
    }
    return winding == 0 ? StraightSegmentRegion::Outside : StraightSegmentRegion::Inside;
}

} // namespace Slic3r::TreeSupport3D

#endif
