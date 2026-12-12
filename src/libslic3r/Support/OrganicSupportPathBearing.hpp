#ifndef slic3r_OrganicSupportPathBearing_hpp_
#define slic3r_OrganicSupportPathBearing_hpp_

#include "../ClipperUtils.hpp"
#include "../BoundingBox.hpp"
#include "../Line.hpp"
#include "../Polyline.hpp"
#include "../ExtrusionEntity.hpp"
#include "../IntersectionPoints.hpp"
#include "../AABBTreeLines.hpp"
#include "../AABBTreeIndirect.hpp"
#include "OrganicSupportPolygonClipIndex.hpp"
#include "OrganicSupportPathGeometry.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace Slic3r::TreeSupport3D {

// The same bearing allowance is used when reserving trunk space and when
// planning the local width of a carrier below an interface.
inline constexpr double organic_bearing_fraction = 0.20;

// Bridge planning can query a whole component before it has a road. Such a
// query must retain its explicit domain, rather than treating an empty contour
// as an obstacle-free region.
inline BoundingBox organic_support_body_query_bounds(const Polyline &line,coord_t margin,
    const BoundingBox *explicit_bounds=nullptr)
{
    if(explicit_bounds && explicit_bounds->defined) return explicit_bounds->inflated(margin);
    if(line.points.empty()) throw std::invalid_argument("Body keepout query requires a contour or explicit bounds");
    return get_extents<true>(line.points).inflated(margin);
}

struct OrganicSupportPolygonGeometry {
    using PolygonTree = AABBTreeIndirect::Tree<2, coord_t>;

    Polygons polygons;
    std::vector<BoundingBox> polygon_bounds;
    BoundingBox bounds;
    size_t vertex_count{0};
    PolygonTree polygon_tree;
    std::vector<OrganicSupportPolygonClipIndex> clipping_indexes;

    OrganicSupportPolygonGeometry() = default;
    explicit OrganicSupportPolygonGeometry(const Polygons &input) : polygons(input) { initialize(); }
    explicit OrganicSupportPolygonGeometry(Polygons &&input) : polygons(std::move(input)) { initialize(); }

    bool overlaps_window(const BoundingBox &window, size_t first_polygon = 0) const
    {
        return !visit_window(window, first_polygon, [](size_t) { return false; });
    }

    template<class Visit>
    bool visit_window(const BoundingBox &window, size_t first_polygon, Visit &&visit) const
    {
        if (!window.defined || !bounds.defined || first_polygon >= polygons.size() || !bounds.overlap(window))
            return true;
        const PolygonTree::BoundingBox query(window.min, window.max);
        bool complete = true;
        AABBTreeIndirect::traverse(polygon_tree,
            [&](const auto &node) { return node.bbox.intersects(query); },
            [&](const auto &node) {
                if (node.idx >= first_polygon && polygon_bounds[node.idx].overlap(window))
                    complete = visit(node.idx);
                return complete;
            });
        return complete;
    }

    size_t spatial_bytes() const
    {
        size_t bytes = polygon_bounds.capacity() * sizeof(BoundingBox) +
            polygon_tree.nodes().capacity() * sizeof(PolygonTree::Node) +
            clipping_indexes.capacity() * sizeof(OrganicSupportPolygonClipIndex);
        for (const auto &index : clipping_indexes) bytes += index.bytes();
        return bytes;
    }

private:
    void initialize()
    {
        polygon_bounds.reserve(polygons.size());
        clipping_indexes.reserve(polygons.size());
        std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
        boxes.reserve(polygons.size());
        for (size_t index = 0; index < polygons.size(); ++index) {
            const Polygon &polygon = polygons[index];
            vertex_count += polygon.size();
            const BoundingBox polygon_box = get_extents(polygon);
            polygon_bounds.push_back(polygon_box);
            clipping_indexes.emplace_back(polygon.points);
            if (polygon_box.defined) {
                bounds.merge(polygon_box);
                boxes.emplace_back(index, polygon_box);
            }
        }
        polygon_tree.build_modify_input(boxes);
    }
};

// A disconnected group can only be discarded if its whole enclosing box
// misses the demand. A group may enclose an empty space with no member box
// near the demand; the bridge planner still uses the group's outer contour.
inline size_t organic_support_bridge_operand_usage(const std::vector<BoundingBox> &bounds,
    const OrganicSupportPolygonGeometry &demand, coord_t reach, std::vector<uint8_t> &retained)
{
    if (bounds.size() < 2 || demand.polygon_tree.empty() || reach < 0)
        return 0;
    using Tree = OrganicSupportPolygonGeometry::PolygonTree;
    // Keep both the bounds and rounding guard well within Clipper's exact
    // integer range. Outside it the caller retains the complete operand list.
    constexpr int64_t limit = std::min(int64_t(1) << 40, int64_t(std::numeric_limits<coord_t>::max()) / 4);
    if (reach >= limit) return 0;
    const coord_t guard = reach + 4;
    std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
    boxes.reserve(bounds.size());
    for (size_t i = 0; i < bounds.size(); ++i) {
        const BoundingBox &box = bounds[i];
        if (!box.defined || (box.min.array() < -limit).any() || (box.max.array() > limit).any())
            return 0;
        boxes.emplace_back(i, box);
    }
    Tree tree;
    tree.build_modify_input(boxes);
    std::vector<uint8_t> unassigned;
    unassigned.reserve(tree.nodes().size());
    for (const auto &node : tree.nodes()) unassigned.push_back(node.is_valid());
    std::vector<uint8_t> assigned(bounds.size());
    retained.assign(bounds.size(), 0);
    std::vector<size_t> group;
    size_t removed = 0;
    auto gather = [&](auto &&self, size_t node_id, const Tree::BoundingBox &query) -> void {
        if (!unassigned[node_id]) return;
        const auto &node = tree.node(node_id);
        if (!node.bbox.intersects(query)) return;
        if (node.is_leaf()) {
            assigned[node.idx] = 1;
            group.push_back(node.idx);
            unassigned[node_id] = 0;
            return;
        }
        const size_t left = Tree::left_child_idx(node_id), right = Tree::right_child_idx(node_id);
        self(self, left, query);
        self(self, right, query);
        unassigned[node_id] = unassigned[left] || unassigned[right];
    };
    for (size_t i = 0; i < bounds.size(); ++i) {
        if (assigned[i]) continue;
        group.clear();
        BoundingBox enclosing = bounds[i];
        auto gather_near = [&](const BoundingBox &box) {
            const BoundingBox query = box.inflated(guard);
            gather(gather, 0, Tree::BoundingBox(query.min, query.max));
        };
        gather_near(enclosing);
        for (size_t j = 0; j < group.size(); ++j) {
            const auto &box = bounds[group[j]];
            enclosing.merge(box);
            gather_near(box);
        }
        const BoundingBox reachable = enclosing.inflated(guard);
        const Tree::BoundingBox query(reachable.min, reachable.max);
        bool has_demand = false;
        AABBTreeIndirect::traverse(demand.polygon_tree,
            [&](const auto &node) { return node.bbox.intersects(query); },
            [&](const auto &) { has_demand = true; return false; });
        if (has_demand) {
            for (size_t index : group) retained[index] = 1;
        } else {
            removed += group.size();
        }
    }
    return removed;
}

