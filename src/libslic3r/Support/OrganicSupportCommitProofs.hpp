#ifndef slic3r_OrganicSupportCommitProofs_hpp_
#define slic3r_OrganicSupportCommitProofs_hpp_

#include "libslic3r/Support/OrganicSupportPathBearing.hpp"
#include <boost/range/iterator_range.hpp>
#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_map>

namespace Slic3r::TreeSupport3D {

// Reuse a positive proof only for the same road and unchanged material in
// its physical floor window. Changed providers on an unrelated XY region or
// below the road's bearing range cannot invalidate the proof.
class OrganicSupportCommitProofs {
public:
    enum class Bearing { EarlierPlanes, MayUseSamePlane };
    struct Readiness { bool bearing{false}, occupancy{false}; };
    using Sources = boost::iterator_range<const double *>;

private:
    using Tree = AABBTreeIndirect::Tree<2, coord_t>;
    struct PathIdentity {
        ExtrusionRole role;
        float width, height;
        double volume;
        size_t first_point, point_count;
    };
    struct Record {
        size_t first_path, path_count;
        BoundingBox material, floor;
        Bearing bearing;
        bool positive{false}, printed{false};
        size_t first_source{0}, source_count{0};
        bool known_sources{false};
    };
    using PointRange = boost::iterator_range<Points::const_iterator>;
    struct Plane {
        std::vector<Record> records;
        std::unordered_map<const ExtrusionEntity *, size_t> by_entity;
        // Road snapshots share contiguous storage for this physical plane.
        // Small clipped paths do not allocate their own identity or XY array.
        std::vector<PathIdentity> paths;
        Points points;
        std::vector<double> source_caps;
        size_t bytes{0};
        Tree index;
        bool reusable{true};
        bool indexed{false};

        auto path_range(const Record &record) const {
            const auto first = paths.begin() + record.first_path;
            return boost::make_iterator_range(first, first + record.path_count);
        }
        PointRange point_range(const PathIdentity &path) const {
            const auto first = points.begin() + path.first_point;
            return boost::make_iterator_range(first, first + path.point_count);
        }
    };
    struct ChangedRegions {
        BoundingBox bounds;
        std::vector<BoundingBox> regions;

        void add(const BoundingBox &region) {
            if (!region.defined) return;
            bounds.merge(region);
            // Dense edits already require nearby reconstruction. A bounded
            // set avoids turning many changed roads into quadratic queries.
            if (regions.size() <= 64) regions.push_back(region);
        }
        bool overlaps(const BoundingBox &window) const {
            return bounds.defined && bounds.overlap(window) && (regions.size() > 64 ||
                std::any_of(regions.begin(), regions.end(), [&](const BoundingBox &region) { return region.overlap(window); }));
        }
    };
    struct MaterialChange {
        double cap;
        ChangedRegions changed;
        bool unknown;
    };
    std::map<double, Plane> m_planes;
    std::vector<MaterialChange> m_changes;
    size_t m_budget, m_bytes{0};
    Plane *m_active{nullptr};
    double m_active_z{0.};
    bool m_unknown_plane{false};
    bool m_ordered_commit{false};
    ChangedRegions m_changed_at_cap;
    const double m_scale{SCALING_FACTOR};
    struct Segment { const Point *a, *b; size_t owner; float width, height; };
    std::vector<Segment> m_segments;
    Tree m_segment_tree;
    bool m_segments_built{false};

