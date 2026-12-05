#ifndef slic3r_OrganicSupportContactDomain_hpp_
#define slic3r_OrganicSupportContactDomain_hpp_

#include "OrganicSupportPathBearing.hpp"
#include <map>

namespace Slic3r::TreeSupport3D {

// An immutable physical contact plan, available BEFORE branch roads are made.
// A branch may touch a contact's bottom; a positive slab intersection is a
// keepout even if its top belongs to another independent support plane.
class OrganicSupportContactDomain {
    struct Slab { double bottom, top, emitted_top; std::unique_ptr<OrganicSupportPolygonGeometry> geometry; };

public:
    struct Input { double print_z; const ExtrusionPath *path; };

    explicit OrganicSupportContactDomain(const std::vector<Input> &inputs)
    {
        std::map<std::pair<double, float>, Polygons> grouped;
        for (const auto &input : inputs) {
            const auto &path = *input.path;
            if (path.width <= 0. || path.height <= 0. || path.mm3_per_mm <= 0. || path.is_force_no_extrusion()) continue;
            append(grouped[{input.print_z, path.height}], make_organic_support_bead_geometry(
                organic_support_deposited_polyline(path.polyline), path.width, scale_(0.001))->polygons);
        }
        m_slabs.reserve(grouped.size());
        for (auto &[key, material] : grouped) {
            m_maximum_height = std::max(m_maximum_height, double(key.second));
            m_slabs.push_back({key.first - key.second, key.first, organic_support_emitted_z(key.first),
                std::make_unique<OrganicSupportPolygonGeometry>(union_(std::move(material)))});
        }
    }

    bool empty() const { return m_slabs.empty(); }

    struct LandingMaterial { double print_z; Polygons material; };