inline size_t organic_support_prune_bridge_operands(Polygons &operands,
    const OrganicSupportPolygonGeometry &demand, coord_t reach)
{
    std::vector<BoundingBox> bounds;
    bounds.reserve(operands.size());
    for (const Polygon &polygon : operands) bounds.push_back(get_extents(polygon));
    std::vector<uint8_t> retained;
    const size_t removed = organic_support_bridge_operand_usage(bounds, demand, reach, retained);
    if (removed) {
        // Keep the kernel's original input ordering, including hole rings.
        size_t dst = 0;
        for (size_t src = 0; src < operands.size(); ++src)
            if (retained[src]) {
                if (dst != src) operands[dst] = std::move(operands[src]);
                ++dst;
            }
        operands.resize(dst);
    }
    return removed;
}

class OrganicSupportOrderedPlane {
public:
    void append(const Polygons &polygons)
    {
        if (polygons.empty())
            return;
        const size_t index = m_entries.size();
        m_entries.push_back({polygons, get_extents(polygons), nullptr});
        index_entry(index);
    }

    void append(Polygons &&polygons)
    {
        if (polygons.empty())
            return;
        const size_t index = m_entries.size();
        const BoundingBox bounds = get_extents(polygons);
        m_entries.push_back({std::move(polygons), bounds, nullptr});
        index_entry(index);
    }

    size_t size() const { return m_entries.size(); }

    // Bounds must enclose the exact eventual geometry. Providers retain their
    // original insertion index; only construction of unused operands is lazy.
    void append_lazy(const BoundingBox &bounds, std::function<Polygons()> factory)
    {
        if (!bounds.defined) { append(factory()); return; }
        const size_t index = m_entries.size();
        m_entries.push_back({{}, bounds, nullptr, std::move(factory)});
        index_entry(index);
    }

    template<typename Callback>
    void for_each_geometry(const BoundingBox &query, Callback &&callback) const
    {
        if (!query.defined)
            return;
        std::vector<size_t> candidates;
        Cell first,last;
        if (bounded_cells(query,first,last)) {
            candidates=m_large_entries;
            for (int64_t x=first.x;x<=last.x;++x)
                for (int64_t y=first.y;y<=last.y;++y) {
                    const auto found=m_cells.find(Cell{x,y});
                    if (found!=m_cells.end()) candidates.insert(candidates.end(),found->second.begin(),found->second.end());
                }
            std::sort(candidates.begin(),candidates.end());
            candidates.erase(std::unique(candidates.begin(),candidates.end()),candidates.end());
        } else {
            // Broad queries already overlap much of the plane. Avoid a
            // potentially unbounded grid walk and retain insertion order.
            for (size_t i=0;i<m_entries.size();++i)
                if (m_entries[i].bounds.defined) candidates.push_back(i);
        }
        for (const size_t index : candidates) {
            const Entry &entry = m_entries[index];
            if (!entry.bounds.overlap(query)) continue;
            if (!entry.geometry) {
                if (entry.factory) { entry.polygons = entry.factory(); entry.factory = {}; }
                entry.geometry = std::make_shared<OrganicSupportPolygonGeometry>(std::move(entry.polygons));
            }
            // A lazy provider's index uses a conservative box. Retain the
            // original exact provider callback set and order after loading it.
            if (!entry.geometry->bounds.defined || !entry.geometry->bounds.overlap(query)) continue;
            callback(*entry.geometry);
        }
    }

private:
    struct Cell {
        int64_t x,y;
        bool operator==(const Cell &other) const {return x==other.x && y==other.y;}
    };
    struct CellHash {
        size_t operator()(const Cell &cell) const {
            size_t h=std::hash<int64_t>{}(cell.x);
            return h^(std::hash<int64_t>{}(cell.y)+size_t(0x9e3779b9)+(h<<6)+(h>>2));
        }
    };
    const coord_t m_cell_size=std::max<coord_t>(1,coord_t(scale_(4.)));
    static constexpr uint64_t maximum_cells=4096;
    int64_t cell_coordinate(coord_t value) const {
        const int64_t result=value/m_cell_size;
        return value<0 && value%m_cell_size ? result-1 : result;
    }
    bool bounded_cells(const BoundingBox &bounds,Cell &first,Cell &last) const {
        first={cell_coordinate(bounds.min.x()),cell_coordinate(bounds.min.y())};
        last={cell_coordinate(bounds.max.x()),cell_coordinate(bounds.max.y())};
        const uint64_t width=uint64_t(last.x-first.x)+1,height=uint64_t(last.y-first.y)+1;
        return width<=maximum_cells && height<=maximum_cells && width*height<=maximum_cells;
    }
    void index_entry(size_t index) {
        const BoundingBox &bounds=m_entries[index].bounds;
        if (!bounds.defined) return;
        Cell first,last;
        if (!bounded_cells(bounds,first,last)) {m_large_entries.push_back(index);return;}
        for (int64_t x=first.x;x<=last.x;++x)
            for (int64_t y=first.y;y<=last.y;++y) m_cells[Cell{x,y}].push_back(index);
    }
    struct Entry {
        mutable Polygons polygons;
        BoundingBox bounds;
        mutable std::shared_ptr<OrganicSupportPolygonGeometry> geometry;
        mutable std::function<Polygons()> factory;
    };

    std::vector<Entry> m_entries;
    std::unordered_map<Cell,std::vector<size_t>,CellHash> m_cells;
    std::vector<size_t> m_large_entries;
};



inline Polygons organic_support_clipped_candidates(const BoundingBox &bead_bounds,
    const OrganicSupportPolygonGeometry &material,
    size_t first_polygon = 0, std::vector<size_t> *source_indices = nullptr)
{
    if (source_indices) source_indices->clear();
    if (first_polygon >= material.polygons.size() ||
        !bead_bounds.defined || !material.bounds.defined || !material.bounds.overlap(bead_bounds))
        return {};
    const OrganicSupportPolygonGeometry::PolygonTree::BoundingBox query(bead_bounds.min, bead_bounds.max);
    std::vector<size_t> overlapping;
    AABBTreeIndirect::traverse(material.polygon_tree,
        [&query](const OrganicSupportPolygonGeometry::PolygonTree::Node &node) { return node.bbox.intersects(query); },
        [&](const OrganicSupportPolygonGeometry::PolygonTree::Node &node) {
            if (node.idx >= first_polygon) overlapping.push_back(node.idx);
            return true;
        });
    std::sort(overlapping.begin(), overlapping.end());
    Polygons candidates;
    candidates.reserve(overlapping.size());
    if (source_indices) source_indices->reserve(overlapping.size());
    for (const size_t index : overlapping) {
        const BoundingBox &bounds = material.polygon_bounds[index];
        if (!bounds.overlap(bead_bounds))
            continue;
        const Polygon &polygon = material.polygons[index];
        const bool contained = polygon.size() >= 3 && bead_bounds.contains(bounds.min) && bead_bounds.contains(bounds.max);
        const bool indexed = !material.clipping_indexes.empty() && !material.clipping_indexes[index].empty();
        Polygon candidate;
        if (contained) {
            candidate = polygon;
        } else if (indexed)
            candidate.points = material.clipping_indexes[index].clip(polygon.points, bead_bounds);
        else
            candidate = ClipperUtils::clip_clipper_polygon_with_subject_bbox(polygon, bead_bounds);
        if (!candidate.empty()) {
            if (source_indices) source_indices->push_back(index);
            candidates.push_back(std::move(candidate));
        }
    }
    return candidates;
}

