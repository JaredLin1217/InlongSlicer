#ifndef slic3r_OrganicSupportPathWindow_hpp_
#define slic3r_OrganicSupportPathWindow_hpp_
#include "libslic3r/Support/OrganicSupportPathBearing.hpp"

namespace Slic3r::TreeSupport3D {
// Retain a conservative union of segment boxes around
// the ACTUAL road, instead of its large enclosing rectangle. Removing a raw
// operand disjoint from this band cannot change winding or rounded reach at
// the road. Signed hole operands use the same test and retain original order.
class OrganicSupportPathWindow {
    using Tree=AABBTreeIndirect::Tree<2,coord_t>;
    Tree m_tree;
    bool m_valid{false};
public:
    OrganicSupportPathWindow(const Polyline&source,coord_t margin) {
        if(source.size()<2||source.size()>4096||margin<=0)return;
        std::vector<AABBTreeIndirect::BoundingBoxWrapper>boxes;boxes.reserve(source.size()-1);
        for(size_t i=1;i<source.size();++i){
            const Point&a=source[i-1],&b=source[i];
            const BoundingBox bounds=BoundingBox(Point(std::min(a.x(),b.x()),std::min(a.y(),b.y())),
                Point(std::max(a.x(),b.x()),std::max(a.y(),b.y()))).inflated(margin);
            boxes.emplace_back(i-1,bounds);
        }
        m_tree.build_modify_input(boxes);m_valid=!m_tree.empty();
    }
    bool relevant(const Polygon&polygon)const {
        if(!m_valid)return true;
        const BoundingBox bounds=get_extents(polygon);if(!bounds.defined)return true;
        const Tree::BoundingBox query(bounds.min,bounds.max);bool relevant=false;
        AABBTreeIndirect::traverse(m_tree,[&](const auto&node){return node.bbox.intersects(query);},
            [&](const auto&){relevant=true;return false;});
        return relevant;
    }
    bool enabled()const{return m_valid;}
    void prune(Polygons&material)const {
        if(!m_valid||material.size()<4)return;
        material.erase(std::remove_if(material.begin(),material.end(),[&](const Polygon&p){
            return !relevant(p);
        }),material.end());
    }
};
}
#endif