    // These are source-owner candidates, never printed/rooted certificates.
    // Their strictly earlier caps establish a DAG; ascending admission still
    // requires actual already-rooted material before publishing a body road.
    std::vector<LandingMaterial> landing_materials(double body_cap, double minimum_height,
        double maximum_height, const BoundingBox &window) const
    {
        const double quantum = GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)];
        std::map<double, Polygons> grouped;
        auto first = std::lower_bound(m_slabs.begin(), m_slabs.end(), body_cap - maximum_height - quantum,
            [](const Slab &slab, double z) { return slab.top < z; });
        for (; first != m_slabs.end() && first->top <= body_cap - minimum_height + quantum; ++first) {
            const double height = body_cap - first->emitted_top;
            if (height < minimum_height - EPSILON || height > maximum_height + EPSILON) continue;
            append(grouped[first->emitted_top], organic_support_clipped_candidates(window, *first->geometry));
        }
        std::vector<LandingMaterial> result;
        for (auto it = grouped.rbegin(); it != grouped.rend(); ++it)
            if (!it->second.empty()) result.push_back({it->first, union_(std::move(it->second))});
        return result;
    }

    Polygons bearing_material(double bottom, double top, float flow_height, const BoundingBox &window) const
    {
        const double quantum = GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)];
        Polygons material;
        auto first = std::lower_bound(m_slabs.begin(), m_slabs.end(), bottom - 2. * quantum,
            [](const Slab &slab, double z) { return slab.top < z; });
        for (; first != m_slabs.end() && first->top < top + quantum; ++first)
            if (first->emitted_top < top - EPSILON &&
                organic_support_emitted_cap_bears(first->emitted_top, bottom, flow_height))
                append(material, organic_support_clipped_candidates(window, *first->geometry));
        return material.empty() ? Polygons{} : union_(std::move(material));
    }

    // Installation may share a native slot with several EPS-equivalent
    // source records. Bind their immutable slabs to that one real output
    // owner once, before the body filler chooses any deposited road.
    void bind_emitted_planes(std::vector<double> planes)
    {
        std::sort(planes.begin(), planes.end());
        for (Slab &slab : m_slabs) {
            auto plane = std::lower_bound(planes.begin(), planes.end(), slab.top - EPSILON);
            if (plane == planes.end() || std::abs(*plane - slab.top) >= EPSILON)
                throw std::logic_error("Immutable contact has no installed output plane");
            slab.emitted_top = organic_support_emitted_z(*plane);
        }
    }

    // A physical parent ends at this contact's bottom. An earlier top inside
    // its extrusion slab is an overlap, not a floor; using it here suppresses
    // the native branches that the contact actually needs.
    Polygons earlier_material(double bottom, double top) const
    {
        Polygons material;
        auto first = std::lower_bound(m_slabs.begin(), m_slabs.end(), bottom - EPSILON,
            [](const Slab &slab, double z) { return slab.top < z; });
        for (; first != m_slabs.end() && first->top <= bottom + EPSILON && first->top < top - EPSILON; ++first)
            append(material, first->geometry->polygons);
        return material.empty() ? Polygons{} : union_(std::move(material));
    }

    // Native branch routing must see the same physical contact volumes as
    // its later road generator. Merely clipping a completed hollow tube can
    // sever its parent chain. A touching bottom remains a legal bearing.
    Polygons slab_material(double bottom, double top, bool emitted = false) const
    {
        Polygons material;
        const double halo = emitted ? GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)] : 0.;
        const auto first = std::lower_bound(m_slabs.begin(), m_slabs.end(), bottom - halo + EPSILON,
            [](const Slab &slab, double z) { return slab.top < z; });
        for (auto it = first; it != m_slabs.end() && it->top < top + m_maximum_height + halo + EPSILON; ++it) {
            const double cap = emitted ? it->emitted_top : it->top;
            const double base = emitted ? cap - (it->top - it->bottom) : it->bottom;
            if (base < top - EPSILON && cap > bottom + EPSILON)
                append(material, it->geometry->polygons);
        }
        return material.empty() ? Polygons{} : union_(std::move(material));
    }

    // Branch topology uses its existing geometric resolution, while the
    // deposited contact domain remains exact. Budget one resolution for
    // simplification and each of the two rounded offsets. The extra 5 um
    // preserves physical separation after those bounded approximations.
    Polygons native_slab_material(double bottom, double top, coord_t resolution, bool emitted = false) const
    {
        Polygons simplified;
        for (const Polygon &polygon : slab_material(bottom, top, emitted)) {
            Polygons part = polygons_simplify(Polygons{polygon}, resolution);
            // A tiny positive component must not disappear. Removing a tiny
            // hole only makes the routing obstacle more conservative.
            if (part.empty() && polygon.area() > 0.) part.push_back(polygon);
            append(simplified, std::move(part));
        }
        if (simplified.empty()) return {};
        return offset(union_(std::move(simplified)), 3. * resolution + scale_(0.005), jtRound, resolution);
    }

    Polygons centerline_keepout(double bottom, double top, float width, const BoundingBox &bounds) const
    {
        if (!bounds.defined || width <= 0.) return {};
        return make_keepout(bottom, top, width, &bounds);
    }

    Polygons full_centerline_keepout(double bottom, double top, float width, bool emitted = false,
        bool endpoint_joints = false) const
    {
        return width <= 0. ? Polygons{} : make_keepout(bottom, top, width, nullptr, emitted, endpoint_joints);
    }

    // Candidate admission sees the immutable contact curves at their actual
    // exported cap, before any body height is chosen or road is published.
    Polygons emitted_centerline_keepout(double raw_top, float height, float width, const BoundingBox &bounds,
        bool endpoint_joints = false) const
    {
        if (!bounds.defined || width <= 0.) return {};
        const double top = organic_support_emitted_z(raw_top);
        return make_keepout(top - height, top, width, &bounds, true, endpoint_joints);
    }

    Polygons full_emitted_centerline_keepout(double raw_top, float height, float width, bool endpoint_joints = false) const
    {
        const double top = organic_support_emitted_z(raw_top);
        return width <= 0. ? Polygons{} : make_keepout(top - height, top, width, nullptr, true, endpoint_joints);
    }

    struct KeepoutInputs {
        Polygons material, same_cap_material;
        double padding{0.}, same_cap_padding{0.};
    };

    // Heights can share a mask only when they select the same ordered slabs.
    std::vector<size_t> emitted_keepout_slabs(double raw_top, float height) const
    {
        const double top = organic_support_emitted_z(raw_top);
        std::vector<size_t> slabs;
        for_each_keepout_slab(top - height, top, true, [&](const Slab &slab, double) {
            slabs.push_back(size_t(&slab - m_slabs.data()));
        });
        return slabs;
    }

    std::vector<size_t> keepout_slabs_in_window(float width, const BoundingBox &bounds,
        const std::vector<size_t> &slabs) const
    {
        const BoundingBox window = bounds.inflated(coord_t(std::ceil(keepout_padding(width).padding)));
        std::vector<size_t> local;
        local.reserve(slabs.size());
        for (size_t index : slabs)
            if (m_slabs[index].geometry->overlaps_window(window))
                local.push_back(index);
        return local;
    }

    bool keepout_overlaps_window(const BoundingBox &padded_window, const std::vector<size_t> &slabs) const
    {
        return std::any_of(slabs.begin(), slabs.end(), [&](size_t index) {
            return m_slabs[index].geometry->overlaps_window(padded_window);
        });
    }

    template<class Clear>
    bool keepout_slabs_clear(const std::vector<size_t> &slabs, Clear &&clear) const
    {
        return std::all_of(slabs.begin(), slabs.end(), [&](size_t index) { return clear(*m_slabs[index].geometry); });
    }

    bool slab_owns_emitted_cap(size_t index, double emitted_top) const
    {
        return std::abs(m_slabs[index].emitted_top - emitted_top) <= EPSILON;
    }

    KeepoutInputs emitted_keepout_inputs(double raw_top, float width, const BoundingBox &bounds,
        const std::vector<size_t> &slabs) const
    {
        if (!bounds.defined || width <= 0.) return {};
        const double top = organic_support_emitted_z(raw_top);
        KeepoutInputs result = keepout_padding(width);
        const BoundingBox window = bounds.inflated(coord_t(std::ceil(result.padding)));
        for (size_t index : slabs) {
            const Slab &slab = m_slabs[index];
            append_keepout_slab(result, slab, slab_owns_emitted_cap(index, top), &window);
        }
        return result;
    }

    KeepoutInputs emitted_keepout_inputs(double raw_top, float height, float width,
        const BoundingBox &bounds, bool endpoint_joints = false) const
    {
        if (!bounds.defined || width <= 0.) return {};
        const double top = organic_support_emitted_z(raw_top);
        return collect_keepout(top - height, top, width, &bounds, true, endpoint_joints);
    }

    using BodyContactSlabs = std::vector<size_t>;
    struct BodyContact {
        double top;
        bool can_bear;
        BodyContactSlabs slabs;
    };
    using BodyPlan = std::vector<BodyContact>;

    BodyPlan plan_body(double bottom, double top, double minimum_height, bool emitted) const
    {
        std::map<double, BodyContactSlabs> by_top;
        for_each_keepout_slab(bottom, top, emitted, [&](const Slab &slab, double cap) {
            by_top[cap].push_back(size_t(&slab - m_slabs.data()));
        });
        BodyPlan result;
        result.reserve(by_top.size());
        for (auto &[contact_top, slabs] : by_top)
            result.push_back({contact_top, top - contact_top >= minimum_height - EPSILON, std::move(slabs)});
        return result;
    }

    Polygons body_contact_material(const BodyContactSlabs &slabs) const
    {
        Polygons material;
        for (size_t slab : slabs)
            append(material, m_slabs[slab].geometry->polygons);
        return union_(std::move(material));
    }