inline Polygons organic_support_clipped_intersection(const Polygons &bead, const BoundingBox &bead_bounds,
    const OrganicSupportPolygonGeometry &material)
{
    if (bead.empty() || material.polygons.empty())
        return {};
    const Polygons candidates = organic_support_clipped_candidates(bead_bounds.inflated(SCALED_EPSILON), material);
    return candidates.empty() ? Polygons{} : intersection(bead, candidates);
}

// A clipped tube may land with its wall on an exposed model ledge even when
// its centre disk cannot fit completely inside that ledge. This is a source
// position domain only; generated bottom contacts still need real bead floors.
inline Polygons organic_support_partial_root_centres(const Polygons &influence,
    const OrganicSupportPolygonGeometry &placeable_zero,coord_t xy_gap,coord_t radius,coord_t line_width)
{
    if(influence.empty() || placeable_zero.polygons.empty()) return {};
    const BoundingBox window=get_extents(influence).inflated(radius+xy_gap+4*SCALED_EPSILON);
    const OrganicSupportPolygonGeometry::PolygonTree::BoundingBox query(window.min,window.max);
    std::vector<size_t> indices;
    AABBTreeIndirect::traverse(placeable_zero.polygon_tree,
        [&](const auto &node){return node.bbox.intersects(query);},
        [&](const auto &node){indices.push_back(node.idx);return true;});
    std::sort(indices.begin(),indices.end());
    Polygons local;local.reserve(indices.size());
    for(size_t index:indices)
        if(placeable_zero.polygon_bounds[index].overlap(window)) local.push_back(placeable_zero.polygons[index]);
    // Undo the same XY halo that the original full-disc placeable rule erodes.
    // Preserve whole contour normals before either offset.
    const Polygons surface=offset(union_(std::move(local)),-double(xy_gap),jtMiter,1.2);
    return intersection(influence,offset(surface,float(std::max(0.,double(radius)-.5*line_width)),
        jtRound,scale_(.001)));
}

// Normal bottom contacts expand the touching surface by one support line
// before the filler applies its half-line inset. Splitting an organic root
// into model-height steps must retain that same printable contact margin.
// The original branch bounds it; this region is only a fill candidate and
// never substitutes for collision checks or deposited model bearing.
inline Polygons organic_support_model_root_footprint(const Polygons &branch,
    const Polygons &touching,coord_t line_width)
{
    if(branch.empty() || touching.empty()) return {};
    return intersection(branch,offset(touching,float(line_width),jtSquare,0.));
}

inline Polygons organic_support_clipped_intersection(const Polygons &bead, const OrganicSupportPolygonGeometry &material)
{
    return organic_support_clipped_intersection(bead, get_extents(bead), material);
}

struct OrganicSupportBeadGeometry {
    Polygons polygons;
    BoundingBox bounds;
    size_t vertex_count{0};
};

inline double organic_support_bead_arc_tolerance(double config_resolution)
{
    return std::min(scaled<double>(0.03), config_resolution);
}

// A physical bearing reach is a Euclidean distance from real material.
// Miter corners extend beyond that radius and can hide a curved cantilever.
// Share this envelope between demand discovery, candidate proofs and caches.
inline Polygons organic_support_bearing_envelope(const Polygons &material, double reach)
{
    return offset(material, reach, jtRound, scale_(.001));
}

inline std::shared_ptr<const OrganicSupportBeadGeometry> make_organic_support_bead_geometry(const Polyline &line, float width,
    double arc_tolerance = scale_(0.01))
{
    auto result = std::make_shared<OrganicSupportBeadGeometry>();
    result->polygons = offset(line, float(scale_(width * 0.5)), jtRound, arc_tolerance, etOpenRound);
    result->bounds = get_extents(result->polygons);
    for (const Polygon &polygon : result->polygons)
        result->vertex_count += polygon.size();
    return result;
}

inline Polygons organic_support_accumulate_bead_polygons(
    const std::vector<std::shared_ptr<const OrganicSupportBeadGeometry>> &beads)
{
    Polygons result;
    for (const auto &bead : beads)
        append(result, bead->polygons);
    return result;
}

// A deposited road is one material operand: its outer contours and holes
// must enter the same winding union. Splitting the flat polygon vector at
// an arbitrary count can turn an isolated hole into positive material.
inline Polygons organic_support_union_bead_batch(
    const std::vector<std::shared_ptr<const OrganicSupportBeadGeometry>> &beads,
    size_t begin, size_t end)
{
    if (begin == end) return {};
    if (end == begin + 1) return beads[begin]->polygons;
    Polygons material;
    for (size_t index = begin; index < end; ++index)
        append(material, beads[index]->polygons);
    return union_(material);
}

struct OrganicSupportRoadGeometry {
    Polyline line;
    Points junctions;
    BoundingBox bead_bounds;
    std::vector<std::shared_ptr<const OrganicSupportBeadGeometry>> path_beads;
    double width{std::numeric_limits<double>::max()};
    double max_width{0.};
    double latest_bottom{-std::numeric_limits<double>::max()};
    bool continuous{true};
    bool uniform{true};
};

struct OrganicSupportContactDemand {
    Polyline line;
    float width;
};

// A short closed contour has identical first/last samples. Its seam is not
// a geometric reason to lose the entire contact: retain alternative vertices
// for the native center search, without densifying ordinary long spans.
inline Points organic_support_contact_tip_samples(const Polyline &span, double spacing)
{
    if (span.length() <= spacing) {
        Points points=span.points;
        if (points.size()>1 && points.front()==points.back()) points.pop_back();
        points.erase(std::unique(points.begin(),points.end()),points.end());
        return points;
    }
    Points points=span.equally_spaced_points(spacing);
    points.push_back(span.last_point());
    // A regularly spaced target can be printable while the adjacent sharp
    // corner lies outside that tip's supporting annulus. Preserve the actual
    // corners as targets; smooth curves retain the original spacing and order.
    const bool closed=span.first_point()==span.last_point();
    const size_t count=span.points.size()-(closed?1:0);
    for(size_t i=closed?0:1;i<(closed?count:count-1);++i) {
        const Vec2d incoming=(span.points[i]-span.points[(i+count-1)%count]).cast<double>();
        const Vec2d outgoing=(span.points[(i+1)%count]-span.points[i]).cast<double>();
        const double lengths=incoming.squaredNorm()*outgoing.squaredNorm();
        const double dot=incoming.dot(outgoing);
        if(lengths==0. || (dot>0. && 2.*dot*dot>lengths)) continue;
        if(std::find(points.begin(),points.end(),span.points[i])==points.end())
            points.push_back(span.points[i]);
    }
    return points;
}

struct OrganicSupportContactTipDemand {
    Point point;
    Polyline span;
};

