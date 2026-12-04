#ifndef slic3r_OrganicSupportInteriorFloor_hpp_
#define slic3r_OrganicSupportInteriorFloor_hpp_

#include "libslic3r/Support/OrganicSupportPathBearing.hpp"

namespace Slic3r::TreeSupport3D {

// A positive-only, one-dimensional certificate: the complete centerline is
// strictly inside the original raw floor. Its starting sign and absence of
// any nearby boundary prove that it cannot leave that filled face. Ambiguous
// signs, large inputs, boundary crossings and exhausted budgets use Clipper.
class OrganicSupportInteriorFloor {
    AABBTreeLines::LinesDistancer<Linef> m_boundary;
    bool m_valid{false};
public:
    explicit OrganicSupportInteriorFloor(const Polygons &floor)
    {
        size_t count = 0;
        for (const auto &polygon : floor) count += polygon.size();
        if (count == 0) return;
        if (count > organic_support_certificate_max_edges) return;
        std::vector<Linef> lines;
        lines.reserve(count);
        for (const auto &polygon : floor)
            for (size_t i = 0; i < polygon.size(); ++i) {
                const Point &a = polygon[i], &b = polygon[(i + 1) % polygon.size()];
                if (a != b) lines.emplace_back(a.cast<double>(), b.cast<double>());
            }
        if (lines.empty()) return;
        m_boundary = AABBTreeLines::LinesDistancer<Linef>(std::move(lines));
        m_valid = true;
    }

    static bool can_certify(const Polygons &floor, const Polyline &line, double width)
    {
        return line.size() >= 2 && line.size() <= 128 && width > scale_(.04) &&
            Slic3r::contains(floor, line.first_point());
    }

    bool contains(const Polyline &line, double width) const
    {
        if (!m_valid) return false;
        if (line.size() < 2) return false;
        if (line.size() > 128) return false;
        if (width <= scale_(.04)) return false;
        const double guard = std::max(double(scale_(.005)), double(4 * SCALED_EPSILON));
        const double distance = m_boundary.distance_from_lines<true>(line.first_point().cast<double>());
        if (!std::isfinite(distance) || distance >= -guard) return false;
        size_t remaining = 512;
        for (size_t i = 1; i < line.size(); ++i) {
            const Linef segment(line[i - 1].cast<double>(), line[i].cast<double>());
            const Vec2d middle = .5 * (segment.a + segment.b);
            const double radius = .5 * (segment.b - segment.a).norm() + guard;
            const auto edges = m_boundary.all_lines_in_radius(middle, radius);
            if (edges.size() > remaining) return false;
            remaining -= edges.size();
            for (const size_t edge_index : edges) {
                const Linef &edge = m_boundary.get_line(edge_index);
                Vec2d point;
                if (line_alg::intersection(segment, edge, &point)) return false;
                const double separation = std::min({
                    line_alg::distance_to_squared(segment, edge.a), line_alg::distance_to_squared(segment, edge.b),
                    line_alg::distance_to_squared(edge, segment.a), line_alg::distance_to_squared(edge, segment.b)});
                if (!std::isfinite(separation) || separation <= guard * guard) return false;
            }
        }
        return true;
    }
};

} // namespace Slic3r::TreeSupport3D
#endif
