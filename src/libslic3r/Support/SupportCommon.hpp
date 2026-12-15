#ifndef slic3r_SupportCommon_hpp_
#define slic3r_SupportCommon_hpp_

#include "../BoundingBox.hpp"
#include "../Polygon.hpp"
#include "../Print.hpp"
#include "../libslic3r.h"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "SupportLayer.hpp"
#include "SupportParameters.hpp"
#include "../Point.hpp"
#include "../libslic3r.h"
#include <utility>
#include <algorithm>
#include <cstddef>
#include <vector>
#include <set>
#include <functional>

#include <memory>
#include <optional>

namespace Slic3r { class Fill; }
namespace Slic3r { class Flow; }
namespace Slic3r { struct FillParams; }
namespace Slic3r { struct SlicingParameters; }
namespace Slic3r::TreeSupport3D { class OrganicSupportContactDomain; }

namespace Slic3r {

Polygons organic_bounded_union(const Polygons &polygons);

class PrintObject;
class SupportLayer;

// Preserve interface ownership while a normal support plan is captured for
// organic roofs. The calling-thread scope is copied into worker jobs; an
// unrelated print never observes it. Ordinary generation is unchanged.
struct SupportContactSourceRegion {
    double print_z,bottom_z,height;
    size_t model_above;
    bool bridging;
    Polygons polygons;
};
class SupportInterfaceSourceCapture {
public:
    explicit SupportInterfaceSourceCapture(bool include_base_material = false);
    ~SupportInterfaceSourceCapture();
    SupportInterfaceSourceCapture(const SupportInterfaceSourceCapture &)=delete;
    SupportInterfaceSourceCapture &operator=(const SupportInterfaceSourceCapture &)=delete;
    const std::vector<SupportContactSourceRegion> &regions() const { return captured_regions; }
    void add_region(SupportContactSourceRegion region) { captured_regions.push_back(std::move(region)); }
    const std::vector<SupportContactSourceRegion> &transitions() const { return transition_regions; }
    void add_transition(SupportContactSourceRegion region) { transition_regions.push_back(std::move(region)); }
    bool includes_base_material() const { return capture_base_material; }
private:
    bool previous;
    bool capture_base_material;
    SupportInterfaceSourceCapture *previous_capture;
    std::vector<SupportContactSourceRegion> captured_regions;
    std::vector<SupportContactSourceRegion> transition_regions;
};
std::optional<SupporLayerType> captured_support_interface_type(const ExtrusionPath &path);
ExPolygons support_tip_contact_regions(const ExPolygons &current, const ExPolygons &lower,
    const Points &tips, coord_t reach);

// Follow a bounded native center domain without crossing holes or collisions.
bool route_support_path(const Point &from, const Point &to, const ExPolygons &centers,
    const ExPolygons &visible, double reach, Points &output);

// Splice compatible interface fragments with full-width local connectors.
// Model contacts retain their physical bottom and all unreplaced source roads.
size_t connect_support_interface_paths(ExtrusionEntityCollection &collection,
    const ExPolygons &allowed, float height, double max_link, const ExtrusionPaths &upper_paths = {},
    std::set<const ExtrusionEntity *> *changed = nullptr);

// Recompute the physical height of joined interface roads over printed planes.
// XY geometry and process width remain intact; unmodified entities are retained.
// An optional maximum height and collision callback also close small gaps to
// actual predecessors. The caller supplies full-road-width clearance masks.
size_t modulate_joined_support_paths(SupportLayerPtrs &layers, float minimum_height,
    const std::set<const ExtrusionEntity *> &changed, std::vector<coordf_t> *affected_print_zs = nullptr,
    float maximum_height = 0.f,
    const std::function<const Polygons &(coordf_t, coordf_t, float)> &gap_collisions = {});

// Build the common first-layer raft footprint. Box mode takes precedence over
// filling internal contours so legacy presets with both options enabled remain
// deterministic.
ExPolygons build_raft_first_layer_footprint(
    const ExPolygons &object_areas,
    const ExPolygons &support_areas,
    bool              generate_bounding_box,
    bool              ignore_internal_contours);

// Additional cumulative XY expansion for a raft layer. Layer zero is the
// bottom layer and the last layer is the top contact layer.
coordf_t raft_layer_expansion_offset(
    const PrintObjectConfig &config,
    size_t                   raft_layer_count,
    size_t                   layer_id);

struct RaftPathInstance
{
    const ExtrusionEntityCollection *paths;
    const ExPolygons                 *footprint;
    Point                             shift;
    const PrintObject                *object { nullptr };
    const SupportLayer               *layer { nullptr };
    int                               support_extruder { -1 };
    int                               interface_extruder { -1 };
};

// Remove portions of later raft paths that are already covered by an earlier
// instance at the same print Z. Results are in instance-local coordinates;
// nullptr means the source paths did not overlap and may be used unchanged.
std::vector<std::unique_ptr<ExtrusionEntityCollection>> clip_overlapping_raft_paths(
    const std::vector<RaftPathInstance> &instances);

// Boolean-union compatible overlapping raft instances and regenerate each
// connected component once in its owner's local coordinate system. Instances
// with incompatible raft parameters use path clipping as a safe fallback.
std::vector<std::unique_ptr<ExtrusionEntityCollection>> merge_overlapping_raft_paths(
    const std::vector<RaftPathInstance> &instances);

// Turn some of the base layers into base interface layers.
// For soluble interfaces with non-soluble bases, print maximum two first interface layers with the base
// extruder to improve adhesion of the soluble filament to the base.
// For Organic supports, merge top_interface_layers & top_base_interface_layers with the interfaces
// produced by this function.
std::pair<SupportGeneratorLayersPtr, SupportGeneratorLayersPtr> generate_interface_layers(
    const PrintObjectConfig           &config,
    const SupportParameters           &support_params,
    const SupportGeneratorLayersPtr   &bottom_contacts,
    const SupportGeneratorLayersPtr   &top_contacts,
    // Input / output, will be merged with output
    SupportGeneratorLayersPtr         &top_interface_layers,
    SupportGeneratorLayersPtr         &top_base_interface_layers,
    // Input, will be trimmed with the newly created interface layers.
    SupportGeneratorLayersPtr         &intermediate_layers,
    SupportGeneratorLayerStorage      &layer_storage);

// Generate raft layers, also expand the 1st support layer
// in case there is no raft layer to improve support adhesion.
SupportGeneratorLayersPtr generate_raft_base(
	const PrintObject				&object,
	const SupportParameters			&support_params,
	const SlicingParameters			&slicing_params,
	const SupportGeneratorLayersPtr &top_contacts,
	const SupportGeneratorLayersPtr &interface_layers,
	const SupportGeneratorLayersPtr &base_interface_layers,
	const SupportGeneratorLayersPtr &base_layers,
	SupportGeneratorLayerStorage    &layer_storage);

void tree_supports_generate_paths(ExtrusionEntitiesPtr &dst, const Polygons &polygons, const Flow &flow, const SupportParameters &support_params);

// Add inward perimeter walls and fill only their interior. The same planner
// serves normal, organic and non-organic tree contact/interface regions.
// Return single-road centerlines when a closed interface contour has no
// printable hollow interior. Regions are legal center domains, including
// original holes/clearances. Empty output means the original contour stays.
Polylines support_interface_single_road(
    const Polyline &contour, const ExPolygons &regions, coord_t spacing, coord_t width);

void fill_support_interface_with_walls(
    ExtrusionEntitiesPtr &dst,
    const ExPolygons     &regions,
    Fill                 *filler,
    const FillParams     &fill_params,
    ExtrusionRole         role,
    const Flow           &flow,
    int                   wall_count,
    bool                  preserve_narrow_regions = false,
    const ExPolygons     *wall_regions = nullptr,
    double                wall_overlap = 0.,
    bool                  crop_wall_keepout = false);

void fill_expolygons_with_sheath_generate_paths(
    ExtrusionEntitiesPtr &dst,
    const Polygons       &polygons,
    Fill                 *filler,
    float                 density,
    ExtrusionRole         role,
    const Flow           &flow,
    const SupportParameters &support_params,
    bool                  with_sheath,
    bool                  no_sort,
    bool                  fill_concentric_gaps = false,
    bool                  connect_support_zigzag = false,
    bool                  respect_extrusion_width = false,
    const FloatOrPercent *organic_wall_seam_gap = nullptr,
    const Polygons       *organic_bearing = nullptr);

// Return every logical filament which may be selected for this support role.
// An explicit assignment has one result; "current filament" is intentionally
// print-wide because Orca resolves it later while ordering tools and wiping.
std::vector<unsigned int> support_exclusion_filaments(
    const PrintObject &object,
    bool interface_material);

// Build conservative, object-local exclusion masks for generated support.
// `interface_material` selects the support-interface filament; false selects
// the base support filament. Each pair describes the actual extrusion slab.
std::vector<Polygons> support_exclusion_areas_for_layers(
    const PrintObject &object,
    const std::vector<std::pair<coordf_t, coordf_t>> &layer_z_ranges,
    bool interface_material);

// Remove exclusion volumes from every support and raft polygon category before
// SupportLayer installation and toolpath generation.
void trim_support_layers_by_exclusion_volumes(
    const PrintObject                     &object,
    const SupportGeneratorLayersPtr       &raft_layers,
    const SupportGeneratorLayersPtr       &bottom_contacts,
    const SupportGeneratorLayersPtr       &top_contacts,
    const SupportGeneratorLayersPtr       &intermediate_layers,
    const SupportGeneratorLayersPtr       &interface_layers,
    const SupportGeneratorLayersPtr       &base_interface_layers);

// returns sorted layers
SupportGeneratorLayersPtr generate_support_layers(
	PrintObject							&object,
    const SupportGeneratorLayersPtr     &raft_layers,
    const SupportGeneratorLayersPtr     &bottom_contacts,
    const SupportGeneratorLayersPtr     &top_contacts,
    const SupportGeneratorLayersPtr     &intermediate_layers,
    const SupportGeneratorLayersPtr     &interface_layers,
    const SupportGeneratorLayersPtr     &base_interface_layers);

// Produce the support G-code.
// Used by both classic and tree supports.
size_t generate_support_toolpaths(
	SupportLayerPtrs    				&support_layers,
	const PrintObjectConfig 			&config,
	const SupportParameters 			&support_params,
	const SlicingParameters 			&slicing_params,
    const SupportGeneratorLayersPtr 	&raft_layers,
    const SupportGeneratorLayersPtr   	&bottom_contacts,
    const SupportGeneratorLayersPtr   	&top_contacts,
    const SupportGeneratorLayersPtr   	&intermediate_layers,
	const SupportGeneratorLayersPtr   	&interface_layers,
    const SupportGeneratorLayersPtr   	&base_interface_layers,
    SupportGeneratorLayerPager         *pager = nullptr,
    const Point                        &support_offset = Point(),
    std::vector<coordf_t>              *affected_print_zs = nullptr);

size_t generate_support_toolpaths(
    SupportLayerPtrs &support_layers, const PrintObjectConfig &config,
    const SupportParameters &support_params, const SlicingParameters &slicing_params,
    const SupportGeneratorLayersPtr &raft_layers, const SupportGeneratorLayersPtr &bottom_contacts,
    const SupportGeneratorLayersPtr &top_contacts, const SupportGeneratorLayersPtr &intermediate_layers,
    const SupportGeneratorLayersPtr &interface_layers, const SupportGeneratorLayersPtr &base_interface_layers,
    SupportGeneratorLayerPager *pager, const Point &support_offset, std::vector<coordf_t> *affected_print_zs,
    const TreeSupport3D::OrganicSupportContactDomain *contact_domain,
    const std::function<void()> &admit_generated_candidates = {},
    bool native_model_contacts = false);

// Iron the support interface surface that touches the model: fill polys_to_iron with the support ironing
// pattern and append the paths to dst as ironing extrusions.
// Used by both the organic and the normal tree support, so that they iron the same way.
void generate_support_ironing(
    ExtrusionEntitiesPtr    &dst,
    ExPolygons             &&polys_to_iron,
    const SupportParameters &support_params,
    const BoundingBox       &bbox_object,
    size_t                   layer_id,
    coordf_t                 print_z,
    float                    angle);

// FN_HIGHER_EQUAL: the provided object pointer has a Z value >= of an internal threshold.
// Find the first item with Z value >= of an internal threshold of fn_higher_equal.
// If no vec item with Z value >= of an internal threshold of fn_higher_equal is found, return vec.size()
// If the initial idx is size_t(-1), then use binary search.
// Otherwise search linearly upwards.
template<typename IteratorType, typename IndexType, typename FN_HIGHER_EQUAL>
IndexType idx_higher_or_equal(IteratorType begin, IteratorType end, IndexType idx, FN_HIGHER_EQUAL fn_higher_equal)
{
    auto size = int(end - begin);
    if (size == 0) {
        idx = 0;
    } else if (idx == IndexType(-1)) {
        // First of the batch of layers per thread pool invocation. Use binary search.
        int idx_low  = 0;
        int idx_high = std::max(0, size - 1);
        while (idx_low + 1 < idx_high) {
            int idx_mid  = (idx_low + idx_high) / 2;
            if (fn_higher_equal(begin[idx_mid]))
                idx_high = idx_mid;
            else
                idx_low  = idx_mid;
        }
        idx =  fn_higher_equal(begin[idx_low])  ? idx_low  :
              (fn_higher_equal(begin[idx_high]) ? idx_high : size);
    } else {
        // For the other layers of this batch of layers, search incrementally, which is cheaper than the binary search.
        while (int(idx) < size && ! fn_higher_equal(begin[idx]))
            ++ idx;
    }
    return idx;
}
template<typename T, typename IndexType, typename FN_HIGHER_EQUAL>
IndexType idx_higher_or_equal(const std::vector<T>& vec, IndexType idx, FN_HIGHER_EQUAL fn_higher_equal)
{
    return idx_higher_or_equal(vec.begin(), vec.end(), idx, fn_higher_equal);
}

// FN_LOWER_EQUAL: the provided object pointer has a Z value <= of an internal threshold.
// Find the first item with Z value <= of an internal threshold of fn_lower_equal.
// If no vec item with Z value <= of an internal threshold of fn_lower_equal is found, return -1.
// If the initial idx is < -1, then use binary search.
// Otherwise search linearly downwards.
template<typename IT, typename FN_LOWER_EQUAL>
int idx_lower_or_equal(IT begin, IT end, int idx, FN_LOWER_EQUAL fn_lower_equal)
{
    auto size = int(end - begin);
    if (size == 0) {
        idx = -1;
    } else if (idx < -1) {
        // First of the batch of layers per thread pool invocation. Use binary search.
        int idx_low  = 0;
        int idx_high = std::max(0, size - 1);
        while (idx_low + 1 < idx_high) {
            int idx_mid  = (idx_low + idx_high) / 2;
            if (fn_lower_equal(begin[idx_mid]))
                idx_low  = idx_mid;
            else
                idx_high = idx_mid;
        }
        idx =  fn_lower_equal(begin[idx_high]) ? idx_high :
              (fn_lower_equal(begin[idx_low ]) ? idx_low  : -1);
    } else {
        // For the other layers of this batch of layers, search incrementally, which is cheaper than the binary search.
        while (idx >= 0 && ! fn_lower_equal(begin[idx]))
            -- idx;
    }
    return idx;
}
template<typename T, typename FN_LOWER_EQUAL>
int idx_lower_or_equal(const std::vector<T*> &vec, int idx, FN_LOWER_EQUAL fn_lower_equal)
{
    return idx_lower_or_equal(vec.begin(), vec.end(), idx, fn_lower_equal);
}

// Belt floor: compute the belt-side half-plane polygon at a given print_z.
// Used to clip support polygons against the belt surface.
Polygons belt_floor_surface_polygon(
    const SlicingParameters &slicing_params, const PrintConfig &print_config,
    const PrintObject &object, coordf_t print_z);

// Build plate tilt: XY drift of gravity per unit of layer height, zero on a level plate.
// The tilt is capped below 90 degrees to keep the drift finite.
Vec2d build_plate_tilt_slope(const PrintConfig &print_config);

} // namespace Slic3r

#endif /* slic3r_SupportCommon_hpp_ */