// Partition the actual contour by arc length between the original targets.
// Adjacent targets own adjoining half intervals, including the real vertices.
// Point-only constraints can leave the intervening line inside a hollow tube.
inline std::vector<OrganicSupportContactTipDemand> organic_support_contact_tip_demands(
    const Polyline &span,double spacing)
{
    const Points samples=organic_support_contact_tip_samples(span,spacing);
    if(samples.empty()) return {};
    std::vector<double> cumulative(span.points.size(),0.);
    for(size_t i=1;i<span.points.size();++i)
        cumulative[i]=cumulative[i-1]+(span.points[i]-span.points[i-1]).cast<double>().norm();
    const double length=cumulative.back();
    const size_t regular=length>spacing?span.equally_spaced_points(spacing).size():0;
    std::vector<std::pair<double,size_t>> order;
    size_t vertex=0;
    for(size_t i=0;i<samples.size();++i) {
        double position;
        if(regular && i<regular) position=std::min(length,i*spacing);
        else if(regular && i==regular) position=length;
        else {
            while(vertex<span.points.size() && span.points[vertex]!=samples[i]) ++vertex;
            assert(vertex<span.points.size());
            position=cumulative[vertex++];
        }
        order.emplace_back(position,i);
    }
    std::stable_sort(order.begin(),order.end());
    order.erase(std::unique(order.begin(),order.end(),[](const auto&a,const auto&b){return a.first==b.first;}),order.end());
    auto at=[&](double distance) {
        if(distance<=0.) return span.first_point();
        if(distance>=length) return span.last_point();
        const size_t i=size_t(std::upper_bound(cumulative.begin(),cumulative.end(),distance)-cumulative.begin());
        const double t=(distance-cumulative[i-1])/(cumulative[i]-cumulative[i-1]);
        return Point((span.points[i-1].cast<double>()+t*(span.points[i]-span.points[i-1]).cast<double>()).cast<coord_t>());
    };
    std::vector<OrganicSupportContactTipDemand> result(samples.size());
    for(size_t i=0;i<order.size();++i) {
        const double begin=i?.5*(order[i-1].first+order[i].first):0.;
        const double end=i+1<order.size()?.5*(order[i].first+order[i+1].first):length;
        Points owned{at(begin)};
        for(size_t j=size_t(std::upper_bound(cumulative.begin(),cumulative.end(),begin)-cumulative.begin());
            j<cumulative.size() && cumulative[j]<end;++j)
            if(owned.back()!=span.points[j]) owned.push_back(span.points[j]);
        const Point last=at(end);
        if(owned.size()==1 || owned.back()!=last) owned.push_back(last);
        result[order[i].second]={samples[order[i].second],Polyline(std::move(owned))};
    }
    result.erase(std::remove_if(result.begin(),result.end(),[](const auto&d){return d.span.empty();}),result.end());
    return result;
}

// A nearest obstacle normal can cross a second wall in a concave pocket.
// Search the complete supporting annulus instead of treating that one failed
// projection as proof that no legal centre exists.
inline bool organic_support_tip_covers_span(const Polyline &span,const Point &centre,double wall_radius,double reach)
{
    if(span.empty()) return false;
    const double outer=wall_radius+reach,inner=std::max(0.,wall_radius-reach);
    for(const Point &point:span.points) {
        const double distance=(point-centre).cast<double>().squaredNorm();
        if(distance>outer*outer || distance<inner*inner) return false;
    }
    for(size_t i=1;i<span.points.size();++i) {
        const Vec2d a=(span.points[i-1]-centre).cast<double>(),edge=(span.points[i]-span.points[i-1]).cast<double>();
        const double t=edge.squaredNorm()>0.?std::clamp(-a.dot(edge)/edge.squaredNorm(),0.,1.):0.;
        if((a+t*edge).squaredNorm()<inner*inner) return false;
    }
    return true;
}

// Centres which support the WHOLE assigned short contour. Keeping only the
// first target's annulus lets later model-root placement move a valid head
// away from its other vertices, even though its original target still passes.
inline Polygons organic_support_contact_span_tip_domain(const Polyline &span,double wall_radius,double reach)
{
    if(span.empty()) return {};
    const double error=std::max<double>(1.,scale_(.001));
    Polygons common;
    for(const Point &point:span.points) {
        Polygon disc=Slic3r::make_circle(std::floor(wall_radius+reach),error);disc.translate(point);
        if(common.empty()) common.push_back(std::move(disc));
        else {common=intersection(common,Polygons{std::move(disc)});if(common.empty())return {};}
    }
    if(wall_radius>reach)
        common=diff(common,offset(Polylines{span},std::ceil(wall_radius-reach+2.*error),jtRound,error,etOpenRound));
    return common;
}

inline bool organic_support_project_tip_center(const Point &contact, double wall_radius, double reach,
    const OrganicSupportPolygonGeometry &obstacles, Point &preferred, Polygons *center_domain=nullptr,
    const Polygons *contact_domain=nullptr)
{
    if (center_domain) center_domain->clear();
    const double error=std::max<double>(1.,scale_(.001));
    Polygons annulus;
    if(contact_domain) annulus=*contact_domain;
    else {
    Polygon outer=Slic3r::make_circle(std::floor(wall_radius+reach),error);
    outer.translate(contact);
    annulus.push_back(std::move(outer));
    if (wall_radius>reach) {
        // Expand the inner polygon slightly so its approximation cannot
        // admit a centre inside the exact supporting annulus.
        Polygon inner=Slic3r::make_circle(std::ceil(wall_radius-reach+2.*error),error);
        inner.translate(contact);
        annulus=diff(annulus,Polygons{std::move(inner)});
    }
    }
    const BoundingBox window=get_extents(annulus).inflated(4*SCALED_EPSILON);
    const Polygons legal=diff(annulus,organic_support_clipped_candidates(window,obstacles));
    const Polygons inset=offset(legal,-double(scale_(.005)),jtRound,scale_(.001));
    if (inset.empty()) return false;
    if (!contains(inset,preferred)) {
        std::vector<Linef> edges;
        for (const Polygon &polygon:inset)
            for(size_t i=0;i<polygon.size();++i)
                if(polygon[i]!=polygon[(i+1)%polygon.size()])
                    edges.emplace_back(polygon[i].cast<double>(),polygon[(i+1)%polygon.size()].cast<double>());
        if(edges.empty()) return false;
        const AABBTreeLines::LinesDistancer<Linef> index(std::move(edges));
        const auto [distance,edge,nearest]=index.distance_from_lines_extra<false>(preferred.cast<double>());
        preferred=nearest.cast<coord_t>();
    }
    if (center_domain) {
        // The nearest point is rounded to integer coordinates. Preserve it
        // across that sub-micron rounding without exposing the physical
        // obstacle: the domain remains inside the original legal annulus
        // and almost the full 5 um construction inset is still reserved.
        *center_domain=intersection(legal,offset(inset,double(SCALED_EPSILON),jtRound,
            std::max(1.,double(SCALED_EPSILON)/10.)));
    }
    return !contains(obstacles.polygons,preferred) &&
        std::abs((preferred-contact).cast<double>().norm()-wall_radius)<=reach;
}