private:
    static KeepoutInputs keepout_padding(float width)
    {
        // Chord approximation and emitted XY quantization, not a process gap.
        return {{}, {}, scale_(0.5 * double(width) + 0.005), scale_(0.5 * double(width))};
    }

    template<class Consume>
    void for_each_keepout_slab(double bottom, double top, bool emitted, Consume &&consume) const
    {
        const double quantum = emitted ? GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(false)] : 0.;
        const auto first = std::lower_bound(m_slabs.begin(), m_slabs.end(), bottom - quantum + EPSILON,
            [](const Slab &slab, double z) { return slab.top < z; });
        for (auto it = first; it != m_slabs.end() && it->top < top + m_maximum_height + quantum + EPSILON; ++it) {
            const double cap = emitted ? it->emitted_top : it->top;
            const double base = emitted ? cap - (it->top - it->bottom) : it->bottom;
            if (base < top - EPSILON && cap > bottom + EPSILON) consume(*it, cap);
        }
    }

    static void append_keepout_slab(KeepoutInputs &result, const Slab &slab, bool endpoint_joint,
        const BoundingBox *window)
    {
        // A same-cap contact may meet the new road at its physical boundary.
        Polygons &destination = endpoint_joint ? result.same_cap_material : result.material;
        if (window) append(destination, organic_support_clipped_candidates(*window, *slab.geometry));
        else append(destination, slab.geometry->polygons);
    }

    KeepoutInputs collect_keepout(double bottom, double top, float width, const BoundingBox *bounds, bool emitted = false,
        bool endpoint_joints = false) const
    {
        KeepoutInputs result = keepout_padding(width);
        const BoundingBox window = bounds ? bounds->inflated(coord_t(std::ceil(result.padding))) : BoundingBox{};
        for_each_keepout_slab(bottom, top, emitted, [&](const Slab &slab, double cap) {
            append_keepout_slab(result, slab, emitted && endpoint_joints && std::abs(cap - top) <= EPSILON,
                bounds ? &window : nullptr);
        });
        return result;
    }

    Polygons make_keepout(double bottom, double top, float width, const BoundingBox *bounds, bool emitted = false,
        bool endpoint_joints = false) const
    {
        KeepoutInputs input = collect_keepout(bottom, top, width, bounds, emitted, endpoint_joints);
        Polygons result = input.material.empty() ? Polygons{} : offset(union_(std::move(input.material)), float(input.padding), jtRound, scale_(0.001));
        if (input.same_cap_material.empty()) return result;
        append(result, offset(union_(std::move(input.same_cap_material)), float(input.same_cap_padding), jtRound, scale_(0.001)));
        return union_(std::move(result));
    }