    template<class Consume>
    static bool paths(const ExtrusionEntity &entity, Consume &&consume)
    {
        if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) return consume(*path);
        if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
            if (multi->paths.empty()) return false;
            for (const auto &path : multi->paths) if (!consume(path)) return false;
            return true;
        }
        if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
            if (loop->paths.empty()) return false;
            for (const auto &path : loop->paths) if (!consume(path)) return false;
            return true;
        }
        return false;
    }

    static bool printable(const ExtrusionPath &path)
    {
        return is_support(path.role()) && !path.is_force_no_extrusion() && path.mm3_per_mm > 0. &&
            path.width > 0. && path.height > 0. && !path.z_contoured;
    }

    static BoundingBox material_bounds(const ExtrusionPath &path, const Points &points)
    {
        return get_extents<true>(points).inflated(scale_(double(path.width) * .5 + .002) + 4 * SCALED_EPSILON);
    }

    static bool capture(const ExtrusionEntity &entity, Plane &plane, Record &record)
    {
        return paths(entity, [&](const ExtrusionPath &path) {
            if (!printable(path)) return false;
            const Polyline line = organic_support_deposited_polyline(path.polyline);
            if (line.size() < 2) return false;
            record.material.merge(material_bounds(path, line.points));
            plane.paths.push_back({path.role(), path.width, path.height, path.mm3_per_mm, plane.points.size(), line.size()});
            plane.points.insert(plane.points.end(), line.points.begin(), line.points.end());
            return true;
        });
    }

    static bool same_centerline(const Polyline3 &line, const PointRange &expected)
    {
        const auto &points = line.points;
        if (line.fitting_result.empty())
            return points.size() == expected.size() && std::equal(points.begin(), points.end(), expected.begin(),
                [](const auto &point, const Point &other) { return point.to_point() == other; });
        const auto &fit = line.fitting_result.front();
        if (line.fitting_result.size() != 1 || fit.path_type != EMovePathType::Linear_move ||
            fit.start_point_index != 0 || points.empty() || fit.end_point_index != points.size() - 1) {
            const Polyline deposited = organic_support_deposited_polyline(line);
            return std::equal(deposited.points.begin(), deposited.points.end(), expected.begin(), expected.end());
        }
        size_t index = 0;
        for (const auto &point : points) {
            const Point xy = point.to_point();
            if (index > 0 && xy == expected[index - 1]) continue;
            if (index >= expected.size() || xy != expected[index]) return false;
            ++index;
        }
        return index == expected.size();
    }

    static bool matches(const ExtrusionEntity &entity, const Plane &plane, const Record &record)
    {
        const auto identities = plane.path_range(record);
        size_t index = 0;
        const bool valid = paths(entity, [&](const ExtrusionPath &path) {
            if (index >= identities.size() || path.z_contoured || path.is_force_no_extrusion()) return false;
            const auto &expected = identities[index++];
            return path.role() == expected.role && path.width == expected.width && path.height == expected.height &&
                path.mm3_per_mm == expected.volume && same_centerline(path.polyline, plane.point_range(expected));
        });
        return valid && index == identities.size();
    }

    void save(double z, const ExtrusionEntity &entity, const BoundingBox &floor, Bearing bearing, bool positive,
        std::optional<Sources> sources = std::nullopt)
    {
        Plane &plane = m_planes[z];
        if (!plane.reusable) return;
        const auto known = plane.by_entity.find(&entity);
        if (known != plane.by_entity.end()) {
            if (!matches(entity, plane, plane.records[known->second])) plane.reusable = false;
            return;
        }
        Record record{plane.paths.size(), 0, {}, floor, bearing, positive, false};
        const size_t first_point = plane.points.size();
        const bool valid = std::isfinite(z) && SCALING_FACTOR == m_scale && (!positive || floor.defined) &&
            capture(entity, plane, record) && record.material.defined;
        record.path_count = plane.paths.size() - record.first_path;
        record.known_sources = sources.has_value();
        record.source_count = sources ? sources->size() : 0;
        const size_t bytes = sizeof(Record) + 4 * sizeof(void *) + record.path_count * sizeof(PathIdentity) +
            (plane.points.size() - first_point) * sizeof(Point) + record.source_count * sizeof(double);
        if (!valid || bytes > m_budget - std::min(m_budget, m_bytes)) {
            plane.paths.resize(record.first_path);
            plane.points.resize(first_point);
            plane.reusable = false;
            return;
        }
        if (!positive) record.floor = record.material;
        if (sources) {
            assert(positive && bearing == Bearing::EarlierPlanes && std::is_sorted(sources->begin(), sources->end()));
            record.first_source = plane.source_caps.size();
            plane.source_caps.insert(plane.source_caps.end(), sources->begin(), sources->end());
        }
        plane.by_entity.emplace(&entity, plane.records.size());
        plane.records.push_back(std::move(record));
        plane.bytes += bytes;
        m_bytes += bytes;
    }