template<class Accept>
inline std::optional<Polyline> organic_support_short_contact_bearing(const Polyline &span,
    const Polygons &legal_centers, float width_mm, Accept &&accept)
{
    const double width = scale_(double(width_mm));
    if (!span.is_valid() || legal_centers.empty() || width <= 0.) return std::nullopt;
    const Polygons near = intersection(legal_centers,
        make_organic_support_bead_geometry(span, 4. * double(width_mm), scale_(.002))->polygons);
    const Polygons safe = offset(near, -double(scale_(.005)), jtRound, scale_(.001));
    if (safe.empty()) return std::nullopt;
    std::vector<Linef> edges;
    for (const Polygon &poly : safe)
        for (size_t i=0;i<poly.size();++i)
            if (poly[i]!=poly[(i+1)%poly.size()])
                edges.emplace_back(poly[i].cast<double>(),poly[(i+1)%poly.size()].cast<double>());
    if (edges.empty()) return std::nullopt;
    const AABBTreeLines::LinesDistancer<Linef> edge_index(edges);
    std::set<std::array<coord_t,4>> offered;
    Points samples=organic_support_contact_tip_samples(span,width*.5);
    for (const Point &sample : samples) {
        const auto [distance,edge,nearest]=edge_index.distance_from_lines_extra<false>(sample.cast<double>());
        Point center=contains(safe,sample)?sample:nearest.cast<coord_t>();
        Vec2d tangent=(span.last_point()-span.first_point()).cast<double>();
        if(tangent.squaredNorm()<1.)tangent=(span[1]-span[0]).cast<double>();
        const Vec2d border=edges[size_t(edge)].b-edges[size_t(edge)].a;
        std::array<Vec2d,3> directions{tangent,border,Vec2d(-border.y(),border.x())};
        for(double fraction:{.25,.5,1.})for(Vec2d direction:directions) {
            if(direction.squaredNorm()<1.)continue;
            direction.normalize();
            const Vec2d delta=direction*(width*fraction*.5);
            Polyline ray(Points{(center.cast<double>()-delta).cast<coord_t>(),
                (center.cast<double>()+delta).cast<coord_t>()});
            for(Polyline &piece:intersection_pl(Polylines{std::move(ray)},safe)) {
                if(piece.length()<std::max(scale_(.05),width*.25))continue;
                const auto &a=piece.first_point(),&b=piece.last_point();
                const std::array<coord_t,4> key{a.x(),a.y(),b.x(),b.y()};
                if(!offered.insert(key).second)continue;
                if(accept(piece))return std::move(piece);
            }
        }
    }
    return std::nullopt;
}


struct OrganicSupportBearingSample {
    Point point;
    double width; // scaled millimetres
    Vec2d normal{Vec2d::Zero()};
};

// One immutable sample index serves proposal relevance, local bend rays and
// exact greedy coverage. A physical candidate is a subset of its prepared
// proposal, so a proposal with zero possible gain needs no height proofs.
class OrganicSupportBearingSampleIndex {
public:
    explicit OrganicSupportBearingSampleIndex(const std::vector<OrganicSupportBearingSample> &samples) : m_samples(samples)
    {
        for (const auto &sample : samples) m_max_width = std::max(m_max_width, sample.width);
        m_cell_size = std::max(double(scale_(1.)), 4. * m_max_width);
        for (size_t i = 0; i < samples.size(); ++i) m_cells[cell(samples[i].point)].push_back(i);
    }

    template<class Visitor> bool for_each_in(const BoundingBox &window, Visitor &&visitor) const
    {
        if (!window.defined) return true;
        const Cell first = cell(window.min), last = cell(window.max);
        const double count = double(last.first - first.first + 1) * double(last.second - first.second + 1);
        auto visit = [&](size_t sample) {
            return !window.contains(m_samples[sample].point) || visitor(sample);
        };
        if (count < double(m_samples.size())) {
            for (int64_t x = first.first; x <= last.first; ++x)
                for (int64_t y = first.second; y <= last.second; ++y) {
                    const auto found = m_cells.find({x, y});
                    if (found != m_cells.end()) for (size_t sample : found->second)
                        if (!visit(sample)) return false;
                }
        } else for (size_t sample = 0; sample < m_samples.size(); ++sample)
            if (!visit(sample)) return false;
        return true;
    }

    template<class Visitor> bool for_each_covered(const Polyline &line, double scaled_width, Visitor &&visitor) const
    {
        if (!line.is_valid()) return true;
        BoundingBox bounds = get_extents<true>(line.points);
        bounds.offset(coord_t(std::ceil(0.5 * (scaled_width + m_max_width))));
        return for_each_in(bounds, [&](size_t sample) {
            const auto &bearing = m_samples[sample];
            const double reach = 0.5 * (scaled_width + bearing.width) - scale_(0.002);
            for (size_t segment = 1; segment < line.size(); ++segment)
                if (line_alg::distance_to_squared(Line(line[segment - 1], line[segment]), bearing.point) <= sqr(reach))
                    return visitor(sample);
            return true;
        });
    }

private:
    using Cell = std::pair<int64_t, int64_t>;
    Cell cell(const Point &point) const
    {
        return {int64_t(std::floor(double(point.x()) / m_cell_size)), int64_t(std::floor(double(point.y()) / m_cell_size))};
    }
    const std::vector<OrganicSupportBearingSample> &m_samples;
    std::map<Cell, std::vector<size_t>> m_cells;
    double m_max_width{0.};
    double m_cell_size{1.};
};

// The normal of the local tangent bisector reaches the banks of a curved
// contact. A whole-head bridge angle can miss this direction at a small bend.
inline Vec2d organic_support_contact_normal(const Polyline &line, size_t vertex)
{
    Vec2d tangent = Vec2d::Zero();
    Vec2d fallback = Vec2d::Zero();
    auto add = [&](const Point &a, const Point &b) {
        const Vec2d delta = (b - a).cast<double>();
        if (delta.squaredNorm() > 0.) {
            fallback = delta.normalized();
            tangent += fallback;
        }
    };
    if (vertex > 0) add(line[vertex - 1], line[vertex]);
    if (vertex + 1 < line.size()) add(line[vertex], line[vertex + 1]);
    if (tangent.squaredNorm() == 0.) tangent = fallback;
    if (tangent.squaredNorm() == 0.) return Vec2d::Zero();
    tangent.normalize();
    return Vec2d(-tangent.y(), tangent.x());
}

// A carrier at this cap can touch only the flow fragments whose physical
// bottom is this cap. Sampling a joined multi-height contour loses those
// boundaries and lets a candidate claim demand belonging to a different Z.
inline std::vector<OrganicSupportContactDemand> organic_support_contact_demands(
    const std::vector<std::reference_wrapper<const ExtrusionPath>> &paths,
    const std::vector<Polylines> &part_unbacked, const Polylines &failed_spans,
    double target_z, double cap_z)
{
    if (part_unbacked.size() != paths.size())
        throw std::invalid_argument("Organic contact demand has no per-flow floor");
    const Polygons failed_region = offset(failed_spans, float(scale_(0.005)),
        jtRound, scale_(0.001), etOpenRound);
    std::vector<OrganicSupportContactDemand> result;
    for (size_t part = 0; part < paths.size(); ++part) {
        const ExtrusionPath &path = paths[part];
        if (std::abs(target_z - path.height - cap_z) > EPSILON)
            continue;
        for (Polyline &line : intersection_pl(part_unbacked[part], failed_region))
            result.push_back({std::move(line), path.width});
    }
    return result;
}

