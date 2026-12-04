#ifndef slic3r_OrganicSupportFloorIdentity_hpp_
#define slic3r_OrganicSupportFloorIdentity_hpp_

#include "../Polygon.hpp"
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace Slic3r::TreeSupport3D {

// Road-local identities of immutable, borrowed provider clips. The caller keeps
// every clip at a stable address and unchanged until this table is destroyed.
// An empty vector contributes no operands; a vector containing empty polygons
// is still an operand stream. Hashes only select buckets, never prove equality.
class OrganicSupportFloorIdentity {
public:
    using Identity = const Polygons *;
    static bool same(const Polygons &a, const Polygons &b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i].points != b[i].points) return false;
        return true;
    }
    Identity identify(const Polygons &clip) {
        if (clip.empty()) return nullptr;
        // A road usually sees only a few providers. Compare them directly
        // before hashing every vertex and allocating a hash table.
        if (m_buckets.empty()) {
            for (size_t i = 0; i < m_inline_count; ++i) {
                const Identity previous = m_inline[i];
                if (previous == &clip || same(*previous, clip)) return previous;
            }
            if (m_inline_count < m_inline.size()) {
                m_inline[m_inline_count++] = &clip;
                return &clip;
            }
            for (const Identity previous : m_inline)
                m_buckets[hash(*previous)].push_back(previous);
        }
        auto &bucket = m_buckets[hash(clip)];
        for (Identity previous : bucket)
            if (previous == &clip || same(*previous, clip)) return previous;
        bucket.push_back(&clip);
        return &clip;
    }
private:
    static uint64_t hash(const Polygons &input) {
        uint64_t value = 1469598103934665603ULL;
        auto word = [&](uint64_t word) { value ^= word; value *= 1099511628211ULL; };
        word(input.size());
        for (const Polygon &polygon : input) {
            word(polygon.size());
            for (const Point &point : polygon.points) { word(uint64_t(point.x())); word(uint64_t(point.y())); }
        }
        return value;
    }
    std::array<Identity, 8> m_inline{};
    size_t m_inline_count{0};
    std::unordered_map<uint64_t, std::vector<Identity>> m_buckets;
};
}
#endif
