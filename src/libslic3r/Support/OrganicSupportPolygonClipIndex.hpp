#ifndef slic3r_OrganicSupportPolygonClipIndex_hpp_
#define slic3r_OrganicSupportPolygonClipIndex_hpp_

#include "../BoundingBox.hpp"
#include "../Point.hpp"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace Slic3r::TreeSupport3D {

// Reusable index for ClipperUtils::clip_clipper_polygon_with_subject_bbox.
// That operation removes vertices whose predecessor, vertex and successor
// share an outside half-plane. It does not intersect edges with the box.
// Index contiguous vertex ranges, including their one-vertex lookahead, so
// entire runs can be skipped without changing the retained vertices, their
// order, winding, integer coordinates or the final seam rule.
class OrganicSupportPolygonClipIndex {
public:

    OrganicSupportPolygonClipIndex() = default;
    explicit OrganicSupportPolygonClipIndex(const Points &points) {
        constexpr size_t minimum_vertices = 128;
        if (points.size() >= minimum_vertices) {
            m_nodes.reserve(4 * (points.size() / leaf_vertices + 1));
            build(points, 0, points.size() - 1);
        }
    }

    bool empty() const { return m_nodes.empty(); }
    size_t bytes() const { return m_nodes.capacity() * sizeof(Node); }

    // Visit only original edges. The range bounds include the last edge's
    // successor, so the same tree also encloses the complete edge boxes.
    template<class Visit>
    bool visit_edges(const Points &points, const BoundingBox &window, Visit &&visit, bool closed = true) const
    {
        if (points.size() < (closed ? 3 : 2)) return true;
        auto edge = [&](const Point &a, const Point &b) {
            return a == b || std::max(a.x(), b.x()) < window.min.x() ||
                std::min(a.x(), b.x()) > window.max.x() || std::max(a.y(), b.y()) < window.min.y() ||
                std::min(a.y(), b.y()) > window.max.y() || visit(a, b);
        };
        if (m_nodes.empty()) {
            for (size_t i = 0; i + 1 < points.size(); ++i)
                if (!edge(points[i], points[i + 1])) return false;
        } else {
            auto walk = [&](auto &&self, size_t index) -> bool {
                const Node &node = m_nodes[index];
                if (!node.bounds.overlap(window)) return true;
                if (node.left != no_child)
                    return self(self, node.left) && self(self, node.right);
                for (size_t i = node.begin; i < node.end; ++i)
                    if (!edge(points[i], points[i + 1])) return false;
                return true;
            };
            if (!walk(walk, 0)) return false;
        }
        return !closed || edge(points.back(), points.front());
    }

    Points clip(const Points &points, const BoundingBox &box) const {
        Points result;
        if (points.size() < 3 || m_nodes.empty()) return result;
        int previous = sides(points.back(), box);
        auto visit = [&](auto &&self, size_t index) -> void {
            const Node &node = m_nodes[index];
            // Every point in this range, AND its successor, is outside a
            // common side of the box with the last retained predecessor.
            if ((previous & outside_sides(node.bounds, box)) != 0) {
                return;
            }
            if (box.contains(node.bounds.min) && box.contains(node.bounds.max)) {
                result.insert(result.end(), points.begin() + node.begin, points.begin() + node.end);
                previous = 0;
                return;
            }
            if (node.left != no_child) {
                self(self, node.left);
                self(self, node.right);
                return;
            }
            for (size_t i = node.begin; i < node.end; ++i) {
                const int current = sides(points[i], box);
                const int next = sides(points[i + 1], box);
                if (current == 0 || (previous & current & next) == 0) {
                    result.push_back(points[i]);
                    previous = current;
                }
            }
        };
        visit(visit, 0);
        // Match the original seam handling, including its empty-output case.
        if (!result.empty()) {
            const int current = sides(points.back(), box);
            const int next = sides(result.front(), box);
            if (current == 0 || (previous & current & next) == 0)
                result.push_back(points.back());
        }
        return result;
    }

private:
    static constexpr size_t leaf_vertices = 32;
    static constexpr size_t no_child = size_t(-1);
    struct Node {
        BoundingBox bounds;
        size_t begin, end, left{no_child}, right{no_child};
    };
    std::vector<Node> m_nodes;

    static int sides(const Point &point, const BoundingBox &box) {
        return int(point.x() < box.min.x()) + 2 * int(point.x() > box.max.x()) +
            4 * int(point.y() > box.max.y()) + 8 * int(point.y() < box.min.y());
    }
    static int outside_sides(const BoundingBox &range, const BoundingBox &box) {
        return int(range.max.x() < box.min.x()) + 2 * int(range.min.x() > box.max.x()) +
            4 * int(range.min.y() > box.max.y()) + 8 * int(range.max.y() < box.min.y());
    }
    size_t build(const Points &points, size_t begin, size_t end) {
        const size_t index = m_nodes.size();
        m_nodes.push_back({BoundingBox{}, begin, end});
        if (end - begin <= leaf_vertices) {
            BoundingBox &bounds = m_nodes[index].bounds;
            bounds.min = bounds.max = points[begin];
            bounds.defined = true;
            for (size_t i = begin + 1; i <= end; ++i) {
                bounds.min = bounds.min.cwiseMin(points[i]);
                bounds.max = bounds.max.cwiseMax(points[i]);
            }
        } else {
            const size_t middle = begin + (end - begin) / 2;
            const size_t left = build(points, begin, middle);
            const size_t right = build(points, middle, end);
            m_nodes[index].left = left;
            m_nodes[index].right = right;
            m_nodes[index].bounds = m_nodes[left].bounds;
            m_nodes[index].bounds.min = m_nodes[left].bounds.min.cwiseMin(m_nodes[right].bounds.min);
            m_nodes[index].bounds.max = m_nodes[left].bounds.max.cwiseMax(m_nodes[right].bounds.max);
        }
        return index;
    }
};

} // namespace Slic3r::TreeSupport3D
#endif