inline const ExtrusionPath &organic_support_road_path(const ExtrusionPath &path) { return path; }
inline const ExtrusionPath &organic_support_road_path(std::reference_wrapper<const ExtrusionPath> path) { return path.get(); }

// A self-crossing contact has several topological branches at one XY point.
// A supported segment elsewhere on its parametric walk cannot anchor a tiny
// detached cycle at that junction. Cache these points with the immutable road.
inline Points organic_support_contact_junctions(const Polyline &line)
{
    std::set<std::pair<coord_t, coord_t>> unique;
    for (const auto &hit : get_intersections(to_lines(Polylines{line}))) {
        const Point point = hit.intersection.cast<coord_t>();
        unique.emplace(point.x(), point.y());
    }
    std::set<std::pair<coord_t, coord_t>> vertices;
    const size_t count = line.size() - size_t(line.size() > 1 && line.first_point() == line.last_point());
    for (size_t i = 0; i < count; ++i) {
        const auto key = std::make_pair(line[i].x(), line[i].y());
        if (!vertices.insert(key).second) unique.insert(key);
    }
    Points result;
    for (const auto &[x, y] : unique) result.emplace_back(x, y);
    return result;
}

template<typename PathRange, typename BeadProvider>
inline OrganicSupportRoadGeometry make_organic_support_road_geometry(const PathRange &paths, double target_print_z,
    BeadProvider &&bead_provider)
{
    OrganicSupportRoadGeometry result;
    result.path_beads.reserve(paths.size());
    for (const auto &entry : paths) {
        const ExtrusionPath &path = organic_support_road_path(entry);
        Polyline part = organic_support_deposited_polyline(path.polyline);
        auto bead = bead_provider(path, part);
        result.bead_bounds.merge(bead->bounds);
        if (result.line.empty())
            result.line = std::move(part);
        else if (result.line.last_point() == part.first_point())
            result.line.points.insert(result.line.points.end(), part.points.begin() + 1, part.points.end());
        else
            result.continuous = false;
        result.uniform &= std::abs(path.width - organic_support_road_path(paths.front()).width) < EPSILON &&
            std::abs(path.height - organic_support_road_path(paths.front()).height) < EPSILON;
        result.width = std::min(result.width, double(path.width));
        result.max_width = std::max(result.max_width, double(path.width));
        result.latest_bottom = std::max(result.latest_bottom, target_print_z - path.height);
        result.path_beads.emplace_back(std::move(bead));
    }
    if (result.continuous && !paths.empty() && std::all_of(paths.begin(), paths.end(), [](const auto &entry) {
            return organic_support_road_path(entry).role() == erSupportMaterialInterface;
        })) result.junctions = organic_support_contact_junctions(result.line);
    return result;
}

inline OrganicSupportRoadGeometry make_organic_support_road_geometry(const ExtrusionPaths &paths, double target_print_z)
{
    return make_organic_support_road_geometry(paths, target_print_z, [](const ExtrusionPath &path, const Polyline &line) {
        return make_organic_support_bead_geometry(line, path.width);
    });
}

// An open straight bridge with both ends strictly inside the real foundation
// passes the native span checker: interior clipped spans have two anchors and
// zero bridge deviation. Stay clear of polygon rounding and leave polylines,
// boundary points and cantilevers to the full checker.
inline bool organic_support_definitely_bridged(const Polyline &line,
    const AABBTreeLines::LinesDistancer<Linef> &foundation, double coordinate_tolerance)
{
    if (line.size() != 2 || !line.is_valid() || foundation.get_lines().empty()) return false;
    const double guard = std::max(double(4 * SCALED_EPSILON), 2. * coordinate_tolerance);
    auto anchored = [&](const Point &point) {
        const double distance = foundation.distance_from_lines<true>(point.cast<double>());
        return std::isfinite(distance) && distance < -guard;
    };
    return anchored(line.first_point()) && anchored(line.last_point());
}

// Positive certificate only: a tube around every source segment lies strictly
// inside real earlier material. Distance to a closed boundary is 1-Lipschitz,
// so a midpoint ball certifies a whole interval without polygon offsets. Any
// ambiguous sign, narrow clearance or exhausted query budget uses the original
// geometric checker instead. Disjoint inscribed disks bound actual bearing area.
inline constexpr size_t organic_support_certificate_max_edges = 4096;

inline bool organic_support_definitely_backed(const Polyline &line,
    const AABBTreeLines::LinesDistancer<Linef> &foundation, double line_width, double minimum_area)
{
    if (!line.is_valid() || foundation.get_lines().empty()) return false;
    const double margin = line_width * 0.125;
    const double guard = std::max(double(4 * SCALED_EPSILON), double(scale_(0.004)));
    const double radius = margin - guard;
    if (radius <= guard) return false;
    // This is an optional positive certificate, not the full bearing test.
    // Long roads over a narrow foundation can require thousands of signed
    // distance/ray-count queries and still exhaust the certificate. Bound
    // that speculative work; ambiguous roads retain the exact checker below.
    // Large foundations already have a spatial index, but a full recursive
    // certificate query is still more expensive than the exact fallback. Use
    // a small bounded proof budget for them: a positive result remains exact,
    // while an inconclusive result immediately takes the existing fallback.
    size_t remaining = foundation.get_lines().size() > organic_support_certificate_max_edges ? 8 : 64;
    auto covered = [&](auto &&self, const Vec2d &a, const Vec2d &b, unsigned depth) -> bool {
        if (remaining == 0) return false;
        --remaining;
        const Vec2d middle = 0.5 * (a + b);
        const double clearance = -foundation.distance_from_lines<true>(middle);
        if (!std::isfinite(clearance) || clearance <= margin + guard) return false;
        if (clearance > 0.5 * (b - a).norm() + margin + guard) return true;
        return depth < 10 && self(self, a, middle, depth + 1) && self(self, middle, b, depth + 1);
    };
    double longest = 0.;
    for (size_t i = 1; i < line.size(); ++i) {
        const Vec2d a = line.points[i - 1].cast<double>(), b = line.points[i].cast<double>();
        if (!covered(covered, a, b, 0)) return false;
        longest = std::max(longest, (b - a).norm());
    }
    const double required = minimum_area + sqr(guard);
    // A segment capsule contains its rectangle and two half diamonds.
    if (2. * radius * longest + 2. * sqr(radius) > required) return true;
    std::vector<Vec2d> disks;
    for (const Point &point : line.points) {
        const Vec2d center = point.cast<double>();
        if (std::all_of(disks.begin(), disks.end(), [&](const Vec2d &other) {
                return (center - other).squaredNorm() > 4. * sqr(radius);
            })) {
            disks.push_back(center);
            if (2. * disks.size() * sqr(radius) > required) return true;
            if (disks.size() >= 64) return false;
        }
    }
    return false;
}

