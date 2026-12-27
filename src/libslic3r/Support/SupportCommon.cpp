#include "../AABBTreeLines.hpp"
#include "../ClipperUtils.hpp"
#include "../ClipperUnionOffset.hpp"
#include "../ExclusionVolumeGeometry.hpp"
#include "../ClipperZUtils.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Layer.hpp"
#include "../Print.hpp"
#include "../Fill/FillBase.hpp"
#include "../VariableWidth.hpp"
#include "../MutablePolygon.hpp"
#include "../Geometry.hpp"
#include "../Geometry/ConvexHull.hpp"
#include "../Point.hpp"
#include "OrganicSupportContactDomain.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <mutex>
#include <new>
#include <deque>
#include <boost/container/static_vector.hpp>
#include <boost/container/small_vector.hpp>
#include <boost/functional/hash.hpp>
#include <boost/log/trivial.hpp>
#include <boost/pending/disjoint_sets.hpp>

#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <tuple>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <tbb/global_control.h>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>
#include <clipper2/clipper.h>

#include "SupportCommon.hpp"
#include "SupportPolygonAccumulator.hpp"
#include "SupportLayer.hpp"
#include "SupportParameters.hpp"
#include "SupportCacheBudget.hpp"
#include "OrganicSupportPathBearing.hpp"
#include "OrganicSupportRoadIntervals.hpp"

// #define SLIC3R_DEBUG

// Make assert active if SLIC3R_DEBUG
#ifdef SLIC3R_DEBUG
    #define DEBUG
    #define _DEBUG
    #undef NDEBUG
    #include "../utils.hpp"
    #include "../SVG.hpp"
#endif

#include <cassert>
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/MultiMaterialSegmentation.hpp"

namespace Slic3r {

namespace {
thread_local bool capture_interface_sources=false;
thread_local SupportInterfaceSourceCapture *interface_source_capture=nullptr;
constexpr float captured_interface_source_marker=-3000.f;
}
SupportInterfaceSourceCapture::SupportInterfaceSourceCapture(bool include_base_material)
    : previous(capture_interface_sources), capture_base_material(include_base_material), previous_capture(interface_source_capture)
{ capture_interface_sources=true;interface_source_capture=this; }
SupportInterfaceSourceCapture::~SupportInterfaceSourceCapture()
{ capture_interface_sources=previous;interface_source_capture=previous_capture; }
ExPolygons support_tip_contact_regions(const ExPolygons &current, const ExPolygons &lower,
    const Points &tips, coord_t reach)
{
    if (tips.empty())
        return {};
    const Polygon circle = make_circle(reach, scale_(0.01));
    Polygons neighborhoods;
    neighborhoods.reserve(tips.size());
    for (const Point &tip : tips) {
        Polygon &local = neighborhoods.emplace_back(circle);
        local.translate(tip);
    }
    return intersection_ex(diff_ex(current, lower), union_(neighborhoods));
}
std::optional<SupporLayerType> captured_support_interface_type(const ExtrusionPath &path)
{
    if (path.role()!=erSupportMaterialInterface) return std::nullopt;
    const float type=captured_interface_source_marker-path.overhang_degree;
    if (type<0.f || type>float(int(SupporLayerType::Intermediate)) || std::floor(type)!=type) return std::nullopt;
    return SupporLayerType(int(type));
}

Polygons organic_bounded_union(const Polygons &polygons)
{
    constexpr size_t chunk_size = 64;
    if (polygons.empty())
        return {};
    if (polygons.size() == 1 && polygons.front().is_valid())
        return polygons;
    Polygons merged;
    for (size_t begin = 0; begin < polygons.size(); begin += chunk_size) {
        const size_t end = std::min(begin + chunk_size, polygons.size());
        append_support_polygons(merged, union_(polygons.begin() + begin, polygons.begin() + end));
    }
    return union_(merged);
}

namespace {

int object_layer_id_at_z(const PrintObject &object, const coordf_t print_z)
{
    const ConstLayerPtrsAdaptor layers = object.layers();
    if (layers.empty())
        return -1;
    const auto it = std::lower_bound(layers.begin(), layers.end(), print_z - EPSILON,
        [](const Layer *layer, const coordf_t z) { return layer->print_z < z; });
    return int(it == layers.end() ? layers.size() - 1 : size_t(it - layers.begin()));
}

bool support_layer_uses_interface_material(const SupportGeneratorLayer &layer)
{
    return one_of(layer.layer_type, {
        SupporLayerType::RaftInterface,
        SupporLayerType::BottomContact,
        SupporLayerType::BottomInterface,
        SupporLayerType::TopContact,
        SupporLayerType::TopInterface });
}

void trim_polygons(Polygons &polygons, const Polygons &excluded)
{
    if (!polygons.empty() && !excluded.empty())
        polygons = diff(polygons, excluded, ApplySafetyOffset::Yes);
}

} // namespace

std::vector<unsigned int> support_exclusion_filaments(
    const PrintObject &object,
    const bool interface_material)
{
    const int configured = interface_material ? object.config().support_interface_filament.value :
                                                object.config().support_filament.value;
    if (configured > 0)
        return { unsigned(configured - 1) };

    // "Current filament" is assigned during tool ordering, not from the
    // supported object. It may therefore use a filament from another object,
    // or one selected for flush-into-support, on any particular layer.
    return object.print() == nullptr ? object.object_extruders() : object.print()->extruders(false);
}

std::vector<Polygons> support_exclusion_areas_for_layers(
    const PrintObject &object,
    const std::vector<std::pair<coordf_t, coordf_t>> &layer_z_ranges,
    const bool interface_material)
{
    std::vector<Polygons> result(layer_z_ranges.size());
    if (layer_z_ranges.empty() || object.print() == nullptr)
        return result;

    const Print &print = *object.print();
    // Preserve established support output for legacy bed-exclude areas. Support
    // avoidance is an opt-in property of explicit collision volumes.
    if (!has_bed_exclude_volumes(print.config()))
        return result;

    std::vector<std::vector<BedExcludeRegion>> regions_by_extruder =
        get_bed_excluded_regions_by_extruder(print.config());
    for (std::vector<BedExcludeRegion> &regions : regions_by_extruder)
        regions.erase(std::remove_if(regions.begin(), regions.end(),
            [](const BedExcludeRegion &region) { return !region.is_collision_volume(); }), regions.end());
    if (regions_by_extruder.empty() ||
        std::all_of(regions_by_extruder.begin(), regions_by_extruder.end(),
            [](const std::vector<BedExcludeRegion> &regions) { return regions.empty(); }))
        return result;

    const std::vector<unsigned int> filaments = support_exclusion_filaments(object, interface_material);
    for (size_t idx = 0; idx < layer_z_ranges.size(); ++idx) {
        const auto [z_min, z_max] = layer_z_ranges[idx];
        const int layer_id = object_layer_id_at_z(object, z_max);
        const std::vector<size_t> physical_extruders = bed_exclusion_physical_extruders(
            print, filaments, regions_by_extruder.size(), layer_id);
        result[idx] = to_polygons(active_bed_exclusion_footprints_for_object(
            object, regions_by_extruder, physical_extruders, z_min, z_max, coord_t(SCALED_EPSILON)));
    }
    return result;
}

void trim_support_layers_by_exclusion_volumes(
    const PrintObject                     &object,
    const SupportGeneratorLayersPtr       &raft_layers,
    const SupportGeneratorLayersPtr       &bottom_contacts,
    const SupportGeneratorLayersPtr       &top_contacts,
    const SupportGeneratorLayersPtr       &intermediate_layers,
    const SupportGeneratorLayersPtr       &interface_layers,
    const SupportGeneratorLayersPtr       &base_interface_layers)
{
    SupportGeneratorLayersPtr layers;
    layers.reserve(raft_layers.size() + bottom_contacts.size() + top_contacts.size() +
                   intermediate_layers.size() + interface_layers.size() + base_interface_layers.size());
    for (const SupportGeneratorLayersPtr *source : {
             &raft_layers, &bottom_contacts, &top_contacts, &intermediate_layers,
             &interface_layers, &base_interface_layers })
        append(layers, *source);
    std::sort(layers.begin(), layers.end());
    layers.erase(std::unique(layers.begin(), layers.end()), layers.end());

    for (const bool interface_material : { false, true }) {
        SupportGeneratorLayersPtr selected;
        std::vector<std::pair<coordf_t, coordf_t>> z_ranges;
        for (SupportGeneratorLayer *layer : layers) {
            if (layer != nullptr && support_layer_uses_interface_material(*layer) == interface_material) {
                selected.emplace_back(layer);
                z_ranges.emplace_back(layer->bottom_print_z(), layer->print_z);
            }
        }

        const std::vector<Polygons> excluded =
            support_exclusion_areas_for_layers(object, z_ranges, interface_material);
        for (size_t idx = 0; idx < selected.size(); ++idx) {
            SupportGeneratorLayer &layer = *selected[idx];
            trim_polygons(layer.polygons, excluded[idx]);
            if (layer.contact_polygons)
                trim_polygons(*layer.contact_polygons, excluded[idx]);
            if (layer.overhang_polygons)
                trim_polygons(*layer.overhang_polygons, excluded[idx]);
            if (layer.enforcer_polygons)
                trim_polygons(*layer.enforcer_polygons, excluded[idx]);
        }
    }
}

// how much we extend support around the actual contact area
//FIXME this should be dependent on the nozzle diameter!
#define SUPPORT_MATERIAL_MARGIN 1.5

//#define SUPPORT_SURFACES_OFFSET_PARAMETERS jtMiter, 3.
//#define SUPPORT_SURFACES_OFFSET_PARAMETERS jtMiter, 1.5
#define SUPPORT_SURFACES_OFFSET_PARAMETERS jtSquare, 0.

ExPolygons build_raft_first_layer_footprint(
    const ExPolygons &object_areas,
    const ExPolygons &support_areas,
    bool              generate_bounding_box,
    bool              ignore_internal_contours)
{
    if (generate_bounding_box) {
        BoundingBox bbox = get_extents(object_areas);
        if (!support_areas.empty()) {
            const BoundingBox support_bbox = get_extents(support_areas);
            if (support_bbox.defined)
                bbox.merge(support_bbox);
        }

        if (!bbox.defined)
            return {};

        ExPolygon footprint;
        footprint.contour = bbox.polygon();
        footprint.contour.make_counter_clockwise();
        return {std::move(footprint)};
    }

    ExPolygons footprint;
    footprint.reserve(object_areas.size() + support_areas.size());
    if (ignore_internal_contours) {
        for (const ExPolygon &area : object_areas) {
            ExPolygon outer_area;
            outer_area.contour = area.contour;
            outer_area.contour.make_counter_clockwise();
            footprint.emplace_back(std::move(outer_area));
        }
    } else {
        footprint.insert(footprint.end(), object_areas.begin(), object_areas.end());
    }
    footprint.insert(footprint.end(), support_areas.begin(), support_areas.end());
    return footprint;
}

coordf_t raft_layer_expansion_offset(
    const PrintObjectConfig &config,
    size_t                   raft_layer_count,
    size_t                   layer_id)
{
    if (raft_layer_count <= 1 || layer_id >= raft_layer_count)
        return 0.;
    return config.raft_layer_expansion_step.value * coordf_t(raft_layer_count - layer_id - 1);
}

namespace {

// The support generator passes raw pointer vectors to the fill algorithms.
// Transfer ownership only after the destination has successfully grown.
void append_support_entity(ExtrusionEntitiesPtr &dst, std::unique_ptr<ExtrusionEntity> entity)
{
    dst.push_back(entity.get());
    entity.release();
}

void transfer_support_entity(ExtrusionEntitiesPtr &dst, ExtrusionEntity *&entity)
{
    dst.push_back(entity);
    entity = nullptr;
}

void transfer_support_entities(ExtrusionEntitiesPtr &dst, ExtrusionEntitiesPtr &src)
{
    if (dst.empty())
        dst.swap(src);
    else {
        dst.insert(dst.end(), src.begin(), src.end());
        src.clear();
    }
}

// Avoid leaving duplicates or deleted pointers in a collection when a
// geometry predicate throws after several successful removals.
template<class Predicate>
void remove_support_entities_if(ExtrusionEntitiesPtr &entities, const Predicate &remove)
{
    size_t kept = 0;
    for (ExtrusionEntity *&entity : entities) {
        const bool drop = remove(entity);
        auto *value = std::exchange(entity, nullptr);
        if (drop)
            delete value;
        else
            entities[kept++] = value;
    }
    entities.resize(kept);
}

void append_valid_clipped_paths(
    const ExtrusionPath         &path,
    const ExPolygons            &occupied,
    ExtrusionEntityCollection   &out)
{
    ExtrusionEntityCollection fragments;
    path.subtract_expolygons(occupied, &fragments);
    for (ExtrusionEntity *&entity : fragments.entities) {
        const auto *fragment = dynamic_cast<const ExtrusionPath *>(entity);
        if (fragment != nullptr && fragment->polyline.points.size() >= 2 && fragment->length() > EPSILON)
            transfer_support_entity(out.entities, entity);
    }
}

void append_paths_without_overlap(
    const ExtrusionEntity &entity,
    const ExPolygons      &occupied,
    ExtrusionEntityCollection &out)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            append_paths_without_overlap(*child, occupied, out);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        append_valid_clipped_paths(*path, occupied, out);
    } else if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multipath->paths)
            append_valid_clipped_paths(path, occupied, out);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            append_valid_clipped_paths(path, occupied, out);
    } else {
        throw Slic3r::InvalidArgument("Unsupported raft extrusion entity");
    }
}

} // namespace

std::vector<std::unique_ptr<ExtrusionEntityCollection>> clip_overlapping_raft_paths(
    const std::vector<RaftPathInstance> &instances)
{
    std::vector<std::unique_ptr<ExtrusionEntityCollection>> result(instances.size());
    ExPolygons occupied;

    for (size_t index = 0; index < instances.size(); ++index) {
        const RaftPathInstance &instance = instances[index];
        if (instance.paths == nullptr || instance.paths->empty())
            continue;

        ExPolygons footprint = instance.footprint == nullptr ? ExPolygons{} : *instance.footprint;
        if (footprint.empty())
            footprint = union_ex(instance.paths->polygons_covered_by_spacing());
        if (footprint.empty())
            continue;

        ExPolygons global_footprint = footprint;
        translate(global_footprint, instance.shift);

        if (!occupied.empty()) {
            ExPolygons local_occupied = occupied;
            translate(local_occupied, -instance.shift);
            if (!intersection_ex(footprint, local_occupied).empty()) {
                auto clipped = std::make_unique<ExtrusionEntityCollection>();
                clipped->no_sort = instance.paths->no_sort;
                append_paths_without_overlap(*instance.paths, local_occupied, *clipped);
                result[index] = std::move(clipped);
            }
        }

        expolygons_append(occupied, std::move(global_footprint));
        occupied = union_ex(occupied);
    }

    return result;
}

// Convert some of the intermediate layers into top/bottom interface layers as well as base interface layers.
std::pair<SupportGeneratorLayersPtr, SupportGeneratorLayersPtr> generate_interface_layers(
    const PrintObjectConfig           &config,
    const SupportParameters           &support_params,
    const SupportGeneratorLayersPtr   &bottom_contacts,
    const SupportGeneratorLayersPtr   &top_contacts,
    // Input / output, will be merged with output. Only provided for Organic supports.
    SupportGeneratorLayersPtr         &top_interface_layers,
    SupportGeneratorLayersPtr         &top_base_interface_layers,
    // Input, will be trimmed with the newly created interface layers.
    SupportGeneratorLayersPtr         &intermediate_layers,
    SupportGeneratorLayerStorage      &layer_storage)
{
    std::pair<SupportGeneratorLayersPtr, SupportGeneratorLayersPtr> base_and_interface_layers;

    // Organic interfaces may reach the bed and leave no intermediate layers, they still have to be returned.
    if (support_params.has_interfaces()) {
        const bool legacy_interface = support_params.support_style != smsTreeOrganic;
        // For all intermediate layers, collect top contact surfaces, which are not further than support_material_interface_layers.
        BOOST_LOG_TRIVIAL(debug) << "PrintObjectSupportMaterial::generate_interface_layers() in parallel - start";
        const bool                 snug_supports          = support_params.support_style == smsSnug;
        const bool                 smooth_supports        = support_params.support_style != smsGrid;
        SupportGeneratorLayersPtr &interface_layers       = base_and_interface_layers.first;
        SupportGeneratorLayersPtr &base_interface_layers  = base_and_interface_layers.second;
        // Contacts printed separately consume one requested interface layer.
        // Organic bottom contacts are emitted as real toolpaths too, so they
        // must consume the same configured layer as classic support contacts.
        const size_t num_top_interface_layers         = support_params.has_top_contacts ?
                                                        support_params.num_top_interface_layers - 1 : 0;
        const size_t num_bottom_interface_layers      = support_params.has_bottom_contacts ?
                                                        support_params.num_bottom_interface_layers - 1 : 0;
        const size_t num_top_base_interface_layers    = std::min(support_params.num_top_base_interface_layers,    num_top_interface_layers);
        const size_t num_bottom_base_interface_layers = std::min(support_params.num_bottom_base_interface_layers, num_bottom_interface_layers);
        const size_t num_top_interface_layers_only    = num_top_interface_layers    - num_top_base_interface_layers;
        const size_t num_bottom_interface_layers_only = num_bottom_interface_layers - num_bottom_base_interface_layers;

        interface_layers.assign(intermediate_layers.size(), nullptr);
        if (support_params.has_base_interfaces())
            base_interface_layers.assign(intermediate_layers.size(), nullptr);
        const auto smoothing_distance    = support_params.support_material_interface_flow.scaled_spacing() * 1.5;
        // INLONG: use top/bottom interface densities for smoothing.
        const auto minimum_island_radius_top = support_params.support_material_interface_flow.scaled_spacing() / support_params.top_interface_density;
        const auto minimum_island_radius_bottom = support_params.support_material_interface_flow.scaled_spacing() / support_params.bottom_interface_density;
        const auto closing_distance      = smoothing_distance; // scaled<float>(config.support_material_closing_radius.value);
        const coord_t organic_seam_distance = std::max<coord_t>(1,
            support_params.support_material_interface_flow.scaled_width() / 2);
        // Insert a new layer into base_interface_layers, if intersection with base exists.
        // INLONG: regularize top and bottom interfaces with separate minimum island radii.
        auto insert_layer = [&layer_storage, legacy_interface, smooth_supports, closing_distance, smoothing_distance,
                             minimum_island_radius_top, minimum_island_radius_bottom, organic_seam_distance](
                SupportGeneratorLayer &intermediate_layer, Polygons &bottom, Polygons &&top, SupportGeneratorLayer *top_interface_layer,
                const Polygons *subtract, SupporLayerType type) -> SupportGeneratorLayer* {
            bool has_top_interface = top_interface_layer && ! top_interface_layer->polygons.empty();
            assert(! bottom.empty() || ! top.empty() || has_top_interface);
            // INLONG: regularize interfaces using the top/bottom radii.
            auto regularize = [&](Polygons polys, coordf_t minimum_island_radius, bool top_projection) -> Polygons {
                if (polys.empty())
                    return polys;
                // Remove intersecting contours before expanding closed paths.
                // Otherwise the same overlapping roof fragments are expanded
                // independently and only merged by the expensive offset stage.
                if (smooth_supports && !legacy_interface) {
                    polys = union_(polys);
                    // Organic roofs already carry the collision-safe contact
                    // footprint. The classic density-dependent outward smoothing
                    // converts nearby trunks into extra interface platforms.
                    // Close only sub-bead seams in the real projected demand;
                    // leave the remaining region to the structural tree planner.
                    // Keep the established bed foundation unchanged.
                    if (top_projection && intermediate_layer.bottom_z > EPSILON)
                        return to_polygons(closing_ex(polys, organic_seam_distance));
                }
                return smooth_supports ?
                    smooth_outward(closing(std::move(polys), closing_distance + minimum_island_radius, closing_distance, SUPPORT_SURFACES_OFFSET_PARAMETERS), smoothing_distance) :
                    union_safety_offset(std::move(polys));
            };
            // INLONG: apply independent smoothing to bottom vs top.
            // A model landing must retain the normal transition from its
            // contact pad into the wider trunk footprint. Bound roof demand,
            // while retaining that existing bottom-interface regularization.
            Polygons bottom_polys = regularize(std::move(bottom), minimum_island_radius_bottom, false);
            Polygons top_polys = regularize(std::move(top), minimum_island_radius_top, true);
            append(bottom_polys, std::move(top_polys));
            bottom = intersection(std::move(bottom_polys), intermediate_layer.polygons);
            if (has_top_interface) {
                // Don't trim the precomputed Organic supports top interface with base layer
                // as the precomputed top interface likely expands over multiple tree tips.
                bottom = union_(std::move(top_interface_layer->polygons), bottom);
                top_interface_layer->polygons.clear();
            }
            if (! bottom.empty()) {
                //FIXME Remove non-printable tiny islands, let them be printed using the base support.
                //bottom = opening(std::move(bottom), minimum_island_radius);
                if (! bottom.empty()) {
                    SupportGeneratorLayer &layer_new = top_interface_layer ? *top_interface_layer : layer_storage.allocate(type);
                    layer_new.polygons   = std::move(bottom);
                    layer_new.print_z    = intermediate_layer.print_z;
                    layer_new.bottom_z   = intermediate_layer.bottom_z;
                    layer_new.height     = intermediate_layer.height;
                    layer_new.bridging   = intermediate_layer.bridging;
                    // Subtract the interface from the base regions.
                    intermediate_layer.polygons = diff(intermediate_layer.polygons, layer_new.polygons);
                    if (subtract)
                        // Trim the base interface layer with the interface layer.
                        layer_new.polygons = diff(std::move(layer_new.polygons), *subtract);
                    //FIXME filter layer_new.polygons islands by a minimum area?
        //                  $interface_area = [ grep abs($_->area) >= $area_threshold, @$interface_area ];
                    return &layer_new;
                }
            }
            return nullptr;
        };
        tbb::parallel_for(tbb::blocked_range<int>(0, int(intermediate_layers.size())),
            [&bottom_contacts, &top_contacts, &top_interface_layers, &top_base_interface_layers, &intermediate_layers, &insert_layer,
             num_top_interface_layers, num_bottom_interface_layers, num_top_base_interface_layers, num_bottom_base_interface_layers,
             num_top_interface_layers_only, num_bottom_interface_layers_only,
             snug_supports, &interface_layers, &base_interface_layers](const tbb::blocked_range<int>& range) {
                // Gather the top / bottom contact layers intersecting with num_interface_layers resp. num_interface_layers_only intermediate layers above / below
                // this intermediate layer.
                // Index of the first top contact layer intersecting the current intermediate layer.
                auto idx_top_contact_first        = -1;
                // Index of the first bottom contact layer intersecting the current intermediate layer.
                auto idx_bottom_contact_first     = -1;
                // Index of the first top interface layer intersecting the current intermediate layer.
                auto idx_top_interface_first      = -1;
                // Index of the first top contact interface layer intersecting the current intermediate layer.
                auto idx_top_base_interface_first = -1;
                auto num_intermediate = int(intermediate_layers.size());
                for (int idx_intermediate_layer = range.begin(); idx_intermediate_layer < range.end(); ++ idx_intermediate_layer) {
                    SupportGeneratorLayer &intermediate_layer = *intermediate_layers[idx_intermediate_layer];
                    Polygons polygons_top_contact_projected_interface;
                    Polygons polygons_top_contact_projected_base;
                    Polygons polygons_bottom_contact_projected_interface;
                    Polygons polygons_bottom_contact_projected_base;
                    if (num_top_interface_layers > 0) {
                        // Top Z coordinate of a slab, over which we are collecting the top / bottom contact surfaces
                        coordf_t top_z              = intermediate_layers[std::min(num_intermediate - 1, idx_intermediate_layer + int(num_top_interface_layers) - 1)]->print_z;
                        coordf_t top_interface_z     = std::numeric_limits<coordf_t>::max();
                        if (num_top_base_interface_layers > 0)
                            // Some top base interface layers will be generated.
                            top_interface_z = num_top_interface_layers_only == 0 ?
                                // Only base interface layers to generate.
                                - std::numeric_limits<coordf_t>::max() :
                                intermediate_layers[std::min(num_intermediate - 1, idx_intermediate_layer + int(num_top_interface_layers_only) - 1)]->print_z;
                        // Move idx_top_contact_first up until above the current print_z.
                        idx_top_contact_first = idx_higher_or_equal(top_contacts, idx_top_contact_first, [&intermediate_layer](const SupportGeneratorLayer *layer){ return layer->print_z >= intermediate_layer.print_z; }); //  - EPSILON
                        // Collect the top contact areas above this intermediate layer, below top_z.
                        for (int idx_top_contact = idx_top_contact_first; idx_top_contact < int(top_contacts.size()); ++ idx_top_contact) {
                            const SupportGeneratorLayer &top_contact_layer = *top_contacts[idx_top_contact];
                            //FIXME maybe this adds one interface layer in excess?
                            if (top_contact_layer.bottom_z - EPSILON > top_z)
                                break;
                            polygons_append(top_contact_layer.bottom_z - EPSILON > top_interface_z ? polygons_top_contact_projected_base : polygons_top_contact_projected_interface,
                                // For snug supports, project the overhang polygons covering the whole overhang, so that they will merge without a gap with support polygons of the other layers.
                                // For grid supports, merging of support regions will be performed by the projection into grid.
                                snug_supports ? *top_contact_layer.overhang_polygons : top_contact_layer.polygons);
                        }
                    }
                    if (num_bottom_interface_layers > 0) {
                        // Bottom Z coordinate of a slab, over which we are collecting the top / bottom contact surfaces
                        coordf_t bottom_z           = intermediate_layers[std::max(0, idx_intermediate_layer - int(num_bottom_interface_layers) + 1)]->bottom_z;
                        coordf_t bottom_interface_z = - std::numeric_limits<coordf_t>::max();
                        if (num_bottom_base_interface_layers > 0)
                            // Some bottom base interface layers will be generated.
                            bottom_interface_z = num_bottom_interface_layers_only == 0 ?
                                // Only base interface layers to generate.
                                std::numeric_limits<coordf_t>::max() :
                                intermediate_layers[std::max(0, idx_intermediate_layer - int(num_bottom_interface_layers_only))]->bottom_z;
                        // Move idx_bottom_contact_first up until touching bottom_z.
                        idx_bottom_contact_first = idx_higher_or_equal(bottom_contacts, idx_bottom_contact_first, [bottom_z](const SupportGeneratorLayer *layer){ return layer->print_z >= bottom_z - EPSILON; });
                        // Collect the top contact areas above this intermediate layer, below top_z.
                        for (int idx_bottom_contact = idx_bottom_contact_first; idx_bottom_contact < int(bottom_contacts.size()); ++ idx_bottom_contact) {
                            const SupportGeneratorLayer &bottom_contact_layer = *bottom_contacts[idx_bottom_contact];
                            if (bottom_contact_layer.print_z - EPSILON > intermediate_layer.bottom_z)
                                break;
                            const Polygons &seed = bottom_contact_layer.overhang_polygons ?
                                *bottom_contact_layer.overhang_polygons : bottom_contact_layer.polygons;
                            polygons_append(bottom_contact_layer.print_z - EPSILON > bottom_interface_z ?
                                polygons_bottom_contact_projected_interface : polygons_bottom_contact_projected_base, seed);
                        }
                    }
                    auto resolve_same_layer = [](SupportGeneratorLayersPtr &layers, int &idx, coordf_t print_z) -> SupportGeneratorLayer* {
                        if (! layers.empty()) {
                            idx = idx_higher_or_equal(layers, idx, [print_z](const SupportGeneratorLayer *layer) { return layer->print_z > print_z - EPSILON; });
                            if (idx < int(layers.size()) && layers[idx]->print_z < print_z + EPSILON)
                                return layers[idx];
                        }
                        return nullptr;
                    };
                    SupportGeneratorLayer *top_interface_layer      = resolve_same_layer(top_interface_layers, idx_top_interface_first, intermediate_layer.print_z);
                    SupportGeneratorLayer *top_base_interface_layer = resolve_same_layer(top_base_interface_layers, idx_top_base_interface_first, intermediate_layer.print_z);
                    SupportGeneratorLayer *interface_layer          = nullptr;
                    if (! polygons_bottom_contact_projected_interface.empty() || ! polygons_top_contact_projected_interface.empty() ||
                        (top_interface_layer && ! top_interface_layer->polygons.empty())) {
                        interface_layer = insert_layer(
                            intermediate_layer, polygons_bottom_contact_projected_interface, std::move(polygons_top_contact_projected_interface), top_interface_layer,
                            nullptr, polygons_top_contact_projected_interface.empty() ? SupporLayerType::BottomInterface : SupporLayerType::TopInterface);
                        interface_layers[idx_intermediate_layer] = interface_layer;
                    }
                    if (! polygons_bottom_contact_projected_base.empty() || ! polygons_top_contact_projected_base.empty() ||
                        (top_base_interface_layer && ! top_base_interface_layer->polygons.empty()))
                        base_interface_layers[idx_intermediate_layer] = insert_layer(
                            intermediate_layer, polygons_bottom_contact_projected_base, std::move(polygons_top_contact_projected_base), top_base_interface_layer,
                            interface_layer ? &interface_layer->polygons : nullptr, SupporLayerType::Base);
                }
            });

        // Compress contact_out, remove the nullptr items.
        // The parallel_for above may not have merged all the interface and base_interface layers
        // generated by the Organic supports code, do it here.
        auto merge_remove_empty = [](SupportGeneratorLayersPtr &in1, SupportGeneratorLayersPtr &in2) {
            std::set<const SupportGeneratorLayer *> seen;
            auto remove_empty = [&seen](SupportGeneratorLayersPtr &vec) {
                vec.erase(
                    std::remove_if(vec.begin(), vec.end(), [&seen](const SupportGeneratorLayer *ptr) {
                        // insert_layer may reuse a precomputed organic layer.
                        // It then occurs in both inputs, but still has one owner.
                        return ptr == nullptr || ptr->polygons.empty() || !seen.insert(ptr).second;
                    }),
                    vec.end());
            };
            remove_empty(in1);
            remove_empty(in2);
            if (in2.empty())
                return std::move(in1);
            else if (in1.empty())
                return std::move(in2);
            else {
                SupportGeneratorLayersPtr out(in1.size() + in2.size(), nullptr);
                std::merge(in1.begin(), in1.end(), in2.begin(), in2.end(), out.begin(), [](auto* l, auto* r) { return l->print_z < r->print_z; });
                return out;
            }
        };
        interface_layers      = merge_remove_empty(interface_layers,      top_interface_layers);
        base_interface_layers = merge_remove_empty(base_interface_layers, top_base_interface_layers);
        BOOST_LOG_TRIVIAL(debug) << "PrintObjectSupportMaterial::generate_interface_layers() in parallel - end";
    }

    return base_and_interface_layers;
}

SupportGeneratorLayersPtr generate_raft_base(
    const PrintObject                 &object,
    const SupportParameters           &support_params,
	const SlicingParameters			  &slicing_params,
    const SupportGeneratorLayersPtr   &top_contacts,
    const SupportGeneratorLayersPtr   &interface_layers,
    const SupportGeneratorLayersPtr   &base_interface_layers,
    const SupportGeneratorLayersPtr   &base_layers,
    SupportGeneratorLayerStorage      &layer_storage)
{
    // If there is brim to be generated, calculate the trimming regions.
    Polygons brim;
    if (object.has_brim()) {
        // The object does not have a raft.
        // Calculate the area covered by the brim.
        const BrimType brim_type       = object.config().brim_type;
        // btLeadingEdgeOnly only means anything on a belt printer, where this code path
        // does not run; elsewhere it degrades to an outer brim (see Brim.cpp).
        const bool     brim_outer      = brim_type == btOuterOnly || brim_type == btOuterAndInner || brim_type == btLeadingEdgeOnly;
        const bool     brim_inner      = brim_type == btInnerOnly || brim_type == btOuterAndInner;
        // BBS: the pattern of raft and brim are the same, thus the brim can be serpated by support raft.
        const auto     brim_object_gap = scaled<float>(object.config().brim_object_gap.value);
        //const auto     brim_object_gap = scaled<float>(object.config().brim_object_gap.value + object.config().brim_width.value);
        for (const ExPolygon &ex : object.layers().front()->lslices) {
            if (brim_outer && brim_inner)
                polygons_append(brim, offset(ex, brim_object_gap));
            else {
                if (brim_outer)
                    polygons_append(brim, offset(ex.contour, brim_object_gap, jtRound, float(scale_(0.1))));
                else
                    brim.emplace_back(ex.contour);
                if (brim_inner) {
                    Polygons holes = ex.holes;
                    polygons_reverse(holes);
                    holes = shrink(holes, brim_object_gap, jtRound, float(scale_(0.1)));
                    polygons_reverse(holes);
                    polygons_append(brim, std::move(holes));
                } else
                    polygons_append(brim, ex.holes);
            }
        }
        brim = union_(brim);
    }

    // How much to inflate the support columns to be stable. This also applies to the 1st layer, if no raft layers are to be printed.
    const float inflate_factor_fine      = float(scale_((slicing_params.raft_layers() > 1) ? 0.5 : EPSILON));
    // On a belt the first support layer is the leading tip of the support, a sliver
    // where the belt crosses the layer, not a flange on a flat bed: inflating it
    // puts lines in the air ahead of the belt crossing (and into the belt behind
    // it).  The belt brim takes the adhesion role instead.
    const bool  belt_floor_active        = std::abs(slicing_params.belt_floor_shear_factor) > EPSILON;
    const float inflate_factor_1st_layer = belt_floor_active ? 0.f :
        std::max(0.f, float(scale_(object.config().raft_first_layer_expansion)) - inflate_factor_fine);
    SupportGeneratorLayer       *contacts         = top_contacts         .empty() ? nullptr : top_contacts         .front();
    SupportGeneratorLayer       *interfaces       = interface_layers     .empty() ? nullptr : interface_layers     .front();
    SupportGeneratorLayer       *base_interfaces  = base_interface_layers.empty() ? nullptr : base_interface_layers.front();
    SupportGeneratorLayer       *columns_base     = base_layers          .empty() ? nullptr : base_layers          .front();
    if (contacts != nullptr && contacts->print_z > std::max(slicing_params.first_print_layer_height, slicing_params.raft_contact_top_z) + EPSILON)
        // This is not the raft contact layer.
        contacts = nullptr;
    if (interfaces != nullptr && interfaces->bottom_print_z() > slicing_params.raft_interface_top_z + EPSILON)
        // This is not the raft column base layer.
        interfaces = nullptr;
    if (base_interfaces != nullptr && base_interfaces->bottom_print_z() > slicing_params.raft_interface_top_z + EPSILON)
        // This is not the raft column base layer.
        base_interfaces = nullptr;
    if (columns_base != nullptr && columns_base->bottom_print_z() > slicing_params.raft_interface_top_z + EPSILON)
        // This is not the raft interface layer.
        columns_base = nullptr;

    Polygons interface_polygons;
    if (contacts != nullptr && ! contacts->polygons.empty())
        polygons_append(interface_polygons, expand(contacts->polygons, inflate_factor_fine, SUPPORT_SURFACES_OFFSET_PARAMETERS));
    if (interfaces != nullptr && ! interfaces->polygons.empty())
        polygons_append(interface_polygons, expand(interfaces->polygons, inflate_factor_fine, SUPPORT_SURFACES_OFFSET_PARAMETERS));
    if (base_interfaces != nullptr && ! base_interfaces->polygons.empty())
        polygons_append(interface_polygons, expand(base_interfaces->polygons, inflate_factor_fine, SUPPORT_SURFACES_OFFSET_PARAMETERS));

    // Output vector.
    SupportGeneratorLayersPtr raft_layers;
    auto apply_layer_expansion = [&object, &slicing_params](Polygons polygons, size_t layer_id) {
        const coordf_t expansion = raft_layer_expansion_offset(
            object.config(), slicing_params.raft_layers(), layer_id);
        return expansion > EPSILON ? expand(polygons, scaled<float>(expansion)) : polygons;
    };

    if (slicing_params.raft_layers() > 1) {
        Polygons base;
        Polygons columns;
        Polygons first_layer;
        if (columns_base != nullptr) {
            if (columns_base->bottom_print_z() > slicing_params.raft_interface_top_z - EPSILON) {
                // Classic supports with colums above the raft interface.
                base = columns_base->polygons;
                columns = base;
                if (! interface_polygons.empty())
                    // Trim the 1st layer columns with the inflated interface polygons.
                    columns = diff(columns, interface_polygons);
            } else {
                // Organic supports with raft on print bed.
                assert(is_approx(columns_base->print_z, slicing_params.first_print_layer_height));
                first_layer = columns_base->polygons;
            }
        }
        if (! interface_polygons.empty()) {
            // Merge the untrimmed columns base with the expanded raft interface, to be used for the support base and interface.
            base = union_(base, interface_polygons);
        }
        // Do not add the raft contact layer, only add the raft layers below the contact layer.
        // Insert the 1st layer.
        {
            SupportGeneratorLayer &new_layer = layer_storage.allocate(slicing_params.base_raft_layers > 0 ? SupporLayerType::RaftBase : SupporLayerType::RaftInterface);
            raft_layers.push_back(&new_layer);
            new_layer.print_z = slicing_params.first_print_layer_height;
            new_layer.height  = slicing_params.first_print_layer_height;
            new_layer.bottom_z = 0.;
            first_layer = union_(std::move(first_layer), base);
            new_layer.polygons = inflate_factor_1st_layer > 0 ? expand(first_layer, inflate_factor_1st_layer) : first_layer;
            new_layer.polygons = apply_layer_expansion(std::move(new_layer.polygons), 0);
        }
        // Insert the base layers.
        for (size_t i = 1; i < slicing_params.base_raft_layers; ++ i) {
            coordf_t print_z = raft_layers.back()->print_z;
            SupportGeneratorLayer &new_layer  = layer_storage.allocate_unguarded(SupporLayerType::RaftBase);
            raft_layers.push_back(&new_layer);
            new_layer.print_z  = print_z + slicing_params.base_raft_layer_height;
            new_layer.height   = slicing_params.base_raft_layer_height;
            new_layer.bottom_z = print_z;
            new_layer.polygons = apply_layer_expansion(base, i);
        }
        // Insert the interface layers.
        for (size_t i = 1; i < slicing_params.interface_raft_layers; ++ i) {
            coordf_t print_z = raft_layers.back()->print_z;
            SupportGeneratorLayer &new_layer = layer_storage.allocate_unguarded(SupporLayerType::RaftInterface);
            raft_layers.push_back(&new_layer);
            new_layer.print_z = print_z + slicing_params.interface_raft_layer_height;
            new_layer.height  = slicing_params.interface_raft_layer_height;
            new_layer.bottom_z = print_z;
            const size_t layer_id = slicing_params.base_raft_layers + i - 1;
            new_layer.polygons = apply_layer_expansion(interface_polygons, layer_id);
            //FIXME misusing contact_polygons for support columns.
            new_layer.contact_polygons = std::make_unique<Polygons>(columns);
        }
    } else {
        if (columns_base != nullptr) {
            // Expand the bases of the support columns in the 1st layer.
            Polygons &raft     = columns_base->polygons;
            Polygons  trimming;
            // BBS: if first layer of support is intersected with object island, it must have the same function as brim unless in nobrim mode.
            // brim_object_gap is changed to 0 by default, it's no longer appropriate to use it to determine the gap of first layer support.
            trimming = offset(object.layers().front()->lslices, (float) scale_(support_params.gap_xy_first_layer), SUPPORT_SURFACES_OFFSET_PARAMETERS);
            if (inflate_factor_1st_layer > SCALED_EPSILON) {
                // Inflate in multiple steps to avoid leaking of the support 1st layer through object walls.
                auto  nsteps = std::max(5, int(ceil(inflate_factor_1st_layer / support_params.first_layer_flow.scaled_width())));
                float step   = inflate_factor_1st_layer / nsteps;
                for (int i = 0; i < nsteps; ++ i)
                    raft = diff(expand(raft, step), trimming);
            } else
                raft = diff(raft, trimming);
            if (! interface_polygons.empty())
                columns_base->polygons = diff(columns_base->polygons, interface_polygons);
        }
        if (! brim.empty()) {
            if (columns_base)
                columns_base->polygons = diff(columns_base->polygons, brim);
            if (contacts)
                contacts->polygons = diff(contacts->polygons, brim);
            if (interfaces)
                interfaces->polygons = diff(interfaces->polygons, brim);
            if (base_interfaces)
                base_interfaces->polygons = diff(base_interfaces->polygons, brim);
        }
    }

    return raft_layers;
}

static inline void fill_expolygon_generate_paths(
    ExtrusionEntitiesPtr    &dst,
    ExPolygon              &&expolygon,
    Fill                    *filler,
    const FillParams        &fill_params,
    float                    density,
    ExtrusionRole            role,
    const Flow              &flow)
{
    Surface surface(stInternal, std::move(expolygon));
    Polylines polylines;
    try {
        assert(!fill_params.use_arachne);
        polylines = filler->fill_surface(&surface, fill_params);
    } catch (InfillFailedException &) {
    }
    extrusion_entities_append_paths(
        dst,
        std::move(polylines),
        role,
        flow.mm3_per_mm(), flow.width(), flow.height());
}

static inline void fill_expolygons_generate_paths(
    ExtrusionEntitiesPtr    &dst,
    ExPolygons             &&expolygons,
    Fill                    *filler,
    const FillParams        &fill_params,
    float                    density,
    ExtrusionRole            role,
    const Flow              &flow)
{
    for (ExPolygon &expoly : expolygons)
        fill_expolygon_generate_paths(dst, std::move(expoly), filler, fill_params, density, role, flow);
}

static inline void fill_expolygons_generate_paths(
    ExtrusionEntitiesPtr    &dst,
    ExPolygons             &&expolygons,
    Fill                    *filler,
    float                    density,
    ExtrusionRole            role,
    const Flow              &flow,
    bool                     fill_concentric_gaps = false,
    bool                     preserve_short_paths = false,
    bool                     connect_concentric_loops = false)
{
    FillParams fill_params;
    fill_params.density               = density;
    fill_params.dont_adjust           = true;
    fill_params.fill_concentric_gaps  = fill_concentric_gaps;
    fill_params.preserve_short_paths  = preserve_short_paths;
    fill_params.connect_concentric_loops = connect_concentric_loops;
    if (fill_concentric_gaps)
        fill_params.flow = flow;
    fill_expolygons_generate_paths(dst, std::move(expolygons), filler, fill_params, density, role, flow);
}

// A clipped contact strip can be narrower than one normal infill line. Keep
// that strip printable with a variable-width medial-axis path instead of
// widening it to a full bead or dropping it with ordinary infill cleanup.
// This is intentionally used only for organic support contact/interface
// regions; regular model and base-support infill retain their normal filters.
static void append_narrow_contact_paths(
    ExtrusionEntitiesPtr &dst,
    const ExPolygons      &regions,
    size_t                 first_entity,
    ExtrusionRole          role,
    const Flow            &flow)
{
    if (regions.empty() || flow.scaled_width() <= 0 || first_entity > dst.size())
        return;

    Polygons covered;
    for (size_t idx = first_entity; idx < dst.size(); ++ idx)
        if (dst[idx] != nullptr)
            dst[idx]->polygons_covered_by_width(covered, 1.f);

    const float line_width = float(flow.scaled_width());
    // Identify narrow source geometry before subtracting the paths already
    // produced by the selected pattern. Otherwise a normal 0.05 mm spacing
    // between broad contact lines would look like a narrow leftover and be
    // incorrectly filled.
    const ExPolygons narrow_features = diff_ex(
        regions, opening_ex(regions, line_width / 2.f));
    if (narrow_features.empty())
        return;
    const ExPolygons remaining = covered.empty() ? regions :
        diff_ex(regions, union_ex(std::move(covered)));
    const ExPolygons narrow_remaining = intersection_ex(remaining, narrow_features);
    const coord_t width_correction = scaled<coord_t>(
        flow.height() * float(1. - 0.25 * PI));
    // The final printable-width check follows height modulation: a narrow
    // contact can become valid when an overlapping lower layer reduces height.
    const coord_t minimum_width = width_correction + SCALED_EPSILON;
    const coord_t maximum_width = std::max<coord_t>(
        minimum_width, line_width);
    // The normal interface fill already covers broad/long contact regions.
    // Running a medial-axis/Voronoi rescue over a complex clipped contour is
    // both expensive and prone to producing isolated micro-roads. Restrict
    // the rescue to genuinely small, simple remnants; larger regions remain
    // governed by the configured interface rows and their ordinary envelope.
    const size_t max_medial_vertices = 256;
    const double max_medial_area = sqr(double(line_width * 8));
    // Wall/infill subtraction may leave nanometre-wide slivers or holes.
    // They cannot carry positive flow and can produce an invalid Voronoi
    // diagram. Opening at the minimum printable width only removes them;
    // it never widens the contact footprint or restores occupied material.
    for (const ExPolygon &region : opening_ex(narrow_remaining, 0.5f * float(minimum_width))) {
        size_t vertex_count = region.contour.points.size();
        for (const Polygon &hole : region.holes)
            vertex_count += hole.points.size();
        if (vertex_count > max_medial_vertices || region.area() > max_medial_area)
            continue;

        ThickPolylines medial;
        region.medial_axis(
            minimum_width,
            maximum_width,
            &medial);
        for (ThickPolyline &path : medial) {
            // MedialAxis may accept a polyline when only one endpoint meets
            // min_width. Keep only paths whose complete bead can stay inside
            // the narrow source geometry, then compensate for the width term
            // that variable_width() adds for the rounded extrusion model.
            if (path.width.empty() || std::any_of(path.width.begin(), path.width.end(),
                [minimum_width](coordf_t width) { return width < minimum_width; })) {
                path.clear();
                continue;
            }
            for (coordf_t &width : path.width)
                width -= width_correction;
        }
        medial.erase(std::remove_if(medial.begin(), medial.end(),
            [](const ThickPolyline &path) { return !path.is_valid(); }), medial.end());
        if (!medial.empty())
            variable_width(medial, role, flow, dst);
    }
}

// Compact generic roof islands may use an original legal one-way arc.
// True contact pads retain their complete footprint for root handoff.
static Polylines compact_interface_source_arc(
    const Polyline &contour, const ExPolygons &regions, coord_t spacing, coord_t width)
{
    if (!contour.is_closed() || contour.points.size() < 4 || spacing <= 0 || width <= 0) return {};
    if (contour.length() > 4. * width) return {};
    Points points = contour.points;
    points.pop_back();
    const ExPolygon envelope(Geometry::convex_hull(points));
    if (!envelope.is_valid() || !offset_ex(envelope, -0.5f * float(spacing)).empty()) return {};
    const auto span = get_extents(points).size();
    const int axis = span.x() >= span.y() ? 0 : 1;
    const auto less = [axis](const Point &a, const Point &b) {
        return a[axis] < b[axis] || (a[axis] == b[axis] && a[1-axis] < b[1-axis]);
    };
    const size_t first = size_t(std::min_element(points.begin(), points.end(), less) - points.begin());
    const size_t last = size_t(std::max_element(points.begin(), points.end(), less) - points.begin());
    if (first == last) return {};
    const Polygons before = offset(contour, 0.5f * float(width),
        jtRound, double(SCALED_EPSILON), etOpenRound);
    Polylines result;
    double best = std::numeric_limits<double>::max();
    for (const int direction : {1, -1}) {
        Points arc{points[first]};
        for (size_t i = first; i != last;) {
            i = direction > 0 ? (i + 1) % points.size() : (i + points.size() - 1) % points.size();
            if (arc.back() != points[i]) arc.push_back(points[i]);
        }
        Polyline candidate(std::move(arc));
        candidate.simplify(SCALED_EPSILON);
        if (!candidate.is_valid() || !diff_pl(Polylines{candidate}, regions).empty()) continue;
        const Polygons after = offset(candidate, 0.5f * float(width),
            jtRound, double(SCALED_EPSILON), etOpenRound);
        const double lost = area(diff_ex(before, after));
        if (lost < best) { best = lost; result = Polylines{std::move(candidate)}; }
    }
    return result;
}

// A contour whose enclosed center domain cannot accommodate another half-pitch
// inset has no printable hollow interior. Its two return sides would overlap.
// Use one medial road at the original flow instead, retaining real source holes
// and every broad contour. This applies only to support interfaces, never trunks.
Polylines support_interface_single_road(
    const Polyline &contour, const ExPolygons &regions, coord_t spacing, coord_t width)
{
    if (!contour.is_closed() || contour.points.size() < 4 || spacing <= 0 || width <= 0)
        return {};
    Points points = contour.points;
    points.pop_back();
    Polygon polygon(std::move(points));
    polygon.make_counter_clockwise();
    ExPolygon center(std::move(polygon));
    // Projection during width normalization can make a tiny return contour
    // self-touch or retrace its own tail. Use its narrow envelope only when
    // that complete envelope still fits the original legal center domain.
    // A real hole or a broad/curved region therefore cannot be bridged.
    if (!center.is_valid() || offset_ex(center, -0.5f * float(spacing)).empty()) {
        ExPolygon envelope(Geometry::convex_hull(center.contour.points));
        if (envelope.is_valid() && offset_ex(envelope, -0.5f * float(spacing)).empty()) {
            if (diff_ex(ExPolygons{envelope}, regions).empty())
                center = std::move(envelope);
            else {
                // A valid bent strip can have a narrow hull that cuts across
                // its concave clearance. Keep the original curved center
                // domain, canonicalized before the Voronoi construction.
                ExPolygons legal = intersection_ex(opening_ex(intersection_ex(
                    union_ex(center.contour.simplify(2. * SCALED_EPSILON)), regions),
                    10.f * float(SCALED_EPSILON)), regions);
                if (legal.size() != 1 || !legal.front().holes.empty())
                    return {};
                center = std::move(legal.front());
            }
        }
    }
    if (!center.is_valid() || !offset_ex(center, -0.5f * float(spacing)).empty() ||
        !diff_ex(ExPolygons{center}, regions).empty())
        return {};
    // Keep the original closed road for complex contours.  Collapsing those
    // contours through medial-axis/Voronoi is both costly and can turn a
    // continuous interface envelope into tiny isolated roads.  The ordinary
    // interface rows already cover broad regions; this helper is only a
    // narrow-contour simplifier.
    size_t vertex_count = center.contour.points.size();
    for (const Polygon &hole : center.holes)
        vertex_count += hole.points.size();
    if (vertex_count > 256 || center.area() > sqr(double(width * 8)))
        return {};
    Polylines medial;
    center.medial_axis(SCALED_EPSILON, 2. * spacing, &medial);
    medial.erase(std::remove_if(medial.begin(), medial.end(), [](const Polyline &line) {
        return !line.is_valid() || line.length() <= SCALED_EPSILON;
    }), medial.end());
    if (medial.size() > 1) {
        const double longest = std::max_element(medial.begin(), medial.end(),
            [](const Polyline &a, const Polyline &b) { return a.length() < b.length(); })->length();
        if (longest > width)
            medial.erase(std::remove_if(medial.begin(), medial.end(), [width](const Polyline &line) {
                return line.length() < width;
            }), medial.end());
    }
    return medial;
}

static void collapse_narrow_interface_contours(
    ExtrusionEntitiesPtr &dst, size_t first_entity, const ExPolygons &regions, const Flow &flow,
    bool compact_roof_arcs = false)
{
    ExtrusionEntityCollection result;
    const ExPolygons legal_centers = offset_ex(regions,
        -0.5f * float(flow.scaled_width()) + float(SCALED_EPSILON));
    for (size_t idx = first_entity; idx < dst.size(); ++idx) {
        auto *path = dynamic_cast<ExtrusionPath *>(dst[idx]);
        if (path == nullptr || path->role() != erSupportMaterialInterface || path->z_contoured ||
            path->first_point3() != path->last_point3() ||
            std::abs(path->width - flow.width()) > EPSILON) {
            transfer_support_entity(result.entities, dst[idx]);
            continue;
        }
        Polylines medial = support_interface_single_road(path->polyline.to_polyline(), legal_centers,
            flow.scaled_spacing(), flow.scaled_width());
        if (compact_roof_arcs) {
            medial.erase(std::remove_if(medial.begin(), medial.end(),
                [](const Polyline &line) { return line.is_closed(); }), medial.end());
            if (medial.empty())
                medial = compact_interface_source_arc(path->polyline.to_polyline(), legal_centers,
                    flow.scaled_spacing(), flow.scaled_width());
        }
        if (medial.empty()) {
            transfer_support_entity(result.entities, dst[idx]);
            continue;
        }
        for (Polyline &line : medial)
            append_support_entity(result.entities, std::make_unique<ExtrusionPath>(Polyline3(std::move(line)), *path));
        delete std::exchange(dst[idx], nullptr);
    }
    dst.resize(first_entity);
    transfer_support_entities(dst, result.entities);
}

// Group only disjoint wall footprints. Include the full miter reach before
// separating components so offsets cannot meet across component boundaries.
static Polygons offset_organic_walls(Polygons &strokes, float expansion)
{
    using Tree = AABBTreeIndirect::Tree<2, coord_t>;
    const coord_t margin = coord_t(std::ceil(DefaultMiterLimit * std::abs(expansion))) + SCALED_EPSILON;
    std::vector<AABBTreeIndirect::BoundingBoxWrapper> bounds;
    bounds.reserve(strokes.size());
    for (const Polygon &p : strokes)
        bounds.emplace_back(bounds.size(), get_extents(p).inflated(margin));

    Tree tree;
    tree.build_modify_input(bounds);
    boost::disjoint_sets_with_storage<> components(strokes.size());
    size_t count = strokes.size();
    for (const auto &box : bounds) {
        AABBTreeIndirect::traverse(tree,
            [&](const Tree::Node &node) { return node.bbox.intersects(box.bbox()); },
            [&](const Tree::Node &node) {
                if (node.idx < box.idx()) {
                    const size_t a = components.find_set(box.idx()), b = components.find_set(node.idx);
                    if (a != b) {
                        components.link(a, b);
                        --count;
                    }
                }
                return count > 1;
            });
        if (count == 1)
            return offset_union(strokes, expansion);
    }

    // Preserve input order inside each component. Move only point buffers,
    // avoiding a second copy of every vertex on the largest layers.
    std::vector<size_t> group(strokes.size(), size_t(-1));
    std::vector<size_t> sizes;
    sizes.reserve(count);
    for (size_t i = 0; i < strokes.size(); ++i) {
        size_t &index = group[components.find_set(i)];
        if (index == size_t(-1)) {
            index = sizes.size();
            sizes.push_back(0);
        }
        ++sizes[index];
    }
    std::vector<Polygons> parts(count);
    for (size_t i = 0; i < count; ++i)
        parts[i].reserve(sizes[i]);
    for (size_t i = 0; i < strokes.size(); ++i)
        parts[group[components.find_set(i)]].emplace_back().points.swap(strokes[i].points);
    tbb::parallel_for(size_t(0), count, [&](size_t i) {
        parts[i] = offset_union(parts[i], expansion);
    });
    Polygons result;
    for (auto &part : parts)
        append_support_polygons(result, std::move(part));
    return result;
}

// The wall mask only affects infill. Skip portions of long walls that cannot
// reach any infill region, even after both offsets. Include an edge on each
// side of an internal block boundary so every square join is still generated.
static Polygons support_interface_wall_keepout(
    const ExtrusionEntitiesPtr &walls, size_t begin, size_t end,
    const ExPolygons &fill_regions, const Flow &flow, float inset, float expansion)
{
    using Tree = AABBTreeIndirect::Tree<2, coord_t>;
    const float radius = 0.5f * float(flow.scaled_spacing()) + 1.f;
    const coord_t padding = coord_t(std::ceil(2.f * radius +
        3.f * (std::abs(inset) + std::abs(expansion)))) + 4 * SCALED_EPSILON;
    std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
    boxes.reserve(fill_regions.size());
    for (const ExPolygon &region : fill_regions)
        boxes.emplace_back(boxes.size(), get_extents(region.contour).inflated(padding));
    Tree tree;
    tree.build_modify_input(boxes);
    const auto reaches_fill = [&tree](const BoundingBoxBase<Point, Points> &bounds) {
        const Tree::BoundingBox window(bounds.min, bounds.max);
        bool found = false;
        AABBTreeIndirect::traverse(tree,
            [&window](const Tree::Node &node) { return node.bbox.intersects(window); },
            [&found](const Tree::Node &) { found = true; return false; });
        return found;
    };

    Polygons strokes;
    constexpr size_t block_edges = 128;
    for (size_t idx = begin; idx < end; ++idx) {
        const auto *path = dynamic_cast<const ExtrusionPath*>(walls[idx]);
        if (path == nullptr || is_bridge(path->role())) {
            walls[idx]->polygons_covered_by_spacing(strokes, 1.f);
            continue;
        }
        const Polyline line = path->polyline.to_polyline();
        if (!line.is_valid())
            continue;
        const size_t edges = line.points.size() - 1;
        if (edges <= block_edges) {
            if (reaches_fill(get_extents(line)))
                append_support_polygons(strokes, offset(line, radius));
            continue;
        }
        for (size_t lo = 0; lo < edges; lo += block_edges) {
            const auto first = line.points.begin() + (lo == 0 ? 0 : lo - 1);
            const auto last = line.points.begin() + std::min(edges, lo + block_edges + 1) + 1;
            if (reaches_fill(BoundingBoxBase<Point, Points>(first, last)))
                append_support_polygons(strokes, offset(Polyline(Points(first, last)), radius));
        }
    }
    // Building a second spatial index pays off only on dense wall layers.
    // A long wall may produce many strokes, so count the original walls.
    constexpr size_t min_walls_for_partition = 1024;
    if (end - begin >= min_walls_for_partition && strokes.size() > 1)
        return offset_organic_walls(strokes, expansion);
    return offset_union(strokes, expansion);
}

void fill_support_interface_with_walls(
    ExtrusionEntitiesPtr &dst,
    const ExPolygons     &regions,
    Fill                 *filler,
    const FillParams     &fill_params,
    ExtrusionRole         role,
    const Flow           &flow,
    int                   wall_count,
    bool                  preserve_narrow_regions,
    const ExPolygons     *wall_regions,
    double                wall_overlap,
    bool                  crop_wall_keepout)
{
    if (regions.empty())
        return;
    FillParams effective_params = fill_params;
    if (fill_params.fill_concentric_gaps && fill_params.density > 0.) {
        // Concentric walls and their keepout use the actual layer's flow.
        // Using the nominal support-height spacing for the fill puts its
        // rings inside that keepout at independent, thinner contact planes.
        // Preserve the configured clear spacing while changing the reference
        // bead spacing; changing density alone would change the process gap.
        const double clear_spacing = std::max(0., filler->spacing * (1. / fill_params.density - 1.));
        filler->spacing = flow.spacing();
        effective_params.density = filler->spacing / (filler->spacing + clear_spacing);
    }
    const size_t first_entity = dst.size();
    wall_count = std::max(0, wall_count);
    if (wall_count == 0) wall_regions = nullptr;
    const float spacing = float(flow.scaled_spacing());
    const float half_width = 0.5f * float(flow.scaled_width());
    // The fill can enter the wall bead but must stay on the interior side of its centerline.
    const float overlap = std::clamp(float(wall_overlap * flow.scaled_width()), 0.f,
        std::max(0.f, spacing - 2.f * float(SCALED_EPSILON)));
    ExPolygons fill_regions;
    for (const ExPolygon &region : wall_regions == nullptr ? regions : *wall_regions) {
        int generated_walls = 0;
        ExPolygons inner_wall_centers;
        for (; generated_walls < wall_count; ++ generated_walls) {
            ExPolygons centers = offset_ex(region, -half_width - generated_walls * spacing);
            if (wall_regions != nullptr && wall_count == 1 && generated_walls == 0 &&
                region.holes.empty() && centers.size() > 1)
                centers = ExPolygons{region};
            if (centers.empty())
                break;
            inner_wall_centers = centers;
            Polylines walls;
            for (const Polygon &polygon : to_polygons(std::move(centers)))
                walls.emplace_back(polygon.split_at_index(0));
            // Support height modulation consumes paths, not model-wall loop
            // entities. These paths remain closed and keep their support role.
            extrusion_entities_append_paths(dst, std::move(walls), role,
                flow.mm3_per_mm(), flow.width(), flow.height(), wall_regions == nullptr);
        }
        if (generated_walls == 0)
            fill_regions.push_back(region);
        else
            // Fill::fill_surface applies another half-spacing inset. Inset from
            // the actual wall to leave one spacing less the requested overlap.
            expolygons_append(fill_regions, offset_ex(inner_wall_centers,
                -0.5f * spacing + overlap - 2.f * SCALED_EPSILON));
    }
    // A stepped landing has one structural rim but several physical contact
    // patches. Its wall follows the complete parent section; only the true
    // patches receive the configured contact infill at this height.
    if (wall_regions != nullptr)
        fill_regions = intersection_ex(fill_regions, regions);
    const size_t first_fill = dst.size();
    const ExPolygons narrow_fill_regions = preserve_narrow_regions ? fill_regions : ExPolygons{};
    Polygons wall_keepout;
    if (first_fill > first_entity && !fill_regions.empty()) {
        // Plan links in the safe center domain, rather than connecting across
        // a concave wall and cutting that connection into isolated fragments.
        // Account for Fill::fill_surface's normal inset exactly once, keeping
        // the rectilinear phase and configured pitch unchanged.
        const float inset = float(scale_(filler->overlap - 0.5 * filler->spacing));
        const float expansion = 0.5f * spacing - overlap - float(SCALED_EPSILON);
        if (crop_wall_keepout) {
            wall_keepout = support_interface_wall_keepout(
                dst, first_entity, first_fill, fill_regions, flow, inset, expansion);
        } else {
            for (size_t idx = first_entity; idx < first_fill; ++idx)
                dst[idx]->polygons_covered_by_spacing(wall_keepout, 1.f);
            wall_keepout = offset_union(wall_keepout, expansion);
        }
        fill_regions = offset_ex(diff_ex(offset_ex(fill_regions, inset), wall_keepout),
            -2.f * SCALED_EPSILON);
        if (crop_wall_keepout || !wall_keepout.empty())
            effective_params.boundary_is_center_domain = true;
    }
    fill_expolygons_generate_paths(dst, std::move(fill_regions), filler, effective_params,
        float(effective_params.density), role, flow);
    if (first_fill > first_entity && dst.size() > first_fill) {
        // Rectilinear connections may cut concave corners. Use the same wall
        // clearance for the connectors and the clipped fill paths. Index the
        // mask once so each road only clips against its own neighbourhood.
        const TreeSupport3D::OrganicSupportPolygonGeometry wall_geometry(std::move(wall_keepout));
        ExtrusionEntityCollection clipped;
        for (size_t idx = first_fill; idx < dst.size(); ++idx) {
            const auto *path = dynamic_cast<const ExtrusionPath*>(dst[idx]);
            assert(path != nullptr);
            const Polyline line = path->polyline.to_polyline();
            const BoundingBox window = get_extents(line).inflated(SCALED_EPSILON);
            const Polygons nearby_walls = TreeSupport3D::organic_support_clipped_candidates(window, wall_geometry);
            for (Polyline &fragment : diff_pl(line, nearby_walls))
                if (fragment.is_valid())
                    append_support_entity(clipped.entities, std::make_unique<ExtrusionPath>(Polyline3(std::move(fragment)), *path));
            delete std::exchange(dst[idx], nullptr);
        }
        dst.resize(first_fill);
        transfer_support_entities(dst, clipped.entities);
    }
    if (fill_params.preserve_short_paths && role == erSupportMaterialInterface)
        collapse_narrow_interface_contours(dst, first_entity, regions, flow);
    if (preserve_narrow_regions) {
        // Preserve thin original contacts as well as an interior remainder
        // that collapses after the requested walls. Coverage includes the new
        // walls, so the fallback cannot duplicate their material.
        const size_t first_narrow = dst.size();
        append_narrow_contact_paths(dst, regions, first_entity, role, flow);
        append_narrow_contact_paths(dst, narrow_fill_regions, first_entity, role, flow);
        // variable_width() may return a closed ExtrusionLoop for a thin annulus.
        // Support height modulation requires paths; retain every segment's flow.
        ExtrusionEntityCollection narrow_paths;
        for (size_t idx = first_narrow; idx < dst.size(); ++idx)
            if (auto *loop = dynamic_cast<ExtrusionLoop*>(dst[idx])) {
                for (ExtrusionPath &path : loop->paths)
                    append_support_entity(narrow_paths.entities, std::make_unique<ExtrusionPath>(std::move(path)));
                delete std::exchange(dst[idx], nullptr);
            } else
                transfer_support_entity(narrow_paths.entities, dst[idx]);
        dst.resize(first_narrow);
        transfer_support_entities(dst, narrow_paths.entities);
    }
    // A clipped interface can leave a positive-flow remnant shorter than the
    // printer's coordinate resolution. Keeping those remnants produces many
    // isolated one-segment islands on tree trunks; discard only new interface
    // paths below the fixed 0.1 mm minimum.
    if (role == ExtrusionRole::erSupportMaterialInterface) {
        const coord_t minimum_path_length = scale_(0.1);
        for (size_t idx = first_entity; idx < dst.size();) {
            auto *path = dynamic_cast<ExtrusionPath *>(dst[idx]);
            if (path != nullptr && path->length() < minimum_path_length) {
                delete dst[idx];
                dst.erase(dst.begin() + idx);
            } else
                ++idx;
        }
    }
}

void generate_support_ironing(
    ExtrusionEntitiesPtr    &dst,
    ExPolygons             &&polys_to_iron,
    const SupportParameters &support_params,
    const BoundingBox       &bbox_object,
    size_t                   layer_id,
    coordf_t                 print_z,
    float                    angle)
{
    auto f = std::unique_ptr<Fill>(Fill::new_from_type(support_params.ironing_pattern));
    f->set_bounding_box(bbox_object);
    f->layer_id        = layer_id;
    f->z               = print_z;
    f->overlap         = 0;
    f->angle           = angle;
    f->spacing         = support_params.ironing_spacing;
    f->link_max_length = (coord_t) scale_(3. * f->spacing);
    fill_expolygons_generate_paths(dst, std::move(polys_to_iron), f.get(), 1.f, ExtrusionRole::erIroning, support_params.ironing_flow);
}

static Polylines draw_perimeters(const ExPolygon &expoly, double clip_length)
{
    // Draw the perimeters.
    Polylines polylines;
    polylines.reserve(expoly.holes.size() + 1);
    for (size_t i = 0; i <= expoly.holes.size();  ++ i) {
        Polyline pl(i == 0 ? expoly.contour.points : expoly.holes[i - 1].points);
        pl.points.emplace_back(pl.points.front());
        if (i > 0)
            // It is a hole, reverse it.
            pl.reverse();
        // so that all contours are CCW oriented.
        pl.clip_end(clip_length);
        polylines.emplace_back(std::move(pl));
    }
    return polylines;
}

void TreeSupport3D::OrganicSupportWallPath::finish_seam()
{
    if (m_seam_gap == 0. || !polyline.is_valid() || polyline.first_point() != polyline.last_point())
        return;

    if (m_seam_gap > 0.) {
        // Leave at least one bead width of the wall.
        const double max_gap = std::max(0., polyline.length() - scale_(width));
        polyline.clip_end(std::min(m_seam_gap, max_gap));
    } else if (TreeSupport3D::organic_support_export_has_arc(polyline)) {
        ExtrusionPaths overlap;
        ExtrusionLoop(*this).clip_end(m_seam_gap, &overlap);
        if (overlap.size() > 1)
            polyline.append(overlap.back().polyline);
    } else {
        // Repeat a prefix of the contour, at most one complete circuit.
        double remaining_overlap = -m_seam_gap;
        const size_t contour_size = polyline.points.size();
        for (size_t i = 1; i < contour_size && remaining_overlap > 0.; ++i) {
            const Point3 from = polyline.points[i - 1];
            const Point3 to = polyline.points[i];
            const double length = (to.cast<double>() - from.cast<double>()).norm();
            if (length == 0.)
                continue;
            polyline.append(remaining_overlap < length ? lerp(from, to, remaining_overlap / length) : to);
            remaining_overlap -= length;
        }
    }
    m_seam_gap = 0.;
}

static void append_organic_support_walls(ExtrusionEntitiesPtr &dst, Polylines walls, const Flow &flow,
    const FloatOrPercent &seam_gap, bool can_reverse)
{
    const double gap = scale_(seam_gap.get_abs_value(flow.nozzle_diameter()));
    if (gap == 0.) {
        extrusion_entities_append_paths(dst, std::move(walls), erSupportMaterial, flow.mm3_per_mm(), flow.width(),
            flow.height(), can_reverse);
        return;
    }

    dst.reserve(dst.size() + walls.size());
    for (const Polyline &wall : walls)
        if (wall.is_valid())
            dst.push_back(new TreeSupport3D::OrganicSupportWallPath(wall, flow.mm3_per_mm(), flow.width(), flow.height(), gap));
}

void tree_supports_generate_paths(
    ExtrusionEntitiesPtr    &dst,
    const Polygons          &polygons,
    const Flow              &flow,
    const SupportParameters &support_params)
{
    if (support_params.support_style == smsTreeOrganic) {
        // Keep the seam on the organic contour so the extrusion stays on the branch wall.
        auto printable_contours = [&](const ExPolygon &region) {
            Polylines result = draw_perimeters(region, 0.);
            // A mesh-union pinhole smaller than one bead cannot have a
            // printable inner wall. Printing its perimeter creates an
            // isolated blob inside an otherwise hollow branch. Retain real
            // fork/model voids and every original outside contour.
            for (size_t idx = result.size(); idx-- > 1;) {
                const auto size = get_extents(result[idx]).size();
                if (size.x() < flow.scaled_width() && size.y() < flow.scaled_width())
                    result.erase(result.begin() + idx);
            }
            return result;
        };
        for (const ExPolygon &region : closing_ex(polygons, float(SCALED_EPSILON),
                float(SCALED_EPSILON))) {
            auto walls = std::make_unique<ExtrusionEntityCollection>();
            walls->no_sort = true;
            if (region.area() > support_params.tree_branch_diameter_double_wall_area_scaled)
                for (const ExPolygon &inner : offset2_ex({region}, -1.5 * flow.scaled_width(), 0.5 * flow.scaled_width()))
                    append_organic_support_walls(walls->entities, printable_contours(inner), flow,
                        support_params.tree_support_wall_seam_gap, false);
            append_organic_support_walls(walls->entities, printable_contours(region), flow,
                support_params.tree_support_wall_seam_gap, false);
            for (ExtrusionEntity *wall : walls->entities)
                wall->set_reverse();
            if (!walls->empty())
                append_support_entity(dst, std::move(walls));
        }
        return;
    }
    // Offset expolygon inside, returns number of expolygons collected (0 or 1).
    // Vertices of output paths are marked with Z = source contour index of the expoly.
    // Vertices at the intersection of source contours are marked with Z = -1.
    auto shrink_expolygon_with_contour_idx = [](const Slic3r::ExPolygon &expoly, const float delta, JoinType joinType, double miterLimit, ClipperZUtils::ZPaths &out) -> int
    {
        assert(delta > 0);
        auto append_paths_with_z = [](const Polygons &src, coord_t contour_idx, ClipperZUtils::ZPaths &dst) {
            dst.reserve(next_highest_power_of_2(dst.size() + src.size()));
            for (const Polygon &contour : src)
                dst.emplace_back(ClipperZUtils::to_zpath(contour.points, contour_idx));
        };
        // Oriented CCW, the sign of d alone decides between growing and shrinking.
        auto offset_ccw = [joinType, miterLimit](Polygon polygon, float d) {
            if (! polygon.is_counter_clockwise())
                polygon.reverse();
            return offset(polygon, d, joinType, miterLimit);
        };

        // 1) Offset the outer contour.
        ClipperZUtils::ZPaths contours;
        {
            Polygons contours_raw = offset_ccw(expoly.contour, - delta);
            if (contours_raw.empty())
                // No need to try to offset the holes.
                return 0;
            append_paths_with_z(contours_raw, 0, contours);
        }

        if (expoly.holes.empty()) {
            // No need to subtract holes from the offsetted expolygon, we are done.
            append(out, std::move(contours));
        } else {
            // 2) Offset the holes one by one, collect the offsetted holes.
            ClipperZUtils::ZPaths holes;
            for (const Polygon &hole : expoly.holes)
                append_paths_with_z(offset_ccw(hole, delta), 1 + (&hole - expoly.holes.data()), holes);

            // 3) Subtract holes from the contours.
            if (holes.empty()) {
                // No hole remaining after an offset. Just copy the outer contour.
                append(out, std::move(contours));
            } else {
                // Negative offset. There is a chance, that the offsetted hole intersects the outer contour.
                // Subtract the offsetted holes from the offsetted contours.
                ClipperZUtils::ZPaths output = ClipperZUtils::clip_zpaths(ctDifference, contours, false, holes,
                    [](const ClipperZUtils::ZPoint &, const ClipperZUtils::ZPoint &, const ClipperZUtils::ZPoint &, const ClipperZUtils::ZPoint &, ClipperZUtils::ZPoint &pt) {
                        // Just mark the intersection.
                        pt.z() = -1;
                    });
                if (! output.empty()) {
                    append(out, std::move(output));
                } else {
                    // The offsetted holes have eaten up the offsetted outer contour.
                    return 0;
                }
            }
        }

        return 1;
    };

    const double spacing = flow.scaled_spacing();
    // Clip the sheath path to avoid the extruder to get exactly on the first point of the loop.
    const double clip_length = spacing * 0.15;
    const double anchor_length = spacing * 6.;
    ClipperZUtils::ZPaths anchor_candidates;
    for (ExPolygon& expoly : closing_ex(polygons, float(SCALED_EPSILON), float(SCALED_EPSILON + 0.5 * flow.scaled_width()))) {
        std::unique_ptr<ExtrusionEntityCollection> eec;
        ExPolygons                                 regions_to_draw_inner_wall{expoly};
        if (support_params.tree_branch_diameter_double_wall_area_scaled > 0)
            if (double area = expoly.area(); area > support_params.tree_branch_diameter_double_wall_area_scaled) {
                BOOST_LOG_TRIVIAL(debug)<< "TreeSupports: double wall area: " << area<< " > " << support_params.tree_branch_diameter_double_wall_area_scaled;
                eec = std::make_unique<ExtrusionEntityCollection>();
                // Don't reorder internal / external loops of the same island, always start with the internal loop.
                eec->no_sort = true;
                // Make the tree branch stable by adding another perimeter.
                ExPolygons level2 = offset2_ex({expoly}, -1.5 * flow.scaled_width(), 0.5 * flow.scaled_width());
                if (level2.size() > 0) {
                    regions_to_draw_inner_wall = level2;
                    extrusion_entities_append_paths(eec->entities, draw_perimeters(expoly, clip_length), ExtrusionRole::erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height(),
                            // Disable reversal of the path, always start with the anchor, always print CCW.
                            false);
                    expoly = level2.front();
                }
            }
        for (ExPolygon &expoly : regions_to_draw_inner_wall)
        {
            // Try to produce one more perimeter to place the seam anchor.
            // First genrate a 2nd perimeter loop as a source for anchor candidates.
            // The anchor candidate points are annotated with an index of the source contour or with -1 if on intersection.
            anchor_candidates.clear();
            shrink_expolygon_with_contour_idx(expoly, flow.scaled_width(), jtMiter, 1.2, anchor_candidates);
            // Orient all contours CW.
            for (auto &path : anchor_candidates)
                if (ClipperZUtils::area(path) > 0) std::reverse(path.begin(), path.end());

            // Draw the perimeters.
            Polylines polylines;
            polylines.reserve(expoly.holes.size() + 1);
            for (int idx_loop = 0; idx_loop < int(expoly.num_contours()); ++idx_loop) {
                // Open the loop with a seam.
                const Polygon &loop = expoly.contour_or_hole(idx_loop);
                Polyline       pl(loop.points);
                // Orient all contours CW, because the anchor will be added to the end of polyline while we want to start a loop with the anchor.
                if (idx_loop == 0)
                    // It is an outer contour.
                    pl.reverse();
                pl.points.emplace_back(pl.points.front());
                pl.clip_end(clip_length);
                if (pl.size() < 2) continue;
                // Find the foot of the seam point on anchor_candidates. Only pick an anchor point that was created by offsetting the source contour.
                ClipperZUtils::ZPath *closest_contour = nullptr;
                Vec2d                 closest_point;
                int                   closest_point_idx = -1;
                double                closest_point_t   = 0.;
                double                d2min             = std::numeric_limits<double>::max();
                Vec2d                 seam_pt           = pl.back().cast<double>();
                for (ClipperZUtils::ZPath &path : anchor_candidates)
                    for (int i = 0; i < int(path.size()); ++i) {
                        int j = next_idx_modulo(i, path);
                        if (path[i].z() == idx_loop || path[j].z() == idx_loop) {
                            Vec2d pi(path[i].x(), path[i].y());
                            Vec2d pj(path[j].x(), path[j].y());
                            Vec2d v  = pj - pi;
                            Vec2d w  = seam_pt - pi;
                            auto  l2 = v.squaredNorm();
                            auto  t  = std::clamp((l2 == 0) ? 0 : v.dot(w) / l2, 0., 1.);
                            if ((path[i].z() == idx_loop || t > EPSILON) && (path[j].z() == idx_loop || t < 1. - EPSILON)) {
                                // Closest point.
                                Vec2d  fp = pi + v * t;
                                double d2 = (fp - seam_pt).squaredNorm();
                                if (d2 < d2min) {
                                    d2min             = d2;
                                    closest_contour   = &path;
                                    closest_point     = fp;
                                    closest_point_idx = i;
                                    closest_point_t   = t;
                                }
                            }
                        }
                    }
                if (d2min < sqr(flow.scaled_width() * 3.)) {
                    // Try to cut an anchor from the closest_contour.
                    // Both closest_contour and pl are CW oriented.
                    pl.points.emplace_back(closest_point.cast<coord_t>());
                    const ClipperZUtils::ZPath &path             = *closest_contour;
                    double                      remaining_length = anchor_length - (seam_pt - closest_point).norm();
                    int                         i                = closest_point_idx;
                    int                         j                = next_idx_modulo(i, *closest_contour);
                    Vec2d                       pi(path[i].x(), path[i].y());
                    Vec2d                       pj(path[j].x(), path[j].y());
                    Vec2d                       v = pj - pi;
                    double                      l = v.norm();
                    if (remaining_length < (1. - closest_point_t) * l) {
                        // Just trim the current line.
                        pl.points.emplace_back((closest_point + v * (remaining_length / l)).cast<coord_t>());
                    } else {
                        // Take the rest of the current line, continue with the other lines.
                        pl.points.emplace_back(path[j].x(), path[j].y());
                        pi = pj;
                        for (i = j; path[i].z() == idx_loop && remaining_length > 0; i = j, pi = pj) {
                            j  = next_idx_modulo(i, path);
                            pj = Vec2d(path[j].x(), path[j].y());
                            v  = pj - pi;
                            l  = v.norm();
                            if (i == closest_point_idx) {
                                // Back at the first segment. Most likely this should not happen and we may end the anchor.
                                break;
                            }
                            if (remaining_length <= l) {
                                pl.points.emplace_back((pi + v * (remaining_length / l)).cast<coord_t>());
                                break;
                            }
                            pl.points.emplace_back(path[j].x(), path[j].y());
                            remaining_length -= l;
                        }
                    }
                }
                // Start with the anchor.
                pl.reverse();
                polylines.emplace_back(std::move(pl));
            }

            ExtrusionEntitiesPtr &out = eec ? eec->entities : dst;
            extrusion_entities_append_paths(out, std::move(polylines), ExtrusionRole::erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height(),
                                            // Disable reversal of the path, always start with the anchor, always print CCW.
                                            false);
        }
        if (eec) {
            if (!eec->empty()) {
                std::reverse(eec->entities.begin(), eec->entities.end());
                append_support_entity(dst, std::move(eec));
            }
        }
    }
}

void fill_expolygons_with_sheath_generate_paths(
    ExtrusionEntitiesPtr    &dst,
    const Polygons          &polygons,
    Fill                    *filler,
    float                    density,
    ExtrusionRole            role,
    const Flow              &flow,
    const SupportParameters& support_params,
    bool                     with_sheath,
    bool                     no_sort,
    bool                     fill_concentric_gaps,
    bool                     connect_support_zigzag,
    bool                     respect_extrusion_width,
    const FloatOrPercent    *organic_wall_seam_gap,
    const Polygons          *organic_bearing)
{
    if (polygons.empty())
        return;

    FillParams fill_params;
    fill_params.density              = density;
    fill_params.dont_adjust          = true;
    fill_params.fill_concentric_gaps = fill_concentric_gaps;
    if (fill_concentric_gaps)
        fill_params.flow = flow;
    fill_params.connect_support_zigzag = connect_support_zigzag;

    std::optional<TreeSupport3D::OrganicSupportPolygonGeometry> bearing_index;
    if (organic_bearing && density < 1.f)
        bearing_index.emplace(*organic_bearing);
    const auto fill_interior = [&](ExtrusionEntitiesPtr &out, ExPolygons regions) {
        if (bearing_index && !regions.empty()) {
            const Polygons nearby = TreeSupport3D::organic_support_clipped_candidates(
                get_extents(regions).inflated(SCALED_EPSILON), *bearing_index);
            ExPolygons bearing = nearby.empty() ? ExPolygons{} : intersection_ex(regions, nearby);
            if (!bearing.empty()) {
                regions = density > 0.f ? diff_ex(regions, bearing) : ExPolygons{};
                std::unique_ptr<Fill> floor(Fill::new_from_type(ipRectilinear));
                floor->set_bounding_box(filler->bounding_box);
                floor->angle = filler->angle;
                floor->spacing = flow.spacing();
                FillParams floor_params;
                floor_params.density = 1.f;
                floor_params.dont_adjust = true;
                fill_expolygons_generate_paths(out, std::move(bearing), floor.get(), floor_params,
                    1.f, role, flow);
            }
        }
        if (density > 0.f)
            fill_expolygons_generate_paths(out, std::move(regions), filler, fill_params, density, role, flow);
    };

    if (with_sheath) {
        if (density == 0) {
            tree_supports_generate_paths(dst, polygons, flow, support_params);
            if (organic_bearing)
                for (const ExPolygon &region : union_ex(polygons)) {
                    const double walls = region.area() > support_params.tree_branch_diameter_double_wall_area_scaled ? 1.4 : 0.4;
                    fill_interior(dst, offset_ex(region, float(-walls * flow.scaled_width())));
                }
            return;
        }
    }
    else {
        ExPolygons fill_regions = closing_ex(polygons, float(SCALED_EPSILON));
        if (respect_extrusion_width) {
            // Fill::fill_surface() insets by half the reference line spacing.
            // Keep that spacing for aligned support rows, but reserve the
            // complete bead width at the collision-trimmed boundary.
            const double extra_inset = std::max(0., 0.5 * (flow.width() - filler->spacing));
            if (extra_inset > EPSILON)
                fill_regions = offset_ex(fill_regions, float(-scale_(extra_inset)));
        }
        fill_interior(dst, std::move(fill_regions));
        return;
    }

    const double spacing = flow.scaled_spacing();
    // Clip the sheath path to avoid the extruder to get exactly on the first point of the loop.
    const double clip_length = spacing * 0.15;

    for (ExPolygon &expoly : closing_ex(polygons, float(SCALED_EPSILON), float(SCALED_EPSILON + 0.5*flow.scaled_width()))) {
        // Don't reorder the skirt and its infills.
        std::unique_ptr<ExtrusionEntityCollection> eec;
        if (no_sort) {
            eec = std::make_unique<ExtrusionEntityCollection>();
            eec->no_sort = true;
        }
        ExtrusionEntitiesPtr &out = no_sort ? eec->entities : dst;
        if (organic_wall_seam_gap)
            append_organic_support_walls(out, draw_perimeters(expoly, 0.), flow, *organic_wall_seam_gap, true);
        else
            extrusion_entities_append_paths(out, draw_perimeters(expoly, clip_length), erSupportMaterial,
                flow.mm3_per_mm(), flow.width(), flow.height());
        // Fill in the rest.
        fill_interior(out, offset_ex(expoly, float(-0.4 * spacing)));
        if (no_sort && ! eec->empty())
            append_support_entity(dst, std::move(eec));
    }
}

namespace {

using RaftExtrusionSignature = std::tuple<int, int64_t, int64_t, int64_t>;

int64_t quantize_raft_value(double value)
{
    return int64_t(std::llround(value * 1'000'000.));
}

bool collect_raft_path_signatures(
    const ExtrusionEntity              &entity,
    std::set<RaftExtrusionSignature>   &signatures,
    std::set<ExtrusionRole>            &roles)
{
    auto collect_path = [&signatures, &roles](const ExtrusionPath &path) {
        roles.insert(path.role());
        signatures.emplace(
            int(path.role()), quantize_raft_value(path.mm3_per_mm),
            quantize_raft_value(path.width), quantize_raft_value(path.height));
    };

    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            if (child == nullptr || !collect_raft_path_signatures(*child, signatures, roles))
                return false;
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        collect_path(*path);
    } else if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multipath->paths)
            collect_path(path);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            collect_path(path);
    } else {
        return false;
    }
    return true;
}

bool raft_path_signatures(
    const ExtrusionEntityCollection    &paths,
    std::set<RaftExtrusionSignature>   &signatures,
    std::set<ExtrusionRole>            &roles)
{
    return collect_raft_path_signatures(paths, signatures, roles) &&
        std::all_of(roles.begin(), roles.end(), [](ExtrusionRole role) {
            return role == erSupportMaterial || role == erSupportMaterialInterface;
        });
}

bool raft_instances_compatible(const RaftPathInstance &lhs, const RaftPathInstance &rhs)
{
    if (lhs.object == nullptr || rhs.object == nullptr || lhs.layer == nullptr || rhs.layer == nullptr)
        return false;
    if (lhs.layer->id() != rhs.layer->id() ||
        std::abs(lhs.layer->height - rhs.layer->height) > EPSILON ||
        std::abs(lhs.layer->print_z - rhs.layer->print_z) > EPSILON ||
        lhs.support_extruder != rhs.support_extruder ||
        lhs.interface_extruder != rhs.interface_extruder)
        return false;

    const PrintObjectConfig &lhs_config = lhs.object->config();
    const PrintObjectConfig &rhs_config = rhs.object->config();
    const SlicingParameters &lhs_slicing = lhs.object->slicing_parameters();
    const SlicingParameters &rhs_slicing = rhs.object->slicing_parameters();
    if (lhs_slicing.base_raft_layers != rhs_slicing.base_raft_layers ||
        lhs_slicing.interface_raft_layers != rhs_slicing.interface_raft_layers ||
        lhs_config.raft_base_pattern.value != rhs_config.raft_base_pattern.value ||
        lhs_config.support_style.value != rhs_config.support_style.value ||
        lhs_config.support_filament.value != rhs_config.support_filament.value ||
        lhs_config.support_interface_filament.value != rhs_config.support_interface_filament.value ||
        lhs_config.tree_support_wall_count.value != rhs_config.tree_support_wall_count.value ||
        lhs_config.support_ironing.value != rhs_config.support_ironing.value ||
        std::abs(lhs_config.raft_base_pattern_spacing.value - rhs_config.raft_base_pattern_spacing.value) > EPSILON ||
        std::abs(lhs_config.raft_first_layer_density.value - rhs_config.raft_first_layer_density.value) > EPSILON ||
        std::abs(lhs_config.raft_layer_expansion_step.value - rhs_config.raft_layer_expansion_step.value) > EPSILON ||
        std::abs(lhs_config.support_angle.value - rhs_config.support_angle.value) > EPSILON)
        return false;

    std::set<RaftExtrusionSignature> lhs_signatures;
    std::set<RaftExtrusionSignature> rhs_signatures;
    std::set<ExtrusionRole> lhs_roles;
    std::set<ExtrusionRole> rhs_roles;
    return lhs.paths != nullptr && rhs.paths != nullptr &&
        raft_path_signatures(*lhs.paths, lhs_signatures, lhs_roles) &&
        raft_path_signatures(*rhs.paths, rhs_signatures, rhs_roles) &&
        lhs_signatures == rhs_signatures && lhs_roles == rhs_roles;
}

struct RaftRoleRegions
{
    ExPolygons support;
    ExPolygons interface;
};

bool get_raft_role_regions(const RaftPathInstance &instance, RaftRoleRegions &regions)
{
    if (instance.layer == nullptr || instance.paths == nullptr)
        return false;

    std::set<RaftExtrusionSignature> signatures;
    std::set<ExtrusionRole> roles;
    if (!raft_path_signatures(*instance.paths, signatures, roles))
        return false;

    regions.support = instance.layer->raft_support_islands;
    regions.interface = instance.layer->raft_interface_islands;
    if (regions.support.empty() && regions.interface.empty()) {
        ExPolygons footprint = instance.footprint == nullptr ? ExPolygons{} : *instance.footprint;
        if (footprint.empty())
            footprint = union_ex(instance.paths->polygons_covered_by_spacing());
        if (footprint.empty())
            return false;

        if (roles.size() == 1 && *roles.begin() == erSupportMaterial)
            regions.support = std::move(footprint);
        else if (roles.size() == 1 && *roles.begin() == erSupportMaterialInterface)
            regions.interface = std::move(footprint);
        else if (instance.layer->id() == 0 && roles.size() == 2 &&
                 roles.count(erSupportMaterial) != 0 && roles.count(erSupportMaterialInterface) != 0)
            // A one-layer raft uses the support role for its outer sheath and
            // the interface role for the fill. Regenerating the interface
            // region with a sheath reproduces both roles.
            regions.interface = std::move(footprint);
        else
            return false;
    }

    if (regions.support.empty() && roles.count(erSupportMaterial) != 0 &&
        !(instance.layer->id() == 0 && !regions.interface.empty()))
        return false;
    if (regions.interface.empty() && roles.count(erSupportMaterialInterface) != 0)
        return false;
    return true;
}

bool is_nonorganic_tree_style(SupportMaterialStyle style)
{
    return style == smsTreeSlim || style == smsTreeStrong || style == smsTreeHybrid;
}

void generate_merged_raft_region(
    ExtrusionEntityCollection  &dst,
    const ExPolygons           &regions,
    ExtrusionRole               role,
    const PrintObject          &object,
    const SupportLayer         &layer)
{
    if (regions.empty())
        return;

    const PrintObjectConfig &config = object.config();
    const SlicingParameters &slicing_params = object.slicing_parameters();
    const SupportParameters support_params(object);
    const bool first_layer = layer.id() == 0;
    const bool interface_role = role == erSupportMaterialInterface;
    const bool nonorganic_tree = is_nonorganic_tree_style(support_params.support_style);

    const InfillPattern pattern = interface_role ?
        support_params.raft_interface_fill_pattern : support_params.raft_base_fill_pattern;
    std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
    filler->set_bounding_box(get_extents(regions));
    filler->layer_id = layer.id();
    filler->z = layer.print_z;

    Flow flow = first_layer ? support_params.first_layer_flow :
        (interface_role ? support_params.raft_interface_flow : support_params.support_material_flow)
            .with_height(float(layer.height));
    float density = first_layer ? float(config.raft_first_layer_density.value * 0.01) :
        float(interface_role ? support_params.raft_interface_density : support_params.raft_base_density);

    if (first_layer) {
        filler->angle = nonorganic_tree ? float(M_PI_2) : support_params.raft_angle_1st_layer;
        filler->spacing = flow.spacing();
    } else if (interface_role) {
        filler->angle = nonorganic_tree ? float(M_PI_2) :
            support_params.raft_interface_angle(layer.interface_id());
        filler->spacing = nonorganic_tree ? flow.spacing() : support_params.raft_interface_flow.spacing();
    } else if (nonorganic_tree) {
        filler->angle = layer.id() < slicing_params.base_raft_layers ? 0.f : float(M_PI_2);
        filler->spacing = flow.spacing();
        if (layer.id() >= slicing_params.base_raft_layers)
            density = layer.id() < slicing_params.base_raft_layers + slicing_params.interface_raft_layers ?
                float(config.raft_first_layer_density.value * 0.01) : float(support_params.raft_interface_density);
    } else {
        filler->angle = support_params.raft_angle_base;
        if (config.raft_base_pattern == smpRectilinearGrid && (layer.id() & 1) != 0)
            filler->angle = support_params.raft_angle_interface;
        filler->spacing = support_params.support_material_flow.spacing();
    }

    Polygons polygons = to_polygons(regions);
    fill_expolygons_with_sheath_generate_paths(
        dst.entities, polygons, filler.get(), density, role, flow,
        support_params, first_layer, first_layer, pattern == ipConcentric);
}

std::unique_ptr<ExtrusionEntityCollection> generate_merged_raft_paths(
    const RaftPathInstance &owner,
    ExPolygons              support_regions,
    ExPolygons              interface_regions)
{
    if (owner.object == nullptr || owner.layer == nullptr)
        return nullptr;
    if (owner.layer->id() == 0 && !support_regions.empty() && !interface_regions.empty())
        return nullptr;

    auto result = std::make_unique<ExtrusionEntityCollection>();
    result->no_sort = owner.paths != nullptr && owner.paths->no_sort;
    generate_merged_raft_region(*result, support_regions, erSupportMaterial, *owner.object, *owner.layer);
    generate_merged_raft_region(*result, interface_regions, erSupportMaterialInterface, *owner.object, *owner.layer);
    return result->empty() ? nullptr : std::move(result);
}

} // namespace

std::vector<std::unique_ptr<ExtrusionEntityCollection>> merge_overlapping_raft_paths(
    const std::vector<RaftPathInstance> &instances)
{
    std::vector<std::unique_ptr<ExtrusionEntityCollection>> result(instances.size());
    if (instances.size() < 2)
        return result;

    std::vector<ExPolygons> global_footprints(instances.size());
    std::vector<BoundingBox> global_footprint_bboxes(instances.size());
    for (size_t index = 0; index < instances.size(); ++index) {
        const RaftPathInstance &instance = instances[index];
        global_footprints[index] = instance.footprint == nullptr ? ExPolygons{} : *instance.footprint;
        if (global_footprints[index].empty() && instance.paths != nullptr)
            global_footprints[index] = union_ex(instance.paths->polygons_covered_by_spacing());
        translate(global_footprints[index], instance.shift);
        global_footprint_bboxes[index] = get_extents(global_footprints[index]);
    }

    std::vector<size_t> parent(instances.size());
    std::iota(parent.begin(), parent.end(), size_t(0));
    auto find_root = [&parent](size_t index) {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    };
    auto unite = [&parent, &find_root](size_t lhs, size_t rhs) {
        lhs = find_root(lhs);
        rhs = find_root(rhs);
        if (lhs != rhs)
            parent[rhs] = lhs;
    };

    for (size_t lhs = 0; lhs < instances.size(); ++lhs)
        for (size_t rhs = lhs + 1; rhs < instances.size(); ++rhs)
            if (global_footprint_bboxes[lhs].defined && global_footprint_bboxes[rhs].defined &&
                global_footprint_bboxes[lhs].overlap(global_footprint_bboxes[rhs]) &&
                !intersection_ex(global_footprints[lhs], global_footprints[rhs]).empty())
                unite(lhs, rhs);

    std::map<size_t, std::vector<size_t>> components;
    for (size_t index = 0; index < instances.size(); ++index)
        components[find_root(index)].push_back(index);

    for (const auto &[root, members] : components) {
        (void) root;
        if (members.size() < 2)
            continue;

        const size_t owner_index = members.front();
        bool compatible = std::all_of(std::next(members.begin()), members.end(),
            [&instances, owner_index](size_t index) {
                return raft_instances_compatible(instances[owner_index], instances[index]);
            });
        ExPolygons support_regions;
        ExPolygons interface_regions;
        if (compatible) {
            for (size_t index : members) {
                RaftRoleRegions local_regions;
                if (!get_raft_role_regions(instances[index], local_regions)) {
                    compatible = false;
                    break;
                }
                translate(local_regions.support, instances[index].shift);
                translate(local_regions.interface, instances[index].shift);
                expolygons_append(support_regions, std::move(local_regions.support));
                expolygons_append(interface_regions, std::move(local_regions.interface));
            }
        }

        if (compatible) {
            support_regions = union_ex(support_regions);
            interface_regions = union_ex(interface_regions);
            if (!support_regions.empty() && !interface_regions.empty())
                interface_regions = diff_ex(interface_regions, support_regions);
            translate(support_regions, -instances[owner_index].shift);
            translate(interface_regions, -instances[owner_index].shift);
            result[owner_index] = generate_merged_raft_paths(
                instances[owner_index], std::move(support_regions), std::move(interface_regions));
            compatible = result[owner_index] != nullptr;
        }

        if (compatible) {
            for (size_t index : members)
                if (index != owner_index) {
                    result[index] = std::make_unique<ExtrusionEntityCollection>();
                    result[index]->no_sort = instances[index].paths != nullptr && instances[index].paths->no_sort;
                }
            continue;
        }

        std::vector<RaftPathInstance> fallback_instances;
        fallback_instances.reserve(members.size());
        for (size_t index : members)
            fallback_instances.emplace_back(instances[index]);
        auto fallback = clip_overlapping_raft_paths(fallback_instances);
        for (size_t member_index = 0; member_index < members.size(); ++member_index)
            result[members[member_index]] = std::move(fallback[member_index]);
    }

    return result;
}

// Support layers, partially processed.
struct SupportGeneratorLayerExtruded
{
    SupportGeneratorLayerExtruded& operator=(SupportGeneratorLayerExtruded &&rhs) {
        this->layer = rhs.layer;
        this->extrusions.clear();
        this->extrusions.entities.swap(rhs.extrusions.entities);
        m_polygons_to_extrude = std::move(rhs.m_polygons_to_extrude);
        rhs.layer = nullptr;
        return *this;
    }

    bool empty() const {
        return layer == nullptr || layer->polygons.empty();
    }

    void set_polygons_to_extrude(Polygons &&polygons) {
        if (m_polygons_to_extrude == nullptr)
            m_polygons_to_extrude = std::make_unique<Polygons>(std::move(polygons));
        else
            *m_polygons_to_extrude = std::move(polygons);
    }
    void release_fill_polygons() { m_polygons_to_extrude.reset(); }
    Polygons& polygons_to_extrude() { return (m_polygons_to_extrude == nullptr) ? layer->polygons : *m_polygons_to_extrude; }
    const Polygons& polygons_to_extrude() const { return (m_polygons_to_extrude == nullptr) ? layer->polygons : *m_polygons_to_extrude; }

    bool could_merge(const SupportGeneratorLayerExtruded &other) const {
        return ! this->empty() && ! other.empty() &&
            std::abs(this->layer->height - other.layer->height) < EPSILON &&
            this->layer->bridging == other.layer->bridging;
    }

    // Merge regions, perform boolean union over the merged polygons.
    void merge(SupportGeneratorLayerExtruded &&other) {
        assert(this->could_merge(other));
        // 1) Merge the rest polygons to extrude, if there are any.
        if (other.m_polygons_to_extrude != nullptr) {
            if (m_polygons_to_extrude == nullptr) {
                // This layer has no extrusions generated yet, if it has no m_polygons_to_extrude (its area to extrude was not reduced yet).
                assert(this->extrusions.empty());
                m_polygons_to_extrude = std::make_unique<Polygons>(this->layer->polygons);
            }
            Slic3r::polygons_append(*m_polygons_to_extrude, std::move(*other.m_polygons_to_extrude));
            *m_polygons_to_extrude = union_safety_offset(*m_polygons_to_extrude);
            other.m_polygons_to_extrude.reset();
        } else if (m_polygons_to_extrude != nullptr) {
            assert(other.m_polygons_to_extrude == nullptr);
            // The other layer has no extrusions generated yet, if it has no m_polygons_to_extrude (its area to extrude was not reduced yet).
            assert(other.extrusions.empty());
            Slic3r::polygons_append(*m_polygons_to_extrude, other.layer->polygons);
            *m_polygons_to_extrude = union_safety_offset(*m_polygons_to_extrude);
        }
        // 2) Merge the extrusions.
        transfer_support_entities(this->extrusions.entities, other.extrusions.entities);
        // 3) Merge the infill polygons.
        Slic3r::polygons_append(this->layer->polygons, std::move(other.layer->polygons));
        this->layer->polygons = union_safety_offset(this->layer->polygons);
        other.layer->polygons.clear();
    }

    void polygons_append(Polygons &dst) const {
        if (layer != NULL && ! layer->polygons.empty())
            Slic3r::polygons_append(dst, layer->polygons);
    }

    // The source layer. It carries the height and extrusion type (bridging / non bridging, extrusion height).
    SupportGeneratorLayer  *layer { nullptr };
    // Collect extrusions. They will be exported sorted by the bottom height.
    ExtrusionEntityCollection             extrusions;

private:
    // In case the extrusions are non-empty, m_polygons_to_extrude may contain the rest areas yet to be filled by additional support.
    // This is useful mainly for the loop interfaces, which are generated before the zig-zag infills.
    std::unique_ptr<Polygons>             m_polygons_to_extrude;
};

typedef std::vector<SupportGeneratorLayerExtruded*> SupportGeneratorLayerExtrudedPtrs;

struct LoopInterfaceProcessor
{
    LoopInterfaceProcessor(coordf_t circle_r) :
        n_contact_loops(0),
        circle_radius(circle_r),
        circle_distance(circle_r * 3.)
    {
        // Shape of the top contact area.
        circle.points.reserve(6);
        for (size_t i = 0; i < 6; ++ i) {
            double angle = double(i) * M_PI / 3.;
            circle.points.push_back(Point(circle_radius * cos(angle), circle_radius * sin(angle)));
        }
    }

    // Generate loop contacts at the top_contact_layer,
    // trim the top_contact_layer->polygons with the areas covered by the loops.
    void generate(SupportGeneratorLayerExtruded &top_contact_layer, const Flow &interface_flow_src) const;

    int         n_contact_loops;
    coordf_t    circle_radius;
    coordf_t    circle_distance;
    Polygon     circle;
};

void LoopInterfaceProcessor::generate(SupportGeneratorLayerExtruded &top_contact_layer, const Flow &interface_flow_src) const
{
    if (n_contact_loops == 0 || top_contact_layer.empty())
        return;

    Flow flow = interface_flow_src.with_height(top_contact_layer.layer->height);

    Polygons overhang_polygons;
    if (top_contact_layer.layer->overhang_polygons != nullptr)
        overhang_polygons = std::move(*top_contact_layer.layer->overhang_polygons);

    // Generate the outermost loop.
    // Find centerline of the external loop (or any other kind of extrusions should the loop be skipped)
    ExPolygons top_contact_expolygons = offset_ex(union_ex(top_contact_layer.layer->polygons), - 0.5f * flow.scaled_width());

    // Grid size and bit shifts for quick and exact to/from grid coordinates manipulation.
    coord_t circle_grid_resolution = 1;
    coord_t circle_grid_powerof2 = 0;
    {
        // epsilon to account for rounding errors
        coord_t circle_grid_resolution_non_powerof2 = coord_t(2. * circle_distance + 3.);
        while (circle_grid_resolution < circle_grid_resolution_non_powerof2) {
            circle_grid_resolution <<= 1;
            ++ circle_grid_powerof2;
        }
    }

    struct PointAccessor {
        const Point* operator()(const Point &pt) const { return &pt; }
    };
    typedef ClosestPointInRadiusLookup<Point, PointAccessor> ClosestPointLookupType;

    Polygons loops0;
    {
        // find centerline of the external loop of the contours
        // Only consider the loops facing the overhang.
        Polygons external_loops;
        // Holes in the external loops.
        Polygons circles;
        Polygons overhang_with_margin = offset(union_ex(overhang_polygons), 0.5f * flow.scaled_width());
        for (ExPolygons::iterator it_contact_expoly = top_contact_expolygons.begin(); it_contact_expoly != top_contact_expolygons.end(); ++ it_contact_expoly) {
            // Store the circle centers placed for an expolygon into a regular grid, hashed by the circle centers.
            ClosestPointLookupType circle_centers_lookup(coord_t(circle_distance - SCALED_EPSILON));
            Points circle_centers;
            Point  center_last;
            // For each contour of the expolygon, start with the outer contour, continue with the holes.
            for (size_t i_contour = 0; i_contour <= it_contact_expoly->holes.size(); ++ i_contour) {
                Polygon     &contour = (i_contour == 0) ? it_contact_expoly->contour : it_contact_expoly->holes[i_contour - 1];
                const Point *seg_current_pt = nullptr;
                coordf_t     seg_current_t  = 0.;
                if (! intersection_pl(contour.split_at_first_point(), overhang_with_margin).empty()) {
                    // The contour is below the overhang at least to some extent.
                    //FIXME ideally one would place the circles below the overhang only.
                    // Walk around the contour and place circles so their centers are not closer than circle_distance from each other.
                    if (circle_centers.empty()) {
                        // Place the first circle.
                        seg_current_pt = &contour.points.front();
                        seg_current_t  = 0.;
                        center_last    = *seg_current_pt;
                        circle_centers_lookup.insert(center_last);
                        circle_centers.push_back(center_last);
                    }
                    for (Points::const_iterator it = contour.points.begin() + 1; it != contour.points.end(); ++it) {
                        // Is it possible to place a circle on this segment? Is it not too close to any of the circles already placed on this contour?
                        const Point &p1 = *(it-1);
                        const Point &p2 = *it;
                        // Intersection of a ray (p1, p2) with a circle placed at center_last, with radius of circle_distance.
                        const Vec2d v_seg(coordf_t(p2(0)) - coordf_t(p1(0)), coordf_t(p2(1)) - coordf_t(p1(1)));
                        const Vec2d v_cntr(coordf_t(p1(0) - center_last(0)), coordf_t(p1(1) - center_last(1)));
                        coordf_t a = v_seg.squaredNorm();
                        coordf_t b = 2. * v_seg.dot(v_cntr);
                        coordf_t c = v_cntr.squaredNorm() - circle_distance * circle_distance;
                        coordf_t disc = b * b - 4. * a * c;
                        if (disc > 0.) {
                            // The circle intersects a ray. Avoid the parts of the segment inside the circle.
                            coordf_t t1 = (-b - sqrt(disc)) / (2. * a);
                            coordf_t t2 = (-b + sqrt(disc)) / (2. * a);
                            coordf_t t0 = (seg_current_pt == &p1) ? seg_current_t : 0.;
                            // Take the lowest t in <t0, 1.>, excluding <t1, t2>.
                            coordf_t t;
                            if (t0 <= t1)
                                t = t0;
                            else if (t2 <= 1.)
                                t = t2;
                            else {
                                // Try the following segment.
                                seg_current_pt = nullptr;
                                continue;
                            }
                            seg_current_pt = &p1;
                            seg_current_t  = t;
                            center_last    = Point(p1(0) + coord_t(v_seg(0) * t), p1(1) + coord_t(v_seg(1) * t));
                            // It has been verified that the new point is far enough from center_last.
                            // Ensure, that it is far enough from all the centers.
                            std::pair<const Point*, coordf_t> circle_closest = circle_centers_lookup.find(center_last);
                            if (circle_closest.first != nullptr) {
                                -- it;
                                continue;
                            }
                        } else {
                            // All of the segment is outside the circle. Take the first point.
                            seg_current_pt = &p1;
                            seg_current_t  = 0.;
                            center_last    = p1;
                        }
                        // Place the first circle.
                        circle_centers_lookup.insert(center_last);
                        circle_centers.push_back(center_last);
                    }
                    external_loops.push_back(std::move(contour));
                    for (const Point &center : circle_centers) {
                        circles.push_back(circle);
                        circles.back().translate(center);
                    }
                }
            }
        }
        // Apply a pattern to the external loops.
        loops0 = diff(external_loops, circles);
    }

    Polylines loop_lines;
    {
        // make more loops
        Polygons loop_polygons = loops0;
        for (int i = 1; i < n_contact_loops; ++ i)
            polygons_append(loop_polygons,
                opening(
                    loops0,
                    i * flow.scaled_spacing() + 0.5f * flow.scaled_spacing(),
                    0.5f * flow.scaled_spacing()));
        // Clip such loops to the side oriented towards the object.
        // Collect split points, so they will be recognized after the clipping.
        // At the split points the clipped pieces will be stitched back together.
        loop_lines.reserve(loop_polygons.size());
        std::unordered_map<Point, int, PointHash> map_split_points;
        for (Polygons::const_iterator it = loop_polygons.begin(); it != loop_polygons.end(); ++ it) {
            assert(map_split_points.find(it->first_point()) == map_split_points.end());
            map_split_points[it->first_point()] = -1;
            loop_lines.push_back(it->split_at_first_point());
        }
        loop_lines = intersection_pl(loop_lines, expand(overhang_polygons, scale_(SUPPORT_MATERIAL_MARGIN)));
        // Because a closed loop has been split to a line, loop_lines may contain continuous segments split to 2 pieces.
        // Try to connect them.
        for (int i_line = 0; i_line < int(loop_lines.size()); ++ i_line) {
            Polyline &polyline = loop_lines[i_line];
            auto it = map_split_points.find(polyline.first_point());
            if (it != map_split_points.end()) {
                // This is a stitching point.
                // If this assert triggers, multiple source polygons likely intersected at this point.
                assert(it->second != -2);
                if (it->second < 0) {
                    // First occurence.
                    it->second = i_line;
                } else {
                    // Second occurence. Join the lines.
                    Polyline &polyline_1st = loop_lines[it->second];
                    assert(polyline_1st.first_point() == it->first || polyline_1st.last_point() == it->first);
                    if (polyline_1st.first_point() == it->first)
                        polyline_1st.reverse();
                    polyline_1st.append(std::move(polyline));
                    it->second = -2;
                }
                continue;
            }
            it = map_split_points.find(polyline.last_point());
            if (it != map_split_points.end()) {
                // This is a stitching point.
                // If this assert triggers, multiple source polygons likely intersected at this point.
                assert(it->second != -2);
                if (it->second < 0) {
                    // First occurence.
                    it->second = i_line;
                } else {
                    // Second occurence. Join the lines.
                    Polyline &polyline_1st = loop_lines[it->second];
                    assert(polyline_1st.first_point() == it->first || polyline_1st.last_point() == it->first);
                    if (polyline_1st.first_point() == it->first)
                        polyline_1st.reverse();
                    polyline.reverse();
                    polyline_1st.append(std::move(polyline));
                    it->second = -2;
                }
            }
        }
        // Remove empty lines.
        remove_degenerate(loop_lines);
    }

    // add the contact infill area to the interface area
    // note that growing loops by $circle_radius ensures no tiny
    // extrusions are left inside the circles; however it creates
    // a very large gap between loops and contact_infill_polygons, so maybe another
    // solution should be found to achieve both goals
    // Store the trimmed polygons into a separate polygon set, so the original infill area remains intact for
    // "modulate by layer thickness".
    top_contact_layer.set_polygons_to_extrude(diff(top_contact_layer.layer->polygons, offset(loop_lines, float(circle_radius * 1.1))));

    // Transform loops into ExtrusionPath objects.
    extrusion_entities_append_paths(
        top_contact_layer.extrusions.entities,
        std::move(loop_lines),
        ExtrusionRole::erSupportMaterialInterface, flow.mm3_per_mm(), flow.width(), flow.height());
}

#ifdef SLIC3R_DEBUG
static std::string dbg_index_to_color(int idx)
{
    if (idx < 0)
        return "yellow";
    idx = idx % 3;
    switch (idx) {
        case 0: return "red";
        case 1: return "green";
        default: return "blue";
    }
}
#endif /* SLIC3R_DEBUG */

// When extruding a bottom interface layer over an object, the bottom interface layer is extruded in a thin air, therefore
// it is being extruded with a bridging flow to not shrink excessively (the die swell effect).
// Tiny extrusions are better avoided and it is always better to anchor the thread to an existing support structure if possible.
// Therefore the bottom interface spots are expanded a bit. The expanded regions may overlap with another bottom interface layers,
// leading to over extrusion, where they overlap. The over extrusion is better avoided as it often makes the interface layers
// to stick too firmly to the object.
//
// Modulate thickness (increase bottom_z) of extrusions_in_out generated for this_layer
// if they overlap with overlapping_layers, whose print_z is above this_layer.bottom_z() and below this_layer.print_z.
// A contact field is immutable after construction. Several physical body
// heights can select the same ordered contact slabs.
struct SupportContactField {
    explicit SupportContactField(Polygons material) : polygons(std::move(material)) {}

    template<class Paths>
    static Clipper2Lib::Paths64 clipper_paths(const Paths &paths)
    {
        Clipper2Lib::Paths64 result;
        result.reserve(paths.size());
        for (const auto &path : paths) result.push_back(clipper_path(path.points));
        return result;
    }

    static Clipper2Lib::Path64 clipper_path(const Points &points)
    {
        Clipper2Lib::Path64 path;
        path.reserve(points.size());
        for (const Point &point : points) path.emplace_back(point.x(), point.y());
        return path;
    }

    bool add_clip_inputs(Clipper2Lib::Clipper64 &clipper, const BoundingBox &window) const
    {
        constexpr coord_t limit = coord_t(std::min(int64_t(1) << 40, int64_t(std::numeric_limits<coord_t>::max()) / 4));
        const auto bounded = [=](const BoundingBox &box) {
            return box.defined && (box.min.array() >= -limit).all() && (box.max.array() <= limit).all();
        };
        std::call_once(m_blocks_ready, [&] {
            for (size_t first = 0; first < polygons.size(); first += rings_per_block) {
                ClipBlock &block = m_blocks.emplace_back();
                block.begin = first;
                block.end = std::min(first + rings_per_block, polygons.size());
                for (size_t ring = block.begin; ring < block.end; ++ring) {
                    const BoundingBox bounds = get_extents(polygons[ring]);
                    block.bounds.merge(bounds);
                    block.bounded &= bounded(bounds);
                }
            }
        });
        const BoundingBox guarded = bounded(window) ? window.inflated(4 * SCALED_EPSILON) : BoundingBox{};
        bool attached = false;
        // The open path sees the same ordered signed rings. A detached block
        // cannot affect its winding; a containing contour always overlaps.
        for (ClipBlock &block : m_blocks) {
            if (guarded.defined && block.bounded && !block.bounds.overlap(guarded)) continue;
            std::call_once(block.ready, [&] {
                Clipper2Lib::Paths64 paths;
                paths.reserve(block.end - block.begin);
                for (size_t ring = block.begin; ring < block.end; ++ring)
                    paths.push_back(clipper_path(polygons[ring].points));
                block.clip.AddPaths(paths, Clipper2Lib::PathType::Clip, false);
            });
            clipper.AddReuseableData(block.clip);
            attached = true;
        }
        return attached;
    }

    size_t estimated_bytes() const
    {
        size_t bytes = sizeof(SupportContactField) + polygons.capacity() * sizeof(Polygon) +
            ((polygons.size() + rings_per_block - 1) / rings_per_block) * sizeof(ClipBlock);
        for (const Polygon &polygon : polygons)
            bytes += polygon.points.capacity() * (sizeof(Point) + 2 * sizeof(Clipper2Lib::Vertex));
        return bytes;
    }

    const Polygons polygons;

private:
    static constexpr size_t rings_per_block = 8;
    struct ClipBlock {
        size_t begin{0}, end{0};
        BoundingBox bounds;
        bool bounded{true};
        std::once_flag ready;
        Clipper2Lib::ReuseableDataContainer64 clip;
    };
    mutable std::once_flag m_blocks_ready;
    mutable std::deque<ClipBlock> m_blocks;
};

class SupportContactFieldCache {
public:
    using Slabs = TreeSupport3D::OrganicSupportContactDomain::BodyContactSlabs;
    using Field = std::shared_ptr<const SupportContactField>;

    explicit SupportContactFieldCache(const TreeSupport3D::OrganicSupportContactDomain &domain)
        : m_domain(domain), m_budget(size_t(96) << 20, support_memory_snapshot()) {}

    Field get(const Slabs &slabs, float padding)
    {
        auto construct = [&] {
            return std::make_shared<SupportContactField>(padding == 0.f ? m_domain.body_contact_material(slabs) :
                offset(get(slabs, 0.f)->polygons, padding, jtRound, scale_(0.001)));
        };
        const size_t limit = m_budget.bytes();
        if (!limit) return construct();
        Key key;
        std::shared_ptr<Entry> entry;
        try {
            key = {slabs, padding};
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto found = m_entries.find(key);
            if (found != m_entries.end())
                entry = found->second;
            else {
                entry = std::make_shared<Entry>();
                m_entries.emplace(key, entry);
            }
        } catch (const std::bad_alloc &) {
            // The lookup is optional. Errors building the geometry must propagate.
            return construct();
        }
        // Compute a missing field outside the cache lock. Only callers with
        // the same exact ordered slabs and padding wait for the same result.
        std::call_once(entry->ready, [&] {
            entry->field = construct();
            entry->bytes = entry->field->estimated_bytes() + key.first.capacity() * sizeof(size_t) +
                sizeof(Entry) + sizeof(Entries::value_type) + sizeof(Entries::iterator);
            std::lock_guard<std::mutex> lock(m_mutex);
            if (entry->bytes > limit) {
                m_entries.erase(key);
                return;
            }
            while (m_bytes > limit - entry->bytes) {
                const auto oldest = m_order.front();
                m_bytes -= oldest->second->bytes;
                m_order.pop_front();
                m_entries.erase(oldest);
            }
            try {
                m_order.push_back(m_entries.find(key));
                m_bytes += entry->bytes;
            } catch (const std::bad_alloc &) {
                m_entries.erase(key);
            }
        });
        return entry->field;
    }

private:
    using Key = std::pair<Slabs, float>;
    struct Entry {
        std::once_flag ready;
        Field field;
        size_t bytes{0};
    };
    using Entries = std::map<Key, std::shared_ptr<Entry>>;
    const TreeSupport3D::OrganicSupportContactDomain &m_domain;
    // Keep the shared reservation until all cached fields have been released.
    SupportBatchBudget m_budget;
    std::mutex m_mutex;
    Entries m_entries;
    std::deque<Entries::iterator> m_order;
    size_t m_bytes{0};
};

struct SupportHeightBearing {
    double top;
    SupportContactFieldCache::Field field;
};

static std::pair<Polylines, Polylines> split_support_open_paths(Clipper2Lib::Clipper64 &clipper, bool has_clip)
{
    auto convert = [](const Clipper2Lib::Paths64 &open) {
        Polylines paths;
        paths.reserve(open.size());
        for (const auto &path : open) {
            Points points;
            points.reserve(path.size());
            for (const auto &point : path)
                points.emplace_back(point.x, point.y);
            paths.emplace_back(std::move(points));
        }
        return paths;
    };
    auto clip = [&](Clipper2Lib::ClipType operation) {
        Clipper2Lib::Paths64 closed, open;
        clipper.Execute(operation, Clipper2Lib::FillRule::NonZero, closed, open);
        return convert(open);
    };

    Polylines bearing;
    if (has_clip) {
        Clipper2Lib::Paths64 inside, outside;
        if (clipper.ExecuteOpenSplit(inside, outside))
            return {convert(inside), convert(outside)};
        // Coincident horizontal ties retain the two original executions.
        bearing = clip(Clipper2Lib::ClipType::Intersection);
    }
    // Even a disjoint mask keeps the original open-path ordering and
    // duplicate-point handling of the difference kernel.
    return {std::move(bearing), clip(Clipper2Lib::ClipType::Difference)};
}

static std::pair<Polylines, Polylines> split_support_height_paths(const Polylines &subject,
    const SupportContactField &field)
{
    if (subject.empty()) return {};
    Clipper2Lib::Clipper64 clipper;
    clipper.PreserveCollinear(false);
    clipper.AddOpenSubject(SupportContactField::clipper_paths(subject));
    return split_support_open_paths(clipper, field.add_clip_inputs(clipper, get_extents(subject)));
}

static void modulate_extrusion_by_overlapping_layers(
    // Extrusions generated for this_layer.
    ExtrusionEntitiesPtr                               &extrusions_in_out,
    const SupportGeneratorLayer          &this_layer,
    // Multiple layers overlapping with this_layer, sorted bottom up.
    const SupportGeneratorLayersPtr      &overlapping_layers,
    bool                                 preserve_attributes = false,
    const std::function<const std::vector<SupportHeightBearing> &(float, float)> &planned_bearings = {},
    double source_centerline_expansion = 0.)
{
    size_t n_overlapping_layers = overlapping_layers.size();
    if ((n_overlapping_layers == 0 && !planned_bearings) || extrusions_in_out.empty())
        // The extrusions do not overlap with any other extrusion.
        return;

    // Split mixed inputs into homogeneous flow runs while keeping ordered
    // hollow walls intact. Every pending path has an owner even on cancellation.
    auto same_flow = [](const ExtrusionEntity *lhs, const ExtrusionEntity *rhs) {
        const auto *a = dynamic_cast<const ExtrusionPath*>(lhs);
        const auto *b = dynamic_cast<const ExtrusionPath*>(rhs);
        return a && b && a->role() == b->role() && a->width == b->width &&
               a->height == b->height && a->mm3_per_mm == b->mm3_per_mm && a->can_reverse() == b->can_reverse();
    };
    if (dynamic_cast<const ExtrusionEntityCollection *>(extrusions_in_out.front()) ||
        std::any_of(extrusions_in_out.begin() + 1, extrusions_in_out.end(),
                    [&](const ExtrusionEntity *entity) { return !same_flow(extrusions_in_out.front(), entity); })) {
        ExtrusionEntityCollection pending;
        auto &source = pending.entities;
        source.swap(extrusions_in_out);
        extrusions_in_out.reserve(source.size());
        for (size_t first = 0; first < source.size();) {
            if (auto *collection = dynamic_cast<ExtrusionEntityCollection *>(source[first])) {
                modulate_extrusion_by_overlapping_layers(collection->entities, this_layer, overlapping_layers,
                    preserve_attributes, planned_bearings, source_centerline_expansion);
                if (!collection->empty())
                    transfer_support_entity(extrusions_in_out, source[first]);
                ++first;
                continue;
            }
            size_t last = first + 1;
            while (last < source.size() && same_flow(source[first], source[last]))
                ++last;
            ExtrusionEntityCollection run;
            run.entities.reserve(last - first);
            for (; first < last; ++first)
                transfer_support_entity(run.entities, source[first]);
            modulate_extrusion_by_overlapping_layers(run.entities, this_layer, overlapping_layers,
                preserve_attributes, planned_bearings, source_centerline_expansion);
            transfer_support_entities(extrusions_in_out, run.entities);
        }
        return;
    }

    // Get the initial extrusion parameters.
    ExtrusionPath *extrusion_path_template = dynamic_cast<ExtrusionPath*>(extrusions_in_out.front());
    assert(extrusion_path_template != nullptr);
    ExtrusionRole extrusion_role  = extrusion_path_template->role();
    float         extrusion_width = extrusion_path_template->width;
    const bool    reversible = extrusion_path_template->can_reverse();
    ExtrusionPath path_attributes;
    if (preserve_attributes) {
        path_attributes = *extrusion_path_template;
        path_attributes.polyline = Polyline3();
    }
    const double nominal_mm3 = preserve_attributes ?
        Flow(extrusion_path_template->width, extrusion_path_template->height, -1.f).mm3_per_mm() : 0.;
    const double flow_ratio = preserve_attributes && nominal_mm3 > 0. ?
        extrusion_path_template->mm3_per_mm / nominal_mm3 : 1.;
    struct OverlappingRegion {
        double print_z;
        const Polygons *polygons;
        const SupportContactField *bearing;
    };
    std::vector<OverlappingRegion> regions;
    regions.reserve(n_overlapping_layers + 4);
    for (const auto *layer : overlapping_layers) regions.push_back({layer->print_z, &layer->polygons, nullptr});
    if (planned_bearings)
        for (const auto &[z, field] : planned_bearings(extrusion_path_template->height, extrusion_width))
            regions.push_back({z, nullptr, field.get()});
    std::stable_sort(regions.begin(), regions.end(), [](const auto &a, const auto &b) { return a.print_z < b.print_z; });
    n_overlapping_layers = regions.size();
    if (n_overlapping_layers == 0) return;

    struct ExtrusionPathFragment
    {
        ExtrusionPathFragment() : mm3_per_mm(-1), width(-1), height(-1) {};
        ExtrusionPathFragment(double mm3_per_mm, float width, float height) : mm3_per_mm(mm3_per_mm), width(width), height(height) {};

        Polylines       polylines;
        double          mm3_per_mm;
        float           width;
        float           height;
    };

    // Split the extrusions by the overlapping layers, reduce their extrusion rate.
    // The last path_fragment is from this_layer.
    std::vector<ExtrusionPathFragment> path_fragments(
        n_overlapping_layers + 1,
        ExtrusionPathFragment(extrusion_path_template->mm3_per_mm, extrusion_path_template->width, extrusion_path_template->height));
    // Don't use it, it will be released.
    extrusion_path_template = nullptr;

#ifdef SLIC3R_DEBUG
    static int iRun = 0;
    ++ iRun;
    BoundingBox bbox;
    for (size_t i_overlapping_layer = 0; i_overlapping_layer < n_overlapping_layers; ++ i_overlapping_layer) {
        bbox.merge(get_extents(*regions[i_overlapping_layer].polygons));
    }
    for (ExtrusionEntitiesPtr::const_iterator it = extrusions_in_out.begin(); it != extrusions_in_out.end(); ++ it) {
        ExtrusionPath *path = dynamic_cast<ExtrusionPath*>(*it);
        assert(path != nullptr);
        bbox.merge(get_extents(path->polyline));
    }
    SVG svg(debug_out_path("support-fragments-%d-%lf.svg", iRun, this_layer.print_z).c_str(), bbox);
    const float transparency = 0.5f;
    // Filled polygons for the overlapping regions.
    svg.draw(union_ex(this_layer.polygons), dbg_index_to_color(-1), transparency);
    for (size_t i_overlapping_layer = 0; i_overlapping_layer < n_overlapping_layers; ++ i_overlapping_layer) {
        svg.draw(union_ex(*regions[i_overlapping_layer].polygons), dbg_index_to_color(int(i_overlapping_layer)), transparency);
    }
    // Contours of the overlapping regions.
    svg.draw(to_polylines(this_layer.polygons), dbg_index_to_color(-1), scale_(0.2));
    for (size_t i_overlapping_layer = 0; i_overlapping_layer < n_overlapping_layers; ++ i_overlapping_layer) {
        svg.draw(to_polylines(*regions[i_overlapping_layer].polygons), dbg_index_to_color(int(i_overlapping_layer)), scale_(0.1));
    }
    // Fill extrusion, the source.
    for (ExtrusionEntitiesPtr::const_iterator it = extrusions_in_out.begin(); it != extrusions_in_out.end(); ++ it) {
        ExtrusionPath *path = dynamic_cast<ExtrusionPath*>(*it);
        std::string color_name;
        switch ((it - extrusions_in_out.begin()) % 9) {
            case 0: color_name = "magenta"; break;
            case 1: color_name = "deepskyblue"; break;
            case 2: color_name = "coral"; break;
            case 3: color_name = "goldenrod"; break;
            case 4: color_name = "orange"; break;
            case 5: color_name = "olivedrab"; break;
            case 6: color_name = "blueviolet"; break;
            case 7: color_name = "brown"; break;
            default: color_name = "orchid"; break;
        }
        svg.draw(path->polyline, color_name, scale_(0.2));
    }
#endif /* SLIC3R_DEBUG */

    // End points of the original paths.
    std::vector<std::pair<Point, Point>> path_ends;
    // Collect the paths of this_layer.
    {
        Polylines &polylines = path_fragments.back().polylines;
        for (ExtrusionEntity *&ee : extrusions_in_out) {
            ExtrusionPath *path = dynamic_cast<ExtrusionPath*>(ee);
            assert(path != nullptr);
            polylines.emplace_back(path->polyline.to_polyline());
            path_ends.emplace_back(std::pair<Point, Point>(polylines.back().points.front(), polylines.back().points.back()));
            delete std::exchange(ee, nullptr);
        }
    }
    // Destroy the original extrusion paths, their polylines were moved to path_fragments already.
    // This will be the destination for the new paths.
    extrusions_in_out.clear();

    // Fragment the path segments by overlapping layers. The overlapping layers are sorted by an increasing print_z.
    // Trim by the highest overlapping layer first.
    for (int i_overlapping_layer = int(n_overlapping_layers) - 1; i_overlapping_layer >= 0; -- i_overlapping_layer) {
        const OverlappingRegion &overlapping_layer = regions[i_overlapping_layer];
        ExtrusionPathFragment &frag = path_fragments[i_overlapping_layer];
        // Organic source contours are wall CENTERLINES. A previous branch
        // occupies half a bead outside that contour as well. Reserve both
        // half widths before choosing the new road's physical bottom; the
        // generic filled-support source keeps its original boundary contract.
        Polylines &remaining = path_fragments.back().polylines;
        if (overlapping_layer.bearing) {
            auto [inside, outside] = split_support_height_paths(remaining, *overlapping_layer.bearing);
            frag.polylines = std::move(inside);
            remaining = std::move(outside);
        } else {
            const double source_reach = 0.5 * extrusion_width + source_centerline_expansion;
            const Polygons polygons_trimming = offset(union_ex(*overlapping_layer.polygons), float(scale_(source_reach)));
            frag.polylines = intersection_pl(remaining, polygons_trimming);
            remaining = diff_pl(remaining, polygons_trimming);
        }
        // Adjust the extrusion parameters for a reduced layer height and a non-bridging flow (nozzle_dmr = -1, does not matter).
        assert(this_layer.print_z > overlapping_layer.print_z);
        frag.height = float(this_layer.print_z - overlapping_layer.print_z);
        frag.mm3_per_mm = Flow(frag.width, frag.height, -1.f).mm3_per_mm() * flow_ratio;
#ifdef SLIC3R_DEBUG
        svg.draw(frag.polylines, dbg_index_to_color(i_overlapping_layer), scale_(0.1));
#endif /* SLIC3R_DEBUG */
    }

#ifdef SLIC3R_DEBUG
    svg.draw(path_fragments.back().polylines, dbg_index_to_color(-1), scale_(0.1));
    svg.Close();
#endif /* SLIC3R_DEBUG */

    // Now chain the split segments using hashing and a nearly exact match, maintaining the order of segments.
    // Create a single ExtrusionPath or ExtrusionEntityCollection per source ExtrusionPath.
    // Map of fragment start/end points to a pair of <i_overlapping_layer, i_polyline_in_layer>
    // Because a non-exact matching is used for the end points, a multi-map is used.
    // As the clipper library may reverse the order of some clipped paths, store both ends into the map.
    struct ExtrusionPathFragmentEnd
    {
        ExtrusionPathFragmentEnd(size_t alayer_idx, size_t apolyline_idx, bool ais_start) :
            layer_idx(alayer_idx), polyline_idx(apolyline_idx), is_start(ais_start) {}
        size_t layer_idx;
        size_t polyline_idx;
        bool   is_start;
    };
    class ExtrusionPathFragmentEndPointAccessor {
    public:
        ExtrusionPathFragmentEndPointAccessor(const std::vector<ExtrusionPathFragment> &path_fragments) : m_path_fragments(path_fragments) {}
        // Return an end point of a fragment, or nullptr if the fragment has been consumed already.
        const Point* operator()(const ExtrusionPathFragmentEnd &fragment_end) const {
            const Polyline &polyline = m_path_fragments[fragment_end.layer_idx].polylines[fragment_end.polyline_idx];
            return polyline.points.empty() ? nullptr :
                (fragment_end.is_start ? &polyline.points.front() : &polyline.points.back());
        }
    private:
        const std::vector<ExtrusionPathFragment> &m_path_fragments;
    };
    const coord_t search_radius = 7;
    ClosestPointInRadiusLookup<ExtrusionPathFragmentEnd, ExtrusionPathFragmentEndPointAccessor> map_fragment_starts(
        search_radius, ExtrusionPathFragmentEndPointAccessor(path_fragments));
    for (size_t i_overlapping_layer = 0; i_overlapping_layer <= n_overlapping_layers; ++ i_overlapping_layer) {
        const Polylines &polylines = path_fragments[i_overlapping_layer].polylines;
        for (size_t i_polyline = 0; i_polyline < polylines.size(); ++ i_polyline) {
            // Map a starting point of a polyline to a pair of <layer, polyline>
            if (polylines[i_polyline].points.size() >= 2) {
                map_fragment_starts.insert(ExtrusionPathFragmentEnd(i_overlapping_layer, i_polyline, true));
                map_fragment_starts.insert(ExtrusionPathFragmentEnd(i_overlapping_layer, i_polyline, false));
            }
        }
    }

    // For each source path:
    for (size_t i_path = 0; i_path < path_ends.size(); ++ i_path) {
        const Point &pt_start = path_ends[i_path].first;
        const Point &pt_end   = path_ends[i_path].second;
        Point pt_current = pt_start;
        // Find a chain of fragments with the original / reduced print height.
        ExtrusionMultiPath multipath;
        for (;;) {
            // Find a closest end point to pt_current.
            std::pair<const ExtrusionPathFragmentEnd*, coordf_t> end_and_dist2 = map_fragment_starts.find(pt_current);
            // There may be a bug in Clipper flipping the order of two last points in a fragment?
            // assert(end_and_dist2.first != nullptr);
            assert(end_and_dist2.first == nullptr || end_and_dist2.second < search_radius * search_radius);
            if (end_and_dist2.first == nullptr) {
                // New fragment connecting to pt_current was not found.
                // Verify that the last point found is close to the original end point of the unfragmented path.
                //const double d2 = (pt_end - pt_current).cast<double>.squaredNorm();
                //assert(d2 < coordf_t(search_radius * search_radius));
                // End of the path.
                break;
            }
            const ExtrusionPathFragmentEnd &fragment_end_min = *end_and_dist2.first;
            // Fragment to consume.
            ExtrusionPathFragment &frag = path_fragments[fragment_end_min.layer_idx];
            Polyline              &frag_polyline = frag.polylines[fragment_end_min.polyline_idx];
            // Path to append the fragment to.
            ExtrusionPath         *path = multipath.paths.empty() ? nullptr : &multipath.paths.back();
            if (path != nullptr) {
                // Verify whether the path is compatible with the current fragment.
                // Base and interface pieces can share a predecessor Z. Keep
                // adjacent fragments together when their resulting flow matches.
                if (path->height != frag.height || path->mm3_per_mm != frag.mm3_per_mm) {
                    path = nullptr;
                }
                // Merging with the previous path. This can only happen if the current layer was reduced by a base layer, which was split into a base and interface layer.
            }
            if (path == nullptr) {
                // Allocate a new path.
                if (preserve_attributes) {
                    multipath.paths.emplace_back(path_attributes);
                    multipath.paths.back().mm3_per_mm = frag.mm3_per_mm;
                    multipath.paths.back().width = frag.width;
                    multipath.paths.back().height = frag.height;
                } else
                    multipath.paths.push_back(ExtrusionPath(extrusion_role, frag.mm3_per_mm, frag.width, frag.height));
                path = &multipath.paths.back();
                if (!reversible)
                    path->set_reverse();
            }
            // The Clipper library may flip the order of the clipped polylines arbitrarily.
            // Reverse the source polyline, if connecting to the end.
            if (! fragment_end_min.is_start)
                frag_polyline.reverse();
            // Enforce exact overlap of the end points of successive fragments.
            assert(frag_polyline.points.front() == pt_current);
            frag_polyline.points.front() = pt_current;
            // Don't repeat the first point.
            if (! path->polyline.points.empty())
                path->polyline.points.pop_back();
            // Consume the fragment's polyline, remove it from the input fragments, so it will be ignored the next time.
            path->polyline.append(Polyline3(std::move(frag_polyline)));
            frag_polyline.points.clear();
            const Point3 &pt_back3 = path->polyline.points.back();
            pt_current = Point(pt_back3.x(), pt_back3.y());
            if (pt_current == pt_end) {
                // End of the path.
                break;
            }
        }
        if (!multipath.paths.empty()) {
            if (!reversible)
                multipath.set_reverse();
            if (multipath.paths.size() == 1) {
                // This path was not fragmented.
                append_support_entity(extrusions_in_out, std::make_unique<ExtrusionPath>(std::move(multipath.paths.front())));
            } else {
                // This path was fragmented. Copy the collection as a whole object, so the order inside the collection will not be changed
                // during the chaining of extrusions_in_out.
                append_support_entity(extrusions_in_out, std::make_unique<ExtrusionMultiPath>(std::move(multipath)));
            }
        }
    }
    // If there are any non-consumed fragments, add them separately.
    //FIXME this shall not happen, if the Clipper works as expected and all paths split to fragments could be re-connected.
    for (auto it_fragment = path_fragments.begin(); it_fragment != path_fragments.end(); ++ it_fragment) {
        const size_t first = extrusions_in_out.size();
        if (preserve_attributes) {
            for (Polyline &line : it_fragment->polylines) {
                if (line.size() < 2) continue;
                auto part = std::make_unique<ExtrusionPath>(Polyline3(std::move(line)), path_attributes);
                part->mm3_per_mm = it_fragment->mm3_per_mm;
                part->width = it_fragment->width;
                part->height = it_fragment->height;
                append_support_entity(extrusions_in_out, std::move(part));
            }
        } else
            extrusion_entities_append_paths(extrusions_in_out, std::move(it_fragment->polylines), extrusion_role,
                it_fragment->mm3_per_mm, it_fragment->width, it_fragment->height, reversible);
        if (!reversible)
            for (size_t index = first; index < extrusions_in_out.size(); ++index)
                extrusions_in_out[index]->set_reverse();
    }
}

// Support layer that is covered by some form of dense interface.
static constexpr const std::initializer_list<SupporLayerType> support_types_interface{
    SupporLayerType::RaftInterface, SupporLayerType::BottomContact, SupporLayerType::BottomInterface, SupporLayerType::TopContact, SupporLayerType::TopInterface
};

SupportGeneratorLayersPtr generate_support_layers(
    PrintObject                         &object,
    const SupportGeneratorLayersPtr     &raft_layers,
    const SupportGeneratorLayersPtr     &bottom_contacts,
    const SupportGeneratorLayersPtr     &top_contacts,
    const SupportGeneratorLayersPtr     &intermediate_layers,
    const SupportGeneratorLayersPtr     &interface_layers,
    const SupportGeneratorLayersPtr     &base_interface_layers)
{
    // Install support layers into the object.
    // A support layer installed on a PrintObject has a unique print_z.
    SupportGeneratorLayersPtr layers_sorted;
    layers_sorted.reserve(raft_layers.size() + bottom_contacts.size() + top_contacts.size() + intermediate_layers.size() + interface_layers.size() + base_interface_layers.size());
    append(layers_sorted, raft_layers);
    append(layers_sorted, bottom_contacts);
    append(layers_sorted, top_contacts);
    append(layers_sorted, intermediate_layers);
    append(layers_sorted, interface_layers);
    append(layers_sorted, base_interface_layers);
    // remove dupliated layers
    std::sort(layers_sorted.begin(), layers_sorted.end());
    layers_sorted.erase(std::unique(layers_sorted.begin(), layers_sorted.end()), layers_sorted.end());

    // Sort the layers lexicographically by a raising print_z and a decreasing height.
    std::sort(layers_sorted.begin(), layers_sorted.end(), [](auto *l1, auto *l2) { return *l1 < *l2; });
    int layer_id = 0;
    int layer_id_interface = 0;
    assert(object.support_layers().empty());
    for (size_t i = 0; i < layers_sorted.size();) {
        // Find the last layer with roughly the same print_z, find the minimum layer height of all.
        // Due to the floating point inaccuracies, the print_z may not be the same even if in theory they should.
        size_t j = i + 1;
        coordf_t zmax = layers_sorted[i]->print_z + EPSILON;
        for (; j < layers_sorted.size() && layers_sorted[j]->print_z <= zmax; ++j) ;
        // Assign an average print_z to the set of layers with nearly equal print_z.
        coordf_t zavg = 0.5 * (layers_sorted[i]->print_z + layers_sorted[j - 1]->print_z);
        coordf_t height_min = layers_sorted[i]->height;
        bool     empty = true;
        // For snug supports, layers where the direction of the support interface shall change are accounted for.
        size_t   num_interfaces = 0;
        size_t   num_top_contacts = 0;
        double   top_contact_bottom_z = 0;
        for (size_t u = i; u < j; ++u) {
            SupportGeneratorLayer &layer = *layers_sorted[u];
            if (! layer.polygons.empty()) {
                empty             = false;
                const bool is_base_interface = std::find(base_interface_layers.begin(), base_interface_layers.end(), &layer) != base_interface_layers.end();
                num_interfaces += one_of(layer.layer_type, support_types_interface) || is_base_interface;
                if (layer.layer_type == SupporLayerType::TopContact) {
                    ++ num_top_contacts;
                    assert(num_top_contacts <= 1);
                    // All top contact layers sharing this print_z shall also share bottom_z.
                    //assert(num_top_contacts == 1 || (top_contact_bottom_z - layer.bottom_z) < EPSILON);
                    top_contact_bottom_z = layer.bottom_z;
                }
            }
            layer.print_z = zavg;
            height_min = std::min(height_min, layer.height);
        }
        if (! empty) {
            // Here the upper_layer and lower_layer pointers are left to null at the support layers,
            // as they are never used. These pointers are candidates for removal.
            bool   this_layer_contacts_only = num_top_contacts > 0 && num_top_contacts == num_interfaces;
            size_t this_layer_id_interface  = layer_id_interface;
            if (this_layer_contacts_only) {
                // Find a supporting layer for its interface ID.
                for (auto it = object.support_layers().rbegin(); it != object.support_layers().rend(); ++ it)
                    if (const SupportLayer &other_layer = **it; std::abs(other_layer.print_z - top_contact_bottom_z) < EPSILON) {
                        // other_layer supports this top contact layer. Assign a different support interface direction to this layer
                        // from the layer that supports it.
                        this_layer_id_interface = other_layer.interface_id() + 1;
                    }
            }
            object.add_support_layer(layer_id ++, this_layer_id_interface, height_min, zavg);
            if (num_interfaces && ! this_layer_contacts_only)
                ++ layer_id_interface;
        }
        i = j;
    }
    return layers_sorted;
}

// Evaluate the physical bead after overlapping support planes have reduced its
// height. Filtering at the nominal height would also erase valid thin contacts.
// Split mixed-flow entities into their surviving continuous runs; never create
// an extrusion bridge across an unprintable part.
static void remove_unprintable_interface_paths(ExtrusionEntitiesPtr &entities)
{
    // Organic contact fills may wrap several independent roads in one
    // ExtrusionMultiPath/ExtrusionEntityCollection.  Checking only the
    // container length lets a short, detached road survive whenever another
    // road in the same container is long enough.  Prune those roads before
    // the physical-height filter below, so a retraction/travel jump cannot
    // become a printed floating interface tail.
    const coord_t minimum_interface_length = scale_(3.5);
    std::function<bool(ExtrusionEntity *)> prune_short_children =
        [&](ExtrusionEntity *entity) {
        if (auto *collection = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
            remove_support_entities_if(collection->entities, prune_short_children);
            return collection->empty();
        }
        if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(entity)) {
            multi->paths.erase(std::remove_if(multi->paths.begin(), multi->paths.end(),
                [&](ExtrusionPath &path) {
                    return path.role() == erSupportMaterialInterface && !path.z_contoured &&
                        path.length() < minimum_interface_length;
                }), multi->paths.end());
            return multi->paths.empty();
        }
        if (auto *loop = dynamic_cast<ExtrusionLoop *>(entity)) {
            loop->paths.erase(std::remove_if(loop->paths.begin(), loop->paths.end(),
                [&](ExtrusionPath &path) {
                    return path.role() == erSupportMaterialInterface && !path.z_contoured &&
                        path.length() < minimum_interface_length;
                }), loop->paths.end());
            return loop->paths.empty();
        }
        return entity->role() == erSupportMaterialInterface && entity->length() < minimum_interface_length;
    };
    remove_support_entities_if(entities, prune_short_children);

    auto invalid = [](const ExtrusionPath &path) {
        return path.role() == erSupportMaterialInterface && !path.z_contoured &&
            path.height > 0.f && path.width + float(EPSILON) < path.height;
    };
    // Both lists must own their contents throughout a split, including when
    // allocating a replacement path fails partway through a layer.
    ExtrusionEntityCollection original;
    original.entities.swap(entities);
    entities.reserve(original.entities.size());
    for (ExtrusionEntity *&entity : original.entities) {
        if (auto *collection = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
            remove_unprintable_interface_paths(collection->entities);
            if (!collection->empty())
                transfer_support_entity(entities, entity);
            continue;
        }
        if (entity->role() == erSupportMaterialInterface && entity->length() < scale_(3.5))
            continue;
        bool needs_filter = false;
        for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) { needs_filter |= invalid(path); });
        if (!needs_filter) {
            transfer_support_entity(entities, entity);
            continue;
        }
        ExtrusionPaths run;
        auto finish_run = [&]() {
            if (run.empty()) return;
            auto part = std::make_unique<ExtrusionMultiPath>();
            part->paths = std::move(run);
            if (!entity->can_reverse()) part->set_reverse();
            append_support_entity(entities, std::move(part));
            run.clear();
        };
        for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
            if (invalid(path)) finish_run();
            else {
                if (!run.empty() && run.back().last_point3() != path.first_point3()) finish_run();
                run.push_back(path);
            }
        });
        finish_run();
    }
}

// An organic contact footprint may remain after its originating tip is gone.
// Check the supporting tree and the continuous lower-interface chain before
// emitting top contacts and top interfaces. Bottom contacts keep model bearing.
static BoundingBox support_path_bounds(const ExtrusionPath &path)
{
    BoundingBox bounds;
    for (const Point3 &point : path.polyline.points)
        bounds.merge(point.to_point());
    if (bounds.defined)
        bounds.offset(0.5 * scale_(std::abs(path.width)) + SCALED_EPSILON);
    return bounds;
}

static bool planar_support_interface(const ExtrusionPath &path)
{
    if (path.role() != erSupportMaterialInterface || path.height <= 0.f || path.width <= 0.f)
        return false;
    return !path.z_contoured || path.polyline.points.empty() ||
        std::all_of(path.polyline.points.begin(), path.polyline.points.end(), [&](const Point3 &point) {
            return point.z() == path.polyline.points.front().z();
        });
}

struct Road {
    const ExtrusionEntity *owner;
    const ExtrusionPath *path;
    BoundingBox bounds;
    double bottom;
};

static bool interface_has_contact_footprint(
    size_t index,
    const ExtrusionEntity *entity,
    const SupportLayerPtrs &layers,
    const SupportGeneratorLayersPtr &top_contacts,
    const SupportGeneratorLayersPtr &interface_layers,
    SupportGeneratorLayerPager *pager,
    size_t interface_layer_count,
    float support_spacing,
    double minimum_contact_area,
    std::unordered_map<SupportGeneratorLayer *, std::pair<bool, ExPolygons>> &geometry_cache,
    const std::vector<std::map<const ExtrusionEntity *, SupportGeneratorLayer *>> &interface_sources)
{
    const auto source = interface_sources[index].find(entity);
    if (source == interface_sources[index].end() || source->second == nullptr)
        return false;
    auto geometry = [&](SupportGeneratorLayer *source, const SupportGeneratorLayersPtr &sources,
                        uint32_t group, bool require_platform) -> const std::pair<bool, ExPolygons> & {
        auto [it, inserted] = geometry_cache.try_emplace(source);
        if (inserted) {
            if (pager != nullptr) {
                const auto layer = std::find(sources.begin(), sources.end(), source);
                if (layer != sources.end())
                    pager->load(group, size_t(layer - sources.begin()), *source);
            }
            it->second = {!require_platform ||
                    (area(source->polygons) >= minimum_contact_area &&
                        !offset(source->polygons, -0.5f * support_spacing).empty()),
                union_ex(source->polygons)};
            if (pager != nullptr)
                SupportGeneratorLayerPager::release_payload(*source);
        }
        return it->second;
    };
    SupportGeneratorLayer *generic = source->second;
    const bool top_contact = generic->layer_type == SupporLayerType::TopContact;
    const auto &source_layers = top_contact ? top_contacts : interface_layers;
    const uint32_t source_group = top_contact ? 1 : 3;
    const auto &generic_geometry = geometry(generic, source_layers, source_group, true);
    if (!generic_geometry.first)
        return false;
    const ExPolygons &generic_parts = generic_geometry.second;
    const size_t first = top_contact && index + 1 > interface_layer_count ? index + 1 - interface_layer_count : 0;
    const size_t begin = top_contact ? first : index;
    const size_t end = top_contact ? index : std::min(layers.size(), index + interface_layer_count);
    const SupporLayerType required_type = top_contact ? SupporLayerType::TopInterface : SupporLayerType::TopContact;
    for (size_t upper = begin; upper < end; ++upper) {
        std::vector<SupportGeneratorLayer *> contacts;
        for (const ExtrusionEntity *candidate : layers[upper]->support_fills.entities) {
            const auto contact = interface_sources[upper].find(candidate);
            if (contact != interface_sources[upper].end() && contact->second != nullptr &&
                contact->second->layer_type == required_type &&
                std::find(contacts.begin(), contacts.end(), contact->second) == contacts.end())
                contacts.push_back(contact->second);
        }
        for (SupportGeneratorLayer *contact : contacts) {
            const auto &contact_layers = top_contact ? interface_layers : top_contacts;
            const uint32_t contact_group = top_contact ? 3 : 1;
            const ExPolygons &contact_parts = geometry(contact, contact_layers, contact_group, false).second;
            for (const ExPolygon &generic_part : generic_parts)
                for (const ExPolygon &contact_part : contact_parts)
                    if (diff(to_polygons(generic_part), to_polygons(contact_part)).empty() &&
                        diff(to_polygons(contact_part), to_polygons(generic_part)).empty())
                        return true;
        }
    }
    return false;
}

static void remove_unsupported_interfaces(
    SupportLayerPtrs &layers,
    const SupportGeneratorLayersPtr &top_contacts,
    const SupportGeneratorLayersPtr &interface_layers,
    SupportGeneratorLayerPager *pager,
    const SupportParameters &support_params,
    const SlicingParameters &slicing_params,
    std::vector<std::set<const ExtrusionEntity *>> &generic_interfaces,
    std::vector<std::map<const ExtrusionEntity *, SupporLayerType>> &interface_types,
    std::vector<std::map<const ExtrusionEntity *, SupportGeneratorLayer *>> &interface_sources,
    float process_width)
{
    const double minimum_bead = scale_(process_width);
    constexpr double max_unsupported_beads = 1.5;
    // A fill entity may combine a used contact arc with an unused long span.
    // Split only entities containing such a span so each open path is judged
    // independently, without changing ordinary contact path composition.
    for (size_t index = 0; index < layers.size(); ++index) {
        auto &entities = layers[index]->support_fills.entities;
        ExtrusionEntityCollection original;
        original.entities.swap(entities);
        entities.reserve(original.entities.size());
        for (ExtrusionEntity *&entity : original.entities) {
            auto *multi = dynamic_cast<ExtrusionMultiPath *>(entity);
            const auto source = interface_types[index].find(entity);
            const bool generic = generic_interfaces[index].count(entity) != 0;
            const bool contact = source != interface_types[index].end() &&
                (source->second == SupporLayerType::TopContact || source->second == SupporLayerType::BottomContact);
            bool split = multi != nullptr && multi->paths.size() > 1 && (generic || contact);
            if (split) {
                split = std::any_of(multi->paths.begin(), multi->paths.end(), [&](const ExtrusionPath &path) {
                    return path.length() > max_unsupported_beads * scale_(std::max(path.width, process_width)) &&
                        path.first_point3() != path.last_point3();
                });
            }
            if (!split) {
                transfer_support_entity(entities, entity);
                continue;
            }
            generic_interfaces[index].erase(entity);
            for (const ExtrusionPath &path : multi->paths) {
                auto replacement = std::make_unique<ExtrusionMultiPath>(path);
                entities.push_back(replacement.get());
                auto *part = replacement.release();
                if (!multi->can_reverse())
                    part->set_reverse();
                if (generic)
                    generic_interfaces[index].insert(part);
                interface_types[index][part] = source->second;
                interface_sources[index][part] = interface_sources[index][entity];
            }
            interface_types[index].erase(entity);
            interface_sources[index].erase(entity);
        }
    }
    size_t candidate_count = 0;
    for (size_t index = 0; index < layers.size(); ++index)
        for (const auto &[entity, type] : interface_types[index]) {
            if (generic_interfaces[index].count(entity) == 0 && type != SupporLayerType::TopContact &&
                type != SupporLayerType::BottomContact)
                continue;
            bool eligible = true;
            bool has_path = false;
            for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                eligible = eligible && planar_support_interface(path);
                has_path = true;
            });
            if (eligible && has_path)
                ++candidate_count;
        }
    if (candidate_count == 0)
        return;

    struct LayerPathIndex {
        std::vector<Road> paths;
        // Prefix maxima let a query skip intervals whose right edge is
        // strictly before the query's left edge while retaining exact AABB
        // overlap semantics for every remaining path.
        std::vector<int64_t> prefix_max_x;
        double min_bottom = std::numeric_limits<double>::max();
        double max_bottom = -std::numeric_limits<double>::max();
    };

    // Compact candidates are common on large organic jobs.  Re-walking every
    // nested ExtrusionEntityCollection for every candidate makes cleanup
    // quadratic in the number of interface roads.  Keep a bounded, per-call
    // index of printable support paths and their AABBs when the live cache
    // budget allows it.  The index is only an acceleration structure: all
    // final overlap decisions still use the same exact intersection_pl test.
    // Account for vector growth and the prefix index. Keep the reservation
    // with this index, shared with other objects being sliced concurrently.
    constexpr size_t path_bytes = 2 * sizeof(Road) + sizeof(int64_t);
    const size_t headers = layers.size() * sizeof(LayerPathIndex);
    size_t request = headers;
    for (const auto *layer : layers)
        request += layer->support_fills.entities.size() * path_bytes;
    std::optional<SupportBatchBudget> index_budget;
    index_budget.emplace(std::max(request, size_t(128) << 20), support_memory_snapshot());
    std::vector<LayerPathIndex> support_paths;
    auto build_index = [&]() {
        if (index_budget->bytes() <= headers)
            return false;
        const size_t max_index_paths = (index_budget->bytes() - headers) / path_bytes;
        size_t indexed_paths = 0;
        support_paths.resize(layers.size());
        for (size_t layer_idx = 0; layer_idx < layers.size() && indexed_paths <= max_index_paths; ++layer_idx)
            for (const ExtrusionEntity *entity : layers[layer_idx]->support_fills.entities)
                for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                    if (!is_support(path.role()) || path.z_contoured || path.height <= 0.f)
                        return;
                    if (indexed_paths < max_index_paths) {
                        BoundingBox bounds = support_path_bounds(path);
                        if (bounds.defined) {
                            const double bottom = layers[layer_idx]->print_z - path.height;
                            LayerPathIndex &layer = support_paths[layer_idx];
                            layer.paths.push_back({entity, &path, bounds, bottom});
                            layer.min_bottom = std::min(layer.min_bottom, bottom);
                            layer.max_bottom = std::max(layer.max_bottom, bottom);
                        }
                    }
                    ++indexed_paths;
                });
        if (indexed_paths > max_index_paths)
            return false;
        for (LayerPathIndex &layer : support_paths) {
            std::stable_sort(layer.paths.begin(), layer.paths.end(), [](const Road &lhs, const Road &rhs) {
                if (lhs.bounds.min.x() != rhs.bounds.min.x())
                    return lhs.bounds.min.x() < rhs.bounds.min.x();
                if (lhs.bounds.max.x() != rhs.bounds.max.x())
                    return lhs.bounds.max.x() < rhs.bounds.max.x();
                if (lhs.bounds.min.y() != rhs.bounds.min.y())
                    return lhs.bounds.min.y() < rhs.bounds.min.y();
                return lhs.bounds.max.y() < rhs.bounds.max.y();
            });
            layer.prefix_max_x.reserve(layer.paths.size());
            int64_t prefix_max = std::numeric_limits<int64_t>::min();
            for (const Road &path : layer.paths) {
                prefix_max = std::max(prefix_max, int64_t(path.bounds.max.x()));
                layer.prefix_max_x.push_back(prefix_max);
            }
        }
        return true;
    };
    bool indexed = false;
    try {
        indexed = build_index();
    } catch (const std::bad_alloc &) {
        // An incomplete index cannot answer queries. Use the exact streaming walk.
        indexed = false;
    }
    if (!indexed) {
        std::vector<LayerPathIndex>().swap(support_paths);
        index_budget.reset();
    }
    auto any_indexed_path = [&](size_t layer_idx, const BoundingBox &query, auto &&predicate) {
        if (!query.defined || layer_idx >= support_paths.size())
            return false;
        const LayerPathIndex &layer = support_paths[layer_idx];
        if (layer.paths.empty())
            return false;
        const auto first_it = std::lower_bound(layer.prefix_max_x.begin(), layer.prefix_max_x.end(),
            int64_t(query.min.x()));
        const size_t first = size_t(first_it - layer.prefix_max_x.begin());
        const auto end_it = std::upper_bound(layer.paths.begin(), layer.paths.end(), int64_t(query.max.x()),
            [](int64_t x, const Road &path) { return x < int64_t(path.bounds.min.x()); });
        const size_t end = size_t(end_it - layer.paths.begin());
        for (size_t index = first; index < end; ++index) {
            const Road &ref = layer.paths[index];
            if (ref.bounds.overlap(query) && predicate(ref))
                return true;
        }
        return false;
    };
    std::unordered_map<SupportGeneratorLayer *, std::pair<bool, ExPolygons>> geometry_cache;
    std::set<const ExtrusionEntity *> removed;
    for (size_t index = layers.size(); index-- > 0;) {
        auto &entities = layers[index]->support_fills.entities;
        std::vector<Road> lower_roads;
        bool lower_roads_ready = false;
        auto prepare_lower_roads = [&] {
            if (lower_roads_ready)
                return;
            lower_roads_ready = true;
            for (size_t lower = index + 1; lower-- > 0;) {
                for (const ExtrusionEntity *other : layers[lower]->support_fills.entities)
                    for_each_extrusion_path(*other, [&](const ExtrusionPath &path) {
                        if (path.role() == erSupportMaterial && !path.z_contoured && path.height > 0.f)
                            lower_roads.push_back({other, &path, support_path_bounds(path),
                                layers[lower]->print_z - path.height});
                    });
                if (lower == 0 || lower + 1 == index)
                    break;
            }
        };
        for (auto it = entities.begin(); it != entities.end();) {
            ExtrusionEntity *entity = *it;
            const bool generic = generic_interfaces[index].count(entity) != 0;
            const auto source_type = interface_types[index].find(entity);
            const bool contact = source_type != interface_types[index].end() &&
                (source_type->second == SupporLayerType::TopContact || source_type->second == SupporLayerType::BottomContact);
            if (!generic && !contact) { ++it; continue; }
            double length = 0.;
            float width = 0.f;
            bool eligible = true;
            bool long_open = false;
            for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                eligible = eligible && planar_support_interface(path);
                length += path.length();
                width = std::max(width, path.width);
                long_open = long_open || (path.length() > max_unsupported_beads * scale_(std::max(path.width, process_width)) &&
                    path.first_point3() != path.last_point3());
            });
            // A narrow fallback must not redefine what is compact for this
            // process; use the configured interface width for that decision.
            const double bead = scale_(std::max(width, process_width));
            if (!eligible || width <= 0.f || (!generic && !long_open) ||
                (!long_open && length > 32. * bead)) { ++it; continue; }
            Polygons footprint;
            for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                polygons_append(footprint, offset(path.polyline.to_polyline(), float(0.5 * scale_(path.width)),
                    jtRound, double(SCALED_EPSILON), etOpenRound));
            });
            footprint = union_(footprint);
            const BoundingBox bounds = get_extents(footprint);
            const bool compact = area(footprint) <= 16. * bead * bead &&
                bounds.size().cast<double>().norm() <= 8. * bead;
            if (!compact && !long_open) { ++it; continue; }
            std::map<float, Polygons> expanded;
            auto touches = [&](const Road &road) {
                if (road.owner == entity || removed.count(road.owner) || !bounds.overlap(road.bounds))
                    return false;
                auto [entry, inserted] = expanded.try_emplace(road.path->width);
                if (inserted)
                    entry->second = offset(footprint, float(0.5 * scale_(road.path->width) + SCALED_EPSILON),
                        jtRound, double(SCALED_EPSILON));
                return !intersection_pl(Polylines{road.path->polyline.to_polyline()}, entry->second).empty();
            };
            const bool bed_foundation = generic && layers[index]->bottom_z() <= slicing_params.raft_contact_top_z + EPSILON &&
                std::abs(slicing_params.belt_floor_shear_factor) <= EPSILON;
            bool needed = bed_foundation;
            auto usable_same_layer = [&](const ExtrusionEntity *owner) {
                if (compact)
                    return true;
                const auto subject = interface_types[index].find(entity);
                const auto contact = interface_types[index].find(owner);
                if (subject == interface_types[index].end() || contact == interface_types[index].end())
                    return false;
                return (subject->second == SupporLayerType::TopInterface && contact->second == SupporLayerType::TopContact) ||
                    (subject->second == SupporLayerType::BottomInterface && contact->second == SupporLayerType::BottomContact);
            };
            if (indexed) {
                needed = needed || any_indexed_path(index, bounds, [&](const Road &ref) {
                    return usable_same_layer(ref.owner) && touches(ref);
                });
            } else {
                for (const ExtrusionEntity *other : layers[index]->support_fills.entities) {
                    if (needed || other == entity || removed.count(other))
                        continue;
                    for_each_extrusion_path(*other, [&](const ExtrusionPath &path) {
                        if (needed || !is_support(path.role()) || path.z_contoured || path.height <= 0.f ||
                            !usable_same_layer(other))
                            return;
                        needed = touches(Road{other, &path, support_path_bounds(path), layers[index]->print_z - path.height});
                    });
                }
            }
            const double z = layers[index]->print_z;
            for (size_t upper_index = 0; !needed && upper_index < layers.size(); ++upper_index) {
                if (upper_index == index || layers[upper_index]->print_z < z - EPSILON)
                    continue;
                if (indexed) {
                    const LayerPathIndex &layer_index = support_paths[upper_index];
                    if (layer_index.paths.empty() || layer_index.max_bottom < z - EPSILON ||
                        layer_index.min_bottom > z + EPSILON)
                        continue;
                    needed = any_indexed_path(upper_index, bounds, [&](const Road &ref) {
                        if (ref.bottom < z - EPSILON || ref.bottom > z + EPSILON)
                            return false;
                        return touches(ref);
                    });
                } else {
                    for (const ExtrusionEntity *other : layers[upper_index]->support_fills.entities) {
                        if (needed || other == entity || removed.count(other))
                            continue;
                        for_each_extrusion_path(*other, [&](const ExtrusionPath &path) {
                            if (needed || !is_support(path.role()) || path.z_contoured || path.height <= 0.f)
                                return;
                            const double bottom = layers[upper_index]->print_z - path.height;
                            if (bottom < z - EPSILON || bottom > z + EPSILON)
                                return;
                            needed = touches(Road{other, &path, support_path_bounds(path), bottom});
                        });
                    }
                }
            }
            if (!generic)
                needed = true;
            bool dangling_span = false;
            if (long_open && interface_has_contact_footprint(index, entity, layers,
                    top_contacts, interface_layers, pager, support_params.num_top_interface_layers,
                    float(support_params.support_spacing), support_params.thresh_big_overhang, geometry_cache, interface_sources)) {
                ++it;
                continue;
            }
            if (long_open) {
                prepare_lower_roads();
                auto supported = [&](const Point &point, float interface_width) {
                    const double interface_radius = 0.5 * scale_(interface_width);
                    for (const Road &road : lower_roads) {
                        if (double(point.x()) < road.bounds.min.x() - interface_radius ||
                            double(point.x()) > road.bounds.max.x() + interface_radius ||
                            double(point.y()) < road.bounds.min.y() - interface_radius ||
                            double(point.y()) > road.bounds.max.y() + interface_radius)
                            continue;
                        const double bearing_radius = interface_radius + 0.5 * scale_(road.path->width) + SCALED_EPSILON;
                        const auto &points = road.path->polyline.points;
                        for (size_t segment = 1; segment < points.size(); ++segment)
                            if (line_alg::distance_to_squared(
                                Line(points[segment - 1].to_point(), points[segment].to_point()), point) <= bearing_radius * bearing_radius)
                                return true;
                    }
                    return false;
                };
                for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                    if (dangling_span || path.length() <= max_unsupported_beads * bead ||
                        (!generic && path.first_point3() == path.last_point3()))
                        return;
                    const auto &points = path.polyline.points;
                    double unsupported = 0.;
                    for (size_t segment = 1; segment < points.size() && !dangling_span; ++segment) {
                        const Point a = points[segment - 1].to_point();
                        const Point b = points[segment].to_point();
                        const Vec2d delta = (b - a).cast<double>();
                        const double segment_length = delta.norm();
                        if (segment_length <= EPSILON)
                            continue;
                        const size_t steps = std::max<size_t>(1, size_t(std::ceil(segment_length / bead)));
                        for (size_t step = 0; step < steps; ++step) {
                            const double t = (step + 0.5) / steps;
                            const Point middle = (a.cast<double>() + t * delta).cast<coord_t>();
                            unsupported = supported(middle, path.width) ? 0. : unsupported + segment_length / steps;
                            if (unsupported > max_unsupported_beads * bead) {
                                dangling_span = true;
                                break;
                            }
                        }
                    }
                });
            }
            if (bed_foundation || (needed && !dangling_span)) { ++it; continue; }
            removed.insert(entity);
            delete entity;
            it = entities.erase(it);
        }
    }
}

struct OrganicSupportCandidates {
    ExtrusionEntityCollection fills;
    // A null floor denotes a contact carried by the planned support below.
    std::unordered_map<const ExtrusionEntity *, const Layer *> interface_floors;
    float max_interface_height = 0.f;
};

static void prepare_organic_support_fills(SupportLayer &layer)
{
    // Fit the exported arcs and finish the wall seam before testing bearing.
    // The generic simplification step skips paths with this existing marker.
    layer.simplify_support_extrusion_path();
    for_each_extrusion_path(layer.support_fills, [](const ExtrusionPath &path) {
        const_cast<ExtrusionPath &>(path).overhang_degree = TreeSupport3D::organic_support_template_marker;
    });
}

struct OrganicInterfaceBearingPlane {
    using Footprint = TreeSupport3D::OrganicSupportPolygonGeometry;
    using EdgeIndex = TreeSupport3D::OrganicSupportPolygonClipIndex;

    struct Road {
        const ExtrusionPath *path;
        BoundingBox bounds;
        bool rooted = true;
        const Road *edge_foundation = nullptr;
        const Road *shared_wall = nullptr;
        const Road *infill_foundation = nullptr;
        double foundation_z = 0.;
        size_t footprint_key = 0;
        mutable std::optional<Polyline> centerline;
        mutable std::shared_ptr<const Footprint> bead;
        mutable std::shared_ptr<const EdgeIndex> segments;

        explicit Road(const ExtrusionPath &extrusion)
            : path(&extrusion), bounds(support_path_bounds(extrusion))
        {
            if (!extrusion.polyline.fitting_result.empty())
                bounds = get_extents(line().points).inflated(0.5 * scale_(extrusion.width) + SCALED_EPSILON);
        }

        const Polyline &line() const
        {
            if (!centerline)
                centerline = TreeSupport3D::organic_support_deposited_polyline(path->polyline);
            return *centerline;
        }

        Polygons bead_polygons(float width) const
        {
            return offset(line(), float(scale_(0.5f * width)), jtRound, scale_(0.001), etOpenRound);
        }

        Footprint bearing_footprint(float width) const
        {
            const Points &points = line().points;
            constexpr size_t block_segments = 128;
            if (points.size() <= block_segments + 1)
                return Footprint(bead_polygons(width));

            // A round buffer is the union of the buffers of its consecutive
            // segments. Share the endpoint between blocks and let the local
            // open-path sweep combine their winding only where it is needed.
            Polygons parts;
            const float radius = float(scale_(0.5f * width));
            for (size_t first = 0; first + 1 < points.size(); first += block_segments) {
                const size_t end = std::min(first + block_segments + 1, points.size());
                const Polyline block(Points(points.begin() + first, points.begin() + end));
                append(parts, offset(block, radius, jtRound, scale_(0.001), etOpenRound));
            }
            return Footprint(std::move(parts));
        }

        const Footprint &geometry() const
        {
            if (!bead)
                bead = std::make_shared<const Footprint>(bearing_footprint(path->width));
            return *bead;
        }

        const EdgeIndex &edge_index() const
        {
            static const EdgeIndex linear;
            return segments ? *segments : linear;
        }
    };

    double z;
    std::vector<Road> roads;
    std::vector<coord_t> prefix_max_x;
    std::unordered_multimap<size_t, size_t> footprint_index;
    void add(const ExtrusionEntity &entity)
    {
        for_each_extrusion_path(entity, [&](const ExtrusionPath &path) {
            if (is_support(path.role()) && !path.z_contoured && path.height > 0.f &&
                path.width > 0.f && path.polyline.is_valid())
                roads.emplace_back(path);
        });
    }

    void index()
    {
        std::sort(roads.begin(), roads.end(), [](const Road &a, const Road &b) {
            return a.bounds.min.x() < b.bounds.min.x();
        });
        prefix_max_x.clear();
        prefix_max_x.reserve(roads.size());
        footprint_index.reserve(roads.size());
        auto max_x = std::numeric_limits<coord_t>::min();
        for (size_t index = 0; index < roads.size(); ++index) {
            const Road &road = roads[index];
            max_x = std::max(max_x, road.bounds.max.x());
            prefix_max_x.push_back(max_x);
            footprint_index.emplace(road.footprint_key, index);
        }
    }

    void reuse_footprint(Road &road) const
    {
        const auto [first, last] = footprint_index.equal_range(road.footprint_key);
        // The key only selects candidates. Compare the exact width and
        // complete deposited centerline before sharing any geometry.
        for (auto entry = first; entry != last; ++entry) {
            const Road &previous = roads[entry->second];
            if (previous.path->width == road.path->width && previous.line().points == road.line().points) {
                road.bead = previous.bead;
                road.segments = previous.segments;
                return;
            }
        }
    }

    template<class Visitor>
    bool any_overlapping(const Road &subject, Visitor &&visit) const
    {
        const auto from = std::lower_bound(prefix_max_x.begin(), prefix_max_x.end(), subject.bounds.min.x());
        for (auto it = roads.begin() + (from - prefix_max_x.begin()); it != roads.end(); ++it) {
            if (it->bounds.min.x() > subject.bounds.max.x())
                break;
            if (it->bounds.overlap(subject.bounds) && visit(*it))
                return true;
        }
        return false;
    }
};

static bool contains_bearing_window(const OrganicInterfaceBearingPlane::Footprint &bead, const BoundingBox &window)
{
    if (!window.defined || !bead.bounds.defined || !bead.bounds.contains(window))
        return false;
    // With no ring edge in the window, the center's nonzero winding
    // certifies the whole window, including any holes in the bead.
    const Point center = window.center();
    int winding = 0;
    const bool clear = bead.visit_window(window, 0, [&](size_t i) {
        const auto &index = bead.clipping_indexes[i];
        const Points &ring = bead.polygons[i].points;
        if (!index.visit_edges(ring, window, [](const Point &, const Point &) { return false; }))
            return false;
        if (!bead.polygon_bounds[i].contains(center))
            return true;
        BoundingBox ray(center, Point(bead.polygon_bounds[i].max.x(), center.y()));
        ray.defined = true;
        using Clipper2Lib::Point64;
        const Point64 probe(center.x(), center.y());
        return index.visit_edges(ring, ray, [&](const Point &a, const Point &b) {
            if ((a.y() <= center.y()) != (b.y() <= center.y())) {
                const int side = Clipper2Lib::CrossProductSign(Point64(a.x(), a.y()), Point64(b.x(), b.y()), probe);
                if (a.y() < b.y() && side > 0) ++winding;
                if (a.y() > b.y() && side < 0) --winding;
            }
            return true;
        });
    });
    return clear && winding != 0;
}

// Preserve the contact pattern and its original contour. A structural contact is
// a candidate for local reinforcement, not proof of sufficient printed overlap.
using TreeSupport3D::organic_bearing_fraction;
static constexpr double organic_bearing_guard_mm = 0.008;

struct OrganicLanding {
    const ExtrusionPath *carrier;
    size_t edge;
    float width;
    double start, end;
};

// Work on the actual fitted carrier centerlines. The farthest endpoint of a
// straight span bounds the whole span's distance to the selected carrier edge
// (a capsule is convex). Split at changes of carrier, never split the roof.
template<class Roads>
static void plan_organic_landing(const Polyline &gap, const Roads &carriers, double upper_width,
                                 std::vector<OrganicLanding> &loads)
{
    const double reach = scale_((0.5 - organic_bearing_fraction) * upper_width - organic_bearing_guard_mm);
    auto plan = [&](auto &&self, const Point &from, const Point &to) -> void {
        OrganicLanding best{};
        double min_growth = std::numeric_limits<double>::max();
        for (const auto *road : carriers) {
            const double half = 0.5 * scale_(road->path->width);
            const double limit = half + 0.5 * scale_(upper_width);
            BoundingBox box(from.cwiseMin(to), from.cwiseMax(to));
            box.defined = true;
            box = box.inflated(coord_t(std::ceil(limit)));
            if (!box.overlap(road->bounds))
                continue;
            const Points &points = road->line().points;
            road->edge_index().visit_edges(points, box, [&](const Point &a, const Point &b) {
                const Line edge(a, b);
                const double distance = std::sqrt(std::max(line_alg::distance_to_squared(edge, from),
                                                            line_alg::distance_to_squared(edge, to)));
                const double growth = distance - half - reach;
                if (growth < min_growth) {
                    min_growth = growth;
                    const Vec2d v = (b - a).cast<double>();
                    const double len = v.norm();
                    auto project = [&](const Point &p) {
                        return len > 0. ? std::clamp((p - a).cast<double>().dot(v) / len, 0., len) : 0.;
                    };
                    const double p = project(from), q = project(to);
                    best = {road->path, size_t(&a - points.data()), float(unscaled<double>(2. * (distance - reach))),
                            std::min(p, q), std::max(p, q)};
                }
                return true;
            }, false);
        }
        if (min_growth <= 0.)
            return;
        // Different edges may support opposite ends of a long gap. Subdivide
        // the demand until a single physical edge can carry the whole part.
        if (min_growth > scale_(organic_bearing_fraction * upper_width) &&
            (to - from).cast<double>().squaredNorm() > sqr(scale_(0.001))) {
            const Point mid = from + (to - from) / 2;
            if (mid != from && mid != to) {
                self(self, from, mid);
                self(self, mid, to);
                return;
            }
        }
        if (best.carrier)
            loads.emplace_back(best);
    };
    for (size_t i = 1; i < gap.size(); ++i)
        plan(plan, gap[i - 1], gap[i]);
}

using OrganicLandings = std::unordered_map<const ExtrusionPath *, std::vector<OrganicLanding>>;

// Plan in arclength, across command boundaries. A load on a tiny terminal
// edge must also change real extrusion on its neighbour. Conversely, a load
// at one end of a long straight road must not widen the whole road.
static void append_organic_carrier(ExtrusionPath &path, const OrganicLandings &loads, ExtrusionPaths &out)
{
    const auto entry = loads.find(&path);
    if (entry == loads.end()) {
        out.emplace_back(std::move(path));
        return;
    }

    const Polyline3 &original = path.polyline;
    const Polyline deposited = TreeSupport3D::organic_support_deposited_polyline(original);
    std::vector<double> position(deposited.size(), 0.);
    for (size_t i = 1; i < deposited.size(); ++i)
        position[i] = position[i - 1] + (deposited[i] - deposited[i - 1]).cast<double>().norm();
    const double length = position.back();
    if (length <= 0.) {
        out.emplace_back(std::move(path));
        return;
    }

    const double pad = scale_(path.width) / 10.;
    const size_t count = std::max<size_t>(1, size_t(std::ceil(length / (2. * pad))));
    const double pitch = length / double(count);
    auto cell = [&](double at) {
        return std::min(count - 1, size_t(std::max(0., at) / pitch));
    };
    std::vector<float> widths(count, path.width);
    for (const OrganicLanding &load : entry->second) {
        const size_t start = cell(position[load.edge] + load.start - pad);
        const size_t end = cell(position[load.edge] + load.end + pad);
        const float width = float(std::ceil(100. * load.width) * 0.01);
        for (size_t i = start; i <= end; ++i)
            widths[i] = std::max(widths[i], width);
    }

    // Keep one continuous extrusion. Flow changes stay on the source line
    // or circle and require neither a travel nor another seam.
    const double ratio = path.mm3_per_mm / Flow(path.width, path.height, -1.f).mm3_per_mm();
    Polyline3 piece;
    float current = 0.f;
    auto emit = [&] {
        auto &part = out.emplace_back(std::move(piece), path);
        part.width = current;
        part.mm3_per_mm = Flow(current, path.height, -1.f).mm3_per_mm() * ratio;
        piece = Polyline3();
    };
    auto append = [&](float width, const Point3 &from, const Point3 &to, const PathFittingData *arc) {
        if (current != width && !piece.points.empty())
            emit();
        current = width;
        if (piece.points.empty())
            piece.points.push_back(from);
        const size_t begin = piece.points.size() - 1;
        if (arc) {
            const bool complete = from == original.points[arc->start_point_index] && to == original.points[arc->end_point_index];
            if (complete)
                piece.points.insert(piece.points.end(), original.points.begin() + arc->start_point_index + 1,
                    original.points.begin() + arc->end_point_index + 1);
            else
                piece.points.push_back(to);
            auto &item = piece.fitting_result.emplace_back(*arc);
            if (!complete) {
                const ArcSegment &src = arc->arc_data;
                item.arc_data = ArcSegment(src.center, src.radius, from.to_point(), to.to_point(), src.direction);
            }
            item.start_point_index = begin;
            item.end_point_index = piece.size() - 1;
        } else {
            piece.points.push_back(to);
            if (!original.fitting_result.empty()) {
                if (piece.fitting_result.empty() || !piece.fitting_result.back().is_linear_move())
                    piece.fitting_result.push_back({begin, begin + 1, EMovePathType::Linear_move, {}});
                else
                    piece.fitting_result.back().end_point_index = begin + 1;
            }
        }
    };
    size_t edge = 0;
    auto move = [&](size_t first, size_t last, const PathFittingData *arc) {
        const Point3 &a = original.points[first], &b = original.points[last];
        const double start = position[edge];
        while (edge + 1 < position.size() && deposited[edge] != b.to_point())
            ++edge;
        const double end = position[edge];
        const size_t lo = cell(start), hi = cell(end);
        if (end - start <= 2. * pad || (arc && (!arc->arc_data.is_valid() || end - start <= 4. * pad))) {
            append(*std::max_element(widths.begin() + lo, widths.begin() + hi + 1), a, b, arc);
            return;
        }
        Point3 from = a;
        float width = widths[lo];
        for (size_t i = lo + 1; i <= hi; ++i) {
            if (width == widths[i])
                continue;
            const double at = pitch * i;
            if (at - start < pad || end - at < pad) {
                width = std::max(width, widths[i]);
                continue;
            }
            const double u = (at - start) / (end - start);
            Point3 split(a.x() + u * (b.x() - a.x()), a.y() + u * (b.y() - a.y()), double(a.z()));
            if (arc) {
                const ArcSegment &src = arc->arc_data;
                const Vec2d v = (a.to_point() - src.center).cast<double>();
                const double theta = u * src.angle_radians;
                const double c = std::cos(theta), s = std::sin(theta);
                split = Point3(src.center.x() + c * v.x() - s * v.y(),
                               src.center.y() + s * v.x() + c * v.y(), double(a.z()));
            }
            append(width, from, split, arc);
            width = widths[i];
            from = split;
        }
        append(width, from, b, arc);
    };
    if (original.fitting_result.empty()) {
        for (size_t i = 1; i < original.size(); ++i)
            move(i - 1, i, nullptr);
    } else {
        for (const auto &fit : original.fitting_result) {
            if (fit.path_type == EMovePathType::Linear_move) {
                for (size_t i = fit.start_point_index; i < fit.end_point_index; ++i)
                    move(i, i + 1, nullptr);
            } else {
                move(fit.start_point_index, fit.end_point_index, &fit);
            }
        }
    }
    if (!piece.points.empty())
        emit();
}

static void apply_organic_landings(ExtrusionEntitiesPtr &entities, const OrganicLandings &loads,
                                   std::unordered_set<const ExtrusionPath *> &widened)
{
    for (ExtrusionEntity *&entity : entities) {
        if (auto *group = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
            apply_organic_landings(group->entities, loads, widened);
        } else if (auto *path = dynamic_cast<ExtrusionPath *>(entity)) {
            if (!loads.count(path))
                continue;
            auto chain = std::make_unique<ExtrusionMultiPath>();
            if (!path->can_reverse())
                chain->set_reverse();
            append_organic_carrier(*path, loads, chain->paths);
            if (chain->paths.size() == 1) {
                path->width = chain->paths.front().width;
                path->mm3_per_mm = chain->paths.front().mm3_per_mm;
                widened.insert(path);
            } else {
                for (const auto &part : chain->paths)
                    if (part.width > path->width)
                        widened.insert(&part);
                delete entity;
                entity = chain.release();
            }
        } else {
            auto modify = [&](ExtrusionPaths &paths) {
                if (std::none_of(paths.begin(), paths.end(), [&](auto &p) { return loads.count(&p); }))
                    return;
                ExtrusionPaths adjusted;
                std::vector<size_t> reinforced;
                for (auto &path : paths) {
                    const float original = path.width;
                    const size_t first = adjusted.size();
                    append_organic_carrier(path, loads, adjusted);
                    for (size_t i = first; i < adjusted.size(); ++i)
                        if (adjusted[i].width > original)
                            reinforced.push_back(i);
                }
                paths.swap(adjusted);
                for (size_t i : reinforced)
                    widened.insert(&paths[i]);
            };
            if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(entity))
                modify(multi->paths);
            else if (auto *loop = dynamic_cast<ExtrusionLoop *>(entity))
                modify(loop->paths);
        }
    }
}



// Reserve the contact strokes before routing the nearby trunk wall. Only
// evaluate neighbours of a widened bead, and keep sub-tolerance touches
// out of the routing problem. Adjacent flow changes share the same vertex.
static void route_organic_landings(SupportLayerPtrs &layers, size_t first, size_t last,
    const std::vector<std::unordered_set<const ExtrusionPath *>> &widened, double z,
    const std::vector<std::pair<double, const ExtrusionPath *>> &roofs, double tolerance)
{
    using Plane = OrganicInterfaceBearingPlane;
    using Road = Plane::Road;
    using Intervals = TreeSupport3D::OrganicSupportRoadIntervals;
    Plane floor{z};
    std::unordered_set<const ExtrusionPath *> raised;
    for (size_t i = first; i < last; ++i)
        raised.insert(widened[i].begin(), widened[i].end());
    if (raised.empty())
        return;
    for (size_t i = first; i < last; ++i)
        floor.add(layers[i]->support_fills);
    floor.index();
    auto face = [](const Road &r) { return r.path->role() == erSupportMaterialInterface; };
    auto radius = [](const Road &r) { return 0.5 * scale_(r.path->width); };
    auto ensure_index = [](const Road &r) {
        if (!r.segments && r.line().size() >= 128)
            r.segments = std::make_shared<const Plane::EdgeIndex>(r.line().points);
    };
    std::unordered_set<const Road *> touch;
    for (Road &r : floor.roads) {
        if (!raised.count(r.path))
            continue;
        ensure_index(r);
        floor.any_overlapping(r, [&](const Road &other) {
            if (face(r) == face(other))
                return false;
            ensure_index(other);
            const std::array<Intervals::DepositedRoad, 1> near{{
                {other.line().points, other.edge_index(), other.bounds, radius(r) + radius(other) + scale_(0.002)}}};
            const auto part = Intervals::clip_to_deposited_roads(r.line(), near);
            if (!part || !part->empty()) {
                touch.insert(&r);
                touch.insert(&other);
            }
            return false;
        });
    }
    if (touch.empty())
        return;
    Polygons contacts, trunks;
    for (const Road &r : floor.roads)
        if (touch.count(&r))
            append(face(r) ? contacts : trunks, r.bead_polygons(r.path->width));
    std::vector<BoundingBox> windows;
    const Polygons shared = intersection(trunks, contacts);
    // A group of individually small intersections can exceed the total
    // clearance budget on a single contact plane.
    if (area(shared) > 0.7 * TreeSupport3D::organic_support_overlap_area_mm2 * sqr(scale_(1.)))
        for (const Polygon &p : shared)
            if (p.area() > 0.)
                windows.emplace_back(get_extents(p));
    if (windows.empty())
        return;

    const double pad = scale_(organic_bearing_guard_mm);
    auto nearby = [&](const BoundingBox &box) {
        return std::any_of(windows.begin(), windows.end(), [&](const BoundingBox &window) { return box.overlap(window); });
    };
    std::unordered_map<Point, double, PointHash> junction;
    for (const Road &r : floor.roads)
        if (!face(r) && nearby(r.bounds))
            for (const Point &p : {r.line().points.front(), r.line().points.back()})
                junction[p] = std::max(junction[p], radius(r));
    struct Route {
        Road *body;
        Points original;
        Polyline proposed;
    };
    std::vector<Route> routes;
    for (Road &r : floor.roads) {
        if (face(r))
            continue;
        const double half = radius(r);
        if (!nearby(r.bounds.inflated(coord_t(half))))
            continue;
        Road query(*r.path);
        query.bounds = r.bounds.inflated(coord_t(half));
        std::vector<const Road *> obstacles;
        floor.any_overlapping(query, [&](const Road &other) {
            if (face(other)) {
                ensure_index(other);
                obstacles.push_back(&other);
            }
            return false;
        });
        if (obstacles.empty())
            continue;
        auto place = [&](const Point &p) {
            const auto joint = junction.find(p);
            const double size = joint == junction.end() ? half : std::max(half, joint->second);
            BoundingBox window(p, p);
            window.defined = true;
            window.offset(coord_t(size + pad));
            if (!nearby(window))
                return p;
            double shift = 0.;
            Vec2d direction = Vec2d::Zero();
            for (const Road *o : obstacles) {
                if (!window.overlap(o->bounds))
                    continue;
                const double radius_sum = size + radius(*o);
                const auto region = window.inflated(coord_t(radius(*o)));
                o->edge_index().visit_edges(o->line().points, region, [&](const Point &a, const Point &b) {
                    const Vec2d u = (p - a).cast<double>(), v = (b - a).cast<double>();
                    const Vec2d normal = u - v * std::clamp(u.dot(v) / std::max(1., v.squaredNorm()), 0., 1.);
                    const double distance = normal.norm();
                    const double delta = radius_sum + pad - distance;
                    if (delta > shift && distance > 0.5 * radius_sum) {
                        shift = delta;
                        direction = normal / distance;
                    }
                    return true;
                }, false);
            }
            return Point(coord_t(std::llround(p.x() + direction.x() * shift)),
                         coord_t(std::llround(p.y() + direction.y() * shift)));
        };
        Route route{&r};
        bool moved = false;
        auto add = [&](const Point &p) {
            const Point q = place(p);
            moved |= p != q;
            route.original.push_back(p);
            route.proposed.points.push_back(q);
        };
        const Points &line = r.line().points;
        add(line.front());
        for (size_t i = 1; i < line.size(); ++i) {
            const Point &a = line[i - 1], &b = line[i];
            const Vec2d v = (b - a).cast<double>();
            BoundingBox edge_box(a.cwiseMin(b), a.cwiseMax(b));
            edge_box.defined = true;
            if (nearby(edge_box.inflated(coord_t(half + pad)))) {
                const size_t count = size_t(std::ceil(v.norm() / (0.25 * half)));
                for (size_t k = 1; k < count; ++k) {
                    const double t = double(k) / double(count);
                    add(Point(coord_t(std::llround(a.x() + t * v.x())), coord_t(std::llround(a.y() + t * v.y()))));
                }
            }
            add(b);
        }
        if (moved)
            routes.emplace_back(std::move(route));
    }
    if (routes.empty())
        return;

    // An upper contact can pin a short section of a wall. Resolve those
    // constraints against the proposed centreline before accepting its bend.
    for (Route &route : routes) {
        route.body->centerline = std::move(route.proposed);
        route.body->segments.reset();
        ensure_index(*route.body);
    }
    const auto begin = std::lower_bound(roofs.begin(), roofs.end(), z - tolerance,
        [](const auto &entry, double bottom) { return entry.first < bottom; });
    std::vector<BoundingBox> fixed;
    for (auto roof = begin; roof != roofs.end() && roof->first <= z + tolerance; ++roof) {
        const Road upper(*roof->second);
        if (!nearby(upper.bounds.inflated(coord_t(2 * radius(upper)))))
            continue;
        std::vector<Intervals::DepositedRoad> providers;
        const double reach = (1. - 2. * organic_bearing_fraction) * radius(upper) - 0.5 * pad;
        floor.any_overlapping(upper, [&](const Road &other) {
            ensure_index(other);
            providers.push_back({other.line().points, other.edge_index(), other.bounds, radius(other) + reach});
            return false;
        });
        if (auto gaps = Intervals::clip_to_deposited_roads(upper.line(), providers, true))
            for (const Polyline &gap : *gaps)
                fixed.emplace_back(get_extents(gap.points).inflated(coord_t(2.5 * radius(upper))));
    }
    for (Route &route : routes) {
        Points &line = route.body->centerline->points;
        for (size_t i = 0; i < line.size(); ++i)
            if (std::any_of(fixed.begin(), fixed.end(), [&](const BoundingBox &box) { return box.contains(route.original[i]); }))
                line[i] = route.original[i];
        if (line == route.original)
            continue;
        Polyline &bent = *route.body->centerline;
        bent.remove_duplicate_points();
        if (bent.is_valid())
            const_cast<ExtrusionPath *>(route.body->path)->polyline = Polyline3(bent);
    }
}

static double organic_interface_bearing_reach(const ExtrusionPath &path)
{
    // Leave a contact margin after arc approximation and machine-coordinate
    // rounding. A tangent bead is insufficient to bear an interface road.
    return scale_(0.5 * path.width - std::min(0.025, 0.125 * path.width));
}


// A stroke may be the only foundation of a different branch at its edge.
// Keep that plane in the independent-height schedule even when a matching
// copy of the wall exists directly above. Key by the original seam because
// fitting a landing may replace the extrusion object.
using OrganicTakeoff = std::tuple<coord_t, coord_t, coord_t>;
struct OrganicJunctions {
    std::set<OrganicTakeoff> edges;
    std::map<OrganicTakeoff, std::vector<OrganicTakeoff>> children;
    std::set<OrganicTakeoff> contacts;
};
static auto organic_junction(double z, const ExtrusionPath &path)
{
    const Point p = path.first_point();
    return std::make_tuple(scaled<coord_t>(z), p.x(), p.y());
}

// Plan trunks after contact generation. First schedule complete sections,
// then schedule the common walls between adjacent, rooted takeoffs.
// A landing on a remote branch must not force a thin pass across the plate.
static void combine_organic_trunk_paths(SupportLayerPtrs &layers, const std::vector<Polygons> &contacts,
    const SupportParameters &params, const OrganicJunctions &junctions,
    const SlicingParameters &sp, bool high_precision)
{
    using Tree = AABBTreeIndirect::Tree<2, coord_t>;
    constexpr size_t none = size_t(-1);
    struct Island {
        BoundingBox bounds;
        bool eligible = true;
        std::vector<size_t> entities;
        std::vector<ExtrusionPath *> paths;
        size_t plane = 0, index = 0;
        Island *below = nullptr, *above = nullptr;
        bool fork = false;
        double output_z = 0;
        bool fixed_outline = false;
        bool bearing_plane = false;
        std::vector<double> edge_limits;
    };
    struct Plane {
        std::vector<Island> islands;
        Tree tree;
    };

    const Flow &flow = params.support_material_flow;
    const double max_height = std::min<double>(sp.max_suport_layer_height, flow.width());
    const double min_height = sp.min_layer_height;
    PrintObject &object = *layers.front()->object();
    const auto emitted_z = [high_precision](double z) { return GCodeFormatter::quantize_xyz(z, high_precision); };
    const auto fits = [&](double lo, double hi) {
        const double dz = emitted_z(hi) - emitted_z(lo);
        return hi - lo <= max_height + EPSILON && dz <= max_height + EPSILON &&
               hi - lo >= min_height - EPSILON && dz >= min_height - EPSILON;
    };
    const auto visit = [](const Tree &tree, const BoundingBox &bounds, auto fn) {
        if (tree.empty())
            return;
        const Tree::BoundingBox window(bounds.min, bounds.max);
        AABBTreeIndirect::traverse(tree,
            [&](const Tree::Node &node) { return node.bbox.intersects(window); },
            [&](const Tree::Node &node) { return fn(node.idx); });
    };
    // A long curved contact can enclose hundreds of unrelated trunks in
    // its bounding box. Only its swept segments can constrain a trunk.
    // Reserve at least one quarter of the nominal width on a straight
    // sloping wall. Nearby geometry can only tighten this bound.
    const double max_shift = 0.75 * flow.scaled_width();
    // A neighbour on one side restricts only outward motion on that
    // side. Limit each edge by the available free space. Neighbouring
    // trunks share a gap equally; the model and contact roads never move.
    const auto constrain_edge = [&](Island &part, const Polygon &poly, const Point &a, const Point &b,
                                     double margin, double share) {
        const Line edge(a, b);
        const BoundingBox range(a.cwiseMin(b), a.cwiseMax(b));
        const double cutoff = margin + max_shift / share;
        const BoundingBox window = range.inflated(coord_t(std::ceil(cutoff)));
        Point last = poly.points.back();
        bool touching = false;
        for (size_t k = 0; k < poly.points.size(); ++k) {
            const Point &p = poly.points[k];
            if (window.overlap(BoundingBox(last.cwiseMin(p), last.cwiseMax(p)))) {
                Point hit;
                const double d2 = edge.intersection(Line(last, p), &hit) ? 0. :
                    std::min({edge.distance_to_squared(last), edge.distance_to_squared(p),
                        Line::distance_to_squared(a, last, p), Line::distance_to_squared(b, last, p)});
                if (d2 < sqr(cutoff)) {
                    if (part.edge_limits.empty())
                        part.edge_limits.assign(poly.points.size(), max_shift);
                    double &limit = part.edge_limits[k];
                    limit = std::min(limit, std::max(0., (std::sqrt(d2) - margin) * share));
                    touching |= d2 <= sqr(margin);
                }
            }
            last = p;
        }
        return touching;
    };
    const size_t count = layers.size();
    std::vector<Plane> planes(count);
    tbb::parallel_for(size_t(1), count, [&](size_t i) {
        if (object.print()->canceled())
            throw CanceledException();
        SupportLayer &layer = *layers[i];
        auto &entities = layer.support_fills.entities;
        Plane &plane = planes[i];
        auto &current = plane.islands;
        current.resize(layer.support_islands.size());
        std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
        boxes.reserve(current.size());
        for (size_t j = 0; j < current.size(); ++j) {
            current[j].bounds = get_extents(layer.support_islands[j]);
            current[j].plane = i;
            current[j].index = j;
            current[j].output_z = layer.print_z;
            boxes.emplace_back(j, current[j].bounds);
        }
        if (!boxes.empty())
            plane.tree.build_modify_input(boxes);
        for (size_t j = 0; j < entities.size(); ++j) {
            BoundingBox bounds;
            bool eligible = true;
            boost::container::small_vector<ExtrusionPath *, 4> paths;
            for_each_extrusion_path(*entities[j], [&](const ExtrusionPath &path) {
                bounds.merge(support_path_bounds(path));
                if (path.role() != erSupportMaterial || path.z_contoured || path.width != flow.width() ||
                    path.height <= 0 || path.height > max_height + EPSILON ||
                    std::abs(path.mm3_per_mm - flow.with_height(path.height).mm3_per_mm()) > EPSILON)
                    eligible = false;
                paths.push_back(&const_cast<ExtrusionPath &>(path));
            });
            if (!bounds.defined || paths.empty())
                continue;
            // Diagonal neighbors often have overlapping bounds. Resolve the
            // owner against the actual island, including its holes. A group
            // straddling two islands or containing a landing stays untouched.
            size_t owner = current.size();
            if (eligible) {
                visit(plane.tree, bounds, [&](size_t k) {
                    if (!current[k].bounds.inflated(flow.scaled_width()).contains(bounds))
                        return true;
                    const ExPolygon &region = layer.support_islands[k];
                    for (const ExtrusionPath *path : paths)
                        if (!region.contains(path->first_point()) || !region.contains(path->last_point()))
                            return true;
                    if (owner != current.size()) {
                        owner = current.size();
                        return false;
                    }
                    owner = k;
                    return true;
                });
            }
            if (owner == current.size()) {
                for (const ExtrusionPath *path : paths) {
                    const Polyline line = TreeSupport3D::organic_support_deposited_polyline(path->polyline);
                    const double radius = 0.5 * scale_(path->width) + SCALED_EPSILON;
                    for (size_t r = 1; r < line.points.size(); ++r) {
                        const Point &a = line.points[r - 1], &b = line.points[r];
                        const BoundingBox edge(a.cwiseMin(b), a.cwiseMax(b));
                        visit(plane.tree, edge.inflated(coord_t(radius + max_shift)), [&](size_t k) {
                            Island &part = current[k];
                            if (!part.eligible)
                                return true;
                            const Polygon &poly = layer.support_islands[k].contour;
                            if (constrain_edge(part, poly, a, b, radius, 1.) || poly.contains(a)) {
                                if (path->role() == erSupportMaterialInterface)
                                    part.fixed_outline = true;
                                else
                                    part.eligible = false;
                            }
                            return true;
                        });
                    }
                }
            } else {
                Island &island = current[owner];
                // Keep the bearing plane, while allowing the repeated walls
                // above and below this junction to share the remaining height.
                for (const ExtrusionPath *path : paths)
                    if (junctions.edges.count(organic_junction(emitted_z(layer.print_z), *path)))
                        island.bearing_plane = true;
                for (const ExtrusionPath *path : paths)
                    if (std::abs(path->height - (island.paths.empty() ? paths.front() : island.paths.front())->height) > EPSILON)
                        island.eligible = false;
                island.entities.push_back(j);
                island.paths.insert(island.paths.end(), paths.begin(), paths.end());
            }
        }

        // Only move isolated trunk interiors. Preserve the original model
        // clearance and the contact slabs above and below model surfaces.
        const auto &model = object.layers();
        const double zmin = layer.print_z - max_height - sp.gap_object_support;
        const double zmax = layer.print_z + sp.gap_support_object;
        auto first = std::lower_bound(model.begin(), model.end(), zmin,
            [](const Layer *l, double z) { return l->print_z < z; });
        // Limit displacement by the true separation of adjacent boundaries.
        // Both neighbouring trunks may move, so each can use at most half.
        const auto constrain = [&](const Polygon &poly, double margin, double factor, size_t owner) {
            Point last = poly.points.back();
            for (const Point &p : poly.points) {
                const BoundingBox edge(last.cwiseMin(p), last.cwiseMax(p));
                visit(plane.tree, edge.inflated(coord_t(margin + max_shift / factor)), [&](size_t j) {
                    Island &part = current[j];
                    if (owner != j && part.eligible && !part.fixed_outline)
                        constrain_edge(part, layer.support_islands[j].contour, last, p, margin, factor);
                    return true;
                });
                last = p;
            }
        };
        for (size_t j = 0; j < current.size(); ++j) {
            Island &part = current[j];
            if (part.paths.empty())
                part.eligible = false;
            if (!layer.support_islands[j].holes.empty())
                part.fixed_outline = true;
            constrain(layer.support_islands[j].contour, scale_(0.02), 0.5, j);
        }
        for (auto it = first; it != model.end() && (*it)->bottom_z() <= zmax; ++it) {
            const Layer &slice = **it;
            for (size_t k = 0; k < slice.lslices.size(); ++k) {
                const ExPolygon &region = slice.lslices[k];
                const auto bounds = k < slice.lslices_bboxes.size() ? slice.lslices_bboxes[k] : get_extents(region);
                visit(plane.tree, bounds, [&](size_t j) {
                    Island &part = current[j];
                    if (part.eligible && region.contains(layer.support_islands[j].contour.points.front()))
                        part.eligible = false;
                    return true;
                });
                const double margin = scale_(params.gap_xy + 0.02);
                constrain(region.contour, margin, 1., none);
                for (const Polygon &hole : region.holes)
                    constrain(hole, margin, 1., none);
            }
        }
    });

    // The box selects possible neighbours only. Check both boundaries,
    // including long edges, before replacing a cross-section by another.
    const auto within = [&](const Polygon &a, const Polygon &b, const Island *base) {
        const auto close = [&](const Point &p) {
            Point last = b.points.back();
            const bool restricted = base && !base->edge_limits.empty();
            double best = sqr(max_shift) + 1.;
            size_t edge = 0;
            for (size_t k = 0; k < b.points.size(); ++k) {
                const Point &q = b.points[k];
                const double d2 = Line::distance_to_squared(p, last, q);
                if (d2 < best) {
                    if (!restricted && d2 <= sqr(max_shift))
                        return true;
                    best = d2;
                    edge = k;
                }
                last = q;
            }
            return restricted && best <= sqr(max_shift) &&
                (best <= sqr(base->edge_limits[edge]) || b.contains(p));
        };
        Point last = a.points.back();
        for (const Point &p : a.points) {
            if (!close(p))
                return false;
            const Vec2d d = (p - last).cast<double>();
            const int steps = int(std::ceil(d.norm() / max_shift));
            for (int j = 1; j < steps; ++j)
                if (!close(last + (d * (double(j) / steps)).cast<coord_t>()))
                    return false;
            last = p;
        }
        return true;
    };
    const auto matches = [&](size_t i, size_t j, size_t k, size_t l) {
        const BoundingBox &a = planes[i].islands[j].bounds, &b = planes[k].islands[l].bounds;
        const Island &base = planes[i].islands[j];
        const double limit = base.fixed_outline ? 0. : max_shift;
        if (!a.inflated(coord_t(limit)).contains(b) || !b.inflated(coord_t(limit)).contains(a))
            return false;
        const ExPolygon &pa = layers[i]->support_islands[j];
        const ExPolygon &pb = layers[k]->support_islands[l];
        if (!pa.holes.empty() || !pb.holes.empty() || base.fixed_outline)
            return pa == pb;
        return pa.contour == pb.contour || (within(pa.contour, pb.contour, nullptr) && within(pb.contour, pa.contour, &base));
    };
    // Contacts elsewhere can insert one or more planes inside this slab.
    // Use the physical bottom of this branch, not the preceding array slot.
    tbb::parallel_for(size_t(2), count, [&](size_t i) {
        for (Island &part : planes[i].islands) {
            if (!part.eligible)
                continue;
            const double bottom = layers[i]->print_z - part.paths.front()->height;
            size_t lower = i - 1;
            while (lower > 0 && layers[lower]->print_z > bottom + EPSILON)
                --lower;
            if (lower == 0 || std::abs(layers[lower]->print_z - bottom) > EPSILON)
                continue;
            Plane &below = planes[lower];
            visit(below.tree, part.bounds, [&](size_t k) {
                if (below.islands[k].eligible && matches(lower, k, i, part.index)) {
                    if (part.below) {
                        part.below = nullptr;
                        return false;
                    }
                    part.below = &below.islands[k];
                }
                return true;
            });
        }
    });
    // Each lower island must have a unique continuation, including when
    // its children have different independent heights.
    for (Plane &plane : planes)
        for (Island &part : plane.islands)
            if (Island *parent = part.below) {
                if (parent->fork || parent->above) {
                    parent->fork = true;
                    if (parent->above)
                        parent->above->below = nullptr;
                    parent->above = part.below = nullptr;
                } else
                    parent->above = &part;
            }

    // Coincident shells can enclose different bearing infill. Never sink a
    // new internal line into the preceding slab just because the wall matches.
    const auto repeated_roads = [&](const Island &a, const Island &b) {
        if (a.paths.size() != b.paths.size())
            return false;
        const double tolerance = sqr(0.1 * flow.scaled_width());
        for (size_t j = 0; j < a.paths.size(); ++j) {
            const ExtrusionPath &left = *a.paths[j], &right = *b.paths[j];
            const auto same = [&](Point begin, Point end) {
                return (left.first_point() - begin).cast<double>().squaredNorm() <= tolerance &&
                       (left.last_point() - end).cast<double>().squaredNorm() <= tolerance;
            };
            if (!same(right.first_point(), right.last_point()) && !same(right.last_point(), right.first_point()))
                return false;
        }
        return true;
    };

    // A remote landing can split the global layer list inside a single
    // physical slab. Reuse all existing planes within that slab and share
    // the same maximal-pitch grid across branches, including on both sides
    // of unrelated landings. Never add a second plane at the same emitted Z.
    std::vector<double> levels;
    levels.reserve(count * 2);
    const double origin = layers.front()->print_z;
    for (size_t i = 1; i < count; ++i) {
        const double lo = layers[i - 1]->print_z, hi = layers[i]->print_z;
        // When one object layer is too thin and two exceed the limit,
        // the half-pitch boundaries let three regular layers use two equal
        // support passes, regardless of the phase of the maximal grid.
        const double grid = origin + std::floor((hi - origin) / max_height) * max_height;
        double half = grid;
        if (sp.layer_height > 0 && sp.layer_height * 1.5 <= max_height + EPSILON &&
            sp.layer_height * 2 > max_height + EPSILON)
            half = origin + (std::floor((hi - origin) / sp.layer_height - 0.5) + 0.5) * sp.layer_height;
        for (double z : {std::min(grid, half), std::max(grid, half)})
            if (z > lo + EPSILON && z < hi - EPSILON && emitted_z(z) > emitted_z(lo) &&
                emitted_z(z) < emitted_z(hi) && (levels.empty() || emitted_z(z) > emitted_z(levels.back())))
                levels.push_back(z);
        levels.push_back(hi);
    }

    // Shortest path along each run. Keep the first footprint and the
    // final plane. Prefer the original heights in a tie.
    struct Step {
        size_t row;
        double z;
        size_t cost = size_t(-1);
        size_t prev = size_t(-1);
        bool keep_first = false;
    };
    tbb::parallel_for(size_t(1), count, [&](size_t start) {
        if (object.print()->canceled())
            throw CanceledException();
        std::vector<Island *> run;
        std::vector<Step> steps;
        for (size_t j = 0; j < planes[start].islands.size(); ++j) {
            Island &first = planes[start].islands[j];
            if (first.below || !first.above)
                continue;
            run.clear();
            for (Island *node = &first; node; node = node->above)
                run.push_back(node);
            // A repeated footprint can also include the first slab: the
            // bottom contact then sees the exact same contour at the same Z.
            size_t repeat = 0;
            while (repeat + 1 < run.size()) {
                const Island &next = *run[repeat + 1];
                if (!(layers[start]->support_islands[j] == layers[next.plane]->support_islands[next.index]) ||
                    !repeated_roads(first, next))
                    break;
                ++repeat;
            }
            if (repeat == 0 && run.size() < 3)
                continue;
            // At a change of slope a new run need not start with a thin
            // pass. Its *original* first wall can continue up into the next
            // slab when that slab is clear in the reverse direction too.
            // Never extend a contact, fork, hole or internal bearing stroke.
            const Island &second = *run[1];
            const auto plain_wall = [](const Island &island) {
                return !island.fixed_outline && !island.fork && island.paths.size() == 1 &&
                       dynamic_cast<const TreeSupport3D::OrganicSupportWallPath *>(island.paths.front()) != nullptr;
            };
            const bool extend_first = !repeat && plain_wall(first) && plain_wall(second) &&
                matches(second.plane, second.index, start, j);
            const bool virtual_start = repeat || extend_first;
            steps.clear();
            const double first_z = layers[start]->print_z;
            const size_t pass_cost = 3 * run.size();
            if (virtual_start)
                steps.push_back({none, first_z - first.paths.front()->height, 0});
            steps.push_back({0, first_z, virtual_start ? pass_cost : 0, virtual_start ? 0 : none});
            for (size_t row = 1; row < run.size(); ++row) {
                const size_t i = run[row]->plane;
                const double z = layers[i]->print_z;
                const auto append = [&](double to) {
                    Step step{row, to};
                    // Among equal pass counts, prefer the original height
                    // and then the shared maximal-pitch grid. This avoids
                    // visiting an extra plane for one distant branch.
                    const double grid_index = (to - origin) / max_height;
                    const size_t penalty = to == z ? 0 : std::abs(grid_index - std::round(grid_index)) < EPSILON ? 1 : 2;
                    for (size_t p = steps.size(); p-- > 0;) {
                        const Step &from = steps[p];
                        if (to - from.z > max_height + EPSILON)
                            break;
                        if (from.row == row || from.cost == none || !fits(from.z, to))
                            continue;
                        const size_t begin = from.row == none ? 0 : from.row + 1;
                        if (std::any_of(run.begin() + begin, run.begin() + row, [](const Island *s) { return s->bearing_plane; }))
                            break;
                        const size_t cost = from.cost + pass_cost + penalty;
                        if (cost >= step.cost)
                            continue;
                        const bool keep_first = from.row == none && extend_first && row == 1;
                        bool ok = from.row != none || row <= repeat || keep_first;
                        if (from.keep_first)
                            ok = matches(start, j, i, run[row]->index);
                        for (size_t r = from.row == none ? 0 : from.row; r + 1 < row && ok; ++r) {
                            ok = matches(run[r]->plane, run[r]->index, i, run[row]->index);
                            if (ok && run[r]->fixed_outline)
                                ok = repeated_roads(*run[r], *run[row]);
                        }
                        if (ok) {
                            step.cost = cost;
                            step.prev = p;
                            step.keep_first = keep_first;
                        }
                    }
                    steps.push_back(step);
                };
                if (row + 1 < run.size() && !run[row]->bearing_plane) {
                    const double lo = layers[run[row - 1]->plane]->print_z;
                    auto mid = std::upper_bound(levels.begin(), levels.end(), lo + EPSILON);
                    for (; mid != levels.end() && *mid < z - EPSILON; ++mid)
                        append(*mid);
                }
                append(z);
            }
            if (steps.back().cost >= (run.size() - (virtual_start ? 0 : 1)) * pass_cost)
                continue;
            for (size_t p = steps.size() - 1; p != 0;) {
                const Step &step = steps[p], &from = steps[step.prev];
                if (step.row == 0)
                    break;
                Island &part = step.keep_first ? first : *run[step.row];
                part.output_z = step.z;
                const Flow combined = flow.with_height(float(step.z - from.z));
                for (ExtrusionPath *path : part.paths) {
                    path->height = combined.height();
                    path->mm3_per_mm = combined.mm3_per_mm();
                }
                if (step.keep_first)
                    run[step.row]->output_z = 0;
                else
                    for (size_t r = from.row + 1; r < step.row; ++r)
                        run[r]->output_z = 0;
                p = step.prev;
            }
        }
    });

    // Check exact path identity before considering alternate arc fits.
    const auto same_wall = [](const ExtrusionPath &a, const ExtrusionPath &b) {
        const auto &arcs = a.polyline.fitting_result, &other = b.polyline.fitting_result;
        if (a.polyline.points != b.polyline.points || arcs.size() != other.size())
            return false;
        for (size_t k = 0; k < arcs.size(); ++k) {
            const auto &x = arcs[k], &y = other[k];
            if (x.start_point_index != y.start_point_index || x.end_point_index != y.end_point_index ||
                x.path_type != y.path_type || (x.path_type != EMovePathType::Linear_move &&
                    x.arc_data.center != y.arc_data.center))
                return false;
        }
        return true;
    };
    // A fixed outline can have a different rectilinear phase on each
    // side of a fork. Only test children that actually used this wall.
    // A retained internal stroke may carry that child even midway along a
    // long segment, far from either endpoint.
    const auto supported_fill = [&](const Island &upper, const Island &lower, const ExtrusionPath &wall) {
        const auto key = organic_junction(emitted_z(layers[lower.plane]->print_z), wall);
        const auto load = junctions.children.find(key);
        if (load == junctions.children.end())
            return false;
        const auto &base = layers[lower.plane]->support_fills.entities;
        const auto &top = layers[upper.plane]->support_fills.entities;
        using Intervals = TreeSupport3D::OrganicSupportRoadIntervals;
        using Road = OrganicInterfaceBearingPlane::Road;
        std::vector<Road> infill;
        infill.reserve(lower.entities.size());
        for (size_t idx : lower.entities) {
            const auto *path = dynamic_cast<const ExtrusionPath *>(base[idx]);
            if (path && !dynamic_cast<const TreeSupport3D::OrganicSupportWallPath *>(path))
                infill.emplace_back(*path);
        }
        if (infill.empty())
            return false;
        for (const auto &child : load->second) {
            const ExtrusionPath *fill = nullptr;
            for (size_t idx : upper.entities) {
                const auto *other = dynamic_cast<const ExtrusionPath *>(top[idx]);
                if (other && !dynamic_cast<const TreeSupport3D::OrganicSupportWallPath *>(other) &&
                    organic_junction(emitted_z(layers[upper.plane]->print_z), *other) == child) {
                    if (fill)
                        return false;
                    fill = other;
                }
            }
            if (!fill || std::abs(layers[upper.plane]->print_z - fill->height - layers[lower.plane]->print_z) > EPSILON)
                return false;
            const BoundingBox window = support_path_bounds(*fill);
            const Polyline line = TreeSupport3D::organic_support_deposited_polyline(fill->polyline);
            boost::container::small_vector<Intervals::DepositedRoad, 8> roads;
            for (const Road &road : infill)
                if (road.bounds.overlap(window))
                    roads.push_back({road.line().points, road.edge_index(), road.bounds, 0.75 * flow.scaled_width()});
            if (roads.empty())
                return false;
            const auto bearing = Intervals::clip_to_deposited_roads(line, roads);
            if (bearing && std::none_of(bearing->begin(), bearing->end(),
                    [&](const Polyline &part) { return part.length() >= 0.25 * flow.scaled_width(); }))
                return false;
        }
        return true;
    };
    // At a fork, schedule repeated strokes independently. Matching an
    // internal line does not imply the whole island can change height.
    struct BranchStroke {
        Island *owner;
        size_t entity;
        ExtrusionPath *path;
        double top;
        bool pinned;
        bool side_load;
        bool is_wall;
    };
    // Process ribs before walls. A subsequent wall load may only use
    // a stroke that survived the independent rib schedule.
    using Column = std::vector<BranchStroke>;
    std::map<std::tuple<bool, coord_t, coord_t>, Column> columns;
    // The seam may move around the same wall. Index the original physical
    // section too, without rounding its bottom to a G-code coordinate.
    std::unordered_map<const ExtrusionEntity *, Column *> shell_columns;
    for (size_t i = 1; i < count; ++i) {
        if (object.print()->canceled())
            throw CanceledException();
        SupportLayer &layer = *layers[i];
        auto &source = layer.support_fills.entities;
        for (Island &part : planes[i].islands) {
            if (part.output_z != layer.print_z)
                continue;
            for (size_t idx : part.entities) {
                auto *stroke = dynamic_cast<ExtrusionPath *>(source[idx]);
                if (!stroke)
                    continue;
                const bool is_wall = dynamic_cast<TreeSupport3D::OrganicSupportWallPath *>(stroke) != nullptr;
                if (!is_wall && (!part.eligible || stroke->height >= max_height - min_height + EPSILON))
                    continue;
                const Point start = stroke->first_point(), end = stroke->last_point();
                const auto key = organic_junction(emitted_z(layer.print_z), *stroke);
                const Point anchor = is_wall || start.x() < end.x() || (start.x() == end.x() && start.y() <= end.y()) ? start : end;
                Column *column = &columns[{is_wall, anchor.x(), anchor.y()}];
                if (is_wall) {
                    const double bottom = layer.print_z - stroke->height;
                    if (column->empty() || column->back().top < bottom - EPSILON) {
                        size_t lower = i - 1;
                        while (lower && layers[lower]->print_z > bottom + EPSILON)
                            --lower;
                        if (lower && std::abs(layers[lower]->print_z - bottom) <= EPSILON) {
                            const BoundingBox box = support_path_bounds(*stroke);
                            const coord_t tolerance = flow.scaled_width() / 5;
                            double best = std::numeric_limits<double>::max();
                            visit(planes[lower].tree, box, [&](size_t k) {
                                for (size_t slot : planes[lower].islands[k].entities) {
                                    auto it = shell_columns.find(layers[lower]->support_fills.entities[slot]);
                                    if (it == shell_columns.end())
                                        continue;
                                    const BranchStroke &prev = it->second->back();
                                    if (prev.owner->plane != lower || prev.pinned)
                                        continue;
                                    const BoundingBox other = support_path_bounds(*prev.path);
                                    if (!other.inflated(tolerance).contains(box) || !box.inflated(tolerance).contains(other))
                                        continue;
                                    const double error = (other.min - box.min).cast<double>().squaredNorm() +
                                                         (other.max - box.max).cast<double>().squaredNorm();
                                    if (error < best) {
                                        best = error;
                                        column = it->second;
                                    }
                                }
                                return true;
                            });
                        }
                    }
                    shell_columns.emplace(source[idx], column);
                }
                column->push_back({&part, idx, stroke, layer.print_z,
                    junctions.contacts.count(key) != 0, junctions.children.count(key) != 0, is_wall});
            }
        }
    }

    // Repeated strokes may have different segment breaks and arc
    // fits. Test the complete centreline in both directions, never just the
    // seam or a few sample points. Keep the original clearance constraints.
    const double precision = std::min(0.02, object.print()->config().resolution.value);
    const auto same_footprint = [&](const BranchStroke &a, const BranchStroke &b) {
        if (same_wall(*a.path, *b.path))
            return true;
        const Island &base = *a.owner, &cap = *b.owner;
        if (precision <= 0. || !base.eligible || !cap.eligible)
            return false;
        // A hole or a landing can lock the entire island even though this
        // particular stroke has not moved. Compare it independently,
        // allowing only the error of the two arc fits on a shared boundary.
        const bool stationary = base.fixed_outline || cap.fixed_outline;
        // A lone shell can follow the upper contour within the free
        // lateral margin. Keep internal ribs and hole boundaries fixed.
        const bool free_shell = a.is_wall && base.paths.size() == 1 && cap.paths.size() == 1 &&
            layers[base.plane]->support_islands[base.index].holes.empty() &&
            layers[cap.plane]->support_islands[cap.index].holes.empty();
        const double reach = scale_(stationary ? precision :
            (free_shell ? 0.2 * flow.width() : std::min(0.2 * flow.width(), 2. * precision)));
        if (!stationary && std::any_of(base.edge_limits.begin(), base.edge_limits.end(), [&](double limit) { return limit < reach; }))
            return false;
        using Intervals = TreeSupport3D::OrganicSupportRoadIntervals;
        const Polyline lower = TreeSupport3D::organic_support_deposited_polyline(a.path->polyline);
        const Polyline upper = TreeSupport3D::organic_support_deposited_polyline(b.path->polyline);
        if (!lower.is_valid() || !upper.is_valid())
            return false;
        const BoundingBox low = get_extents(lower.points), high = get_extents(upper.points);
        if (!low.inflated(coord_t(reach)).contains(high) || !high.inflated(coord_t(reach)).contains(low))
            return false;
        const auto covers = [&](const Polyline &wall, const BoundingBox &bounds, const Polyline &line) {
            const OrganicInterfaceBearingPlane::EdgeIndex index(wall.points);
            const Intervals::DepositedRoad road{wall.points, index, bounds, reach};
            return !Intervals::clip_to_deposited_roads(line, std::array<Intervals::DepositedRoad, 1>{road});
        };
        return covers(lower, low, upper) && covers(upper, high, lower);
    };

    const auto may_combine = [&](const BranchStroke &base, const BranchStroke &next) {
        if (!base.side_load)
            return true;
        const auto &loads = junctions.children.at(organic_junction(emitted_z(base.top), *base.path));
        if (loads.size() == 1 && loads.front() == organic_junction(emitted_z(next.top), *next.path))
            return true;
        return base.is_wall && supported_fill(*next.owner, *base.owner, *base.path);
    };

    // Choose the fewest passes between takeoffs, preferring balanced
    // heights when several partitions use the same number of passes.
    // A transition must cover every original slab, with no accumulated
    // drift, and must not span any other branch's required landing plane.
    // Within a run the branch's restart and travel cost is shared by
    // every candidate. For the same number of starts, prefer the shorter
    // deposited route, then the more balanced layer heights.
    struct Cost {
        size_t passes;
        double length;
        double imbalance;
        size_t first;
    };
    std::vector<Cost> plan;
    for (auto &[anchor, chain] : columns) {
        if (chain.size() < 2)
            continue;
        if (object.print()->canceled())
            throw CanceledException();
        plan.resize(chain.size() + 1);
        plan[0] = {0, 0., 0., 0};
        for (size_t n = 1; n <= chain.size(); ++n) {
            const BranchStroke &cap = chain[n - 1];
            Cost &best = plan[n];
            const double length = cap.path->length();
            best = {plan[n - 1].passes + 1, plan[n - 1].length + length,
                plan[n - 1].imbalance + sqr(max_height - cap.path->height), n - 1};
            for (size_t k = n - 1; k > 0; --k) {
                const BranchStroke &base = chain[k - 1];
                const double bottom = base.top - base.path->height;
                if (base.pinned || std::abs(chain[k].top - chain[k].path->height - base.top) > EPSILON ||
                    cap.top - bottom > max_height + EPSILON || !same_footprint(base, cap) ||
                    !may_combine(base, chain[k]))
                    break;
                if (!fits(bottom, cap.top))
                    continue;
                const Cost next{plan[k - 1].passes + 1, plan[k - 1].length + length,
                    plan[k - 1].imbalance + sqr(max_height - (cap.top - bottom)), k - 1};
                if (std::tie(next.passes, next.length, next.imbalance) < std::tie(best.passes, best.length, best.imbalance))
                    best = next;
            }
        }
        for (size_t n = chain.size(); n > 0; n = plan[n].first) {
            const size_t first = plan[n].first;
            if (first + 1 == n)
                continue;
            BranchStroke &cap = chain[n - 1];
            const double bottom = chain[first].top - chain[first].path->height;
            const Flow combined = flow.with_height(float(cap.top - bottom));
            cap.path->height = combined.height();
            cap.path->mm3_per_mm = combined.mm3_per_mm();
            for (size_t k = first; k + 1 < n; ++k) {
                const BranchStroke &base = chain[k];
                auto &lower = layers[base.owner->plane]->support_fills.entities;
                delete lower[base.entity];
                lower[base.entity] = nullptr;
                if (std::none_of(base.owner->entities.begin(), base.owner->entities.end(),
                        [&](size_t j) { return lower[j] != nullptr; }))
                    base.owner->output_z = 0;
            }
        }
    }

    // Move whole sections with their travel geometry. An independently
    // scheduled stroke stays on its original upper plane.
    std::map<double, SupportLayer *> destinations;
    for (SupportLayer *layer : layers)
        destinations.emplace(layer->print_z, layer);
    for (size_t i = 1; i < count; ++i) {
        SupportLayer &layer = *layers[i];
        auto &source = layer.support_fills.entities;
        size_t kept = 0;
        for (size_t j = 0; j < planes[i].islands.size(); ++j) {
            const Island &part = planes[i].islands[j];
            if (part.output_z > 0 && part.eligible && part.entities.size() == 2 &&
                part.paths.size() == 2 && !layer.support_fills.no_sort) {
                // Visit a shell and its single internal line together before
                // crossing to the next branch. Keep both original paths.
                auto *wall = dynamic_cast<TreeSupport3D::OrganicSupportWallPath *>(source[part.entities[0]]);
                auto *fill = dynamic_cast<ExtrusionPath *>(source[part.entities[1]]);
                if (wall && fill && wall->height == fill->height && fill->polyline.points.size() == 2 && fill->can_reverse()) {
                    auto grouped = std::make_unique<ExtrusionEntityCollection>();
                    grouped->no_sort = true;
                    grouped->entities.reserve(2);
                    if ((fill->last_point() - wall->last_point()).cast<double>().squaredNorm() <
                        (fill->first_point() - wall->last_point()).cast<double>().squaredNorm())
                        fill->reverse();
                    grouped->entities.push_back(wall);
                    grouped->entities.push_back(fill);
                    source[part.entities[0]] = grouped.release();
                    source[part.entities[1]] = nullptr;
                }
            }
            if (part.output_z == layer.print_z) {
                if (kept != j)
                    layer.support_islands[kept] = std::move(layer.support_islands[j]);
                ++kept;
            } else if (part.output_z == 0) {
                for (size_t idx : part.entities) {
                    delete source[idx];
                    source[idx] = nullptr;
                }
            } else {
                const double height = part.paths.front()->height;
                SupportLayer *&extra = destinations[part.output_z];
                if (!extra) {
                    extra = object.add_support_layer(int(layers.size()), int(layer.interface_id()), height, part.output_z);
                    extra->support_fills.no_sort = layer.support_fills.no_sort;
                }
                extra->height = std::min(extra->height, height);
                extra->support_islands.push_back(std::move(layer.support_islands[j]));
                for (size_t idx : part.entities) {
                    if (!source[idx])
                        continue;
                    extra->support_fills.entities.push_back(source[idx]);
                    source[idx] = nullptr;
                }
            }
        }
        source.erase(std::remove(source.begin(), source.end(), nullptr), source.end());
        // A first wall extended from a lower slab may already have been
        // appended here. Its geometry is not part of this plane's input.
        for (size_t j = planes[i].islands.size(); j < layer.support_islands.size(); ++j) {
            if (kept != j)
                layer.support_islands[kept] = std::move(layer.support_islands[j]);
            ++kept;
        }
        layer.support_islands.resize(kept);
    }
    tbb::parallel_for(size_t(1), count, [&](size_t i) {
        if (!contacts[i].empty())
            layers[i]->support_islands = union_ex(layers[i]->support_islands, contacts[i]);
    });
    if (layers.size() > count) {
        std::sort(layers.begin(), layers.end(),
            [](const SupportLayer *a, const SupportLayer *b) { return a->print_z < b->print_z; });
        for (size_t i = 0; i < layers.size(); ++i)
            layers[i]->set_id(i);
    }
}


static void publish_organic_support_layers(SupportLayerPtrs &layers,
    std::vector<OrganicSupportCandidates> &candidates, const SlicingParameters &slicing_params,
    bool high_precision, OrganicJunctions *junctions)
{
    using Plane = OrganicInterfaceBearingPlane;
    using Road = Plane::Road;
    const auto plane_z = [high_precision](const SupportLayer *layer) {
        return GCodeFormatter::quantize_xyz(layer->print_z, high_precision);
    };
    const double z_tolerance = GCodeFormatter::pow_10_inv[GCodeFormatter::xyz_digits(high_precision)] + EPSILON;
    const float max_height = std::max_element(candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
        return a.max_interface_height < b.max_interface_height;
    })->max_interface_height;
    if (max_height == 0.f) {
        for (size_t i = 0; i < layers.size(); ++i)
            transfer_support_entities(layers[i]->support_fills.entities, candidates[i].fills.entities);
        return;
    }

    // Only the adjacent deposited planes can carry a newly planned contact.
    OrganicLandings landings;
    std::deque<Plane> printed;
    const auto &model_layers = layers.front()->object()->layers();
    const double bearing_depth = std::max(double(max_height), double(slicing_params.max_suport_layer_height));
    for (size_t first = 0, last = 0; first < layers.size(); first = last) {
        Plane plane{plane_z(layers[first])};
        while (last < layers.size() && plane_z(layers[last]) == plane.z)
            ++last;
        while (!printed.empty() && printed.front().z < plane.z - bearing_depth - z_tolerance)
            printed.pop_front();

        auto lands_on_model = [&](const Road &road, const Layer *floor, double bottom) {
            if (!floor || std::abs(floor->print_z + slicing_params.gap_object_support - bottom) > z_tolerance)
                return false;
            const double min_area = sqr(scale_(road.path->width)) / 64.;
            for (size_t j = 0; j < floor->lslices.size(); ++j) {
                if (j < floor->lslices_bboxes.size() && !floor->lslices_bboxes[j].overlap(road.bounds))
                    continue;
                if (area(intersection(road.geometry().polygons, floor->lslices[j])) > min_area)
                    return true;
            }
            return false;
        };
        auto body_has_foundation = [&](Road &road) {
            const double bottom = plane.z - road.path->height;
            if (bottom <= z_tolerance)
                return true;
            const Plane::Footprint &bead = road.geometry();
            if (!bead.bounds.defined)
                return false;
            const Points &points = road.line().points;
            const auto witness_radius = coord_t(scale_(road.path->width) / 12.);
            const Point witness_delta(witness_radius, witness_radius);
            boost::container::static_vector<Point, 3> witnesses;
            for (const auto index : {size_t(0), points.size() / 2, points.size() - 1}) {
                const Point &point = points[index];
                if (witness_radius > 0 && std::find(witnesses.begin(), witnesses.end(), point) == witnesses.end() &&
                    contains_bearing_window(bead, BoundingBox(point - witness_delta, point + witness_delta)))
                    witnesses.push_back(point);
            }

            struct Neighbor {
                const Road *carrier;
                double z;
                BoundingBox shared;
                double min_area;
            };
            boost::container::small_vector<Neighbor, 8> unresolved;
            for (auto floor = printed.rbegin(); floor != printed.rend() && floor->z >= bottom - z_tolerance; ++floor) {
                if (floor->any_overlapping(road, [&](const Road &other) {
                    if (!other.rooted)
                        return false;
                    const Plane::Footprint &below = other.geometry();
                    const BoundingBox shared(bead.bounds.min.cwiseMax(below.bounds.min), bead.bounds.max.cwiseMin(below.bounds.max));
                    const double width = scale_(std::min(road.path->width, other.path->width));
                    const double min_area = sqr(width) / 48.;
                    if (!shared.defined || shared.area() <= min_area)
                        return false;
                    // A square entirely within both deposited beads proves
                    // sufficient bearing area without a polygon intersection.
                    const coord_t radius = coord_t(width / 12.);
                    if (sqr(2. * radius) > min_area) {
                        const Point delta(radius, radius);
                        for (const Point &point : witnesses) {
                            if (!contains_bearing_window(below, BoundingBox(point - delta, point + delta)))
                                continue;
                            // A continuation of the same shell can be scheduled
                            // together. At a fork prefer a witness on a retained
                            // internal road. A load with no such alternative pins
                            // its supporting wall to this takeoff height.
                            if (junctions && dynamic_cast<const TreeSupport3D::OrganicSupportWallPath *>(other.path) &&
                                (other.path->first_point() != road.path->first_point() ||
                                 !dynamic_cast<const TreeSupport3D::OrganicSupportWallPath *>(road.path))) {
                                if (!road.shared_wall) {
                                    road.shared_wall = &other;
                                    road.foundation_z = floor->z;
                                }
                                return false;
                            }
                            road.shared_wall = nullptr;
                            if (junctions && other.path->role() == erSupportMaterial &&
                                !dynamic_cast<const TreeSupport3D::OrganicSupportWallPath *>(other.path)) {
                                road.infill_foundation = &other;
                                road.foundation_z = floor->z;
                            }
                            return true;
                        }
                    }
                    unresolved.push_back({&other, floor->z, shared, min_area});
                    return false;
                }))
                    return true;
            }
            if (road.shared_wall)
                return true;
            for (const Neighbor &other : unresolved) {
                // The intersection cannot extend outside the common bounds.
                // Use the original indexed rings on both sides of that window.
                const BoundingBox window = other.shared.inflated(SCALED_EPSILON);
                const Polygons above = TreeSupport3D::organic_support_clipped_candidates(window, bead);
                const Polygons below = TreeSupport3D::organic_support_clipped_candidates(window, other.carrier->geometry());
                if (!above.empty() && !below.empty() && area(intersection(above, below)) > other.min_area) {
                    road.edge_foundation = other.carrier;
                    road.foundation_z = other.z;
                    return true;
                }
            }
            const double model_z = bottom - slicing_params.gap_object_support;
            auto model = std::lower_bound(model_layers.begin(), model_layers.end(), model_z - z_tolerance,
                [](const Layer *layer, double z) { return layer->print_z < z; });
            return model != model_layers.end() && lands_on_model(road, *model, bottom);
        };

        struct RoofProjection {
            Road road;
            const Layer *model_floor;
            std::optional<Polylines> clipped;
            std::vector<OrganicLanding> loads;
            std::vector<OrganicTakeoff> walls;
        };
        std::vector<RoofProjection> projections;
        std::unordered_map<const ExtrusionPath *, size_t> projection_index;
        for (size_t i = first; i < last; ++i)
            for (const auto &[entity, model_floor] : candidates[i].interface_floors)
                for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                    if (path.role() != erSupportMaterialInterface || path.z_contoured || path.height <= 0.f ||
                        path.width <= 0.f || !path.polyline.is_valid() || plane.z - path.height <= z_tolerance)
                        return;
                    projection_index.emplace(&path, projections.size());
                    projections.push_back({Road(path), model_floor});
                });

        // Project the actual lower beads onto the roof in one pass, including
        // the contact margin used for machine coordinates and fitted arcs.
        tbb::parallel_for(size_t(0), projections.size(), [&](size_t index) {
            using Intervals = TreeSupport3D::OrganicSupportRoadIntervals;
            RoofProjection &projection = projections[index];
            const Road &road = projection.road;
            const double bottom = plane.z - road.path->height;
            if (lands_on_model(road, projection.model_floor, bottom))
                return;

            boost::container::small_vector<Intervals::DepositedRoad, 8> lower_roads;
            boost::container::small_vector<const Road *, 8> carriers;
            const double reach = organic_interface_bearing_reach(*road.path);
            for (auto floor = printed.rbegin(); floor != printed.rend() && floor->z >= bottom - z_tolerance; ++floor)
                floor->any_overlapping(road, [&](const Road &other) {
                    if (other.rooted) {
                        const double radius = 0.5 * scale_(other.path->width) + reach;
                        const double guard = std::min(0.25 * radius, scale_(0.004));
                        lower_roads.push_back({other.line().points, other.edge_index(), other.bounds, radius - guard});
                        carriers.push_back(&other);
                        if (junctions && other.path->role() == erSupportMaterial) {
                            // A large roof can surround many independent
                            // trunks. A bounding-box hit does not imply load.
                            const std::array<Intervals::DepositedRoad, 1> wall{lower_roads.back()};
                            auto hit = Intervals::clip_to_deposited_roads(road.line(), wall);
                            if (!hit || !hit->empty())
                                projection.walls.push_back(organic_junction(floor->z, *other.path));
                        }
                    }
                    return false;
                });
            if (lower_roads.empty()) {
                projection.clipped.emplace();
                return;
            }
            auto parts = Intervals::clip_to_deposited_roads(road.line(), lower_roads);
            if (parts)
                projection.clipped = TreeSupport3D::organic_support_join_unbacked_parts(std::move(*parts), 0.);

            const double strong_reach = scale_((0.5 - organic_bearing_fraction) * road.path->width - organic_bearing_guard_mm);
            for (size_t j = 0; j < carriers.size(); ++j)
                lower_roads[j].reach = 0.5 * scale_(carriers[j]->path->width) + strong_reach;
            auto reinforce = [&](const Polyline &line) {
                if (auto gaps = Intervals::clip_to_deposited_roads(line, lower_roads, true))
                    for (const Polyline &gap : *gaps)
                        plan_organic_landing(gap, carriers, road.path->width, projection.loads);
            };
            if (!projection.clipped)
                reinforce(road.line());
            else
                for (const Polyline &line : *projection.clipped)
                    if (line.length() >= 0.5 * scale_(road.path->width))
                        reinforce(line);

            // A branch grazing an already supported roof need not stop at
            // this height. Only release it if fixed interface beads alone
            // bear the whole row, including the arc and rounding allowance.
            // Do not use another reschedulable wall as a substitute.
            if (!projection.walls.empty() && !projection.clipped && projection.loads.empty()) {
                boost::container::small_vector<Intervals::DepositedRoad, 8> fixed;
                for (size_t j = 0; j < carriers.size(); ++j)
                    if (carriers[j]->path->role() == erSupportMaterialInterface)
                        fixed.push_back(lower_roads[j]);
                if (!fixed.empty() && !Intervals::clip_to_deposited_roads(road.line(), fixed))
                    projection.walls.clear();
            }
        });
        for (const RoofProjection &projection : projections) {
            for (const OrganicLanding &load : projection.loads)
                landings[load.carrier].push_back(load);
            if (junctions)
                junctions->contacts.insert(projection.walls.begin(), projection.walls.end());
        }

        // Like the node-based tree, derive printable interface roads from
        // the preceding section. The deposited paths provide the section here;
        // a hollow trunk silhouette or a same-plane joint cannot bear a roof.
        const auto fit = [&](auto &&self, std::unique_ptr<ExtrusionEntity> entity, ExtrusionEntityCollection &output) -> void {
            if (auto *group = dynamic_cast<ExtrusionEntityCollection *>(entity.get())) {
                ExtrusionEntityCollection children;
                children.entities.swap(group->entities);
                for (ExtrusionEntity *&child : children.entities)
                    self(self, std::unique_ptr<ExtrusionEntity>(std::exchange(child, nullptr)), *group);
                if (!group->empty())
                    append_support_entity(output.entities, std::move(entity));
                return;
            }
            if (entity->role() != erSupportMaterialInterface) {
                append_support_entity(output.entities, std::move(entity));
                return;
            }

            using PathResult = std::pair<const ExtrusionPath *, const Polylines *>;
            boost::container::small_vector<PathResult, 2> results;
            bool changed = false;
            for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                const Polylines *clipped = nullptr;
                const auto entry = projection_index.find(&path);
                if (entry != projection_index.end() && projections[entry->second].clipped)
                    clipped = &*projections[entry->second].clipped;
                results.emplace_back(&path, clipped);
                changed |= clipped != nullptr;
            });
            if (!changed) {
                append_support_entity(output.entities, std::move(entity));
                return;
            }

            ExtrusionPaths chain;
            auto flush = [&] {
                if (chain.empty())
                    return;
                if (chain.size() == 1) {
                    append_support_entity(output.entities, std::make_unique<ExtrusionPath>(std::move(chain.front())));
                    chain.clear();
                } else {
                    auto path = std::make_unique<ExtrusionMultiPath>();
                    path->paths.swap(chain);
                    if (!entity->can_reverse())
                        path->set_reverse();
                    append_support_entity(output.entities, std::move(path));
                }
            };
            auto append_part = [&](ExtrusionPath part) {
                if (!chain.empty() && chain.back().last_point3() != part.first_point3())
                    flush();
                chain.emplace_back(std::move(part));
            };
            for (const auto &[path, clipped] : results) {
                if (!clipped) {
                    append_part(*path);
                    continue;
                }
                for (const Polyline &line : *clipped) {
                    if (line.length() < 0.5 * scale_(path->width))
                        continue;
                    ExtrusionPath part(*path);
                    part.polyline = Polyline3(line);
                    if (!path->can_reverse())
                        part.set_reverse();
                    append_part(std::move(part));
                }
            }
            flush();
        };
        for (size_t i = first; i < last; ++i) {
            auto &source = candidates[i].fills.entities;
            const auto &origins = candidates[i].interface_floors;
            auto &destination = layers[i]->support_fills;
            if (origins.empty()) {
                transfer_support_entities(destination.entities, source);
            } else {
                // Submit the results of the geometry workers in extrusion order.
                for (ExtrusionEntity *&entity : source) {
                    if (origins.find(entity) == origins.end()) {
                        transfer_support_entity(destination.entities, entity);
                    } else {
                        fit(fit, std::unique_ptr<ExtrusionEntity>(std::exchange(entity, nullptr)), destination);
                    }
                }
                source.clear();
            }
            candidates[i].interface_floors.clear();
            plane.add(destination);
        }
        // Only the committed roads are used by the next plane. Drop the
        // clipped roof geometry before building their footprints and indices.
        std::vector<RoofProjection>().swap(projections);
        decltype(projection_index)().swap(projection_index);
        // An existing trunk road may cross its own hollow interior. Only
        // roads connected to an earlier foundation may carry later interfaces.
        tbb::parallel_for(size_t(0), plane.roads.size(), [&](size_t index) {
            Road &road = plane.roads[index];
            const Points &points = road.line().points;
            road.footprint_key = points.size();
            boost::hash_combine(road.footprint_key, road.path->width);
            if (!points.empty())
                for (const auto sample : {size_t(0), points.size() / 2, points.size() - 1}) {
                    boost::hash_combine(road.footprint_key, points[sample].x());
                    boost::hash_combine(road.footprint_key, points[sample].y());
                }
            if (!printed.empty())
                printed.back().reuse_footprint(road);
            if (!road.segments && points.size() >= 128)
                road.segments = std::make_shared<const Plane::EdgeIndex>(points);
            road.geometry();
            if (road.path->role() != erSupportMaterialInterface)
                road.rooted = body_has_foundation(road);
        });
        // Unrooted body strokes are excluded from the roof projection. They
        // must also stay out of the printable tree: an upper branch printed
        // later cannot provide a foundation for an isolated lower ring.
        if (junctions) {
            std::unordered_set<const ExtrusionPath *> unsupported;
            for (Road &road : plane.roads) {
                if (!road.rooted && road.path->role() == erSupportMaterial)
                    unsupported.insert(road.path);
                if (road.infill_foundation) {
                    junctions->children[organic_junction(road.foundation_z, *road.infill_foundation->path)].push_back(
                        organic_junction(plane.z, *road.path));
                    road.infill_foundation = nullptr;
                }
                if (road.shared_wall) {
                    junctions->children[organic_junction(road.foundation_z, *road.shared_wall->path)].push_back(
                        organic_junction(plane.z, *road.path));
                    road.shared_wall = nullptr;
                }
                if (road.edge_foundation) {
                    const auto key = organic_junction(road.foundation_z, *road.edge_foundation->path);
                    junctions->edges.insert(key);
                    junctions->children[key].push_back(organic_junction(plane.z, *road.path));
                    road.edge_foundation = nullptr;
                }
            }
            if (!unsupported.empty()) {
                auto detached = [&](auto &&self, ExtrusionEntity *entity) -> bool {
                    if (auto *group = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
                        remove_support_entities_if(group->entities, [&](auto *child) { return self(self, child); });
                        return group->empty();
                    }
                    // A continuous multi-path may mix heights or widths.
                    // Keep it intact if any of its strokes has a foundation.
                    bool keep = false, drop = false;
                    for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                        if (unsupported.count(&path)) drop = true;
                        else keep = true;
                    });
                    return drop && !keep;
                };
                plane.roads.erase(std::remove_if(plane.roads.begin(), plane.roads.end(),
                    [](const Road &road) { return !road.rooted; }), plane.roads.end());
                for (size_t i = first; i < last; ++i)
                    remove_support_entities_if(layers[i]->support_fills.entities, [&](auto *entity) { return detached(detached, entity); });
            }
        }
        plane.index();
        printed.push_back(std::move(plane));
    }
    if (landings.empty())
        return;
    std::vector<std::unordered_set<const ExtrusionPath *>> widened(layers.size());
    tbb::parallel_for(size_t(0), layers.size(), [&](size_t i) {
        apply_organic_landings(layers[i]->support_fills.entities, landings, widened[i]);
    });

    std::vector<size_t> planes;
    std::vector<std::pair<double, const ExtrusionPath *>> roofs;
    for (size_t i = 0; i < layers.size(); ++i) {
        const double z = plane_z(layers[i]);
        if (i == 0 || z != plane_z(layers[i - 1]))
            planes.emplace_back(i);
        for_each_extrusion_path(layers[i]->support_fills, [&](const ExtrusionPath &path) {
            if (path.role() == erSupportMaterialInterface && !path.z_contoured && path.height > 0.f && path.width > 0.f)
                roofs.emplace_back(z - path.height, &path);
        });
    }
    std::sort(roofs.begin(), roofs.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    planes.emplace_back(layers.size());
    tbb::parallel_for(size_t(0), planes.size() - 1, [&](size_t i) {
        route_organic_landings(layers, planes[i], planes[i + 1], widened, plane_z(layers[planes[i]]), roofs, z_tolerance);
    });
}

// Find a local continuous route in a full-bead center domain. Boundary vertices
// are only needed when projecting the ends of a segment across a concave corner.
bool route_support_path(const Point &from,const Point &to,const ExPolygons &centers,
    const ExPolygons &visible,double reach,Points &output)
{
    if (from==to) return true;
    std::unique_ptr<Clipper2Lib::ReuseableDataContainer64> prepared;
    auto fits=[&](const Point &a,const Point &b) {
        if (prepared) {
            // Same open difference, fill rule, path order and collinearity
            // policy as diff_pl(). Only immutable clip-vertex preparation is
            // reused; every edge still runs the native clipping kernel.
            Clipper2Lib::Clipper64 clipper;
            clipper.PreserveCollinear(false);
            clipper.AddOpenSubject(Clipper2Lib::Paths64{Clipper2Lib::Path64{
                Clipper2Lib::Point64(a.x(), a.y()), Clipper2Lib::Point64(b.x(), b.y())}});
            clipper.AddReuseableData(*prepared);
            Clipper2Lib::Paths64 closed, open;
            clipper.Execute(Clipper2Lib::ClipType::Difference, Clipper2Lib::FillRule::NonZero, closed, open);
            return open.empty();
        }
        return diff_pl(Polylines{Polyline{Points{a,b}}},visible).empty();
    };
    if (fits(from,to)) { output.push_back(to); return true; }
    // A continuous route cannot leave its connected visible material. Group
    // overlapping bounding boxes, conservatively retaining point contacts and
    // native clipping tolerance. Disjoint groups prove that a route is absent;
    // overlapping boxes alone never claim that a route exists.
    std::vector<BoundingBox> bounds;
    for (const ExPolygon &part : visible) {
        BoundingBox box = get_extents(part);
        if (!box.defined) continue;
        box.offset(4 * SCALED_EPSILON);
        bounds.push_back(box);
    }
    if (bounds.size() > 256) {
        BoundingBox all;
        for (const BoundingBox &box : bounds) all.merge(box);
        bounds = {all};
    }
    std::vector<size_t> parent(bounds.size());
    std::iota(parent.begin(), parent.end(), size_t(0));
    auto root = [&](size_t index) {
        while (parent[index] != index) { parent[index] = parent[parent[index]]; index = parent[index]; }
        return index;
    };
    for (size_t i = 0; i < bounds.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            if (bounds[i].overlap(bounds[j])) parent[root(i)] = root(j);
    std::map<size_t, BoundingBox> grouped;
    for (size_t i = 0; i < bounds.size(); ++i) grouped[root(i)].merge(bounds[i]);
    std::vector<BoundingBox> groups;
    bool possibly_connected = false;
    for (const auto &[index, box] : grouped) {
        groups.push_back(box);
        possibly_connected |= box.contains(from) && box.contains(to);
    }
    if (!possibly_connected) return false;
    Points candidates;
    for (const ExPolygon &part:centers) {
        auto add=[&](const Polygon &boundary) {
            for (const Point &p:boundary.points)
                if (p.x()>=std::min(from.x(),to.x())-reach && p.x()<=std::max(from.x(),to.x())+reach &&
                    p.y()>=std::min(from.y(),to.y())-reach && p.y()<=std::max(from.y(),to.y())+reach)
                    candidates.push_back(p);
        };
        add(part.contour);
        for (const auto &hole:part.holes) add(hole);
    }
    std::sort(candidates.begin(),candidates.end(),[&](const Point &a,const Point &b) {
        const double x=(a-from).cast<double>().norm()+(a-to).cast<double>().norm();
        const double y=(b-from).cast<double>().norm()+(b-to).cast<double>().norm();
        return std::make_tuple(x,a.x(),a.y())<std::make_tuple(y,b.x(),b.y());
    });
    if (candidates.size()>256) candidates.resize(256);
    Points nodes{from,to};
    std::set<Point> unique{from,to};
    for (const Point &p:candidates)
        if (unique.insert(p).second) nodes.push_back(p);
    if (nodes.size() == 2) return false;
    try {
        Clipper2Lib::Paths64 clip_paths;
        for (const Points &boundary : ClipperUtils::ExPolygonsProvider(visible)) {
            auto &path = clip_paths.emplace_back();
            path.reserve(boundary.size());
            for (const Point &point : boundary) path.emplace_back(point.x(), point.y());
        }
        prepared = std::make_unique<Clipper2Lib::ReuseableDataContainer64>();
        prepared->AddPaths(clip_paths, Clipper2Lib::PathType::Clip, false);
    } catch (const std::bad_alloc &) {
        prepared.reset();
    }
    std::vector<uint64_t> memberships(nodes.size(), 0);
    if (groups.size() <= 64)
        for (size_t i = 0; i < nodes.size(); ++i)
            for (size_t group = 0; group < groups.size(); ++group)
                if (groups[group].contains(nodes[i])) memberships[i] |= uint64_t(1) << group;
    std::vector<double> remaining(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) remaining[i] = (nodes[i] - to).cast<double>().norm();
    std::vector<double> distance(nodes.size(),std::numeric_limits<double>::max());
    std::vector<size_t> previous(nodes.size(),nodes.size());
    std::vector<bool> done(nodes.size(),false);
    size_t clip_vertices = 0;
    for (const ExPolygon &part : visible) {
        clip_vertices += part.contour.size();
        for (const Polygon &hole : part.holes) clip_vertices += hole.size();
    }
    const size_t requested_workers = nodes.size() < 32 || clip_vertices < 32768 / nodes.size() ? 1 :
        std::min({size_t(8), size_t(std::max(1u, std::thread::hardware_concurrency())),
            tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism)});
    const size_t workspace = std::max(size_t(4) << 20, clip_vertices * size_t(512));
    SupportBatchBudget route_budget(requested_workers > 1 ? requested_workers * workspace : 0,
        requested_workers > 1 ? support_memory_snapshot() : SupportMemorySnapshot{});
    const size_t workers = std::max<size_t>(1, std::min(requested_workers, route_budget.bytes() / workspace));
    std::optional<tbb::task_arena> arena;
    if (workers > 1) arena.emplace(int(workers));
    distance[0]=0.;
    for (size_t step=0;step<nodes.size();++step) {
        size_t current=nodes.size();
        for (size_t i=0;i<nodes.size();++i)
            if (!done[i] && (current==nodes.size() || distance[i]<distance[current])) current=i;
        if (current==nodes.size() || distance[current]==std::numeric_limits<double>::max()) break;
        if (current==1) {
            Points route;
            for (size_t i=1;i!=0;i=previous[i]) route.push_back(nodes[i]);
            std::reverse(route.begin(),route.end());
            append(output,std::move(route));
            return true;
        }
        done[current]=true;
        // Keep the original Dijkstra settlement and tie order. A Euclidean
        // lower bound only removes edges that cannot improve an existing goal,
        // with a guard much larger than floating-point rounding at this scale.
        if (distance[current] + remaining[current] > distance[1] + 4 * SCALED_EPSILON) continue;
        std::vector<unsigned char> feasible;
        if (arena) {
            Points::size_type count = nodes.size();
            std::vector<size_t> queries;
            feasible.resize(count, 0);
            for (size_t next = 0; next < count; ++next) {
                if (done[next] || (groups.size() <= 64 && (memberships[current] & memberships[next]) == 0)) continue;
                const double cost = distance[current] + (nodes[next] - nodes[current]).cast<double>().norm();
                if (cost < distance[next] && cost + remaining[next] <= distance[1] + 4 * SCALED_EPSILON)
                    queries.push_back(next);
            }
            // Only independent visibility queries run concurrently. Relax the
            // resulting edges below in the unchanged original index order.
            arena->execute([&] {
                tbb::parallel_for(tbb::blocked_range<size_t>(0, queries.size(), 4), [&](const auto &range) {
                    for (size_t i = range.begin(); i < range.end(); ++i) {
                        const size_t next = queries[i];
                        feasible[next] = fits(nodes[current], nodes[next]);
                    }
                });
            });
        }
        for (size_t next=0;next<nodes.size();++next) {
            if (done[next]) continue;
            if (groups.size() <= 64 && (memberships[current] & memberships[next]) == 0) continue;
            const double cost=distance[current]+(nodes[next]-nodes[current]).cast<double>().norm();
            if (cost + remaining[next] > distance[1] + 4 * SCALED_EPSILON) continue;
            if (cost<distance[next] && (arena ? feasible[next] != 0 : fits(nodes[current],nodes[next]))) {
                distance[next]=cost;
                previous[next]=current;
            }
        }
    }
    return false;
}

size_t connect_support_interface_paths(ExtrusionEntityCollection &collection,
    const ExPolygons &allowed, float height, double max_link, const ExtrusionPaths &upper_paths,
    std::set<const ExtrusionEntity *> *changed)
{
    struct Chain {
        ExtrusionEntity **slot;
        ExtrusionPaths paths;
        bool reversible;
        size_t component;
        BoundingBox bounds;
        size_t vertices = 0;
        double total_length = 0.;
        bool closed = false;
    };
    // Bound offset complexity as well as graph size. Keeping the existing
    // roads is the safe fallback when dense geometry exceeds local planning.
    constexpr size_t max_road_vertices = 512, max_obstacle_vertices = 4096;
    auto vertex_count = [](const ExtrusionPaths &paths) {
        size_t count = 0;
        for (const ExtrusionPath &path : paths) count += path.polyline.size();
        return count;
    };
    std::vector<BoundingBox> component_bounds;
    for (const ExPolygon &part : allowed) component_bounds.push_back(get_extents(part));
    std::vector<Chain> chains;
    std::function<void(ExtrusionEntityCollection &)> gather = [&](ExtrusionEntityCollection &group) {
        for (ExtrusionEntity *&entity : group.entities) {
            if (auto *children = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
                gather(*children);
                continue;
            }
            ExtrusionPaths paths;
            if (auto *path = dynamic_cast<ExtrusionPath *>(entity)) paths.push_back(*path);
            else if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(entity)) paths = multi->paths;
            if (paths.empty()) continue;
            const ExtrusionPath &first = paths.front();
            bool valid = true;
            for (size_t i = 0; i < paths.size(); ++i) {
                const ExtrusionPath &path = paths[i];
                valid &= path.role() == erSupportMaterialInterface && !path.z_contoured &&
                    path.mm3_per_mm > 0. && path.height > 0.f && path.width >= path.height &&
                    std::abs(path.height - height) <= EPSILON &&
                    std::abs(path.width - first.width) <= EPSILON &&
                    std::abs(path.mm3_per_mm - first.mm3_per_mm) <= EPSILON &&
                    (i == 0 || paths[i - 1].last_point3() == path.first_point3());
            }
            if (!valid) continue;
            const Point point = first.first_point();
            size_t component = allowed.size();
            for (size_t i = 0; i < allowed.size(); ++i)
                if (component_bounds[i].contains(point) && allowed[i].contains(point)) { component = i; break; }
            if (component == allowed.size()) continue;
            BoundingBox bounds;
            for (const ExtrusionPath &path : paths)
                for (const Point3 &vertex : path.polyline.points) bounds.merge(vertex.to_point());
            chains.push_back({&entity, std::move(paths), entity->can_reverse(), component, bounds});
        }
    };
    gather(collection);
    auto length = [](const ExtrusionPaths &paths) {
        double result = 0.;
        for (const ExtrusionPath &path : paths) result += path.length();
        return result;
    };
    auto reverse = [](ExtrusionPaths &paths) {
        std::reverse(paths.begin(), paths.end());
        for (ExtrusionPath &path : paths) path.reverse();
    };
    for (Chain &chain : chains) {
        chain.vertices = vertex_count(chain.paths);
        chain.total_length = length(chain.paths);
        chain.closed = chain.paths.front().first_point3() == chain.paths.back().last_point3();
    }
    // Candidate ordering remains the original chain index order. The grid only
    // removes chains whose expanded AABB cannot reach the short road; the exact
    // overlap and route tests below remain authoritative.
    constexpr int chain_grid_size = 64;
    BoundingBox chain_grid_bounds;
    for (const Chain &chain : chains)
        if (chain.bounds.defined)
            chain_grid_bounds.merge(chain.bounds);
    const bool chain_grid_enabled = chains.size() >= 64 && chain_grid_bounds.defined &&
        chain_grid_bounds.max.x() > chain_grid_bounds.min.x() &&
        chain_grid_bounds.max.y() > chain_grid_bounds.min.y();
    auto chain_grid_coordinate = [&](coord_t value, coord_t minimum, coord_t maximum) {
        const double normalized = double(value - minimum) / double(maximum - minimum);
        return std::clamp(int(normalized * chain_grid_size), 0, chain_grid_size - 1);
    };
    auto chain_grid_key = [](int x, int y) {
        return (uint64_t(uint32_t(x)) << 32) | uint32_t(y);
    };
    std::unordered_map<uint64_t, std::vector<size_t>> chain_grid;
    if (chain_grid_enabled) {
        for (size_t chain_index = 0; chain_index < chains.size(); ++chain_index) {
            const BoundingBox &bounds = chains[chain_index].bounds;
            if (!bounds.defined)
                continue;
            const int min_x = chain_grid_coordinate(bounds.min.x(), chain_grid_bounds.min.x(), chain_grid_bounds.max.x());
            const int max_x = chain_grid_coordinate(bounds.max.x(), chain_grid_bounds.min.x(), chain_grid_bounds.max.x());
            const int min_y = chain_grid_coordinate(bounds.min.y(), chain_grid_bounds.min.y(), chain_grid_bounds.max.y());
            const int max_y = chain_grid_coordinate(bounds.max.y(), chain_grid_bounds.min.y(), chain_grid_bounds.max.y());
            for (int x = min_x; x <= max_x; ++x)
                for (int y = min_y; y <= max_y; ++y)
                    chain_grid[chain_grid_key(x, y)].push_back(chain_index);
        }
    }
    auto slice = [](const ExtrusionPaths &paths, double begin, double end) {
        ExtrusionPaths result;
        double position = 0.;
        for (const ExtrusionPath &path : paths) {
            const double size = path.length();
            const double a = std::max(0., begin - position), b = std::min(size, end - position);
            if (b > a + SCALED_EPSILON) {
                ExtrusionPath part(path);
                part.polyline.clip_end(size - b);
                part.reverse(); part.polyline.clip_end(a); part.reverse();
                result.push_back(std::move(part));
            }
            position += size;
        }
        return result;
    };
    struct Projection { double position; double distance; };
    auto project = [](const Point3 &point, const ExtrusionPaths &paths) {
        Projection result{0., std::numeric_limits<double>::max()};
        double position = 0.;
        for (const ExtrusionPath &path : paths)
            for (size_t i = 1; i < path.polyline.points.size(); ++i) {
                const Vec3d a = path.polyline.points[i - 1].cast<double>();
                const Vec3d delta = (path.polyline.points[i] - path.polyline.points[i - 1]).cast<double>();
                const double size = delta.norm();
                if (size <= SCALED_EPSILON) continue;
                const double t = std::clamp((point.cast<double>() - a).dot(delta) / delta.squaredNorm(), 0., 1.);
                const double distance = (point.cast<double>() - a - t * delta).norm();
                if (distance < result.distance) result = {position + t * size, distance};
                position += size;
            }
        return result;
    };
    auto footprint = [](const ExtrusionPaths &paths) {
        Polygons result;
        for (const ExtrusionPath &path : paths) path.polygons_covered_by_width(result, 1.f);
        return union_(result);
    };
    size_t joined = 0;
    for (size_t small = 0; small < chains.size(); ++small) {
        if (chains[small].paths.empty()) continue;
        if (chains[small].vertices > max_road_vertices) continue;
        const ExtrusionPath flow = chains[small].paths.front();
        const double small_length = chains[small].total_length;
        if (small_length > 8. * scale_(flow.width)) continue;
        const ExtrusionPaths source = chains[small].paths;
        const bool source_closed = chains[small].closed;
        if (source_closed) continue;
        struct Candidate { double cost; size_t index; bool reversed; bool append; double a; double b; bool receiver_reversed = false; };
        std::vector<Candidate> candidates;
        std::vector<size_t> candidate_indices;
        if (chain_grid_enabled) {
            BoundingBox query = chains[small].bounds;
            query.offset(coord_t(std::ceil(max_link)) + 4 * SCALED_EPSILON);
            if (query.defined) {
                const int min_x = chain_grid_coordinate(query.min.x(), chain_grid_bounds.min.x(), chain_grid_bounds.max.x());
                const int max_x = chain_grid_coordinate(query.max.x(), chain_grid_bounds.min.x(), chain_grid_bounds.max.x());
                const int min_y = chain_grid_coordinate(query.min.y(), chain_grid_bounds.min.y(), chain_grid_bounds.max.y());
                const int max_y = chain_grid_coordinate(query.max.y(), chain_grid_bounds.min.y(), chain_grid_bounds.max.y());
                for (int x = min_x; x <= max_x; ++x)
                    for (int y = min_y; y <= max_y; ++y) {
                        const auto found = chain_grid.find(chain_grid_key(x, y));
                        if (found != chain_grid.end())
                            candidate_indices.insert(candidate_indices.end(), found->second.begin(), found->second.end());
                    }
                std::sort(candidate_indices.begin(), candidate_indices.end());
                candidate_indices.erase(std::unique(candidate_indices.begin(), candidate_indices.end()), candidate_indices.end());
            }
        }
        if (candidate_indices.empty()) {
            candidate_indices.resize(chains.size());
            std::iota(candidate_indices.begin(), candidate_indices.end(), size_t(0));
        }
        for (const size_t other : candidate_indices) {
            if (other == small || chains[other].paths.empty() ||
                chains[other].component != chains[small].component) continue;
            BoundingBox local = chains[small].bounds;
            local.offset(coord_t(std::ceil(max_link)));
            if (!local.overlap(chains[other].bounds)) continue;
            const ExtrusionPaths &receiver = chains[other].paths;
            if (chains[other].vertices > max_road_vertices) continue;
            const ExtrusionPath &other_flow = receiver.front();
            if (std::abs(flow.width - other_flow.width) > EPSILON ||
                std::abs(flow.mm3_per_mm - other_flow.mm3_per_mm) > EPSILON) continue;
            const bool closed = chains[other].closed;
            for (bool reversed : {false, true}) {
                if (reversed && !chains[small].reversible) continue;
                const Point3 a = reversed ? source.back().last_point3() : source.front().first_point3();
                const Point3 b = reversed ? source.front().first_point3() : source.back().last_point3();
                if (!closed)
                    for (bool receiver_reversed : {false, true}) {
                        if (receiver_reversed && !chains[other].reversible) continue;
                        const Point3 end = receiver_reversed ? receiver.front().first_point3() : receiver.back().last_point3();
                        const double gap = (end - a).cast<double>().norm();
                        if (gap <= max_link)
                            candidates.push_back({gap, other, reversed, true, 0., 0., receiver_reversed});
                    }
                if (chains[other].total_length <= small_length + 2. * scale_(flow.width)) continue;
                const Projection pa = project(a, receiver), pb = project(b, receiver);
                const double interval = pb.position - pa.position;
                if (std::max(pa.distance, pb.distance) <= max_link &&
                    (interval > SCALED_EPSILON || closed)) {
                    const double replaced = interval > 0. ? interval : chains[other].total_length + interval;
                    if (replaced <= small_length + 2. * max_link)
                        candidates.push_back({pa.distance + pb.distance, other, reversed, false, pa.position, pb.position});
                }
            }
        }
        std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
            return std::tie(a.cost, a.index, a.reversed, a.append, a.a, a.b) <
                std::tie(b.cost, b.index, b.reversed, b.append, b.a, b.b);
        });
        // Bound geometric routing work on dense support layers. Retaining a
        // fragment is safer than searching unrelated parts of a large model.
        if (candidates.size() > 8) candidates.resize(8);
        for (const Candidate &candidate : candidates) {
            ExtrusionPaths receiver = chains[candidate.index].paths;
            if (candidate.receiver_reversed) reverse(receiver);
            ExtrusionPaths finish(source);
            if (candidate.reversed) reverse(finish);
            // Only roads close to the changed interval can affect a connector
            // or mask a lost upper bearing. Clip their centerlines before
            // offsetting: a distant dense road can otherwise dominate slicing.
            BoundingBox window = chains[small].bounds;
            auto include = [&](const ExtrusionPaths &paths) {
                for (const ExtrusionPath &path : paths)
                    for (const Point3 &point : path.polyline.points) window.merge(point.to_point());
            };
            if (candidate.append)
                window.merge(receiver.back().last_point());
            else if (candidate.a < candidate.b)
                include(slice(receiver, candidate.a, candidate.b));
            else {
                include(slice(receiver, candidate.a, chains[candidate.index].total_length));
                include(slice(receiver, 0., candidate.b));
            }
            double bearing_width = flow.width;
            for (const ExtrusionPath &upper : upper_paths) bearing_width = std::max(bearing_width, double(upper.width));
            window.offset(coord_t(std::ceil(max_link + scale_(4. * bearing_width))) + 4 * SCALED_EPSILON);
            Polygons occupied;
            std::vector<std::pair<Polyline, float>> obstacles;
            size_t obstacle_vertices = 0;
            bool too_complex = false;
            std::function<void(const ExtrusionEntityCollection &)> add_others = [&](const ExtrusionEntityCollection &group) {
                for (const ExtrusionEntity *entity : group.entities) {
                    if (too_complex) break;
                    if (entity == *chains[small].slot || entity == *chains[candidate.index].slot || entity == nullptr) continue;
                    if (const auto *children = dynamic_cast<const ExtrusionEntityCollection *>(entity)) add_others(*children);
                    else for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                        if (too_complex) return;
                        const Polyline line = path.polyline.to_polyline();
                        if (line.size() < 2) return;
                        const BoundingBox bounds = get_extents(line);
                        BoundingBox guard = window;
                        // Keep artificial clipping caps well outside the
                        // queried region, including native square/miter joins.
                        guard.offset(coord_t(std::ceil(scale_(4. * std::abs(path.width)))) + 4 * SCALED_EPSILON);
                        if (!guard.overlap(bounds)) return;
                        const Polylines parts = guard.contains(bounds.min) && guard.contains(bounds.max) ?
                            Polylines{line} : intersection_pl(Polylines{line}, Polygons{guard.polygon()});
                        for (const Polyline &part : parts) {
                            obstacle_vertices += part.size();
                            if (part.size() > max_road_vertices || obstacle_vertices > max_obstacle_vertices) {
                                too_complex = true;
                                break;
                            }
                            obstacles.emplace_back(part, path.width);
                        }
                    });
                }
            };
            add_others(collection);
            if (too_complex) {
                continue;
            }
            for (const auto &[line, width] : obstacles)
                append(occupied, offset(line, float(scale_(width * 0.5)) + 1.f));
            occupied = intersection(occupied, Polygons{window.polygon()});
            Polygons original = footprint(receiver);
            polygons_append(original, footprint(finish));
            const ExPolygons material = diff_ex(union_ex(allowed, original), union_(occupied));
            // Inset into the material, rather than letting visibility epsilon
            // put a full-width bend outside a collision boundary. Existing
            // source centerlines remain valid ways out of a tightly fitted cap.
            ExPolygons centers = offset_ex(material, -0.5f * float(scale_(flow.width)) - 2.f * SCALED_EPSILON);
            for (const ExtrusionPaths *paths : {&receiver, &finish})
                for (const ExtrusionPath &path : *paths)
                    expolygons_append(centers, union_ex(offset(path.polyline.to_polyline(),
                        3.f * float(SCALED_EPSILON), jtRound, 1., etOpenRound)));
            centers = union_ex(centers);
            const ExPolygons visible = offset_ex(centers, float(SCALED_EPSILON));
            auto connector = [&](const Point3 &a, const Point3 &b, ExtrusionPaths &output) {
                if (a == b) return true;
                if ((a - b).cast<double>().norm() > max_link) return false;
                Points points{a.to_point()};
                // Every candidate node lies in this convex window. Clipping
                // only the visibility mask preserves the graph and its order,
                // while avoiding repeated booleans against an entire platform.
                BoundingBox window;
                window.merge(a.to_point()); window.merge(b.to_point());
                window.offset(coord_t(std::ceil(max_link)) + SCALED_EPSILON);
                const Polygon clip{Points{window.min, Point(window.max.x(), window.min.y()),
                    window.max, Point(window.min.x(), window.max.y())}};
                const ExPolygons local_visible = intersection_ex(visible, Polygons{clip});
                if (!route_support_path(a.to_point(), b.to_point(), centers, local_visible, max_link, points)) {
                    return false;
                }
                Polyline line(std::move(points));
                if (line.length() > 1.5 * max_link) {
                    return false;
                }
                ExtrusionPath path(flow);
                path.polyline = Polyline3(std::move(line));
                const ExPolygons fit_material = union_ex(material, offset(original, 4.f * float(SCALED_EPSILON)));
                if (area(diff_ex(path.polygons_covered_by_width(), fit_material)) > sqr(double(scale_(0.002)))) {
                    return false;
                }
                double retraced = 0.;
                for (const Polyline &overlap : intersection_pl(Polylines{path.polyline.to_polyline()},
                        offset(original, -0.25f * float(scale_(flow.width))))) retraced += overlap.length();
                if (retraced > 1.5 * scale_(flow.width)) {
                    return false;
                }
                output.push_back(std::move(path));
                return true;
            };
            ExtrusionPaths proposed;
            if (candidate.append) {
                proposed = receiver;
                if (!connector(proposed.back().last_point3(), finish.front().first_point3(), proposed)) continue;
                proposed.insert(proposed.end(), finish.begin(), finish.end());
            } else {
                const double size = chains[candidate.index].total_length;
                const bool closed = chains[candidate.index].closed;
                if (closed) {
                    proposed = slice(receiver, candidate.b, size);
                    auto remainder = slice(receiver, 0., candidate.a);
                    if (candidate.a > candidate.b) proposed = slice(receiver, candidate.b, candidate.a);
                    else proposed.insert(proposed.end(), remainder.begin(), remainder.end());
                    if (proposed.empty()) continue;
                    const Point3 end = proposed.front().first_point3();
                    if (!connector(proposed.back().last_point3(), finish.front().first_point3(), proposed)) continue;
                    proposed.insert(proposed.end(), finish.begin(), finish.end());
                    if (!connector(proposed.back().last_point3(), end, proposed)) continue;
                } else {
                    proposed = slice(receiver, 0., candidate.a);
                    auto tail = slice(receiver, candidate.b, size);
                    if (proposed.empty() || tail.empty()) continue;
                    if (!connector(proposed.back().last_point3(), finish.front().first_point3(), proposed)) continue;
                    proposed.insert(proposed.end(), finish.begin(), finish.end());
                    if (!connector(proposed.back().last_point3(), tail.front().first_point3(), proposed)) continue;
                    proposed.insert(proposed.end(), tail.begin(), tail.end());
                }
                const Polygons after = footprint(proposed);
                bool loses_bearing = false;
                if (upper_paths.empty()) {
                    loses_bearing = area(opening_ex(diff_ex(original, after), 0.5f * float(scale_(flow.height)))) >
                        sqr(double(SCALED_EPSILON));
                } else {
                    // The contact contour can take a local detour. Protect
                    // what its successor actually uses, rather than keeping
                    // every redundant inside corner of the old lower bead.
                    const Polygons before_all = union_(original, occupied);
                    const Polygons after_all = union_(after, occupied);
                    float expanded_width = -1.f;
                    Polygons before_expanded, after_expanded;
                    BoundingBox before_bounds;
                    for (const ExtrusionPath &upper : upper_paths) {
                        // Every upper road at the same width uses identical
                        // masks. Preserve their exact offset and input order,
                        // rather than rebuilding both masks for each road.
                        if (upper.width != expanded_width) {
                            before_expanded = offset(before_all, float(scale_(upper.width * 0.5) - SCALED_EPSILON));
                            after_expanded = offset(after_all, float(scale_(upper.width * 0.5)));
                            before_bounds = get_extents(before_expanded);
                            expanded_width = upper.width;
                        }
                        const Polyline upper_line = upper.polyline.to_polyline();
                        if (!before_bounds.defined || !before_bounds.overlap(get_extents(upper_line))) continue;
                        const Polylines was_supported = intersection_pl(Polylines{upper_line},
                            before_expanded);
                        for (const Polyline &lost : diff_pl(was_supported, after_expanded))
                            loses_bearing |= lost.length() > scale_(0.002);
                        if (loses_bearing) break;
                    }
                }
                if (loses_bearing) {
                    continue;
                }
            }
            auto merged = std::make_unique<ExtrusionMultiPath>();
            merged->paths = proposed;
            if (!chains[small].reversible || !chains[candidate.index].reversible) merged->set_reverse();
            if (changed != nullptr) {
                changed->erase(*chains[small].slot);
                changed->erase(*chains[candidate.index].slot);
                changed->insert(merged.get());
            }
            delete *chains[candidate.index].slot;
            *chains[candidate.index].slot = merged.release();
            delete *chains[small].slot;
            *chains[small].slot = nullptr;
            chains[candidate.index].paths = std::move(proposed);
            chains[candidate.index].bounds.merge(chains[small].bounds);
            chains[candidate.index].vertices = vertex_count(chains[candidate.index].paths);
            chains[candidate.index].total_length = length(chains[candidate.index].paths);
            chains[candidate.index].closed = chains[candidate.index].paths.front().first_point3() ==
                chains[candidate.index].paths.back().last_point3();
            chains[small].paths.clear();
            chains[small].vertices = 0;
            ++joined;
            break;
        }
    }
    std::function<void(ExtrusionEntityCollection &)> clean = [&](ExtrusionEntityCollection &group) {
        for (ExtrusionEntity *&entity : group.entities)
            if (auto *children = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
                clean(*children);
                if (children->empty()) { delete children; entity = nullptr; }
            }
        group.entities.erase(std::remove(group.entities.begin(), group.entities.end(), nullptr), group.entities.end());
    };
    clean(collection);
    return joined;
}

size_t modulate_joined_support_paths(SupportLayerPtrs &layers, float minimum_height,
    const std::set<const ExtrusionEntity *> &changed, std::vector<coordf_t> *affected_print_zs,
    float maximum_height,
    const std::function<const Polygons &(coordf_t, coordf_t, float)> &gap_collisions)
{
    if (affected_print_zs != nullptr)
        affected_print_zs->clear();
    if (changed.empty()) return 0;
    const bool repair_small_gaps = maximum_height > minimum_height && bool(gap_collisions);

    // Most organic prints enter this repair pass because a stepped contact
    // exists, while every emitted road still ends exactly on its own output
    // plane.  In that case the detailed pass would inspect every path and
    // build bead polygons only to reject them by the same Z test below.  Do
    // that test once up front.  This is deliberately only a vertical
    // conservative prefilter: when any possible overlap remains, the exact
    // footprint/intersection path below is unchanged.
    std::vector<float> max_changed_height(layers.size(), 0.f);
    for (size_t layer_idx = 0; layer_idx < layers.size(); ++layer_idx) {
        const SupportLayer *layer = layers[layer_idx];
        for (const ExtrusionEntity *entity : layer->support_fills.entities) {
            if (changed.count(entity) == 0)
                continue;
            for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                if (repair_small_gaps && path.z_contoured) return;
                max_changed_height[layer_idx] = std::max(max_changed_height[layer_idx],
                    repair_small_gaps ? maximum_height : path.height);
            });
        }
    }
    for (size_t layer_idx = 0; layer_idx < layers.size(); ++layer_idx) {
        const float height = max_changed_height[layer_idx];
        if (height <= 0.f)
            continue;
        const double lower_z = layers[layer_idx]->print_z - height + EPSILON;
        for (size_t below_idx = layer_idx; below_idx-- > 0;) {
            const double delta = layers[layer_idx]->print_z - layers[below_idx]->print_z;
            if (delta < minimum_height - EPSILON)
                continue;
            if (layers[below_idx]->print_z > lower_z) {
                // At least one path can vertically overlap a lower printed
                // layer.  Keep all historical exact geometry checks.
                goto exact_modulation;
            }
            // Layers are ordered by print_z; once below the lower bound no
            // earlier layer can become a candidate.
            break;
        }
    }
    return 0;

exact_modulation:
    double max_height = 0.;
    for (const SupportLayer *layer : layers)
        for_each_extrusion_path(layer->support_fills, [&](const ExtrusionPath &path) {
            max_height = std::max(max_height, double(path.height));
        });
    if (repair_small_gaps)
        max_height = std::max(max_height, double(maximum_height));
    struct PrintedLayer {
        SupportGeneratorLayer source;
        std::unique_ptr<TreeSupport3D::OrganicSupportPolygonGeometry> local_geometry;
        const SupportLayer *printed = nullptr;
        BoundingBox printed_bounds;
        std::vector<BoundingBox> printed_island_bounds;
        bool initialized = false;
    };
    std::deque<PrintedLayer> recent;
    size_t adjusted = 0;
    for (SupportLayer *layer : layers) {
        while (!recent.empty() && recent.front().source.print_z < layer->print_z - max_height - EPSILON)
            recent.pop_front();
        std::function<void(ExtrusionEntityCollection &)> modulate = [&](ExtrusionEntityCollection &group) {
            for (ExtrusionEntity *&entity : group.entities) {
                if (auto *children = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
                    modulate(*children);
                    continue;
                }
                if (changed.count(entity) == 0) continue;
                ExtrusionPaths result;
                bool altered = false;
                for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                    if (repair_small_gaps && (!is_support(path.role()) || path.z_contoured || path.is_force_no_extrusion() || path.mm3_per_mm <= 0.)) {
                        result.push_back(path);
                        return;
                    }
                    SupportGeneratorLayersPtr overlaps;
                    std::deque<SupportGeneratorLayer> permitted_gap_layers;
                    // A verified two-ended bearing bridge keeps its legal
                    // nominal thickness. Growing it down to an unrelated
                    // floor fills the intended bridge void and can intersect
                    // older contact slabs. Real overlaps may still shorten it.
                    const bool extend_height = repair_small_gaps &&
                        path.overhang_degree != TreeSupport3D::organic_support_bridge_height_marker;
                    // Most support layers already meet exactly at their Z
                    // boundaries. They need no geometric height modulation.
                    // Keep earlier material lazy until an actual vertical
                    // overlap query needs it; completed lower layers are stable.
                    std::vector<PrintedLayer *> candidates;
                    const BoundingBox path_bounds = support_path_bounds(path);
                    for (PrintedLayer &below : recent) {
                        const double possible_height = extend_height ? double(maximum_height) : double(path.height);
                        if ((extend_height ? below.source.print_z < layer->print_z - possible_height - EPSILON :
                                below.source.print_z <= layer->print_z - path.height + EPSILON) ||
                            layer->print_z - below.source.print_z < minimum_height - EPSILON)
                            continue;
                        // support_islands is already assembled for every
                        // printed layer. Reject clearly disjoint layers
                        // before constructing bead polygons and running a
                        // Clipper intersection. Empty islands retain the
                        // exact historical path because there is no safe
                        // rejection envelope.
                        if (path_bounds.defined) {
                            if (!below.printed_island_bounds.empty()) {
                                const bool overlaps_island = std::any_of(
                                    below.printed_island_bounds.begin(), below.printed_island_bounds.end(),
                                    [&path_bounds](const BoundingBox &island_bounds) {
                                        return island_bounds.overlap(path_bounds);
                                    });
                                if (!overlaps_island)
                                    continue;
                            } else if (below.printed_bounds.defined && !below.printed_bounds.overlap(path_bounds)) {
                                continue;
                            }
                        }
                        candidates.push_back(&below);
                    }
                    if (candidates.empty()) { result.push_back(path); return; }
                    const Polygons bead = repair_small_gaps ?
                        offset(path.polyline.to_polyline(), float(scale_(path.width * 0.5)), jtRound, scale_(0.002), etOpenRound) :
                        path.polygons_covered_by_width();
                    // support_islands is the union of the printable support
                    // regions and therefore a conservative superset of the
                    // emitted support beads.  Reject candidates that do not
                    // touch that already-built envelope before constructing
                    // the more expensive per-road union below.
                    if (!repair_small_gaps) candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                        [&bead](PrintedLayer *below) {
                            return !below->printed->support_islands.empty() &&
                                intersection(below->printed->support_islands, bead).empty();
                        }), candidates.end());
                    if (candidates.empty()) { result.push_back(path); return; }
                    for (PrintedLayer *below : candidates) {
                        if (!below->initialized) {
                            for_each_extrusion_path(below->printed->support_fills, [&](const ExtrusionPath &printed) {
                                if (!printed.is_force_no_extrusion() && printed.mm3_per_mm > 0.) {
                                    if (repair_small_gaps)
                                        append(below->source.polygons, offset(printed.polyline.to_polyline(),
                                            float(scale_(printed.width * 0.5)) + float(SCALED_EPSILON), jtRound, scale_(0.002), etOpenRound));
                                    else
                                        printed.polygons_covered_by_width(below->source.polygons, float(SCALED_EPSILON));
                                }
                            });
                            if (repair_small_gaps)
                                below->local_geometry = std::make_unique<TreeSupport3D::OrganicSupportPolygonGeometry>(
                                    std::move(below->source.polygons));
                            else
                                below->source.polygons = union_(below->source.polygons);
                            below->initialized = true;
                        }
                        Polygons bearing = repair_small_gaps ?
                            TreeSupport3D::organic_support_clipped_intersection(bead, *below->local_geometry) :
                            intersection(bead, below->source.polygons);
                        if (area(bearing) <= sqr(double(scale_(0.001))))
                            continue;
                        if (repair_small_gaps && below->source.print_z < layer->print_z - path.height - EPSILON) {
                            // The caller grows this mask by a full road width:
                            // the fragmenter below expands the bearing by half
                            // a width, while the new bead needs its other half.
                            bearing = diff(bearing, gap_collisions(below->source.print_z, layer->print_z, path.width));
                            if (area(bearing) <= sqr(double(scale_(0.001)))) continue;
                        }
                        if (repair_small_gaps) {
                            // Only material inside this road's bead can
                            // influence its centerline after the half-width
                            // expansion. Never re-union/offset the complete
                            // predecessor layer for each individual road.
                            permitted_gap_layers.emplace_back();
                            permitted_gap_layers.back().print_z = below->source.print_z;
                            permitted_gap_layers.back().polygons = std::move(bearing);
                            overlaps.push_back(&permitted_gap_layers.back());
                        } else
                            overlaps.push_back(&below->source);
                    }
                    if (overlaps.empty()) { result.push_back(path); return; }
                    SupportGeneratorLayer source;
                    source.print_z = layer->print_z;
                    source.bottom_z = layer->print_z - path.height;
                    source.height = path.height;
                    ExtrusionEntityCollection fragments;
                    append_support_entity(fragments.entities, std::make_unique<ExtrusionPath>(path));
                    modulate_extrusion_by_overlapping_layers(fragments.entities, source, overlaps, repair_small_gaps);
                    for (ExtrusionEntity *fragment : fragments.entities)
                        for_each_extrusion_path(*fragment, [&](const ExtrusionPath &part) { result.push_back(part); });
                    altered = true;
                });
                if (altered) {
                    auto *replacement = new ExtrusionMultiPath;
                    replacement->paths = std::move(result);
                    if (!entity->can_reverse()) replacement->set_reverse();
                    delete entity;
                    entity = replacement;
                    ++adjusted;
                    if (affected_print_zs != nullptr)
                        affected_print_zs->push_back(layer->print_z);
                }
            }
        };
        modulate(layer->support_fills);
        recent.emplace_back();
        recent.back().source.print_z = layer->print_z;
        recent.back().printed = layer;
        if (!layer->support_islands.empty()) {
            recent.back().printed_bounds = get_extents(layer->support_islands);
            recent.back().printed_island_bounds.reserve(layer->support_islands.size());
            for (const ExPolygon &island : layer->support_islands)
                recent.back().printed_island_bounds.push_back(get_extents(island));
        }
    }
    return adjusted;
}


size_t generate_support_toolpaths(
    SupportLayerPtrs &support_layers, const PrintObjectConfig &config,
    const SupportParameters &support_params, const SlicingParameters &slicing_params,
    const SupportGeneratorLayersPtr &raft_layers, const SupportGeneratorLayersPtr &bottom_contacts,
    const SupportGeneratorLayersPtr &top_contacts, const SupportGeneratorLayersPtr &intermediate_layers,
    const SupportGeneratorLayersPtr &interface_layers, const SupportGeneratorLayersPtr &base_interface_layers,
    SupportGeneratorLayerPager *pager, const Point &support_offset, std::vector<coordf_t> *affected_print_zs)
{
    return generate_support_toolpaths(support_layers, config, support_params, slicing_params,
        raft_layers, bottom_contacts, top_contacts, intermediate_layers, interface_layers, base_interface_layers,
        pager, support_offset, affected_print_zs, nullptr);
}

size_t generate_support_toolpaths(
    SupportLayerPtrs                    &support_layers,
    const PrintObjectConfig             &config,
    const SupportParameters             &support_params,
    const SlicingParameters             &slicing_params,
    const SupportGeneratorLayersPtr     &raft_layers,
    const SupportGeneratorLayersPtr     &bottom_contacts,
    const SupportGeneratorLayersPtr     &top_contacts,
    const SupportGeneratorLayersPtr     &intermediate_layers,
    const SupportGeneratorLayersPtr     &interface_layers,
    const SupportGeneratorLayersPtr     &base_interface_layers,
    SupportGeneratorLayerPager          *pager,
    const Point                         &support_offset,
    std::vector<coordf_t>              *affected_print_zs,
    const TreeSupport3D::OrganicSupportContactDomain *contact_domain,
    const std::function<void()> &admit_generated_candidates,
    bool native_model_contacts)
{
    if (native_model_contacts && contact_domain == nullptr)
        throw std::invalid_argument("Native model contacts require a physical contact domain");
    if (affected_print_zs != nullptr)
        affected_print_zs->clear();
    const bool capture_source_types=capture_interface_sources;
    const bool native_organic = support_params.support_style == smsTreeOrganic && !contact_domain;
    const bool check_organic_bearing = native_organic && !capture_source_types &&
        std::abs(slicing_params.belt_floor_shear_factor) <= EPSILON;
    // The normal-support capture consumes only interface extrusion paths.
    // Keep the source polygons for merging and height modulation below.
    const bool capture_interfaces_only = capture_source_types && !contact_domain &&
        support_params.support_style != smsTreeOrganic;
    const bool generate_base_material = !capture_interfaces_only ||
        (interface_source_capture && interface_source_capture->includes_base_material());
    if (capture_source_types && interface_source_capture) {
        for (size_t index=0;index<top_contacts.size();++index) {
            auto *source=top_contacts[index];
            if (!source) continue;
            if (pager) pager->load(1,index,*source);
            // Object clipping can erase the thin printable TopContact patch
            // while its real overhang is carried by an adjacent interface.
            // Preserve that ORIGINAL demand, not only the surviving strokes.
            // It is a projection target, never deposited bearing material.
            Polygons demand=source->polygons;
            // The overhang is a model projection. Its neighbouring contact
            // bead sits outside the configured XY clearance; omitting that
            // offset loses the entire narrow sloped contact after clipping.
            if (source->overhang_polygons) append(demand,offset(*source->overhang_polygons,
                scale_(support_params.gap_xy)+scale_(.005),jtRound,scale_(.001)));
            if (source->contact_polygons) append(demand,*source->contact_polygons);
            if (!demand.empty()) interface_source_capture->add_region({source->print_z,source->bottom_z,source->height,
                source->idx_object_layer_above,source->bridging,union_(std::move(demand))});
            if (pager) SupportGeneratorLayerPager::release_payload(*source);
        }
        for (size_t index=0;index<interface_layers.size();++index) {
            auto *source=interface_layers[index];
            if (!source || source->layer_type!=SupporLayerType::TopInterface) continue;
            if (pager) pager->load(3,index,*source);
            if (!source->polygons.empty()) interface_source_capture->add_transition({source->print_z,source->bottom_z,source->height,
                source->idx_object_layer_above,source->bridging,source->polygons});
            if (pager) SupportGeneratorLayerPager::release_payload(*source);
        }
    }

    size_t physical_height_adjustments = 0;
    // loop_interface_processor with a given circle radius.
    LoopInterfaceProcessor loop_interface_processor(1.5 * support_params.support_material_interface_flow.scaled_width());
    loop_interface_processor.n_contact_loops = config.support_interface_loop_pattern.value ? 1 : 0;

    std::vector<float>      angles { support_params.base_angle };
    if (config.support_base_pattern == smpRectilinearGrid)
        angles.push_back(support_params.interface_angle);
    std::vector<float>      raft_angles { support_params.raft_angle_base };
    if (config.raft_base_pattern == smpRectilinearGrid)
        raft_angles.push_back(support_params.raft_angle_interface);

    BoundingBox bbox_object(Point(-scale_(1.), -scale_(1.0)), Point(scale_(1.), scale_(1.)));

//    const coordf_t link_max_length_factor = 3.;
    const coordf_t link_max_length_factor = 0.;

    // Insert the raft base layers.
    auto n_raft_layers = std::min<size_t>(support_layers.size(), std::max(0, int(slicing_params.raft_layers()) - 1));

    // Keep parallelism while there is workspace. Once we reach the system
    // headroom, process one set of temporary polygons at a time.
    const auto layer_workers = [pager] {
        if (pager)
            return 1;
        const auto memory = support_memory_snapshot();
        const auto budget = support_cache_budget(memory.physical, memory.available);
        return memory.physical && memory.available <= budget.headroom ?
            1 : int(std::max(1u, std::thread::hardware_concurrency()));
    };
    tbb::task_arena raft_arena{ layer_workers() };
    raft_arena.execute([&] {
    tbb::parallel_for(tbb::blocked_range<size_t>(0, n_raft_layers),
        [&support_layers, &raft_layers, &intermediate_layers, &config, &support_params, &slicing_params,
            &bbox_object, &raft_angles, link_max_length_factor, pager]
            (const tbb::blocked_range<size_t>& range) {
        for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++ support_layer_id)
        {
            assert(support_layer_id < raft_layers.size());
            SupportLayer               &support_layer = *support_layers[support_layer_id];
            assert(support_layer.support_fills.entities.empty());
            SupportGeneratorLayer      &raft_layer    = *raft_layers[support_layer_id];
            if (pager != nullptr && support_layer_id < intermediate_layers.size() && intermediate_layers[support_layer_id] != nullptr)
                pager->load(2, support_layer_id, *intermediate_layers[support_layer_id]);

            std::unique_ptr<Fill> filler_interface = std::unique_ptr<Fill>(Fill::new_from_type(support_params.raft_interface_fill_pattern));
            std::unique_ptr<Fill> filler_support   = std::unique_ptr<Fill>(Fill::new_from_type(support_params.raft_base_fill_pattern));
            filler_interface->set_bounding_box(bbox_object);
            filler_support->set_bounding_box(bbox_object);

            Polygons raft_support_regions;
            Polygons raft_interface_regions;
            auto store_raft_regions = [&]() {
                support_layer.raft_support_islands = union_ex(raft_support_regions);
                support_layer.raft_interface_islands = union_ex(raft_interface_regions);
                ExPolygons raft_islands = support_layer.raft_support_islands;
                expolygons_append(raft_islands, support_layer.raft_interface_islands);
                support_layer.support_islands = union_ex(raft_islands);
            };

            // Print the tree supports cutting through the raft with the exception of the 1st layer, where a full support layer will be printed below
            // both the raft and the trees.
            // Trim the raft layers with the tree polygons.
            const Polygons &tree_polygons =
                support_layer_id > 0 && support_layer_id < intermediate_layers.size() && is_approx(intermediate_layers[support_layer_id]->print_z, support_layer.print_z) ?
                intermediate_layers[support_layer_id]->polygons : Polygons();

            // Print the support base below the support columns, or the support base for the support columns plus the contacts.
            if (support_layer_id > 0) {
                const Polygons &to_infill_polygons = (support_layer_id < slicing_params.base_raft_layers) ?
                    raft_layer.polygons :
                    //FIXME misusing contact_polygons for support columns.
                    ((raft_layer.contact_polygons == nullptr) ? Polygons() : *raft_layer.contact_polygons);
                // Trees may cut through the raft layers down to a print bed.
                Flow flow(float(support_params.support_material_flow.width()), float(raft_layer.height), support_params.support_material_flow.nozzle_diameter());
                assert(!raft_layer.bridging);
                if (! to_infill_polygons.empty()) {
                    Polygons support_region = tree_polygons.empty() ?
                        to_infill_polygons : diff(to_infill_polygons, tree_polygons);
                    Fill *filler = filler_support.get();
                    filler->angle = raft_angles[support_layer_id % raft_angles.size()];
                    filler->spacing = support_params.support_material_flow.spacing();
                    filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / support_params.raft_base_density));
                    polygons_append(raft_support_regions, support_region);
                    fill_expolygons_with_sheath_generate_paths(
                        // Destination
                        support_layer.support_fills.entities,
                        // Regions to fill
                        support_region,
                        // Filler and its parameters
                        filler, float(support_params.raft_base_density),
                        // Extrusion parameters
                        ExtrusionRole::erSupportMaterial, flow,
                        support_params, support_params.with_sheath, false,
                        support_params.raft_base_fill_pattern == ipConcentric);
                }
                if (! tree_polygons.empty()) {
                    polygons_append(raft_support_regions, tree_polygons);
                    tree_supports_generate_paths(support_layer.support_fills.entities, tree_polygons, flow, support_params);
                }
            }

            Fill *filler = filler_interface.get();
            Flow  flow = support_params.first_layer_flow;
            float density = 0.f;
            if (support_layer_id == 0) {
                // Base flange.
                filler->angle = support_params.raft_angle_1st_layer;
                filler->spacing = support_params.first_layer_flow.spacing();
                density       = float(config.raft_first_layer_density.value * 0.01);
            } else if (support_layer_id >= slicing_params.base_raft_layers) {
                filler->angle = support_params.raft_interface_angle(support_layer.interface_id());
                // We don't use $base_flow->spacing because we need a constant spacing
                // value that guarantees that all layers are correctly aligned.
                filler->spacing = support_params.support_material_flow.spacing();
                assert(! raft_layer.bridging);
                flow          = Flow(float(support_params.raft_interface_flow.width()), float(raft_layer.height), support_params.raft_interface_flow.nozzle_diameter());
                density       = float(support_params.raft_interface_density);
            } else {
                store_raft_regions();
                continue;
            }
            filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / density));
            Polygons raft_region = tree_polygons.empty() ?
                raft_layer.polygons : diff(raft_layer.polygons, tree_polygons);
            if (support_layer_id < slicing_params.base_raft_layers)
                polygons_append(raft_support_regions, raft_region);
            else
                polygons_append(raft_interface_regions, raft_region);
            fill_expolygons_with_sheath_generate_paths(
                // Destination
                support_layer.support_fills.entities,
                // Regions to fill
                raft_region,
                // Filler and its parameters
                filler, density,
                // Extrusion parameters
                (support_layer_id < slicing_params.base_raft_layers) ? ExtrusionRole::erSupportMaterial : ExtrusionRole::erSupportMaterialInterface, flow,
                // sheath at first layer
                support_params, support_layer_id == 0, support_layer_id == 0,
                support_params.raft_interface_fill_pattern == ipConcentric);

            store_raft_regions();
            if (pager != nullptr && support_layer_id < intermediate_layers.size() && intermediate_layers[support_layer_id] != nullptr)
                SupportGeneratorLayerPager::release_payload(*intermediate_layers[support_layer_id]);
        }
    });
    });

    struct LayerCacheItem {
        LayerCacheItem(SupportGeneratorLayerExtruded *layer_extruded = nullptr) : layer_extruded(layer_extruded) {}
        SupportGeneratorLayerExtruded         *layer_extruded;
        std::vector<SupportGeneratorLayer*>    overlapping;
    };
    struct LayerCache {
        SupportGeneratorLayerExtruded                                     bottom_contact_layer;
        SupportGeneratorLayerExtruded                                     top_contact_layer;
        SupportGeneratorLayerExtruded                                     base_layer;
        SupportGeneratorLayerExtruded                                     interface_layer;
        SupportGeneratorLayerExtruded                                     base_interface_layer;
        std::deque<SupportGeneratorLayerExtruded>                          extra_base_layers;
        boost::container::small_vector<LayerCacheItem, 5>                  nonempty;

        float    ironing_angle;
        Polygons polys_to_iron;

        using ContactGeometry = TreeSupport3D::OrganicSupportPolygonGeometry;
        struct ContactMask {
            float center_padding;
            TreeSupport3D::OrganicSupportContactDomain::BodyPlan contact_plan;
            std::unique_ptr<ContactGeometry> source_index;
            std::unique_ptr<ContactGeometry> boundary_wall_index;
            std::unique_ptr<ContactGeometry> interior;
            std::optional<std::vector<SupportHeightBearing>> bearings;
        };
        // Native model-contact materialization owns its original source curves.
        // Only branch/body generation uses the physical source-space plan.
        bool emitted_body_plan = true;
        SupportContactFieldCache *contact_fields{nullptr};
        std::map<std::pair<float, float>, ContactMask> contact_masks;
        std::map<std::pair<float, float>, std::unique_ptr<ContactGeometry>> emitted_contact_masks;
        const ContactGeometry &emitted_contact_mask(const TreeSupport3D::OrganicSupportContactDomain &domain,
            double top, float height, float width) {
            const auto key = std::make_pair(height, width);
            auto found = emitted_contact_masks.find(key);
            if (found == emitted_contact_masks.end()) {
                const auto slabs = domain.emitted_keepout_slabs(top, height);
                Polygons interior;
                if (width > 0.f && !slabs.empty()) {
                    const float padding = float(scale_(0.5 * double(width) + 0.005));
                    interior = offset(contact_fields->get(slabs, padding)->polygons, -float(SCALED_EPSILON));
                }
                found = emitted_contact_masks.emplace(key, std::make_unique<ContactGeometry>(std::move(interior))).first;
            }
            return *found->second;
        }
        ContactMask &contact_mask(const TreeSupport3D::OrganicSupportContactDomain &domain,
            double top, float height, float width, double minimum_height) {
            const auto key = std::make_pair(height, width);
            auto found = contact_masks.find(key);
            if (found != contact_masks.end()) return found->second;
            // Plan with the same cap the writer and candidate admission use.
            // Adjacent raw slots may round to one physical plane; a touching
            // future interface is not an obstacle inside this body slab.
            const double cap = emitted_body_plan ? TreeSupport3D::organic_support_emitted_z(top) : top;
            ContactMask mask{float(scale_(0.5 * double(width) + 0.005)),
                domain.plan_body(cap - height, cap, minimum_height, emitted_body_plan), {}, {}, {}, {}};
            return contact_masks.emplace(key, std::move(mask)).first->second;
        }

        const ContactGeometry &contact_interior(ContactMask &mask) const {
            if (!mask.interior) {
                Polygons centers;
                for (const auto &contact : mask.contact_plan)
                    append(centers, contact_fields->get(contact.slabs, mask.center_padding)->polygons);
                mask.interior = std::make_unique<ContactGeometry>(offset(union_(std::move(centers)), -float(SCALED_EPSILON)));
            }
            return *mask.interior;
        }

        const std::vector<SupportHeightBearing> &contact_bearings(ContactMask &mask) const {
            if (!mask.bearings) {
                auto &bearings = mask.bearings.emplace();
                for (const auto &contact : mask.contact_plan)
                    if (contact.can_bear)
                        bearings.push_back({contact.top, contact_fields->get(contact.slabs, mask.center_padding)});
            }
            return *mask.bearings;
        }

        Polygons exclude_contacts(const Polygons &source, ContactMask &mask, bool walls_on_boundary = false) const {
            const bool cut_wall_centers = emitted_body_plan && walls_on_boundary;
            auto &source_index = cut_wall_centers ? mask.boundary_wall_index : mask.source_index;
            if (!source_index) {
                // Organic outer walls follow the section boundary. Reserve a
                // full bead radius there, so a cut against a contact leaves a
                // printable wall on the boundary of the new section.
                const float padding = !emitted_body_plan || cut_wall_centers ? mask.center_padding : float(scale_(0.005));
                Polygons exclusions;
                for (const auto &contact : mask.contact_plan)
                    if (!contact.can_bear)
                        append(exclusions, contact_fields->get(contact.slabs, padding)->polygons);
                exclusions = union_(std::move(exclusions));
                if (!emitted_body_plan)
                    exclusions = offset(exclusions, float(scale_(0.002)));
                source_index = std::make_unique<ContactGeometry>(std::move(exclusions));
            }
            if (source_index->polygons.empty()) return source;
            // Every small native neck reads the same immutable plane mask.
            // Build its exact spatial/vertex index once, then submit only
            // nearby clip edges instead of the whole model-wide envelope.
            const BoundingBox window=get_extents(source).inflated(4*SCALED_EPSILON);
            return diff(source,TreeSupport3D::organic_support_clipped_candidates(window,*source_index));
        }

        void add_nonempty_and_sort() {
            // From here on only the original layer and the generated paths
            // are needed. Do not retain clipped polygons across all layers.
            auto add_layer = [this](SupportGeneratorLayerExtruded &item) {
                item.release_fill_polygons();
                if (!item.empty())
                    nonempty.emplace_back(&item);
            };
            for (auto *item : { &bottom_contact_layer, &top_contact_layer, &interface_layer, &base_interface_layer, &base_layer })
                add_layer(*item);
            for (auto &item : extra_base_layers)
                add_layer(item);
            // Sort the layers with the same print_z coordinate by their heights, thickest first.
            std::stable_sort(this->nonempty.begin(), this->nonempty.end(), [](const LayerCacheItem &lc1, const LayerCacheItem &lc2) { return lc1.layer_extruded->layer->height > lc2.layer_extruded->layer->height; });
        }
    };
    std::optional<SupportContactFieldCache> contact_fields;
    if (contact_domain)
        contact_fields.emplace(*contact_domain);
    std::vector<LayerCache>             layer_caches(support_layers.size());

    // Adjacent organic roofs can dominate the entire slice. Give each layer
    // its own task so a worker cannot retain two expensive roofs in one range.
    const auto for_each_layer = [&](const auto &body) {
        const tbb::blocked_range<size_t> layers(n_raft_layers, support_layers.size());
        if (native_organic && !pager)
            tbb::parallel_for(layers, body, tbb::simple_partitioner{});
        else
            tbb::parallel_for(layers, body);
    };
    // Keep body cross-sections separate from the contact travel mask until
    // the independent organic schedule has been finalized.
    const bool plan_trunks = check_organic_bearing && support_params.organic_independent_layer_height &&
        slicing_params.raft_layers() == 0 && support_layers.size() >= 4 &&
        slicing_params.min_layer_height + EPSILON <
            std::min<double>(slicing_params.max_suport_layer_height, support_params.support_material_flow.width()) &&
        (config.support_base_pattern == smpRectilinear || config.support_base_pattern == smpNone ||
         config.support_base_pattern == smpDefault);
    std::vector<Polygons> contact_islands(plan_trunks ? support_layers.size() : 0);
    tbb::task_arena layer_arena{ layer_workers() };
    layer_arena.execute([&] {
    for_each_layer(
        [&config, &slicing_params, &support_params, &support_layers, &contact_islands, &bottom_contacts, &top_contacts, &intermediate_layers, &interface_layers, &base_interface_layers, &layer_caches, &loop_interface_processor,
            &bbox_object, &angles, &contact_fields, n_raft_layers, link_max_length_factor, pager, contact_domain, native_model_contacts,
            capture_interfaces_only, generate_base_material, native_organic]
            (const tbb::blocked_range<size_t>& range) {
        // Indices of the 1st layer in their respective container at the support layer height.
        size_t idx_layer_bottom_contact   = size_t(-1);
        size_t idx_layer_top_contact      = size_t(-1);
        size_t idx_layer_intermediate     = size_t(-1);
        size_t idx_layer_interface        = size_t(-1);
        size_t idx_layer_base_interface   = size_t(-1);
        const auto fill_type_first_layer  = ipRectilinear;
        const bool expanded_snug = config.support_type.value == stNormalAuto &&
            support_params.support_style == smsSnug && config.support_expansion.value > 0.;
        auto interface_pattern = [&](InfillPattern pattern) {
            // Sparse organic interfaces are platforms, not structural trunks.
            // The legacy density fallback chooses SupportBase, which adds
            // arches and return roads instead of the configured straight rows.
            return support_params.support_style == smsTreeOrganic && pattern == ipSupportBase ?
                ipRectilinear : pattern;
        };
        const InfillPattern top_contact_fill_pattern = interface_pattern(support_params.top_contact_fill_pattern);
        const InfillPattern bottom_contact_fill_pattern = interface_pattern(support_params.bottom_contact_fill_pattern);
        const InfillPattern interface_fill_pattern = interface_pattern(support_params.interface_fill_pattern);
        auto filler_top_contact     = std::unique_ptr<Fill>(Fill::new_from_type(top_contact_fill_pattern));
        auto filler_bottom_contact  = std::unique_ptr<Fill>(Fill::new_from_type(bottom_contact_fill_pattern));
        auto filler_interface       = std::unique_ptr<Fill>(Fill::new_from_type(interface_fill_pattern));
        // Filler for the 1st layer interface, if different from filler_interface.
        auto filler_first_layer_ptr = std::unique_ptr<Fill>(range.begin() == 0 && top_contact_fill_pattern != fill_type_first_layer ? Fill::new_from_type(fill_type_first_layer) : nullptr);
        // Pointer to the 1st layer interface filler.
        auto filler_first_layer     = filler_first_layer_ptr ? filler_first_layer_ptr.get() : filler_top_contact.get();
        // Filler for the 1st layer interface, if different from filler_interface.
        const bool top_interfaces_enabled    = support_params.num_top_interface_layers > 0;
        const bool bottom_interfaces_enabled = support_params.num_bottom_interface_layers > 0;
        const coordf_t base_interface_density = top_interfaces_enabled || !bottom_interfaces_enabled ?
            support_params.top_interface_density : support_params.bottom_interface_density;
        auto filler_raft_contact_ptr = std::unique_ptr<Fill>(range.begin() == n_raft_layers && !top_interfaces_enabled ?
            Fill::new_from_type(support_params.raft_interface_fill_pattern) : nullptr);
        // Pointer to the 1st layer interface filler.
        auto filler_raft_contact     = filler_raft_contact_ptr ? filler_raft_contact_ptr.get() : filler_interface.get();
        // Filler for the base interface (to be used for soluble interface / non soluble base, to produce non soluble interface layer below soluble interface layer).
        auto filler_base_interface  = std::unique_ptr<Fill>(base_interface_layers.empty() ? nullptr :
            Fill::new_from_type(base_interface_density > 0.95 || support_params.with_sheath ? ipRectilinear : ipSupportBase));
        auto filler_support         = std::unique_ptr<Fill>(Fill::new_from_type(support_params.base_fill_pattern));
        filler_top_contact->set_bounding_box(bbox_object);
        filler_bottom_contact->set_bounding_box(bbox_object);
        filler_interface->set_bounding_box(bbox_object);
        if (filler_first_layer_ptr)
            filler_first_layer_ptr->set_bounding_box(bbox_object);
        if (filler_raft_contact_ptr)
            filler_raft_contact_ptr->set_bounding_box(bbox_object);
        if (filler_base_interface)
            filler_base_interface->set_bounding_box(bbox_object);
        filler_support->set_bounding_box(bbox_object);
        for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++ support_layer_id)
        {
            SupportLayer &support_layer = *support_layers[support_layer_id];
            LayerCache   &layer_cache   = layer_caches[support_layer_id];
            layer_cache.emitted_body_plan = !native_model_contacts;
            layer_cache.contact_fields = contact_fields ? &*contact_fields : nullptr;
            if (contact_domain && support_layer_id > 0 &&
                std::abs(support_layers[support_layer_id - 1]->print_z - support_layer.print_z) <= EPSILON)
                continue;
            const float support_interface_angle = support_params.support_interface_angle(
                support_params.interface_pattern, support_layer.interface_id());
            const float support_top_contact_angle = support_params.support_interface_angle(
                support_params.top_contact_pattern, support_layer.interface_id());

            // Find polygons with the same print_z.
            SupportGeneratorLayerExtruded &bottom_contact_layer = layer_cache.bottom_contact_layer;
            SupportGeneratorLayerExtruded &top_contact_layer    = layer_cache.top_contact_layer;
            SupportGeneratorLayerExtruded &base_layer           = layer_cache.base_layer;
            SupportGeneratorLayerExtruded &interface_layer      = layer_cache.interface_layer;
            SupportGeneratorLayerExtruded &base_interface_layer = layer_cache.base_interface_layer;
            // Increment the layer indices to find a layer at support_layer.print_z.
            {
                auto fun = [&support_layer](const SupportGeneratorLayer *l){ return l->print_z >= support_layer.print_z - EPSILON; };
                idx_layer_bottom_contact  = idx_higher_or_equal(bottom_contacts,     idx_layer_bottom_contact,  fun);
                idx_layer_top_contact     = idx_higher_or_equal(top_contacts,        idx_layer_top_contact,     fun);
                idx_layer_intermediate    = idx_higher_or_equal(intermediate_layers, idx_layer_intermediate,    fun);
                idx_layer_interface       = idx_higher_or_equal(interface_layers,    idx_layer_interface,       fun);
                idx_layer_base_interface  = idx_higher_or_equal(base_interface_layers, idx_layer_base_interface,fun);
            }
            std::vector<SupportGeneratorLayer *> loaded_payloads;
            auto hydrate = [&](uint32_t group, const SupportGeneratorLayersPtr &layers, size_t index) {
                if (pager == nullptr || index >= layers.size() || layers[index] == nullptr)
                    return;
                SupportGeneratorLayer *layer = layers[index];
                if (std::find(loaded_payloads.begin(), loaded_payloads.end(), layer) == loaded_payloads.end()) {
                    pager->load(group, index, *layer);
                    loaded_payloads.push_back(layer);
                }
            };
            hydrate(0, bottom_contacts, idx_layer_bottom_contact);
            hydrate(1, top_contacts, idx_layer_top_contact);
            hydrate(2, intermediate_layers, idx_layer_intermediate);
            hydrate(3, interface_layers, idx_layer_interface);
            hydrate(4, base_interface_layers, idx_layer_base_interface);
            // Copy polygons from the layers.
            if (idx_layer_bottom_contact < bottom_contacts.size() && bottom_contacts[idx_layer_bottom_contact]->print_z < support_layer.print_z + EPSILON)
                bottom_contact_layer.layer = bottom_contacts[idx_layer_bottom_contact];
            if (idx_layer_top_contact < top_contacts.size() && top_contacts[idx_layer_top_contact]->print_z < support_layer.print_z + EPSILON)
                top_contact_layer.layer = top_contacts[idx_layer_top_contact];
            if (idx_layer_interface < interface_layers.size() && interface_layers[idx_layer_interface]->print_z < support_layer.print_z + EPSILON)
                interface_layer.layer = interface_layers[idx_layer_interface];
            if (idx_layer_base_interface < base_interface_layers.size() && base_interface_layers[idx_layer_base_interface]->print_z < support_layer.print_z + EPSILON)
                base_interface_layer.layer = base_interface_layers[idx_layer_base_interface];
            if (idx_layer_intermediate < intermediate_layers.size() && intermediate_layers[idx_layer_intermediate]->print_z < support_layer.print_z + EPSILON)
                base_layer.layer = intermediate_layers[idx_layer_intermediate];
            if (contact_domain && base_layer.layer) {
                // Several independent heads can end on this print plane.
                // Fill every source separately with its ORIGINAL height and
                // hollow contours. A filled union can erase an internal wall
                // which is the only bearer of a later contact.
                for (size_t source=idx_layer_intermediate+1;source<intermediate_layers.size();++source) {
                    const auto *candidate=intermediate_layers[source];
                    if (!candidate || candidate->print_z>=support_layer.print_z+EPSILON) break;
                    hydrate(2,intermediate_layers,source);
                    layer_cache.extra_base_layers.emplace_back();
                    layer_cache.extra_base_layers.back().layer=intermediate_layers[source];
                }
            }

            // This layer is a raft contact layer. Any contact polygons at this layer are raft contacts.
            bool raft_layer = slicing_params.interface_raft_layers && top_contact_layer.layer && is_approx(top_contact_layer.layer->print_z, slicing_params.raft_contact_top_z);
            const bool organic_tree = support_params.support_style == SupportMaterialStyle::smsTreeOrganic;
            const bool repair_legacy_contacts = organic_tree && !native_organic;
            const bool top_interfaces = support_params.num_top_interface_layers > 0;
            const bool bottom_interfaces = support_params.num_bottom_interface_layers > 0;
            const bool top_contact_matches_interface =
                top_contact_fill_pattern == interface_fill_pattern &&
                std::abs(support_params.top_contact_density -
                    (!interface_layer.empty() && interface_layer.layer->layer_type == SupporLayerType::BottomInterface ?
                     support_params.bottom_interface_density : support_params.top_interface_density)) < EPSILON &&
                support_params.top_contact_wall_count ==
                    (!interface_layer.empty() && interface_layer.layer->layer_type == SupporLayerType::BottomInterface ?
                     support_params.bottom_interface_wall_count : support_params.top_interface_wall_count);
            const bool bottom_contact_matches_interface =
                bottom_contact_fill_pattern == interface_fill_pattern &&
                std::abs(support_params.bottom_contact_density - support_params.bottom_interface_density) < EPSILON &&
                support_params.bottom_contact_wall_count == support_params.bottom_interface_wall_count;
            const bool top_bottom_contacts_match =
                top_contact_fill_pattern == bottom_contact_fill_pattern &&
                std::abs(support_params.top_contact_density - support_params.bottom_contact_density) < EPSILON &&
                support_params.top_contact_wall_count == support_params.bottom_contact_wall_count;
            if (!top_interfaces) {
                // If no top interface layers were requested, we treat the contact layer exactly as a generic base layer.
                // Don't merge the raft contact layer though.
                if (support_params.can_merge_support_regions && ! raft_layer) {
                    if (base_layer.could_merge(top_contact_layer))
                        base_layer.merge(std::move(top_contact_layer));
                    else if (base_layer.empty())
                        base_layer = std::move(top_contact_layer);
                }
            } else {
                if (!capture_interfaces_only && support_params.ironing && !top_contact_layer.empty()) {
                    // Inlong: save the top surface to be ironed later
                    layer_cache.ironing_angle = support_top_contact_angle; // TODO: should we rotate 90 degrees?
                    layer_cache.polys_to_iron = top_contact_layer.polygons_to_extrude();
                }

                loop_interface_processor.generate(top_contact_layer, support_params.support_material_interface_flow);
                // If no loops are allowed, we treat the contact layer exactly as a generic interface layer.
                // Merge interface_layer into top_contact_layer, as the top_contact_layer is not synchronized and therefore it will be used
                // to trim other layers.
                if (top_contact_layer.could_merge(interface_layer) && ! raft_layer && top_contact_matches_interface)
                    top_contact_layer.merge(std::move(interface_layer));
            }
            // Bottom contacts are real support-contact surfaces. Keep the
            // normal merge/difference rules for organic trees as well; using
            // them only as projection seeds drops the entire bottom contact
            // toolpath before extrusion.
            {
                if (!bottom_interfaces && support_params.can_merge_support_regions) {
                    if (base_layer.could_merge(bottom_contact_layer))
                        base_layer.merge(std::move(bottom_contact_layer));
                    else if (base_layer.empty() && ! bottom_contact_layer.empty() && ! bottom_contact_layer.layer->bridging)
                        base_layer = std::move(bottom_contact_layer);
                } else if (bottom_contact_layer.could_merge(top_contact_layer) && ! raft_layer) {
                    if (top_interfaces && bottom_interfaces && top_bottom_contacts_match) {
                        top_contact_layer.merge(std::move(bottom_contact_layer));
                    } else if (bottom_interfaces) {
                        top_contact_layer.set_polygons_to_extrude(
                            diff(top_contact_layer.polygons_to_extrude(), bottom_contact_layer.polygons_to_extrude()));
                    } else {
                        bottom_contact_layer.set_polygons_to_extrude(
                            diff(bottom_contact_layer.polygons_to_extrude(), top_contact_layer.polygons_to_extrude()));
                    }
                } else if (bottom_contact_layer.could_merge(interface_layer)) {
                    const bool interface_layer_is_bottom = interface_layer.layer->layer_type == SupporLayerType::BottomInterface;
                    if (bottom_interfaces && interface_layer_is_bottom && bottom_contact_matches_interface) {
                        bottom_contact_layer.merge(std::move(interface_layer));
                    } else {
                        bottom_contact_layer.set_polygons_to_extrude(
                            diff(bottom_contact_layer.polygons_to_extrude(), interface_layer.polygons_to_extrude()));
                    }
                }
            }

            if (organic_tree && contact_domain == nullptr &&
                (!base_layer.empty() || !base_interface_layer.empty())) {
                // Retain a bounded bead overlap at the existing handoff instead
                // of separating the trunk and interface by another half line.
                const coord_t trim_margin = -scale_(support_params.support_material_flow.nozzle_diameter() * 0.25);
                Polygons interface_polygons;
                if (!top_contact_layer.empty())
                    polygons_append(interface_polygons, top_contact_layer.polygons_to_extrude());
                if (!bottom_contact_layer.empty()) {
                    polygons_append(interface_polygons, bottom_contact_layer.polygons_to_extrude());
                    if (support_params.bottom_contact_wall_count > 0 && bottom_contact_layer.layer->contact_polygons)
                        polygons_append(interface_polygons, *bottom_contact_layer.layer->contact_polygons);
                }
                if (!interface_layer.empty())
                    polygons_append(interface_polygons, interface_layer.polygons_to_extrude());
                const Polygons trimmed_interface = offset(interface_polygons, trim_margin);
                if (!base_layer.empty())
                    base_layer.set_polygons_to_extrude(diff(base_layer.polygons_to_extrude(), trimmed_interface));
                if (!base_interface_layer.empty())
                    base_interface_layer.set_polygons_to_extrude(diff(base_interface_layer.polygons_to_extrude(), trimmed_interface));
            }


            // Top and bottom contacts, interface layers.
            enum class InterfaceLayerType { TopContact, BottomContact, RaftContact, Interface, InterfaceAsBase };
            // A printed contact owns its whole effective pattern region,
            // including intentional line-spacing voids. Generic interfaces
            // must not refill those voids with isolated residual strokes.
            // Actual beads also protect perimeter portions outside the patches.
            Polygons contact_keepout;
            auto extrude_interface = [&](SupportGeneratorLayerExtruded &layer_ex, InterfaceLayerType interface_layer_type) {
                if (!generate_base_material && interface_layer_type == InterfaceLayerType::InterfaceAsBase)
                    return;
                const bool native_top_interface=interface_layer_type==InterfaceLayerType::Interface &&
                    layer_ex.layer && layer_ex.layer->layer_type==SupporLayerType::TopInterface;
                // The initial model-root pass owns native bottom contacts;
                // the later body pass consumes their immutable printed plan.
                // Both use the physical domain without silently suppressing
                // the very model contacts being planned by the first pass.
                const bool native_bottom_interface=native_model_contacts &&
                    (interface_layer_type==InterfaceLayerType::BottomContact ||
                     (interface_layer_type==InterfaceLayerType::Interface && layer_ex.layer &&
                      layer_ex.layer->layer_type==SupporLayerType::BottomInterface));
                if (contact_domain && interface_layer_type != InterfaceLayerType::InterfaceAsBase &&
                    interface_layer_type != InterfaceLayerType::RaftContact && !native_top_interface &&
                    !native_bottom_interface) return;
                if (! layer_ex.empty() && ! layer_ex.polygons_to_extrude().empty()) {
                    bool interface_as_base = interface_layer_type == InterfaceLayerType::InterfaceAsBase;
                    bool raft_contact      = interface_layer_type == InterfaceLayerType::RaftContact;
                    // INLONG: detect bottom interface layers for density selection.
                    bool bottom_interface  = interface_layer_type == InterfaceLayerType::BottomContact ||
                        (interface_layer_type == InterfaceLayerType::Interface && layer_ex.layer->layer_type == SupporLayerType::BottomInterface);
                    //FIXME Bottom interfaces are extruded with the briding flow. Some bridging layers have its height slightly reduced, therefore
                    // the bridging flow does not quite apply. Reduce the flow to area of an ellipse? (A = pi * a * b)
                    auto *filler = raft_contact ? filler_raft_contact :
                        interface_layer_type == InterfaceLayerType::TopContact ? filler_top_contact.get() :
                        interface_layer_type == InterfaceLayerType::BottomContact ? filler_bottom_contact.get() :
                        filler_interface.get();
                    auto interface_flow = layer_ex.layer->bridging ?
                        Flow::bridging_flow(layer_ex.layer->height, support_params.support_material_bottom_interface_flow.nozzle_diameter()) :
                        (raft_contact ? &support_params.raft_interface_flow :
                         interface_as_base ? &support_params.support_material_flow : &support_params.support_material_interface_flow)
                            ->with_height(float(layer_ex.layer->height));
                    const SupportMaterialInterfacePattern pattern =
                        interface_layer_type == InterfaceLayerType::TopContact ? support_params.top_contact_pattern :
                        interface_layer_type == InterfaceLayerType::BottomContact ? support_params.bottom_contact_pattern :
                        support_params.interface_pattern;
                    const InfillPattern fill_pattern = raft_contact ? support_params.raft_interface_fill_pattern :
                        interface_layer_type == InterfaceLayerType::TopContact ? top_contact_fill_pattern :
                        interface_layer_type == InterfaceLayerType::BottomContact ? bottom_contact_fill_pattern :
                        interface_fill_pattern;
                    const InfillPattern legacy_fill_pattern = raft_contact ? support_params.raft_interface_fill_pattern :
                        interface_layer_type == InterfaceLayerType::TopContact ? support_params.top_contact_fill_pattern :
                        interface_layer_type == InterfaceLayerType::BottomContact ? support_params.bottom_contact_fill_pattern :
                        support_params.interface_fill_pattern;
                    filler->angle = interface_as_base ?
                            // If zero interface layers are configured, use the same angle as for the base layers.
                            angles[support_layer_id % angles.size()] :
                            // Use interface angle for the interface layers.
                            raft_contact ?
                                support_params.raft_interface_angle(support_layer.interface_id()) :
                                support_params.support_interface_angle(pattern, support_layer.interface_id());
                    // INLONG: pick density based on interface type.
                    double density = raft_contact ? support_params.raft_interface_density :
                        interface_as_base ? support_params.support_density :
                        interface_layer_type == InterfaceLayerType::TopContact ? support_params.top_contact_density :
                        interface_layer_type == InterfaceLayerType::BottomContact ? support_params.bottom_contact_density :
                        bottom_interface ? support_params.bottom_interface_density : support_params.top_interface_density;
                    filler->spacing = raft_contact ? support_params.raft_interface_flow.spacing() :
                        interface_as_base ? support_params.support_material_flow.spacing() : support_params.support_material_interface_flow.spacing();
                    // Organic contact/interface regions are often split into
                    // adjacent clipped polygons around a sharp overhang. A
                    // zero link length leaves every short fill segment
                    // isolated, even when the connector is fully inside the
                    // collision-safe interface polygon. Keep the existing
                    // base-support behavior, but allow the interface filler
                    // to stitch nearby segments into one printable platform.
                    const coordf_t interface_link_factor =
                        repair_legacy_contacts && !interface_as_base ? 3. : link_max_length_factor;
                    filler->link_max_length = coord_t(scale_(filler->spacing * interface_link_factor / density));
                    // Concentric contact surfaces can collapse into a narrow
                    // center remainder at a sharp tip.  The center paths are
                    // safe because they are clipped to the already collision-
                    // checked contact polygon, and are required for top and
                    // bottom contacts as well as raft contacts.  Without
                    // this, only raft contact layers fill the remainder and
                    // the model-side contact platform has a longitudinal gap.
                    const bool fill_concentric_contact_gaps =
                        fill_pattern == ipConcentric;
                    Polygons interface_fill_polygons = layer_ex.polygons_to_extrude();
                    if (contact_domain && (interface_as_base || native_model_contacts))
                        interface_fill_polygons = layer_cache.exclude_contacts(interface_fill_polygons, layer_cache.contact_mask(
                            *contact_domain, support_layer.print_z, interface_flow.height(), interface_flow.width(),
                            slicing_params.min_layer_height));
                    if (repair_legacy_contacts && !interface_as_base && !interface_fill_polygons.empty()) {
                        // Tree contact regions can be split by sub-nozzle
                        // clipping at a sharp corner. Close only a half-line-
                        // width seam before filling, so neighboring pieces
                        // become one platform while the change remains below
                        // one bead on either side of the seam.
                        const coord_t closing_distance = std::max<coord_t>(
                            1, interface_flow.scaled_width() / 2);
                        interface_fill_polygons = to_polygons(closing_ex(
                            interface_fill_polygons, closing_distance));
                    }
                    if (organic_tree && !interface_as_base &&
                        &layer_ex == &interface_layer && !contact_keepout.empty()) {
                        interface_fill_polygons = diff(
                            std::move(interface_fill_polygons), contact_keepout);
                        // Two separately inset interface walls would only be tangent
                        // at the shared edge. Use their usual extrusion spacing there,
                        // bounded by the configured overlap and the actual top cap.
                        if (native_organic && !bottom_interface && !top_contact_layer.empty() &&
                            support_params.top_contact_wall_count > 0 && support_params.top_interface_wall_count > 0 &&
                            !interface_fill_polygons.empty()) {
                            const float overlap = std::min<float>(interface_flow.scaled_width() - interface_flow.scaled_spacing(),
                                support_params.contact_wall_overlap * interface_flow.scaled_width());
                            if (overlap > 0) {
                                // Extend only an existing printable wall. Growing the
                                // raw region would turn narrow slivers into tiny loops.
                                const float half_width = 0.5f * interface_flow.scaled_width();
                                const Polygons centres = offset(interface_fill_polygons, -half_width);
                                if (!centres.empty())
                                    append(interface_fill_polygons, intersection(
                                        offset(centres, half_width + overlap, jtRound, scale_(0.005)),
                                        top_contact_layer.layer->polygons));
                            }
                        }
                    }
                    const ExtrusionRole interface_role = interface_as_base ?
                        ExtrusionRole::erSupportMaterial : ExtrusionRole::erSupportMaterialInterface;
                    ExPolygons fill_regions = union_safety_offset_ex(std::move(interface_fill_polygons));
                    const int wall_count = raft_contact || interface_as_base ? 0 :
                        interface_layer_type == InterfaceLayerType::TopContact ? support_params.top_contact_wall_count :
                        interface_layer_type == InterfaceLayerType::BottomContact ? support_params.bottom_contact_wall_count :
                        bottom_interface ? support_params.bottom_interface_wall_count : support_params.top_interface_wall_count;
                    const bool forced_first_layer = filler_first_layer_ptr != nullptr && filler == filler_first_layer;
                    const bool first_bed_interface = organic_tree && !interface_as_base && !raft_contact &&
                        layer_ex.layer->bottom_z <= EPSILON && std::abs(slicing_params.belt_floor_shear_factor) <= EPSILON;
                    const bool preserve_organic_narrow_regions = repair_legacy_contacts && !interface_as_base && !first_bed_interface;
                    FillParams fill_params;
                    fill_params.density = density;
                    fill_params.dont_adjust = true;
                    // Without a wall, free ends and U-turns must use the same limit.
                    // Rectilinear fill normally extends free ends into a perimeter.
                    if (expanded_snug && !interface_as_base && !raft_contact && !forced_first_layer &&
                        wall_count == 0 && fill_pattern == ipRectilinear) {
                        fill_regions = offset_ex(fill_regions, -0.5f * scaled<float>(filler->spacing),
                                                 jtRound, scale_(0.005));
                        fill_params.boundary_is_center_domain = true;
                    }
                    fill_params.fill_concentric_gaps = fill_concentric_contact_gaps;
                    fill_params.preserve_short_paths = preserve_organic_narrow_regions;
                    fill_params.connect_concentric_loops = repair_legacy_contacts && !interface_as_base &&
                        fill_pattern == ipConcentric && !forced_first_layer;
                    if (repair_legacy_contacts && !raft_contact && !interface_as_base && !forced_first_layer && fill_pattern == ipRectilinear) {
                        // Generate the rows without unlimited contour anchors,
                        // then use the native bounded support connector. A long
                        // anchor beside a single narrow row would add another
                        // almost coincident road instead of preserving density.
                        fill_params.connect_support_zigzag = true;
                        fill_params.anchor_length = 0.f;
                        fill_params.anchor_length_max = 0.f;
                    }
                    if (fill_concentric_contact_gaps)
                        fill_params.flow = interface_flow;
                    ExPolygons wall_regions;
                    if (organic_tree && interface_layer_type == InterfaceLayerType::BottomContact &&
                        wall_count > 0 && layer_ex.layer->contact_polygons)
                        wall_regions = union_safety_offset_ex(*layer_ex.layer->contact_polygons);
                    if (!wall_regions.empty())
                        support_layer.support_islands = union_ex(support_layer.support_islands, wall_regions);
                    const double wall_overlap =
                        (interface_layer_type == InterfaceLayerType::TopContact ||
                         interface_layer_type == InterfaceLayerType::BottomContact) ? support_params.contact_wall_overlap : 0.;
                    const size_t before_interface_fill = layer_ex.extrusions.size();
                    fill_support_interface_with_walls(layer_ex.extrusions.entities, fill_regions, filler, fill_params,
                        interface_role, interface_flow, wall_count,
                        // Replacing the sparse structural planner must not
                        // also enable new under-width medial fragments. Keep
                        // the existing narrow-contact rescue policy separate
                        // from the choice of row-connection algorithm.
                        preserve_organic_narrow_regions &&
                            (legacy_fill_pattern == ipConcentric || legacy_fill_pattern == ipRectilinear),
                        wall_regions.empty() ? nullptr : &wall_regions, wall_overlap, native_organic);
                    if (first_bed_interface && layer_ex.extrusions.size() == before_interface_fill)
                        for (const ExPolygon &region : fill_regions)
                            extrusion_entities_append_paths(layer_ex.extrusions.entities, draw_perimeters(region, 0.),
                                interface_role, interface_flow.mm3_per_mm(), interface_flow.width(), interface_flow.height());
                    if (organic_tree && !interface_layer.empty() &&
                        (interface_layer_type == InterfaceLayerType::TopContact ||
                         interface_layer_type == InterfaceLayerType::BottomContact)) {
                        if (native_organic) {
                            // Contact and projected roof own separate regions at this Z.
                            // Use the planned contact footprint, including loop and wall
                            // regions, before generating the neighboring roof.
                            if (!layer_ex.extrusions.empty()) {
                                polygons_append(contact_keepout, layer_ex.layer->polygons);
                                polygons_append(contact_keepout, to_polygons(wall_regions));
                            }
                            return;
                        }
                        Polygons printed;
                        for (const ExtrusionEntity *entity : layer_ex.extrusions.entities)
                            if (entity != nullptr) entity->polygons_covered_by_width(printed, 1.f);
                        for (const ExPolygon &part : fill_regions) {
                            Polygons footprint = to_polygons(part);
                            if (area(intersection(printed, footprint)) > sqr(double(scale_(0.001))))
                                polygons_append(contact_keepout, std::move(footprint));
                        }
                    }
                    // Only generic roofs use compact source arcs. A true
                    // top/bottom contact pad and a model-landing interface
                    // retain their original footprint for the trunk handoff.
                    // Run after narrow rescue so every new roof path is checked.
                    if (repair_legacy_contacts && interface_layer_type == InterfaceLayerType::Interface &&
                        layer_ex.layer->layer_type == SupporLayerType::TopInterface &&
                        layer_ex.layer->bottom_z > EPSILON)
                        collapse_narrow_interface_contours(layer_ex.extrusions.entities, 0, fill_regions, interface_flow, true);
                }
            };
            extrude_interface(top_contact_layer,    raft_layer ? InterfaceLayerType::RaftContact : top_interfaces ? InterfaceLayerType::TopContact : InterfaceLayerType::InterfaceAsBase);
            extrude_interface(bottom_contact_layer, bottom_interfaces ? InterfaceLayerType::BottomContact : InterfaceLayerType::InterfaceAsBase);
            if (organic_tree && !interface_layer.empty()) {
                // Contact paths must be generated before they are used as a
                // keepout. Include both contact directions because an
                // interface layer can be shared by top and bottom contact
                // projections on the same output Z.
                if (repair_legacy_contacts)
                    for (const SupportGeneratorLayerExtruded *contact_layer : { &top_contact_layer, &bottom_contact_layer })
                        for (const ExtrusionEntity *entity : contact_layer->extrusions.entities)
                            if (entity != nullptr)
                                entity->polygons_covered_by_width(contact_keepout, 1.f);
                if (!contact_keepout.empty())
                    contact_keepout = organic_bounded_union(std::move(contact_keepout));
            }
            const bool interface_layer_enabled = !interface_layer.empty() &&
                (interface_layer.layer->layer_type == SupporLayerType::BottomInterface ? bottom_interfaces : top_interfaces);
            extrude_interface(interface_layer,      interface_layer_enabled ? InterfaceLayerType::Interface : InterfaceLayerType::InterfaceAsBase);
            // Base interface layers under soluble interfaces
            if (generate_base_material && !base_interface_layer.empty() && !base_interface_layer.polygons_to_extrude().empty()) {
                Fill *filler = filler_base_interface.get();
                //FIXME Bottom interfaces are extruded with the briding flow. Some bridging layers have its height slightly reduced, therefore
                // the bridging flow does not quite apply. Reduce the flow to area of an ellipse? (A = pi * a * b)
                assert(! base_interface_layer.layer->bridging);
                Flow interface_flow = support_params.support_material_flow.with_height(float(base_interface_layer.layer->height));
                if (contact_domain)
                    base_interface_layer.set_polygons_to_extrude(layer_cache.exclude_contacts(base_interface_layer.polygons_to_extrude(),
                        layer_cache.contact_mask(*contact_domain, support_layer.print_z,
                            interface_flow.height(), interface_flow.width(), slicing_params.min_layer_height)));
                filler->angle   = support_interface_angle;
                filler->spacing = support_params.support_material_interface_flow.spacing();
                filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / base_interface_density));
                fill_expolygons_generate_paths(
                    // Destination
                    base_interface_layer.extrusions.entities,
                    //base_layer_interface.extrusions,
                    // Regions to fill
                    union_safety_offset_ex(base_interface_layer.polygons_to_extrude()),
                    // Filler and its parameters
                    filler, float(base_interface_density),
                    // Extrusion parameters
                    ExtrusionRole::erSupportMaterial, interface_flow);
            }

            // Base support or flange.
            auto extrude_base = [&](SupportGeneratorLayerExtruded &base_layer) {
            if (! base_layer.empty() && ! base_layer.polygons_to_extrude().empty()) {
                Fill             *filler          = filler_support.get();
                filler->angle = angles[support_layer_id % angles.size()];
                // We don't use $base_flow->spacing because we need a constant spacing
                // value that guarantees that all layers are correctly aligned.
                assert(! base_layer.layer->bridging);
                auto flow = support_params.support_material_flow.with_height(float(base_layer.layer->height));
                filler->spacing = support_params.support_material_flow.spacing();
                filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / support_params.support_density));
                float density = float(support_params.support_density);
                bool  sheath  = support_params.with_sheath;
                bool  no_sort = false;
                bool  done    = false;
                // Belt printers have no flat bed first layer — the belt is the tilted
                // build surface — so the dense raft_first_layer_density flange must not
                // fire anywhere, including the layer at z=0 (the belt-surface line).
                // (belt_floor_shear_factor is non-zero only when belt_printer is on.)
                // For every other printer type, support z is never negative, so this
                // matches the original "first layer at z=0" behaviour unchanged.
                const bool is_belt_printer = std::abs(slicing_params.belt_floor_shear_factor) > EPSILON;
                if (! is_belt_printer && base_layer.layer->bottom_z < EPSILON) {
                    // Base flange (the 1st layer).
                    filler = filler_first_layer;
                    filler->angle = Geometry::deg2rad(float(config.support_angle.value + 90.));
                    density = float(config.raft_first_layer_density.value * 0.01);
                    flow = support_params.first_layer_flow;
                    // use the proper spacing for first layer as we don't need to align
                    // its pattern to the other layers
                    //FIXME When paralellizing, each thread shall have its own copy of the fillers.
                    filler->spacing = flow.spacing();
                    filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / density));
                    sheath  = true;
                    no_sort = true;
                } else if (support_params.support_style == SupportMaterialStyle::smsTreeOrganic &&
                           (config.support_base_pattern == smpNone || config.support_base_pattern == smpDefault)) {
                    if (contact_domain)
                        base_layer.set_polygons_to_extrude(layer_cache.exclude_contacts(base_layer.polygons_to_extrude(),
                            layer_cache.contact_mask(*contact_domain, support_layer.print_z, flow.height(), flow.width(),
                                slicing_params.min_layer_height), true));
                    if (base_layer.layer->organic_bearing)
                        fill_expolygons_with_sheath_generate_paths(base_layer.extrusions.entities,
                            base_layer.polygons_to_extrude(), filler, 0.f, erSupportMaterial,
                            flow, support_params, true, no_sort, false, false, false,
                            &support_params.tree_support_wall_seam_gap, base_layer.layer->organic_bearing.get());
                    else
                        tree_supports_generate_paths(base_layer.extrusions.entities, base_layer.polygons_to_extrude(), flow, support_params);
                    done = true;
                }
                if (! done) {
                    if (contact_domain)
                        base_layer.set_polygons_to_extrude(layer_cache.exclude_contacts(base_layer.polygons_to_extrude(),
                            layer_cache.contact_mask(*contact_domain, support_layer.print_z, flow.height(), flow.width(),
                                slicing_params.min_layer_height)));
                    fill_expolygons_with_sheath_generate_paths(
                        // Destination
                        base_layer.extrusions.entities,
                        // Regions to fill
                        base_layer.polygons_to_extrude(),
                        // Filler and its parameters
                        filler, density,
                        // Extrusion parameters
                        ExtrusionRole::erSupportMaterial, flow,
                        support_params, sheath, no_sort, false,
                        support_body_uses_zigzag_connections(
                            config.support_base_pattern, density, is_tree(config.support_type)),
                        !is_tree(config.support_type),
                        support_params.support_style == smsTreeOrganic ? &support_params.tree_support_wall_seam_gap : nullptr,
                        base_layer.layer->organic_bearing.get());
                }
            }
            };
            if (generate_base_material) {
                extrude_base(base_layer);
                for (auto &extra : layer_cache.extra_base_layers) extrude_base(extra);
            }

            // Merge base_interface_layers to base_layers to avoid unneccessary retractions
            if (! base_layer.empty() && ! base_interface_layer.empty() && ! base_layer.polygons_to_extrude().empty() && ! base_interface_layer.polygons_to_extrude().empty() &&
                base_layer.could_merge(base_interface_layer))
                base_layer.merge(std::move(base_interface_layer));

            layer_cache.add_nonempty_and_sort();
            if (contact_domain || capture_interfaces_only)
                layer_cache.nonempty.erase(std::remove_if(layer_cache.nonempty.begin(), layer_cache.nonempty.end(),
                    [](const auto &item) { return item.layer_extruded->extrusions.empty(); }), layer_cache.nonempty.end());

            // Collect the support areas with this print_z into islands, as there is no need
            // for retraction over these islands.
            Polygons polys;
            // Collect the extrusions, sorted by the bottom extrusion height.
            for (LayerCacheItem &layer_cache_item : layer_cache.nonempty) {
                // Collect islands to polys.
                if (!contact_islands.empty() && support_layer_id > 0 &&
                    layer_cache_item.layer_extruded != &base_layer &&
                    std::none_of(layer_cache.extra_base_layers.begin(), layer_cache.extra_base_layers.end(),
                        [&](auto &other) { return &other == layer_cache_item.layer_extruded; }))
                    layer_cache_item.layer_extruded->polygons_append(contact_islands[support_layer_id]);
                else if (!capture_interfaces_only)
                    layer_cache_item.layer_extruded->polygons_append(polys);
                // The print_z of the top contact surfaces and bottom_z of the bottom contact surfaces are "free"
                // in a sense that they are not synchronized with other support layers. As the top and bottom contact surfaces
                // are inflated to achieve a better anchoring, it may happen, that these surfaces will at least partially
                // overlap in Z with another support layers, leading to over-extrusion.
                // Mitigate the over-extrusion by modulating the extrusion rate over these regions.
                // The print head will follow the same print_z, but the layer thickness will be reduced
                // where it overlaps with another support layer.
                //FIXME When printing a briging path, what is an equivalent height of the squished extrudate of the same width?
                // Collect overlapping top/bottom surfaces.
                layer_cache_item.overlapping.reserve(20);
                coordf_t bottom_z = layer_cache_item.layer_extruded->layer->bottom_print_z() + EPSILON;
                auto add_overlapping = [&layer_cache_item, bottom_z](const SupportGeneratorLayersPtr &layers, size_t idx_top) {
                    for (int i = int(idx_top) - 1; i >= 0 && layers[i]->print_z > bottom_z; -- i)
                        layer_cache_item.overlapping.push_back(layers[i]);
                };
                add_overlapping(top_contacts, idx_layer_top_contact);
                // An independent organic root may step down to several model
                // surfaces. Its next body/interface extrusion must start on
                // the highest contact beneath that road, not inside it. The
                // contact itself retains its model-derived bottom Z gap.
                if (support_params.support_style == smsTreeOrganic &&
                    layer_cache_item.layer_extruded->layer->layer_type != SupporLayerType::BottomContact)
                    add_overlapping(bottom_contacts, idx_layer_bottom_contact);
                if (support_params.support_style == smsTreeOrganic ||
                    layer_cache_item.layer_extruded->layer->layer_type == SupporLayerType::BottomContact) {
                    // A variable-height organic root may also overlap an
                    // existing trunk whose preceding plane is slightly higher.
                    // Preserve that trunk's flow height independently of the root.
                    add_overlapping(intermediate_layers,   idx_layer_intermediate);
                    add_overlapping(interface_layers,      idx_layer_interface);
                    add_overlapping(base_interface_layers, idx_layer_base_interface);
                }
                // Order the layers by lexicographically by an increasing print_z and a decreasing layer height.
                std::stable_sort(layer_cache_item.overlapping.begin(), layer_cache_item.overlapping.end(), [](auto *l1, auto *l2) { return *l1 < *l2; });
            }
            assert(contact_domain || support_layer.support_islands.empty());
            if (! polys.empty()) {
                support_layer.support_islands = contact_domain ? union_ex(support_layer.support_islands, polys) : union_ex(polys);
                // support_layer.support_islands_bboxes.reserve(support_layer.support_islands.size());
                // for (const ExPolygon &expoly : support_layer.support_islands)
                //     support_layer.support_islands_bboxes.emplace_back(get_extents(expoly).inflated(SCALED_EPSILON));
            }
            for (SupportGeneratorLayer *layer : loaded_payloads)
                SupportGeneratorLayerPager::release_payload(*layer);
            for (auto &entry : layer_cache.contact_masks) {
                entry.second.source_index.reset();
                entry.second.boundary_wall_index.reset();
            }
        } // for each support_layer_id
    });
    });

    // Track the original role and source before contacts/interfaces are flattened
    // into one support collection; an interface role alone cannot identify contacts.
    std::vector<OrganicSupportCandidates> organic_candidates(check_organic_bearing ? support_layers.size() : 0);
    // Now modulate the support layer height in parallel.
    tbb::task_arena finishing_arena{ layer_workers() };
    finishing_arena.execute([&] {
    for_each_layer(
        [&support_layers, &layer_caches, &support_params, &bbox_object, &organic_candidates,
            &slicing_params,
            contact_domain, capture_source_types, native_model_contacts, native_organic]
            (const tbb::blocked_range<size_t>& range) {
        for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++ support_layer_id) {
            SupportLayer &support_layer = *support_layers[support_layer_id];
            LayerCache   &layer_cache   = layer_caches[support_layer_id];
            OrganicSupportCandidates *pending = organic_candidates.empty() ? nullptr : &organic_candidates[support_layer_id];
            // For all extrusion types at this print_z, ordered by decreasing layer height:
            for (LayerCacheItem &layer_cache_item : layer_cache.nonempty) {
                if (contact_domain)
                    // A filled branch cross-section is not a deposited floor:
                    // an organic branch normally prints only its hollow walls.
                    // Keep the native slab height; immutable interface beads
                    // below provide the only additional planned height origins.
                    // Actual body beads are checked by ascending admission.
                    layer_cache_item.overlapping.clear();
                // Trim the extrusion height from the bottom by the overlapping layers.
                if (contact_domain) {
                    // Decide the physical bottom before publishing the road. An
                    // older contact is a bearing surface, not an XY exclusion,
                    // whenever the resulting extrusion height is printable.
                    const auto bearings = [&](float height, float width) -> const std::vector<SupportHeightBearing> & {
                        return layer_cache.contact_bearings(layer_cache.contact_mask(*contact_domain, support_layer.print_z,
                            height, width, slicing_params.min_layer_height));
                    };
                    const auto &print_config = support_layer.object()->print()->config();
                    const double fitting_error = std::min(unscale<double>(SCALED_SUPPORT_RESOLUTION),
                        print_config.resolution.value);
                    const double source_expansion = 0.5 * support_params.support_material_flow.width() +
                        2. * fitting_error + 0.005;
                    modulate_extrusion_by_overlapping_layers(layer_cache_item.layer_extruded->extrusions.entities,
                        *layer_cache_item.layer_extruded->layer, layer_cache_item.overlapping, true, bearings, source_expansion);
                } else
                    modulate_extrusion_by_overlapping_layers(layer_cache_item.layer_extruded->extrusions.entities,
                        *layer_cache_item.layer_extruded->layer, layer_cache_item.overlapping);
                const SupporLayerType type = layer_cache_item.layer_extruded->layer->layer_type;
                if (support_params.support_style == smsTreeOrganic && !native_organic &&
                    !layer_cache_item.layer_extruded->layer->bridging)
                    remove_unprintable_interface_paths(layer_cache_item.layer_extruded->extrusions.entities);
                if (contact_domain) {
                    const auto &print_config = support_layer.object()->print()->config();
                    const bool fit_arcs = print_config.enable_arc_fitting.value == ArcFittingMode::Enabled && !print_config.spiral_mode;
                    const double resolution = std::min(double(SCALED_SUPPORT_RESOLUTION), scale_(print_config.resolution.value));
                    std::map<float, float> emitted_body_heights;
                    std::function<bool(ExtrusionEntity *)> admit = [&](ExtrusionEntity *entity) {
                        auto legal = [&](ExtrusionPath &path) {
                            if (!is_support(path.role())) return true;
                            if (!native_model_contacts && path.role() == erSupportMaterial && !path.z_contoured &&
                                std::abs(slicing_params.belt_floor_shear_factor) <= EPSILON) {
                                auto [entry, inserted] = emitted_body_heights.try_emplace(path.height, path.height);
                                if (inserted)
                                    entry->second = TreeSupport3D::organic_support_native_body_height(support_layers,
                                        support_layer.print_z, path.height, slicing_params.min_layer_height,
                                        slicing_params.max_suport_layer_height);
                                if (entry->second != path.height) {
                                    const double ratio = path.mm3_per_mm / Flow(path.width, path.height, -1.f).mm3_per_mm();
                                    path.height = entry->second;
                                    path.mm3_per_mm = Flow(path.width, path.height, -1.f).mm3_per_mm() * ratio;
                                }
                            }
                            if (path.height < slicing_params.min_layer_height - EPSILON ||
                                path.height > slicing_params.max_suport_layer_height + EPSILON) {
                                return false;
                            }
                            const auto &interior = path.role() == erSupportMaterial && !native_model_contacts ?
                                layer_cache.emitted_contact_mask(*contact_domain, support_layer.print_z, path.height, path.width) :
                                layer_cache.contact_interior(layer_cache.contact_mask(*contact_domain, support_layer.print_z,
                                    path.height, path.width, slicing_params.min_layer_height));
                            if (!TreeSupport3D::OrganicSupportContactDomain::prepare_candidate(path, fit_arcs, resolution, interior)) {
                                return false;
                            }
                            return true;
                        };
                        if (auto *path = dynamic_cast<ExtrusionPath *>(entity)) return legal(*path);
                        if (auto *group = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
                            remove_support_entities_if(group->entities, [&](auto *child) { return !admit(child); });
                            return !group->empty();
                        }
                        auto filter = [&](ExtrusionPaths &paths) {
                            paths.erase(std::remove_if(paths.begin(), paths.end(), [&](auto &path) { return !legal(path); }), paths.end());
                            return !paths.empty();
                        };
                        if (auto *loop = dynamic_cast<ExtrusionLoop *>(entity)) return filter(loop->paths);
                        if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(entity)) return filter(multi->paths);
                        return true;
                    };
                    auto &candidates = layer_cache_item.layer_extruded->extrusions.entities;
                    remove_support_entities_if(candidates, [&](auto *candidate) { return !admit(candidate); });
                }
                const bool interface_requires_bearing = pending && (type == SupporLayerType::TopContact || type == SupporLayerType::TopInterface ||
                    type == SupporLayerType::BottomContact || type == SupporLayerType::BottomInterface);
                const size_t model_layer_idx = layer_cache_item.layer_extruded->layer->idx_object_layer_below;
                const Layer *model_floor = interface_requires_bearing && type == SupporLayerType::BottomContact &&
                    model_layer_idx < support_layer.object()->layer_count() ?
                    support_layer.object()->get_layer(int(model_layer_idx)) : nullptr;
                if (capture_source_types || interface_requires_bearing)
                    for (const ExtrusionEntity *entity : layer_cache_item.layer_extruded->extrusions.entities) {
                        if (interface_requires_bearing)
                            pending->interface_floors.emplace(entity, model_floor);
                        for_each_extrusion_path(*entity, [&](const ExtrusionPath &path) {
                            if (path.role() != erSupportMaterialInterface)
                                return;
                            if (capture_source_types)
                                const_cast<ExtrusionPath &>(path).overhang_degree = captured_interface_source_marker - float(int(type));
                            if (interface_requires_bearing)
                                pending->max_interface_height = std::max(pending->max_interface_height, path.height);
                        });
                    }
                transfer_support_entities(support_layer.support_fills.entities, layer_cache_item.layer_extruded->extrusions.entities);
            }
            layer_cache.contact_masks.clear();
            layer_cache.emitted_contact_masks.clear();

            // Inlong: Generate iron toolpath for contact layer
            if (!layer_cache.polys_to_iron.empty()) {
                ExPolygons polys_to_iron = union_safety_offset_ex(layer_cache.polys_to_iron);
                layer_cache.polys_to_iron.clear();

                // Find the layer above that directly overlaps current layer, clip the overlapped part
                if (support_layer_id < support_layers.size() - 1) {
                    const auto& upper_layer = support_layers[support_layer_id + 1];
                    if (!upper_layer->support_islands.empty() && upper_layer->bottom_z() <= support_layer.print_z + EPSILON) {
                        polys_to_iron = diff_ex(polys_to_iron, upper_layer->support_islands);
                    }
                }

                generate_support_ironing(support_layer.support_fills.entities, std::move(polys_to_iron), support_params,
                    bbox_object, support_layer.id(), support_layer.print_z, layer_cache.ironing_angle);
            }
            if (pending) {
                prepare_organic_support_fills(support_layer);
                pending->fills.swap(support_layer.support_fills);
            }
        }
    });
    // Phase two has transferred every printable path. Release all per-layer
    // geometry before constructing the bearing planes and their spatial index.
    std::vector<LayerCache>().swap(layer_caches);
    contact_fields.reset();

    if (!organic_candidates.empty()) {
        tbb::parallel_for(size_t(0), n_raft_layers, [&](size_t i) { prepare_organic_support_fills(*support_layers[i]); });
        const bool high_precision = support_layers.front()->object()->print()->config().high_precision_gcode.value;
        OrganicJunctions junctions;
        publish_organic_support_layers(support_layers, organic_candidates, slicing_params, high_precision, plan_trunks ? &junctions : nullptr);
        std::vector<OrganicSupportCandidates>().swap(organic_candidates);
        if (plan_trunks)
            combine_organic_trunk_paths(support_layers, contact_islands, support_params, junctions, slicing_params, high_precision);
    }
    });

    if (support_params.support_style == smsTreeOrganic && !native_organic && contact_domain == nullptr &&
        std::any_of(bottom_contacts.begin(), bottom_contacts.end(), [](const SupportGeneratorLayer *contact) {
            return contact != nullptr && contact->contact_polygons != nullptr;
        })) {
        // A restored stepped rim extends beyond the true landing patches.
        // Source-polygon overlap tests therefore cannot describe every bead
        // it supports. Normalize all affected physical support slabs against
        // already printed material, including the later trunk/interface roads.
        std::set<const ExtrusionEntity *> support_owners;
        std::function<void(const ExtrusionEntityCollection &)> collect = [&](const ExtrusionEntityCollection &group) {
            for (const ExtrusionEntity *entity : group.entities)
                if (const auto *children = dynamic_cast<const ExtrusionEntityCollection *>(entity)) collect(*children);
                else if (is_support(entity->role())) support_owners.insert(entity);
        };
        for (const SupportLayer *layer : support_layers) collect(layer->support_fills);
        std::vector<coordf_t> adjusted_print_zs;
        physical_height_adjustments = modulate_joined_support_paths(
            support_layers, float(slicing_params.min_layer_height), support_owners, &adjusted_print_zs);
        if (affected_print_zs != nullptr)
            *affected_print_zs = std::move(adjusted_print_zs);
    }

#ifndef NDEBUG
    struct Test {
        static bool verify_nonempty(const ExtrusionEntityCollection *collection) {
            for (const ExtrusionEntity *ee : collection->entities) {
                if (const ExtrusionPath *path = dynamic_cast<const ExtrusionPath*>(ee))
                    assert(! path->empty());
                else if (const ExtrusionMultiPath *multipath = dynamic_cast<const ExtrusionMultiPath*>(ee))
                    assert(! multipath->empty());
                else if (const ExtrusionEntityCollection *eecol = dynamic_cast<const ExtrusionEntityCollection*>(ee)) {
                    assert(! eecol->empty());
                    return verify_nonempty(eecol);
                } else
                    assert(false);
            }
            return true;
        }
    };
    for (const SupportLayer *support_layer : support_layers)
        assert(Test::verify_nonempty(&support_layer->support_fills));
#endif // NDEBUG
    if (contact_domain && admit_generated_candidates)
        admit_generated_candidates();
    return physical_height_adjustments;
}

/*
void PrintObjectSupportMaterial::clip_by_pillars(
    const PrintObject   &object,
    LayersPtr           &bottom_contacts,
    LayersPtr           &top_contacts,
    LayersPtr           &intermediate_contacts);

{
    // this prevents supplying an empty point set to BoundingBox constructor
    if (top_contacts.empty())
        return;

    coord_t pillar_size    = scale_(PILLAR_SIZE);
    coord_t pillar_spacing = scale_(PILLAR_SPACING);

    // A regular grid of pillars, filling the 2D bounding box.
    Polygons grid;
    {
        // Rectangle with a side of 2.5x2.5mm.
        Polygon pillar;
        pillar.points.push_back(Point(0, 0));
        pillar.points.push_back(Point(pillar_size, 0));
        pillar.points.push_back(Point(pillar_size, pillar_size));
        pillar.points.push_back(Point(0, pillar_size));

        // 2D bounding box of the projection of all contact polygons.
        BoundingBox bbox;
        for (LayersPtr::const_iterator it = top_contacts.begin(); it != top_contacts.end(); ++ it)
            bbox.merge(get_extents((*it)->polygons));
        grid.reserve(size_t(ceil(bb.size()(0) / pillar_spacing)) * size_t(ceil(bb.size()(1) / pillar_spacing)));
        for (coord_t x = bb.min(0); x <= bb.max(0) - pillar_size; x += pillar_spacing) {
            for (coord_t y = bb.min(1); y <= bb.max(1) - pillar_size; y += pillar_spacing) {
                grid.push_back(pillar);
                for (size_t i = 0; i < pillar.points.size(); ++ i)
                    grid.back().points[i].translate(Point(x, y));
            }
        }
    }

    // add pillars to every layer
    for my $i (0..n_support_z) {
        $shape->[$i] = [ @$grid ];
    }

    // build capitals
    for my $i (0..n_support_z) {
        my $z = $support_z->[$i];

        my $capitals = intersection(
            $grid,
            $contact->{$z} // [],
        );

        // work on one pillar at time (if any) to prevent the capitals from being merged
        // but store the contact area supported by the capital because we need to make
        // sure nothing is left
        my $contact_supported_by_capitals = [];
        foreach my $capital (@$capitals) {
            // enlarge capital tops
            $capital = offset([$capital], +($pillar_spacing - $pillar_size)/2);
            push @$contact_supported_by_capitals, @$capital;

            for (my $j = $i-1; $j >= 0; $j--) {
                my $jz = $support_z->[$j];
                $capital = offset($capital, -$self->interface_flow->scaled_width/2);
                last if !@$capitals;
                push @{ $shape->[$j] }, @$capital;
            }
        }

        // Capitals will not generally cover the whole contact area because there will be
        // remainders. For now we handle this situation by projecting such unsupported
        // areas to the ground, just like we would do with a normal support.
        my $contact_not_supported_by_capitals = diff(
            $contact->{$z} // [],
            $contact_supported_by_capitals,
        );
        if (@$contact_not_supported_by_capitals) {
            for (my $j = $i-1; $j >= 0; $j--) {
                push @{ $shape->[$j] }, @$contact_not_supported_by_capitals;
            }
        }
    }
}

sub clip_with_shape {
    my ($self, $support, $shape) = @_;

    foreach my $i (keys %$support) {
        // don't clip bottom layer with shape so that we
        // can generate a continuous base flange
        // also don't clip raft layers
        next if $i == 0;
        next if $i < $self->object_config->raft_layers;
        $support->{$i} = intersection(
            $support->{$i},
            $shape->[$i],
        );
    }
}
*/

Vec2d build_plate_tilt_slope(const PrintConfig &print_config)
{
    auto slope = [](double tilt_deg) { return std::tan(Geometry::deg2rad(std::clamp(tilt_deg, -89., 89.))); };
    return { slope(print_config.build_plate_tilt_y.value), slope(print_config.build_plate_tilt_x.value) };
}

} // namespace Slic3r