public:
    explicit OrganicSupportCommitProofs(size_t budget = size_t(256) << 20) : m_budget(budget) {}

    void disable(double z) { m_planes[z].reusable = false; }

    void record(double z, const ExtrusionEntity &entity, const BoundingBox &floor, Bearing bearing = Bearing::MayUseSamePlane,
        std::optional<Sources> sources = std::nullopt)
    {
        save(z, entity, floor, bearing, true, sources);
    }

    void seed(double z, const ExtrusionEntity &entity)
    {
        // A seed participates in ordering but does not receive a new positive
        // certificate merely because an earlier stage supplied its material.
        save(z, entity, {}, Bearing::MayUseSamePlane, false);
    }

    std::vector<std::optional<size_t>> begin_plane(double z, const std::vector<const ExtrusionEntity *> &entities,
        bool ordered_commit = false)
    {
        std::vector<std::optional<size_t>> tickets(entities.size());
        m_active = nullptr; m_active_z = z; m_unknown_plane = false;
        m_ordered_commit = ordered_commit;
        m_changed_at_cap = {};
        m_segments.clear(); m_segment_tree.clear(); m_segments_built = false;
        const auto found = m_planes.find(z);
        if (found == m_planes.end()) {
            m_unknown_plane = !entities.empty();
            return tickets;
        }
        Plane &plane = found->second;
        m_active = &plane;
        if (!plane.reusable) return tickets;
        std::vector<uint8_t> present(plane.records.size());
        for (size_t i = 0; i < entities.size(); ++i) {
            const ExtrusionEntity &entity = *entities[i];
            const auto record = plane.by_entity.find(&entity);
            // Ordered admission keeps the recorded entities immutable until
            // this plane closes. The delayed pass must compare snapshots.
            if (record != plane.by_entity.end() && SCALING_FACTOR == m_scale &&
                (m_ordered_commit || matches(entity, plane, plane.records[record->second]))) {
                tickets[i] = record->second;
                present[record->second] = true;
            } else if (!note_changed_entity(entity)) {
                plane.reusable = false;
                tickets.assign(entities.size(), std::nullopt);
                return tickets;
            }
        }
        for (size_t i = 0; i < plane.records.size(); ++i) {
            plane.records[i].printed = false;
            if (!present[i]) m_changed_at_cap.add(plane.records[i].material);
        }
        return tickets;
    }

    Readiness readiness(size_t index)
    {
        if (!m_active || !m_active->reusable || index >= m_active->records.size()) return {};
        const Record &record = m_active->records[index];
        if (!record.positive) return {};
        Readiness result = unchanged_earlier_material(record);
        result.occupancy &= !changed_at_cap(record.material);
        if (!result.bearing || record.bearing == Bearing::EarlierPlanes) return result;
        if (changed_at_cap(record.floor)) {
            result.bearing = false;
            return result;
        }
        if (!m_active->indexed) {
            std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
            boxes.reserve(m_active->records.size());
            for (size_t i = 0; i < m_active->records.size(); ++i)
                boxes.emplace_back(i, m_active->records[i].material);
            m_active->index.build_modify_input(boxes);
            m_active->indexed = true;
        }
        const Tree::BoundingBox query(record.floor.min, record.floor.max);
        AABBTreeIndirect::traverse(m_active->index,
            [&query](const Tree::Node &node) { return node.bbox.intersects(query); },
            [&](const Tree::Node &node) {
                const Record &provider = m_active->records[node.idx];
                if (node.idx < index && provider.material.overlap(record.floor) && !provider.printed) result.bearing = false;
                return result.bearing;
            });
        return result;
    }

    const BoundingBox &material_bounds(size_t index) const { return m_active->records[index].material; }
    BoundingBox centerline_bounds(size_t index, size_t path) const {
        const auto points = m_active->point_range(m_active->path_range(m_active->records[index])[path]);
        BoundingBox bounds;
        for (const Point &point : points) bounds.merge(point);
        return bounds;
    }

    bool no_repeated_body(size_t index)
    {
        if (!m_active || !m_active->reusable || index >= m_active->records.size()) return false;
        const auto &record = m_active->records[index];
        // The legacy per-node walk also compares different paths inside one
        // entity. Keep that uncommon multipart case on its original checker.
        const auto paths = m_active->path_range(record);
        if (paths.size() != 1 || paths.front().role != erSupportMaterial) return false;
        const coord_t reach = scale_(.02) + 4 * SCALED_EPSILON;
        if (changed_at_cap(record.material.inflated(reach))) return false;
        if (!m_segments_built) {
            std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
            for (size_t owner = 0; owner < m_active->records.size(); ++owner)
                for (const auto &path : m_active->path_range(m_active->records[owner])) {
                    if (path.role != erSupportMaterial) continue;
                    const auto points = m_active->point_range(path);
                    for (size_t i = 1; i < points.size(); ++i) {
                        const Point &a = points[i - 1], &b = points[i];
                        if (a == b) continue;
                        const BoundingBox bounds(Point(std::min(a.x(),b.x()),std::min(a.y(),b.y())),
                            Point(std::max(a.x(),b.x()),std::max(a.y(),b.y())));
                        boxes.emplace_back(m_segments.size(), bounds);
                        m_segments.push_back({&a, &b, owner, path.width, path.height});
                    }
                }
            m_segment_tree.build_modify_input(boxes);
            m_segments_built = true;
        }
        const double limit = double(reach) * double(reach);
        const auto &path = paths.front();
        const auto points = m_active->point_range(path);
        for (size_t i = 1; i < points.size(); ++i) {
            const Point &a = points[i - 1], &b = points[i];
            if (a == b) continue;
            const BoundingBox bounds = BoundingBox(Point(std::min(a.x(),b.x()),std::min(a.y(),b.y())),
                Point(std::max(a.x(),b.x()),std::max(a.y(),b.y()))).inflated(reach);
            const Tree::BoundingBox query(bounds.min,bounds.max);
            const Linef line(a.cast<double>(),b.cast<double>());
            bool possible = false;
            AABBTreeIndirect::traverse(m_segment_tree,
                [&query](const Tree::Node &node){return node.bbox.intersects(query);},
                [&](const Tree::Node &node){
                    const auto &source = m_segments[node.idx];
                    if (source.owner == index || source.width < path.width - EPSILON || source.height < path.height - EPSILON)
                        return true;
                    const Linef other(source.a->cast<double>(), source.b->cast<double>()); Vec2d hit;
                    const double distance=std::min({line_alg::distance_to_squared(line,other.a),line_alg::distance_to_squared(line,other.b),
                        line_alg::distance_to_squared(other,line.a),line_alg::distance_to_squared(other,line.b)});
                    possible=line_alg::intersection(line,other,&hit)||distance<=limit;
                    return !possible;
                });
            if(possible)return false;
        }
        return true;
    }

    void emitted(const ExtrusionEntity &entity, std::optional<size_t> index)
    {
        if (!m_active || !m_active->reusable) return;
        if (index) m_active->records[*index].printed = true;
        else if (!note_changed_entity(entity)) m_active->reusable = false;
    }

    void finish_plane(bool material_unchanged)
    {
        // In the ordered pass every later proof already sees this plane's
        // published material. Only delayed admission needs change history.
        if (!m_ordered_commit) {
            bool unknown = m_unknown_plane || (m_active && !m_active->reusable);
            if (m_active && m_active->reusable)
                for (const Record &record : m_active->records)
                    if (!record.printed) m_changed_at_cap.add(record.material);
            if (!material_unchanged && !m_changed_at_cap.bounds.defined) unknown = true;
            if (unknown || m_changed_at_cap.bounds.defined)
                m_changes.push_back({organic_support_emitted_z(m_active_z), std::move(m_changed_at_cap), unknown});
        }
        const auto found = m_planes.find(m_active_z);
        if (found != m_planes.end()) {
            m_bytes -= std::min(found->second.bytes, m_bytes);
            m_planes.erase(found);
        }
        m_active = nullptr;
        m_segments.clear(); m_segment_tree.clear(); m_segments_built = false;
    }

