#ifndef slic3r_OrganicSupportFrontierAgenda_hpp_
#define slic3r_OrganicSupportFrontierAgenda_hpp_

#include "../AABBTreeIndirect.hpp"
#include "../BoundingBox.hpp"

#include <cassert>
#include <optional>
#include <set>
#include <vector>

namespace Slic3r::TreeSupport3D {

// Keep the legacy fixed-point walk's (round, source index) order while only
// revisiting roads whose real floor window changed. A newly enabled earlier
// source waits for the next round; processing it immediately changes ownership.
class OrganicSupportFrontierAgenda {
    using Tree = AABBTreeIndirect::Tree<2, coord_t>;
    Tree m_tree;
    std::vector<BoundingBox> m_windows;
    std::vector<size_t> m_unbounded;
    size_t m_size{0}, m_cursor{0};
    bool m_have_cursor{false}, m_after_pass{false};
    std::set<size_t> m_ready, m_next;

public:
    void rebuild(const std::vector<BoundingBox> &windows, const std::vector<uint8_t> &bounded)
    {
        assert(windows.size() == bounded.size());
        m_size = windows.size();
        m_windows = windows;
        m_tree.clear();
        m_unbounded.clear();
        std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
        boxes.reserve(m_size);
        for (size_t i = 0; i < m_size; ++i) {
            if (!bounded[i] || !windows[i].defined) m_unbounded.push_back(i);
            else boxes.emplace_back(i, windows[i]);
        }
        m_tree.build_modify_input(boxes);
    }

    void restart()
    {
        m_ready.clear();
        m_next.clear();
        for (size_t i = 0; i < m_size; ++i) m_next.insert(i);
        m_have_cursor = false;
        m_after_pass = true;
    }

    void begin_round()
    {
        assert(m_ready.empty());
        m_ready.swap(m_next);
        m_have_cursor = false;
        m_after_pass = false;
    }

    std::optional<size_t> pop()
    {
        if (m_ready.empty()) return std::nullopt;
        const size_t index = *m_ready.begin();
        m_ready.erase(m_ready.begin());
        m_cursor = index;
        m_have_cursor = true;
        return index;
    }

    template<class Consume>
    void for_each_ready(size_t limit, Consume &&consume) const
    {
        for (size_t index : m_ready) {
            if (limit == 0) break;
            --limit;
            consume(index);
        }
    }

    void end_round()
    {
        assert(m_ready.empty());
        m_after_pass = true;
    }

    void schedule(size_t index)
    {
        assert(index < m_size);
        if (m_after_pass || (m_have_cursor && index <= m_cursor)) m_next.insert(index);
        else m_ready.insert(index);
    }

    template<class Consume>
    void for_affected(const BoundingBox &added, Consume &&consume) const
    {
        if (!added.defined) {
            for (size_t i = 0; i < m_size; ++i) consume(i);
            return;
        }
        for (const size_t i : m_unbounded) consume(i);
        const Tree::BoundingBox query(added.min, added.max);
        AABBTreeIndirect::traverse(m_tree,
            [&query](const Tree::Node &node) { return node.bbox.intersects(query); },
            [&](const Tree::Node &node) {
                // BoundingBoxWrapper pads leaves for conservative indexing.
                // The original wake predicate uses the unpadded window.
                if (m_windows[node.idx].overlap(added)) consume(node.idx);
                return true;
            });
    }
};

} // namespace Slic3r::TreeSupport3D

#endif