// Clip a filled cross-section, then extract complete contour roads. Clipping
// its boundary as an open polyline leaves hooks instead of printable trunks.
// An open continuation becomes a narrow closed strut, not a dangling road.
inline Polylines organic_support_closed_contours(const Polyline &source, const Polygons &allowed, double width)
{
    if (!source.is_valid() || allowed.empty())
        return {};
    Polygons region;
    if (source.is_closed()) {
        Polygon polygon(Points(source.points.begin(), source.points.end() - 1));
        polygon.make_counter_clockwise();
        region = union_(Polygons{std::move(polygon)});
    } else
        // Keep the source inside the printed strut, rather than exactly on its
        // inner bead edge where later path fitting can remove all bearing.
        region = offset(source, float(width * 0.25), jtRound, scale_(0.01));
    Polylines result;
    for (const ExPolygon &section : intersection_ex(region, allowed)) {
        if (section.area() < sqr(width) * 0.002)
            continue;
        result.push_back(section.contour.split_at_first_point());
        for (const Polygon &hole : section.holes)
            result.push_back(hole.split_at_first_point());
    }
    return result;
}


// Return only spans that cannot be printed from the existing foundation.
// Straight bridges need support at both ends; a curved cantilever does not
// acquire a foundation merely because another part of its loop is supported.
inline Polylines organic_support_filter_unbacked_spans(const Polyline &line, Polylines spans, const Polygons &reachable,
    double line_width, double coordinate_tolerance, double relative_simplification = 0.,
    double maximum_bridge_deviation = -1., bool complete_contour = false,
    const Polygons *prepared_endpoint_region = nullptr,
    const std::function<bool(const Point &)> &endpoint_is_backed = {})
{
    // Even a closed wall can cross a sub-bead span between two anchors. Such
    // a span is shorter than one deposited bead width, not a new cantilever.
    // Keep the stricter closed-wall rule for longer unsupported sections.
    const double permitted_gap = line_width;
    if (spans.empty())
        return {};
    // Clipping a closed road at its seam must not turn one bridge into two
    // apparently unsupported, open-ended cantilevers.
    if (line.first_point() == line.last_point() && spans.size() > 1) {
        const Point &seam = line.first_point();
        for (size_t i = 0; i < spans.size(); ++i) {
            if (spans[i].first_point() != seam && spans[i].last_point() != seam)
                continue;
            if (spans[i].first_point() == seam)
                spans[i].reverse();
            for (size_t j = i + 1; j < spans.size(); ++j) {
                if (spans[j].first_point() != seam && spans[j].last_point() != seam)
                    continue;
                if (spans[j].last_point() == seam)
                    spans[j].reverse();
                spans[i].points.insert(spans[i].points.end(), spans[j].points.begin() + 1, spans[j].points.end());
                spans.erase(spans.begin() + j);
                break;
            }
            break;
        }
    }
    Polygons endpoints;
    bool endpoints_ready = false;
    auto endpoint_region = [&]() -> const Polygons & {
        if (prepared_endpoint_region != nullptr) return *prepared_endpoint_region;
        if (!endpoints_ready) {
            endpoints = offset(reachable, coordinate_tolerance);
            endpoints_ready = true;
        }
        return endpoints;
    };
    spans.erase(std::remove_if(spans.begin(), spans.end(), [&](const Polyline &span) {
        if (span.length() <= permitted_gap)
            return !complete_contour ||
                (contains(endpoint_region(), span.first_point()) && contains(endpoint_region(), span.last_point()));
        if (complete_contour)
            return false;
        if (endpoint_is_backed && (!endpoint_is_backed(span.first_point()) || !endpoint_is_backed(span.last_point())))
            return false;
        if (!contains(endpoint_region(), span.first_point()) || !contains(endpoint_region(), span.last_point()))
            return false;
        const Line bridge(span.first_point(), span.last_point());
        const double requested_deviation = maximum_bridge_deviation < 0. ? line_width * 0.25 : maximum_bridge_deviation;
        // The certificate precedes G-code XY/IJ quantization and bounded arc
        // tessellation. A curve exactly on the geometric bridge limit can
        // cross it after emission. Reserve that error here, so the original
        // planner requests a bearing rather than accepting a marginal bridge.
        const double deviation = std::min(requested_deviation,
            std::max(0., line_width * 0.5 - relative_simplification - double(scale_(0.005))));
        return std::all_of(span.points.begin(), span.points.end(), [&](const Point &point) {
            return line_alg::distance_to_squared(bridge, point) <= sqr(deviation + coordinate_tolerance);
        });
    }), spans.end());
    return spans;
}

// The sub-bead gap allowance describes a tip attached to real material. It
// must never hide a whole, unanchored micro-contact from the bearing planner.
inline Polylines organic_support_contact_spans(const Polyline &line, Polylines spans,
    const Polygons &reachable, double width, bool has_anchor, const Points *junctions = nullptr)
{
    if (!has_anchor) return Polylines{line};
    Polylines failed = organic_support_filter_unbacked_spans(line, std::move(spans), reachable,
        width, scale_(0.002), 0., width * 0.5);
    if (junctions)
        for (const Point &point : *junctions) {
            if (contains(reachable, point)) continue;
            // Retain real source-curve segments as demand. The small query
            // box identifies a junction; it is neither new material nor a
            // synthetic horizontal path used to conceal missing bearing.
            const coord_t radius = scale_(0.005);
            Polygon box;
            box.points = {point + Point(-radius, -radius), point + Point(radius, -radius),
                point + Point(radius, radius), point + Point(-radius, radius)};
            append(failed, intersection_pl(Polylines{line}, Polygons{std::move(box)}));
        }
    return failed;
}

// Candidate extent, not a bearing certificate: a centerline may reach half
// its bead width onto real material and extend at most one bead beyond that
// anchor. Bound a raw ray here before its actual height and floor are proved.
// Rejecting the entire raw ray first loses valid short ends near a contact.
inline Polygons organic_support_carrier_center_domain(const Polygons &material, double width)
{
    return material.empty() ? Polygons{} : offset(material, float(std::max(0.,width*1.5-scale_(.005))),
        jtRound, scale_(.001));
}