private:
    bool note_changed_entity(const ExtrusionEntity &entity) {
        return paths(entity, [&](const ExtrusionPath &path) {
            if (!printable(path)) return false;
            const Polyline line = organic_support_deposited_polyline(path.polyline);
            if (line.size() < 2) return false;
            m_changed_at_cap.add(material_bounds(path, line.points));
            return true;
        });
    }

    bool changed_at_cap(const BoundingBox &bounds) const {
        return m_changed_at_cap.overlaps(bounds);
    }

    Readiness unchanged_earlier_material(const Record &record) const {
        Readiness result{true, true};
        if (m_changes.empty()) return result;
        float maximum_height = 0.f;
        for (const PathIdentity &path : m_active->path_range(record))
            maximum_height = std::max(maximum_height, path.height);
        const double bottom = organic_support_emitted_z(m_active_z) - maximum_height;
        const auto earlier = std::lower_bound(m_changes.begin(), m_changes.end(), bottom,
            [maximum_height](const MaterialChange &change, double z) {
                return !organic_support_emitted_cap_bears(change.cap, z, maximum_height);
            });
        const auto first_source = m_active->source_caps.cbegin() + record.first_source;
        const auto last_source = first_source + record.source_count;
        for (auto change = earlier; change != m_changes.end() && (result.bearing || result.occupancy); ++change) {
            if (result.bearing && (!record.known_sources || std::binary_search(first_source, last_source, change->cap)) &&
                (change->unknown || change->changed.overlaps(record.floor)))
                result.bearing = false;
            if (result.occupancy && change->cap > bottom + EPSILON &&
                (change->unknown || change->changed.overlaps(record.material)))
                result.occupancy = false;
        }
        return result;
    }

};

} // namespace Slic3r::TreeSupport3D
#endif