public:
    // Admission belongs to candidate generation. A fit which leaves its legal
    // center domain is rejected in favor of the original legal linear road.
    // No accepted road is moved or clipped after publication.
    static bool prepare_candidate(ExtrusionPath &path, bool fit_arcs, double resolution,
        const Polygons &centerline_keepout)
    {
        // The safety envelope boundary is legal; only its strict interior is
        // forbidden. Cache this representation at the plane/flow level in
        // production, rather than offsetting it for every candidate.
        const OrganicSupportPolygonGeometry interior(offset(centerline_keepout, -float(SCALED_EPSILON)));
        return prepare_candidate(path, fit_arcs, resolution, interior);
    }

    static bool prepare_candidate(ExtrusionPath &path, bool fit_arcs, double resolution,
        const OrganicSupportPolygonGeometry &interior)
    {
        // Finish the seam on the accepted contour after fitting keeps its original start.
        const auto finish = [&path] {
            finish_organic_support_wall_seam(path);
            return true;
        };
        if (interior.polygons.empty()) {
            prepare_organic_support_path_geometry(path, fit_arcs, resolution);
            return finish();
        }
        const Points3 original = path.polyline.points;
        prepare_organic_support_path_geometry(path, fit_arcs, resolution);
        auto clear = [&](const Polyline &line) {
            const BoundingBox window = get_extents<true>(line.points).inflated(4 * SCALED_EPSILON);
            return intersection_pl(Polylines{line}, organic_support_clipped_candidates(window, interior)).empty();
        };
        if (clear(organic_support_deposited_polyline(path.polyline))) return finish();
        Polyline3 linear(original);
        if (!clear(linear.to_polyline())) return false;
        path.polyline = std::move(linear);
        freeze_organic_support_linear_geometry(path);
        return finish();
    }

    bool prepare_candidate(ExtrusionPath &path, double print_z, bool fit_arcs, double resolution) const
    {
        const auto bounds = get_extents<true>(path.polyline.to_polyline().points);
        return prepare_candidate(path, fit_arcs, resolution,
            centerline_keepout(print_z - path.height, print_z, path.width, bounds));
    }

private:
    std::vector<Slab> m_slabs;
    double m_maximum_height{0.};
};

} // namespace Slic3r::TreeSupport3D
#endif