// Reduce a straight bridge proposal to ordered one-dimensional anchor
// intervals. Trim only the unsupported OUTER tails. Interior gaps between
// real banks remain bridges up to the configured maximum bridge length.
// Intersecting the entire ray with a dilated floor loses those valid spans.
inline Polylines organic_support_trim_carrier_ray(const Polyline &line,const Polygons &reachable,
    double cantilever,double maximum_bridge,const Polygons *lateral_anchors=nullptr)
{
    if (line.size()<2 || reachable.empty()) return {};
    const Vec2d origin=line.first_point().cast<double>();
    const Vec2d delta=(line.last_point()-line.first_point()).cast<double>();
    const double length=delta.norm();
    if (length<=0.) return {};
    const Vec2d direction=delta/length;
    for (const Point &point:line.points) {
        const Vec2d offset=point.cast<double>()-origin;
        if (std::abs(direction.x()*offset.y()-direction.y()*offset.x())>2.*SCALED_EPSILON) return {};
    }
    std::vector<std::pair<double,double>> intervals;
    for (const Polyline &anchor:intersection_pl(Polylines{line},reachable)) {
        double a=(anchor.first_point().cast<double>()-origin).dot(direction);
        double b=(anchor.last_point().cast<double>()-origin).dot(direction);
        if (a>b) std::swap(a,b);
        intervals.emplace_back(std::clamp(a,0.,length),std::clamp(b,0.,length));
    }
    // A legal clipped ray can begin exactly at an already printed bank.
    // The zero-length intersection is an endpoint joint, not an interior
    // anchor. Retain it so candidate generation can propose the short tail;
    // the typed deposited-chain certificate still decides admission.
    const Polygons endpoint_region = offset(reachable, SCALED_EPSILON);
    if (contains(endpoint_region, line.first_point())) intervals.emplace_back(0., 0.);
    if (contains(endpoint_region, line.last_point())) intervals.emplace_back(length, length);
    if (intervals.empty()) return {};
    std::sort(intervals.begin(),intervals.end());
    Polylines result;
    auto publish=[&](double a,double b) {
        a=std::max(0.,a-std::max(0.,cantilever));
        b=std::min(length,b+std::max(0.,cantilever));
        if (b-a<scale_(.002)) return;
        result.emplace_back(Points{(origin+a*direction).cast<coord_t>(),(origin+b*direction).cast<coord_t>()});
    };
    double first=intervals.front().first,last=intervals.front().second;
    for (size_t i=1;i<intervals.size();++i) {
        if (intervals[i].first-last>std::max(0.,maximum_bridge)+SCALED_EPSILON) {
            publish(first,last);first=intervals[i].first;
        }
        last=std::max(last,intervals[i].second);
    }
    publish(first,last);
    if (lateral_anchors && !lateral_anchors->empty() && cantilever>0.) {
        // A coplanar bank is an endpoint joint, not a floor under the middle
        // of a road. Extending BOTH sides of its interval loses that joint.
        // Offer only the outward tails, retaining one real bank boundary as
        // an endpoint. The typed root/volume proof still admits each road.
        std::vector<std::pair<double,double>> banks;
        for (const Polyline &bank:intersection_pl(Polylines{line},*lateral_anchors)) {
            double a=(bank.first_point().cast<double>()-origin).dot(direction);
            double b=(bank.last_point().cast<double>()-origin).dot(direction);
            if(a>b)std::swap(a,b);
            banks.emplace_back(std::clamp(a,0.,length),std::clamp(b,0.,length));
        }
        std::sort(banks.begin(),banks.end());
        size_t used=0;
        for(const auto &bank:banks) {
            if(used && bank.first<=banks[used-1].second+SCALED_EPSILON)
                banks[used-1].second=std::max(banks[used-1].second,bank.second);
            else banks[used++]=bank;
        }
        banks.resize(used);
        std::set<std::array<coord_t,4>> emitted;
        auto key=[](Point a,Point b) {
            if(a.x()>b.x() || (a.x()==b.x() && a.y()>b.y()))std::swap(a,b);
            return std::array<coord_t,4>{a.x(),a.y(),b.x(),b.y()};
        };
        for(const Polyline &road:result)emitted.insert(key(road.first_point(),road.last_point()));
        auto tail=[&](double a,double b) {
            if(b-a<scale_(.002))return;
            const Point start=(origin+a*direction).cast<coord_t>(),end=(origin+b*direction).cast<coord_t>();
            if(start!=end && emitted.insert(key(start,end)).second)
                result.emplace_back(Points{start,end});
        };
        for(size_t i=0;i<banks.size();++i) {
            // Never extend a tail into the next printed bank. A gap between
            // two banks may instead become a directly rooted straight link.
            tail(std::max(i?banks[i-1].second:0.,banks[i].first-cantilever),banks[i].first);
            tail(banks[i].second,std::min(i+1<banks.size()?banks[i+1].first:length,banks[i].second+cantilever));
        }
    }
    return result;
}

inline Polylines organic_support_unbacked_spans(const Polyline &line, const Polygons &foundation,
    double lateral_reach, double line_width, double coordinate_tolerance, double relative_simplification = 0.,
    double maximum_bridge_deviation = -1., bool complete_contour = false)
{
    if (!line.is_valid()) return {};
    // The sub-bead tip allowance requires an actual anchor. A completely
    // detached short proposal still needs a bearing from the generator.
    if (foundation.empty()) return Polylines{line};
    BoundingBox window = get_extents<true>(line.points);
    window.offset(lateral_reach + coordinate_tolerance);
    const Polygons reachable = organic_support_bearing_envelope(
        intersection(foundation, Polygons{window.polygon()}), lateral_reach);
    return organic_support_filter_unbacked_spans(line, diff_pl(line, reachable), reachable,
        line_width, coordinate_tolerance, relative_simplification, maximum_bridge_deviation, complete_contour);
}

// Flow changes do not interrupt a printed contour. Join only touching clipped
// pieces, so a curved unsupported run cannot hide as several short tips.
inline Polylines organic_support_join_unbacked_parts(Polylines parts, double tolerance)
{
    for (size_t i = 0; i < parts.size(); ++i) {
        for (size_t j = i + 1; j < parts.size();) {
            auto touches = [&](const Point &a, const Point &b) {
                return (a.cast<double>() - b.cast<double>()).squaredNorm() <= sqr(tolerance);
            };
            if (touches(parts[i].first_point(), parts[j].first_point()) ||
                touches(parts[i].first_point(), parts[j].last_point())) parts[i].reverse();
            if (touches(parts[i].last_point(), parts[j].last_point())) parts[j].reverse();
            if (touches(parts[i].last_point(), parts[j].first_point())) {
                parts[i].points.insert(parts[i].points.end(), parts[j].points.begin() + 1, parts[j].points.end());
                parts.erase(parts.begin() + j);
                j = i + 1;
            } else ++j;
        }
    }
    return parts;
}

inline std::vector<bool> organic_support_select_brace_candidates(const std::vector<std::vector<size_t>> &coverage,
    const std::vector<double> &lengths, const std::function<bool(size_t)> &reserve = {})
{
    std::vector<std::vector<size_t>> sample_candidates;
    std::vector<size_t> gains(coverage.size(), 0);
    for (size_t candidate = 0; candidate < coverage.size(); ++candidate) {
        gains[candidate] = coverage[candidate].size();
        for (const size_t sample : coverage[candidate]) {
            if (sample >= sample_candidates.size())
                sample_candidates.resize(sample + 1);
            sample_candidates[sample].push_back(candidate);
        }
    }
    std::vector<bool> covered(sample_candidates.size(), false), selected(coverage.size(), false), rejected(coverage.size(), false);
    for (;;) {
        size_t best = coverage.size(), best_gain = 0;
        double best_length = std::numeric_limits<double>::max();
        for (size_t candidate = 0; candidate < coverage.size(); ++candidate) {
            if (selected[candidate] || rejected[candidate])
                continue;
            const size_t gain = gains[candidate];
            if (gain > best_gain || (gain > 0 && gain == best_gain && lengths[candidate] < best_length)) {
                best = candidate;
                best_gain = gain;
                best_length = lengths[candidate];
            }
        }
        if (best == coverage.size())
            break;
        // Ownership is a selection constraint. A conflicting proposal cannot
        // consume coverage and suppress a later compatible bearing.
        if (reserve && !reserve(best)) { rejected[best] = true; continue; }
        selected[best] = true;
        for (const size_t sample : coverage[best]) {
            if (covered[sample])
                continue;
            covered[sample] = true;
            for (const size_t candidate : sample_candidates[sample])
                if (gains[candidate] > 0)
                    --gains[candidate];
        }
    }
    return selected;
}

} // namespace Slic3r::TreeSupport3D

#endif
