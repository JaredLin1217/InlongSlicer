#ifndef slic3r_ClipperUnionOffset_hpp_
#define slic3r_ClipperUnionOffset_hpp_

#include "ClipperUtils.hpp"
#include <clipper2/clipper.core.h>
#include <utility>

namespace Slic3r {

// Ordered union followed by the regular offset, sharing the integer paths.
Polygons offset_union(const Polygons &subject, float delta,
    JoinType join_type = DefaultJoinType, double limit = DefaultMiterLimit);

// Retain ordered outside fragments and report whether the same line has an
// inside fragment. Open intersection and difference share their sweep.
std::pair<Polylines, bool> diff_pl_with_intersection(const Polyline &subject, const Polygons &mask);

// Keep the canonical closed operands in the kernel's coordinate layout.
class PreparedPolygonUnion {
public:
    explicit PreparedPolygonUnion(const Polygons &subject);
    Polygons polygons() const;
    Polygons offset(float delta, JoinType join_type, double limit) const;
    size_t allocated_bytes() const;

private:
    Clipper2Lib::Paths64 m_paths;
};

}
#endif
