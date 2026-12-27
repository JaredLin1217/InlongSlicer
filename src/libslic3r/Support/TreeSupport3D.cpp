// Organic branch generation from OrcaSlicer v2.5.3 (40c0512).
// Tree supports by Thomas Rahm, losely based on Tree Supports by CuraEngine.
// Original source of Thomas Rahm's tree supports:
// https://github.com/ThomasRahm/CuraEngine
//
// Original CuraEngine copyright:
// Copyright (c) 2021 Ultimaker B.V.
// CuraEngine is released under the terms of the AGPLv3 or higher.

#include "TreeSupport3D.hpp"
#include "AABBTreeIndirect.hpp"
#include "AABBTreeLines.hpp"
#include "BuildVolume.hpp"
#include "ClipperUtils.hpp"
#include "EdgeGrid.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "Fill/Fill.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Fill/FillBase.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "Layer.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Line.hpp"
#include "Print.hpp"
#include "MultiPoint.hpp"
#include "Polygon.hpp"
#include "Polyline.hpp"
#include "MutablePolygon.hpp"
#include "BeltFloorContext.hpp"
#include "OrganicSupportLayerPlan.hpp"
#include "OrganicSupportPathBearing.hpp"
#include "SupportPolygonAccumulator.hpp"
#include "../ClipperUnionOffset.hpp"
#include "libslic3r/Support/TreeSupportCommon.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/TreeModelVolumes.hpp"
#include "libslic3r/Support/SupportParameters.hpp"
#include "libslic3r/Support/SupportLayer.hpp"
#include "SupportCommon.hpp"
#include "libslic3r/Surface.hpp"
#include "TriangleMeshSlicer.hpp"
#include "TreeSupport.hpp"
#include "TreeSupportUtils.hpp"
#include "I18N.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Utils.hpp"

#include <algorithm>
#include <array>
#include <Eigen/Geometry>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <memory>
#include <math.h>
#include <numeric>
#include <iterator>
#include <optional>
#include <stdio.h>
#include <string>
#include <string_view>

#include <boost/log/trivial.hpp>

#include <tbb/parallel_for.h>
#include <tbb/parallel_for_each.h>
#include <tbb/parallel_reduce.h>
#include <tbb/spin_mutex.h>
#include <vector>
#include <utility>
#include <unordered_set>
#include <tuple>
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/MultiMaterialSegmentation.hpp"
#include "libslic3r/Slicing.hpp"

#if defined(TREE_SUPPORT_SHOW_ERRORS) && defined(_WIN32)
    #define TREE_SUPPORT_SHOW_ERRORS_WIN32
#endif

#define TREE_SUPPORT_ORGANIC_NUDGE_NEW 1

#ifndef TREE_SUPPORT_ORGANIC_NUDGE_NEW
// Old version using OpenVDB, works but it is extremely slow for complex meshes.
#include "../OpenVDBUtilsLegacy.hpp"
#include <openvdb/tools/VolumeToSpheres.h>
#endif // TREE_SUPPORT_ORGANIC_NUDGE_NEW

#ifndef _L
#define _L(s) Slic3r::I18N::translate(s)
#endif


namespace Slic3r
{

namespace TreeSupport3D
{

using LineInformation = std::vector<std::pair<Point, LineStatus>>;
using LineInformations = std::vector<LineInformation>;
using namespace std::literals;

static inline void validate_range(const Point &pt)
{
    static constexpr const int32_t hi = 65536 * 16384;
    if (pt.x() > hi || pt.y() > hi || -pt.x() > hi || -pt.y() > hi)
      throw RuntimeError("Coordinate outside allowed range");
}

static inline void validate_range(const Points &points)
{
    for (const Point &p : points)
        validate_range(p);
}

static inline void validate_range(const MultiPoint &mp)
{
    validate_range(mp.points);
}

static inline void validate_range(const Polygons &polygons)
{
    for (const Polygon &p : polygons)
        validate_range(p);
}

static inline void validate_range(const Polylines &polylines)
{
    for (const Polyline &p : polylines)
        validate_range(p);
}

static inline void validate_range(const LineInformation &lines)
{
    for (const auto& p : lines)
        validate_range(p.first);
}

static inline void validate_range(const LineInformations &lines)
{
    for (const LineInformation &l : lines)
        validate_range(l);
}

static inline void check_self_intersections(const Polygons &polygons, const std::string_view message)
{
#ifdef TREE_SUPPORT_SHOW_ERRORS_WIN32
    if (!intersecting_edges(polygons).empty())
        ::MessageBoxA(nullptr, (std::string("TreeSupport infill self intersections: ") + std::string(message)).c_str(), "Bug detected!", MB_OK | MB_SYSTEMMODAL | MB_SETFOREGROUND | MB_ICONWARNING);
#endif // TREE_SUPPORT_SHOW_ERRORS_WIN32
}
static inline void check_self_intersections(const ExPolygon &expoly, const std::string_view message)
{
#ifdef TREE_SUPPORT_SHOW_ERRORS_WIN32
    check_self_intersections(to_polygons(expoly), message);
#endif // TREE_SUPPORT_SHOW_ERRORS_WIN32
}

static std::vector<std::pair<TreeSupportSettings, std::vector<size_t>>> group_meshes(const Print &print, const std::vector<size_t> &print_object_ids)
{
    std::vector<std::pair<TreeSupportSettings, std::vector<size_t>>> grouped_meshes;

    // Orca: Recompute static mesh-group state for this support generation pass.
    TreeSupportSettings::zero_top_z_gap = false;

    //FIXME this is ugly, it does not belong here.
    for (size_t object_id : print_object_ids) {
        const PrintObject       &print_object  = *print.get_object(object_id);
        const PrintObjectConfig &object_config = print_object.config();
        if (object_config.support_top_z_distance < EPSILON)
            // || min_feature_size < scaled<coord_t>(0.1) that is the minimum line width
            TreeSupportSettings::zero_top_z_gap = true;
    }

    size_t largest_printed_mesh_idx = 0;

    // Group all meshes that can be processed together. NOTE this is different from mesh-groups! Only one setting object is needed per group,
    // as different settings in the same group may only occur in the tip, which uses the original settings objects from the meshes.
    for (size_t object_id : print_object_ids) {
        const PrintObject       &print_object  = *print.get_object(object_id);

        bool found_existing_group = false;
        TreeSupportSettings next_settings{ TreeSupportMeshGroupSettings{ print_object }, print_object.slicing_parameters() };
        //FIXME for now only a single object per group is enabled.
#if 0
        for (size_t idx = 0; idx < grouped_meshes.size(); ++ idx)
            if (next_settings == grouped_meshes[idx].first) {
                found_existing_group = true;
                grouped_meshes[idx].second.emplace_back(object_id);
                // handle some settings that are only used for performance reasons. This ensures that a horrible set setting intended to improve performance can not reduce it drastically.
                grouped_meshes[idx].first.performance_interface_skip_layers = std::min(grouped_meshes[idx].first.performance_interface_skip_layers, next_settings.performance_interface_skip_layers);
            }
#endif
        if (! found_existing_group)
            grouped_meshes.emplace_back(next_settings, std::vector<size_t>{ object_id });

        // no need to do this per mesh group as adaptive layers and raft setting are not setable per mesh.
        if (print.get_object(largest_printed_mesh_idx)->layers().back()->print_z < print_object.layers().back()->print_z)
            largest_printed_mesh_idx = object_id;
    }

#if 0
    {
        std::vector<coord_t> known_z(storage.meshes[largest_printed_mesh_idx].layers.size());
        for (size_t z = 0; z < storage.meshes[largest_printed_mesh_idx].layers.size(); z++)
            known_z[z] = storage.meshes[largest_printed_mesh_idx].layers[z].printZ;
        for (size_t idx = 0; idx < grouped_meshes.size(); ++ idx)
            grouped_meshes[idx].first.setActualZ(known_z);
    }
#endif

    return grouped_meshes;
}

#if 0
// todo remove as only for debugging relevant
[[nodiscard]] static std::string getPolygonAsString(const Polygons& poly)
{
    std::string ret;
    for (auto path : poly)
        for (Point p : path) {
            if (ret != "")
                ret += ",";
            ret += "(" + std::to_string(p.x()) + "," + std::to_string(p.y()) + ")";
        }
    return ret;
}

[[nodiscard]] static const std::vector<Polygons> generate_overhangs(const TreeSupportSettings &settings, PrintObject &print_object, std::function<void()> throw_on_cancel)
{
    const size_t num_raft_layers   = settings.raft_layers.size();
    const size_t num_object_layers = print_object.layer_count();
    const size_t num_layers        = num_object_layers + num_raft_layers;
    std::vector<Polygons> out(num_layers, Polygons{});

    const PrintConfig       &print_config           = print_object.print()->config();
    const PrintObjectConfig &config                 = print_object.config();
    const bool               support_auto           = config.enable_support.value && is_auto(config.support_type.value);
    const int                support_enforce_layers = config.enforce_support_layers.value;
    std::vector<Polygons>    enforcers_layers{ print_object.slice_support_enforcers() };
    std::vector<Polygons>    blockers_layers{ print_object.slice_support_blockers() };
    print_object.project_and_append_custom_facets(false, EnforcerBlockerType::ENFORCER, enforcers_layers);
    print_object.project_and_append_custom_facets(false, EnforcerBlockerType::BLOCKER, blockers_layers);
    const int                support_threshold      = config.support_threshold_angle.value;
    const bool               support_threshold_auto = support_threshold == 0;
    // +1 makes the threshold inclusive
    double                   tan_threshold          = support_threshold_auto ? 0. : tan(M_PI * double(support_threshold + 1) / 180.);
    // Build plate tilt: compute per-layer XY shift for tilted gravity direction
    const Vec2d              tilt_slope             = build_plate_tilt_slope(print_config);
    const bool               has_tilt               = tilt_slope.cwiseAbs().maxCoeff() > EPSILON;
    //FIXME this is a fudge constant!
    auto                     enforcer_overhang_offset = scaled<double>(config.tree_support_tip_diameter.value);
    const coordf_t radius_sample_resolution = g_config_tree_support_collision_resolution;

    // calc the extrudable expolygons of each layer
    const coordf_t extrusion_width = config.line_width.value;
    const coordf_t extrusion_width_scaled = scale_(extrusion_width);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, print_object.layer_count()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
                if (print_object.print()->canceled())
                    break;
                Layer* layer = print_object.get_layer(layer_nr);
                // Filter out areas whose diameter that is smaller than extrusion_width, but we don't want to lose any details.
                layer->lslices_extrudable = intersection_ex(layer->lslices, offset2_ex(layer->lslices, -extrusion_width_scaled / 2, extrusion_width_scaled));
            }
        });

    size_t num_overhang_layers = support_auto ? num_object_layers : std::min(num_object_layers, std::max(size_t(support_enforce_layers), enforcers_layers.size()));
    tbb::parallel_for(tbb::blocked_range<LayerIndex>(1, num_overhang_layers),
        [&print_object, &config, &print_config, &enforcers_layers, &blockers_layers,
         support_auto, support_enforce_layers, support_threshold_auto, tan_threshold, enforcer_overhang_offset, num_raft_layers, radius_sample_resolution, has_tilt, tilt_slope, &throw_on_cancel, &out]
        (const tbb::blocked_range<LayerIndex> &range) {
        for (LayerIndex layer_id = range.begin(); layer_id < range.end(); ++ layer_id) {
            const Layer   &current_layer  = *print_object.get_layer(layer_id);
            const Layer   &lower_layer    = *print_object.get_layer(layer_id - 1);
            // Full overhangs with zero lower_layer_offset and no blockers applied.
            Polygons       raw_overhangs;
            bool           raw_overhangs_calculated = false;
            // Final overhangs.
            Polygons       overhangs;
            // For how many layers full overhangs shall be supported.
            const bool     enforced_layer = layer_id < support_enforce_layers;
            if (support_auto || enforced_layer) {
                float lower_layer_offset;
                if (enforced_layer)
                    lower_layer_offset = 0;
                else if (support_threshold_auto) {
                    float external_perimeter_width = 0;
                    for (const LayerRegion *layerm : lower_layer.regions())
                        external_perimeter_width += layerm->flow(frExternalPerimeter).scaled_width();
                    external_perimeter_width /= lower_layer.region_count();
                    lower_layer_offset = external_perimeter_width - float(scale_(config.support_threshold_overlap.get_abs_value(unscale_(external_perimeter_width))));
                } else
                    lower_layer_offset = scaled<float>(lower_layer.height / tan_threshold);
                // Apply build plate tilt: shift lower layer polygons to simulate tilted gravity
                Polygons lower_layer_offseted;
                if (has_tilt) {
                    Polygons lower_src = to_polygons(lower_layer.lslices_extrudable);
                    translate(lower_src, Point::new_scale(tilt_slope * lower_layer.height));
                    lower_layer_offseted = offset(lower_src, lower_layer_offset);
                } else {
                    lower_layer_offseted = offset(lower_layer.lslices_extrudable, lower_layer_offset);
                }
                overhangs = diff(current_layer.lslices_extrudable, lower_layer_offseted);
                if (lower_layer_offset == 0) {
                    raw_overhangs = overhangs;
                    raw_overhangs_calculated = true;
                }
                if (! (enforced_layer || blockers_layers.empty() || blockers_layers[layer_id].empty()))
                    overhangs = diff(overhangs, offset_ex(union_(blockers_layers[layer_id]), scale_(radius_sample_resolution)), ApplySafetyOffset::Yes);
                //if (config.bridge_no_support) {
                //    for (const LayerRegion *layerm : current_layer.regions())
                //        remove_bridges_from_contacts(print_config, lower_layer, *layerm,
                //            float(layerm->flow(frExternalPerimeter).scaled_width()), overhangs);
                //}
            }
            //check_self_intersections(overhangs, "generate_overhangs1");
            if (! enforcers_layers.empty() && ! enforcers_layers[layer_id].empty()) {
                // Has some support enforcers at this layer, apply them to the overhangs, don't apply the support threshold angle.
                //enforcers_layers[layer_id] = union_(enforcers_layers[layer_id]);
                //check_self_intersections(enforcers_layers[layer_id], "generate_overhangs - enforcers");
                //check_self_intersections(to_polygons(lower_layer.lslices), "generate_overhangs - lowerlayers");
                if (Polygons enforced_overhangs = intersection(raw_overhangs_calculated ? raw_overhangs : diff(current_layer.lslices, lower_layer.lslices), enforcers_layers[layer_id] /*, ApplySafetyOffset::Yes */);
                    ! enforced_overhangs.empty()) {
                    //FIXME this is a hack to make enforcers work on steep overhangs.
                    //check_self_intersections(enforced_overhangs, "generate_overhangs - enforced overhangs1");
                    //Polygons enforced_overhangs_prev = enforced_overhangs;
                    //check_self_intersections(to_polygons(union_ex(enforced_overhangs)), "generate_overhangs - enforced overhangs11");
                    //check_self_intersections(offset(union_ex(enforced_overhangs),
                    //FIXME enforcer_overhang_offset is a fudge constant!
                    enforced_overhangs = diff(offset(union_ex(enforced_overhangs), enforcer_overhang_offset),
                        lower_layer.lslices);
                    //check_self_intersections(enforced_overhangs, "generate_overhangs - enforced overhangs2");
                    overhangs = overhangs.empty() ? std::move(enforced_overhangs) : union_(overhangs, enforced_overhangs);
                    //check_self_intersections(overhangs, "generate_overhangs - enforcers");
                }
            }
            out[layer_id + num_raft_layers] = std::move(overhangs);
            throw_on_cancel();
        }
    });

#if 0
    if (num_raft_layers > 0) {
        const Layer   &first_layer = *print_object.get_layer(0);
        // Final overhangs.
        Polygons       overhangs =
            // Don't apply blockes on raft layer.
            //(! blockers_layers.empty() && ! blockers_layers[layer_id].empty() ?
            //    diff(first_layer.lslices, blockers_layers[layer_id], ApplySafetyOffset::Yes) :
                to_polygons(first_layer.lslices);
#if 0
        if (! enforcers_layers.empty() && ! enforcers_layers[layer_id].empty()) {
            if (Polygons enforced_overhangs = intersection(first_layer.lslices, enforcers_layers[layer_id] /*, ApplySafetyOffset::Yes */);
                ! enforced_overhangs.empty()) {
                //FIXME this is a hack to make enforcers work on steep overhangs.
                //FIXME enforcer_overhang_offset is a fudge constant!
                enforced_overhangs = offset(union_ex(enforced_overhangs), enforcer_overhang_offset);
                overhangs = overhangs.empty() ? std::move(enforced_overhangs) : union_(overhangs, enforced_overhangs);
            }
        }
#endif
        out[num_raft_layers] = std::move(overhangs);
        throw_on_cancel();
    }
#endif

    return out;
}
#endif

/*!
 * \brief Precalculates all avoidances, that could be required.
 *
 * \param storage[in] Background storage to access meshes.
 * \param currently_processing_meshes[in] Indexes of all meshes that are processed in this iteration
 */
[[nodiscard]] static LayerIndex precalculate(const Print &print, const std::vector<Polygons> &overhangs, const TreeSupportSettings &config, const std::vector<size_t> &object_ids, TreeModelVolumes &volumes, std::function<void()> throw_on_cancel)
{
    // calculate top most layer that is relevant for support
    LayerIndex max_layer = 0;
    for (size_t object_id : object_ids) {
        const PrintObject &print_object      = *print.get_object(object_id);
        const int       num_raft_layers      = int(config.raft_layers.size());
        const int       num_layers           = int(print_object.layer_count()) + num_raft_layers;
        int             max_support_layer_id = 0;
        for (int layer_id = std::max<int>(num_raft_layers, 1); layer_id < num_layers; ++ layer_id)
            if (! overhangs[layer_id].empty())
                max_support_layer_id = layer_id;
        max_layer = std::max(max_support_layer_id - int(config.z_distance_top_layers), 0);
    }
    if (max_layer > 0)
        // The actual precalculation happens in TreeModelVolumes.
        volumes.precalculate(*print.get_object(object_ids.front()), max_layer, throw_on_cancel);
    return max_layer;
}

// picked from convert_lines_to_internal()
[[nodiscard]] LineStatus get_avoidance_status(const Point& p, coord_t radius, LayerIndex layer_idx,
    const TreeModelVolumes& volumes, const TreeSupportSettings& config)
{
    const bool min_xy_dist = config.xy_distance > config.xy_min_distance;

    LineStatus type = LineStatus::INVALID;

    if (!contains(volumes.getAvoidance(radius, layer_idx, TreeModelVolumes::AvoidanceType::FastSafe, false, min_xy_dist), p))
        type = LineStatus::TO_BP_SAFE;
    else if (!contains(volumes.getAvoidance(radius, layer_idx, TreeModelVolumes::AvoidanceType::Fast, false, min_xy_dist), p))
        type = LineStatus::TO_BP;
    else if (config.support_rests_on_model && !contains(volumes.getAvoidance(radius, layer_idx, TreeModelVolumes::AvoidanceType::FastSafe, true, min_xy_dist), p))
        type = LineStatus::TO_MODEL_GRACIOUS_SAFE;
    else if (config.support_rests_on_model && !contains(volumes.getAvoidance(radius, layer_idx, TreeModelVolumes::AvoidanceType::Fast, true, min_xy_dist), p))
        type = LineStatus::TO_MODEL_GRACIOUS;
    else if (config.support_rests_on_model && !contains(volumes.getCollision(radius, layer_idx, min_xy_dist), p))
        type = LineStatus::TO_MODEL;

    return type;
}

/*!
 * \brief Converts a Polygons object representing a line into the internal format.
 *
 * \param polylines[in] The Polyline that will be converted.
 * \param layer_idx[in] The current layer.
 * \return All lines of the \p polylines object, with information for each point regarding in which avoidance it is currently valid in.
 */
// Called by generate_initial_areas()
[[nodiscard]] static LineInformations convert_lines_to_internal(
    const TreeModelVolumes &volumes, const TreeSupportSettings &config,
    const Polylines &polylines, LayerIndex layer_idx)
{
    const bool min_xy_dist = config.xy_distance > config.xy_min_distance;

    LineInformations result;
    // Also checks if the position is valid, if it is NOT, it deletes that point
    for (const Polyline &line : polylines) {
        LineInformation res_line;
        for (Point p : line) {
            if (! contains(volumes.getAvoidance(config.getRadius(0), layer_idx, TreeModelVolumes::AvoidanceType::FastSafe, false, min_xy_dist), p))
                res_line.emplace_back(p, LineStatus::TO_BP_SAFE);
            else if (! contains(volumes.getAvoidance(config.getRadius(0), layer_idx, TreeModelVolumes::AvoidanceType::Fast, false, min_xy_dist), p))
                res_line.emplace_back(p, LineStatus::TO_BP);
            else if (config.support_rests_on_model && ! contains(volumes.getAvoidance(config.getRadius(0), layer_idx, TreeModelVolumes::AvoidanceType::FastSafe, true, min_xy_dist), p))
                res_line.emplace_back(p, LineStatus::TO_MODEL_GRACIOUS_SAFE);
            else if (config.support_rests_on_model && ! contains(volumes.getAvoidance(config.getRadius(0), layer_idx, TreeModelVolumes::AvoidanceType::Fast, true, min_xy_dist), p))
                res_line.emplace_back(p, LineStatus::TO_MODEL_GRACIOUS);
            else if (config.support_rests_on_model && ! contains(volumes.getCollision(config.getRadius(0), layer_idx, min_xy_dist), p))
                res_line.emplace_back(p, LineStatus::TO_MODEL);
            else if (!res_line.empty()) {
                result.emplace_back(res_line);
                res_line.clear();
            }
        }
        if (!res_line.empty()) {
            result.emplace_back(res_line);
            res_line.clear();
        }
    }

    validate_range(result);
    return result;
}

#if 0
/*!
 * \brief Converts lines in internal format into a Polygons object representing these lines.
 *
 * \param lines[in] The lines that will be converted.
 * \return All lines of the \p lines object as a Polygons object.
 */
[[nodiscard]] static Polylines convert_internal_to_lines(LineInformations lines)
{
    Polylines result;
    for (LineInformation line : lines) {
        Polyline path;
        for (auto point_data : line)
            path.points.emplace_back(point_data.first);
        result.emplace_back(std::move(path));
    }
    validate_range(result);
    return result;
}
#endif

/*!
 * \brief Evaluates if a point has to be added now. Required for a split_lines call in generate_initial_areas().
 *
 * \param current_layer[in] The layer on which the point lies, point and its status.
 * \return whether the point is valid.
 */
[[nodiscard]] static bool evaluate_point_for_next_layer_function(
    const TreeModelVolumes &volumes, const TreeSupportSettings &config,
    size_t current_layer, const std::pair<Point, LineStatus> &p)
{
    using AvoidanceType = TreeModelVolumes::AvoidanceType;
    const bool min_xy_dist = config.xy_distance > config.xy_min_distance;
    if (! contains(volumes.getAvoidance(config.getRadius(0), current_layer - 1, p.second == LineStatus::TO_BP_SAFE ? AvoidanceType::FastSafe : AvoidanceType::Fast, false, min_xy_dist), p.first))
        return true;
    if (config.support_rests_on_model && (p.second != LineStatus::TO_BP && p.second != LineStatus::TO_BP_SAFE))
        return ! contains(
            p.second == LineStatus::TO_MODEL_GRACIOUS || p.second == LineStatus::TO_MODEL_GRACIOUS_SAFE ?
                volumes.getAvoidance(config.getRadius(0), current_layer - 1, p.second == LineStatus::TO_MODEL_GRACIOUS_SAFE ? AvoidanceType::FastSafe : AvoidanceType::Fast, true, min_xy_dist) :
                volumes.getCollision(config.getRadius(0), current_layer - 1, min_xy_dist),
            p.first);
    return false;
}

/*!
 * \brief Evaluates which points of some lines are not valid one layer below and which are. Assumes all points are valid on the current layer. Validity is evaluated using supplied lambda.
 *
 * \param lines[in] The lines that have to be evaluated.
 * \param evaluatePoint[in] The function used to evaluate the points.
 * \return A pair with which points are still valid in the first slot and which are not in the second slot.
 */
template<typename EvaluatePointFn>
[[nodiscard]] static std::pair<LineInformations, LineInformations> split_lines(const LineInformations &lines, EvaluatePointFn evaluatePoint)
{
    // assumes all Points on the current line are valid

    LineInformations keep;
    LineInformations set_free;
    for (const std::vector<std::pair<Point, LineStatus>> &line : lines) {
        bool            current_keep = true;
        LineInformation resulting_line;
        for (const std::pair<Point, LineStatus> &me : line) {
            if (evaluatePoint(me) != current_keep) {
                if (! resulting_line.empty())
                    (current_keep ? &keep : &set_free)->emplace_back(std::move(resulting_line));
                current_keep = !current_keep;
            }
            resulting_line.emplace_back(me);
        }
        if (! resulting_line.empty())
            (current_keep ? &keep : &set_free)->emplace_back(std::move(resulting_line));
    }
    validate_range(keep);
    validate_range(set_free);
    return std::pair<std::vector<std::vector<std::pair<Point, LineStatus>>>, std::vector<std::vector<std::pair<Point, LineStatus>>>>(keep, set_free);
}

// Ported from CURA's PolygonUtils::getNextPointWithDistance()
// Sample a next point at distance "dist" from start_pt on polyline segment (start_idx, start_idx + 1).
// Returns sample point and start index of its segment on polyline if such sample exists.
static std::optional<std::pair<Point, size_t>> polyline_sample_next_point_at_distance(const Points &polyline, const Point &start_pt, size_t start_idx, double dist)
{
    const double                dist2  = sqr(dist);
    const auto                  dist2i = int64_t(dist2);
    const auto eps    = scaled<double>(0.01);

    for (size_t i = start_idx + 1; i < polyline.size(); ++ i) {
        const Point p1 = polyline[i];
        if ((p1 - start_pt).cast<int64_t>().squaredNorm() >= dist2i) {
            // The end point is outside the circle with center "start_pt" and radius "dist".
            const Point p0  = polyline[i - 1];
            Vec2d       v   = (p1 - p0).cast<double>();
            double      l2v = v.squaredNorm();
            if (l2v < sqr(eps)) {
                // Very short segment.
                Point c = (p0 + p1) / 2;
                if (std::abs((start_pt - c).cast<double>().norm() - dist) < eps)
                    return std::pair<Point, size_t>{ c, i - 1 };
                else
                    continue;
            }
            Vec2d p0f = (start_pt - p0).cast<double>();
            // Foot point of start_pt into v.
            Vec2d foot_pt = v * (p0f.dot(v) / l2v);
            // Vector from foot point of "start_pt" to "start_pt".
            Vec2d xf = p0f - foot_pt;
            // Squared distance of "start_pt" from the ray (p0, p1).
            double l2_from_line = xf.squaredNorm();
            // Squared distance of an intersection point of a circle with center at the foot point.
            if (double l2_intersection = dist2 - l2_from_line;
                l2_intersection > - SCALED_EPSILON) {
                // The ray (p0, p1) touches or intersects a circle centered at "start_pt" with radius "dist".
                // Distance of the circle intersection point from the foot point.
                l2_intersection = std::max(l2_intersection, 0.);
                if ((v - foot_pt).cast<double>().squaredNorm() >= l2_intersection) {
                    // Intersection of the circle with the segment (p0, p1) is on the right side (close to p1) from the foot point.
                    Point p = p0 + (foot_pt + v * sqrt(l2_intersection / l2v)).cast<coord_t>();
                    validate_range(p);
                    return std::pair<Point, size_t>{ p, i - 1 };
                }
            }
        }
    }
    return {};
}

static std::pair<size_t, size_t> farthest_contour_vertices(const Points &points)
{
    const size_t count = points.size() - 1;
    std::pair<size_t, size_t> best{0, 0};
    double distance_squared = 0.;
    auto consider = [&](size_t a, size_t b) {
        if (b < a)
            std::swap(a, b);
        const double distance = (points[a] - points[b]).cast<double>().squaredNorm();
        if (distance > distance_squared || (distance == distance_squared && std::pair{a, b} < best)) {
            best = {a, b};
            distance_squared = distance;
        }
    };

    if (count <= 32) {
        for (size_t i = 0; i < count; ++i)
            for (size_t j = i + 1; j < count; ++j)
                consider(i, j);
        return best;
    }

    const Polygon hull = Geometry::convex_hull(Points(points.begin(), points.end() - 1));
    if (hull.empty()) {
        // The hull helper returns an empty result for up to two unique vertices.
        for (size_t i = 1; i < count; ++i)
            consider(0, i);
        return best;
    }

    std::unordered_map<Point, size_t, PointHash> original_index;
    original_index.reserve(count);
    for (size_t i = 0; i < count; ++i)
        original_index.try_emplace(points[i], i);
    std::vector<size_t> indices;
    indices.reserve(hull.size());
    for (const Point &point : hull.points)
        indices.push_back(original_index.at(point));

    // Only antipodal hull vertices can realize the diameter. The opposite
    // vertex advances monotonically as the supporting edge rotates.
    size_t opposite = 1;
    for (size_t i = 0; i < hull.size(); ++i) {
        const size_t next = (i + 1) % hull.size();
        const Point edge = hull[next] - hull[i];
        auto rotation = [&] {
            return Geometry::orient(Point::Zero(), edge, hull[(opposite + 1) % hull.size()] - hull[opposite]);
        };
        while (rotation() == Geometry::ORIENTATION_CCW)
            opposite = (opposite + 1) % hull.size();
        consider(indices[i], indices[opposite]);
        consider(indices[next], indices[opposite]);
        if (rotation() == Geometry::ORIENTATION_COLINEAR) {
            const size_t parallel = (opposite + 1) % hull.size();
            consider(indices[i], indices[parallel]);
            consider(indices[next], indices[parallel]);
        }
    }
    return best;
}

/*!
 * \brief Places evenly spaced points along the supplied polylines.
 *
 * \param input[in] The lines on which evenly spaced points should be placed.
 * \param distance[in] The distance the points should be from each other.
 * \param min_points[in] The amount of points that have to be placed. If not enough can be placed the distance will be reduced to place this many points.
 * \return A Polygons object containing the evenly spaced points. Does not represent an area, more a collection of points on lines.
 */
[[nodiscard]] static Polylines ensure_maximum_distance_polyline(const Polylines &input, double distance, size_t min_points)
{
    Polylines result;
    for (Polyline part : input) {
        if (part.empty())
            continue;

        double len = length(part.points);
        Polyline line;
        double current_distance = std::max(distance, scaled<double>(0.1));
        if (len < 2 * distance && min_points <= 1)
        {
            // Insert the opposite point of the first one.
            //FIXME pretty expensive
            Polyline pl(part);
            pl.clip_end(len / 2);
            line.points.emplace_back(pl.points.back());
        }
        else
        {
            size_t optimal_end_index = part.size() - 1;

            if (part.size() > 1 && part.front() == part.back()) {
                // If the polyline was a polygon, there is a high chance it was an overhang. Overhangs that are <60� tend to be very thin areas, so lets get the beginning and end of them and ensure that they are supported.
                // The first point of the line will always be supported, so rotate the order of points in this polyline that one of the two corresponding points that are furthest from each other is in the beginning.
                // The other will be manually added (optimal_end_index)
                size_t optimal_start_index;
                std::tie(optimal_start_index, optimal_end_index) = farthest_contour_vertices(part.points);
                std::rotate(part.begin(), part.begin() + optimal_start_index, part.end() - 1);
                part[part.size() - 1] = part[0]; // restore that property that this polyline ends where it started.
                optimal_end_index = (part.size() + optimal_end_index - optimal_start_index - 1) % (part.size() - 1);
            }

            while (line.size() < min_points && current_distance >= scaled<double>(0.1))
            {
                line.clear();
                Point current_point = part[0];
                line.points.emplace_back(part[0]);
                if (min_points > 1 || (part[0] - part[optimal_end_index]).cast<double>().norm() > current_distance)
                    line.points.emplace_back(part[optimal_end_index]);
                size_t current_index = 0;
                std::optional<std::pair<Point, size_t>> next_point;
                double next_distance = current_distance;
                const auto point_accessor = [](const Point &point) { return &point; };
                std::optional<ClosestPointInRadiusLookup<Point, decltype(point_accessor)>> neighbors;
                const bool indexable = current_distance < (coord_t(1) << 28);
                // Get points so that at least min_points are added and they each are current_distance away from each other. If that is impossible, decrease current_distance a bit.
                // The input are lines, that means that the line from the last to the first vertex does not have to exist, so exclude all points that are on this line!
                while ((next_point = polyline_sample_next_point_at_distance(part.points, current_point, current_index, next_distance))) {
                    // Not every point that is distance away, is valid, as it may be much closer to another point. This is especially the case when the overhang is very thin.
                    // So this ensures that the points are actually a certain distance from each other.
                    // This assurance is only made on a per polygon basis, as different but close polygon may not be able to use support below the other polygon.
                    if (indexable && !neighbors && line.size() >= 16) {
                        neighbors.emplace(coord_t(std::ceil(current_distance)), point_accessor);
                        for (const Point &point : line)
                            neighbors->insert(point);
                    }
                    double min_distance_to_existing_point = std::numeric_limits<double>::max();
                    if (neighbors) {
                        const auto [nearest, squared_distance] = neighbors->find(next_point->first);
                        if (nearest)
                            min_distance_to_existing_point = std::sqrt(squared_distance);
                    } else {
                        for (const Point &point : line)
                            min_distance_to_existing_point = std::min(min_distance_to_existing_point, (point - next_point->first).cast<double>().norm());
                    }
                    if (min_distance_to_existing_point >= current_distance) {
                        // viable point was found. Add to possible result.
                        line.points.emplace_back(next_point->first);
                        if (neighbors)
                            neighbors->insert(next_point->first);
                        current_point = next_point->first;
                        current_index = next_point->second;
                        next_distance = current_distance;
                    } else {
                        if (current_point == next_point->first) {
                            // In case a fixpoint is encountered, better aggressively overcompensate so the code does not become stuck here...
                            BOOST_LOG_TRIVIAL(warning) << "Tree Support: Encountered a fixpoint in polyline_sample_next_point_at_distance. This is expected to happen if the distance (currently " << next_distance <<
                                ") is smaller than 100";
                            tree_supports_show_error("Encountered issue while placing tips. Some tips may be missing."sv, true);
                            if (next_distance > 2 * current_distance)
                                // This case should never happen, but better safe than sorry.
                                break;
                            next_distance += current_distance;
                            continue;
                        }
                        // if the point was too close, the next possible viable point is at least distance-min_distance_to_existing_point away from the one that was just checked.
                        next_distance = std::max(current_distance - min_distance_to_existing_point, scaled<double>(0.1));
                        current_point = next_point->first;
                        current_index = next_point->second;
                    }
                }
                current_distance *= 0.9;
            }
        }
        result.emplace_back(std::move(line));
    }
    validate_range(result);
    return result;
}

/*!
 * \brief Returns Polylines representing the (infill) lines that will result in slicing the given area
 *
 * \param area[in] The area that has to be filled with infill.
 * \param roof[in] Whether the roofing or regular support settings should be used.
 * \param layer_idx[in] The current layer index.
 * \param support_infill_distance[in] The distance that should be between the infill lines.
 *
 * \return A Polygons object that represents the resulting infill lines.
 */
[[nodiscard]] static Polylines generate_support_infill_lines(
    // Polygon to fill in with a zig-zag pattern supporting an overhang.
    const Polygons          &polygon,
    const SupportParameters &support_params,
    bool roof, LayerIndex layer_idx, coord_t support_infill_distance)
{
#if 0
    Polygons gaps;
    // as we effectivly use lines to place our supportPoints we may use the Infill class for it, while not made for it it works perfect

    const EFillMethod pattern = roof ? config.roof_pattern : config.support_pattern;

//    const bool zig_zaggify_infill = roof ? pattern == EFillMethod::ZIG_ZAG : config.zig_zaggify_support;
    const bool connect_polygons = false;
    constexpr coord_t support_roof_overlap = 0;
    constexpr size_t infill_multiplier = 1;
    constexpr coord_t outline_offset = 0;
    const int support_shift = roof ? 0 : support_infill_distance / 2;
    const size_t wall_line_count = include_walls && !roof ? config.support_wall_count : 0;
    const Point infill_origin;
    constexpr Polygons* perimeter_gaps = nullptr;
    constexpr bool use_endpieces = true;
    const bool connected_zigzags = roof ? false : config.connect_zigzags;
    const size_t zag_skip_count = roof ? 0 : config.zag_skip_count;
    constexpr coord_t pocket_size = 0;
    std::vector<AngleRadians> angles = roof ? config.support_roof_angles : config.support_infill_angles;
    std::vector<VariableWidthLines> toolpaths;

    const coord_t z = config.getActualZ(layer_idx);
    int divisor = static_cast<int>(angles.size());
    int index = ((layer_idx % divisor) + divisor) % divisor;
    const AngleRadians fill_angle = angles[index];
    Infill roof_computation(pattern, true /* zig_zaggify_infill */, connect_polygons, polygon,
        roof ? config.support_roof_line_width : config.support_line_width, support_infill_distance, support_roof_overlap, infill_multiplier,
        fill_angle, z, support_shift, config.resolution, wall_line_count, infill_origin,
        perimeter_gaps, connected_zigzags, use_endpieces, false /* skip_some_zags */, zag_skip_count, pocket_size);
    Polygons polygons;
    Polygons lines;
    roof_computation.generate(toolpaths, polygons, lines, config.settings);
    append(lines, to_polylines(polygons));
    return lines;
#else
//    const bool connected_zigzags = roof ? false : config.connect_zigzags;
//    const int support_shift = roof ? 0 : support_infill_distance / 2;

    const Flow            &flow   = roof ? support_params.support_material_interface_flow : support_params.support_material_flow;
    std::unique_ptr<Fill>  filler = std::unique_ptr<Fill>(Fill::new_from_type(roof ? support_params.interface_fill_pattern : support_params.base_fill_pattern));
    FillParams             fill_params;

    filler->layer_id = layer_idx;
    filler->spacing  = flow.spacing();
    filler->angle = roof ?
        //fixme support_layer.interface_id() instead of layer_idx
        (support_params.interface_angle + ((layer_idx & 1) ? float(- M_PI_4) : float(+ M_PI_4))) :
        support_params.base_angle;

    // ORCA: use top-specific interface density after separating top/bottom settings.
    fill_params.density     = float(roof ? support_params.top_interface_density : scaled<float>(filler->spacing) / (scaled<float>(filler->spacing) + float(support_infill_distance)));
    fill_params.dont_adjust = true;

    Polylines out;
    for (ExPolygon &expoly : union_ex(polygon)) {
        // The surface type does not matter.
        assert(area(expoly) > 0.);
#ifdef TREE_SUPPORT_SHOW_ERRORS_WIN32
        if (area(expoly) <= 0.)
            ::MessageBoxA(nullptr, "TreeSupport infill negative area", "Bug detected!", MB_OK | MB_SYSTEMMODAL | MB_SETFOREGROUND | MB_ICONWARNING);
#endif // TREE_SUPPORT_SHOW_ERRORS_WIN32
        assert(intersecting_edges(to_polygons(expoly)).empty());
        check_self_intersections(expoly, "generate_support_infill_lines");
        Surface surface(stInternal, std::move(expoly));
        try {
            Polylines pl = filler->fill_surface(&surface, fill_params);
            assert(pl.empty() || get_extents(surface.expolygon).inflated(SCALED_EPSILON).contains(get_extents(pl)));
#ifdef TREE_SUPPORT_SHOW_ERRORS_WIN32
            if (! pl.empty() && ! get_extents(surface.expolygon).inflated(SCALED_EPSILON).contains(get_extents(pl)))
                ::MessageBoxA(nullptr, "TreeSupport infill failure", "Bug detected!", MB_OK | MB_SYSTEMMODAL | MB_SETFOREGROUND | MB_ICONWARNING);
#endif // TREE_SUPPORT_SHOW_ERRORS_WIN32
            append(out, std::move(pl));
        } catch (InfillFailedException &) {
        }
    }
    validate_range(out);
    return out;
#endif
}

/*!
 * \brief Unions two Polygons. Ensures that if the input is non empty that the output also will be non empty.
 * \param first[in] The first Polygon.
 * \param second[in] The second Polygon.
 * \return The union of both Polygons
 */
[[nodiscard]] static Polygons safe_union(const Polygons &first, const Polygons &second = {})
{
    // unionPolygons can slowly remove Polygons under certain circumstances, because of rounding issues (Polygons that have a thin area).
    // This does not cause a problem when actually using it on large areas, but as influence areas (representing centerpoints) can be very thin, this does occur so this ugly workaround is needed
    // Here is an example of a Polygons object that will loose vertices when unioning, and will be gone after a few times unionPolygons was called:
    /*
    Polygons example;
    Polygon exampleInner;
    exampleInner.add(Point(120410,83599));//A
    exampleInner.add(Point(120384,83643));//B
    exampleInner.add(Point(120399,83618));//C
    exampleInner.add(Point(120414,83591));//D
    exampleInner.add(Point(120423,83570));//E
    exampleInner.add(Point(120419,83580));//F
    example.add(exampleInner);
    for(int i=0;i<10;i++){
         log("Iteration %d Example area: %f\n",i,area(example));
         example=example.unionPolygons();
    }
*/

    Polygons result;
    if (! first.empty() || ! second.empty()) {
        result = second.empty() ? union_(first) : union_(first, second);
        if (result.empty()) {
            BOOST_LOG_TRIVIAL(debug) << "Caught an area destroying union, enlarging areas a bit.";
            // just take the few lines we have, and offset them a tiny bit. Needs to be offsetPolylines, as offset may aleady have problems with the area.
            result = union_(offset(to_polylines(first), scaled<float>(0.002), jtMiter, 1.2), offset(to_polylines(second), scaled<float>(0.002), jtMiter, 1.2));
        }
    }

    return result;
}

/*!
 * \brief Offsets (increases the area of) a polygons object in multiple steps to ensure that it does not lag through over a given obstacle.
 * \param me[in] Polygons object that has to be offset.
 * \param distance[in] The distance by which me should be offset. Expects values >=0.
 * \param collision[in] The area representing obstacles.
 * \param last_step_offset_without_check[in] The most it is allowed to offset in one step.
 * \param min_amount_offset[in] How many steps have to be done at least. As this uses round offset this increases the amount of vertices, which may be required if Polygons get very small. Required as arcTolerance is not exposed in offset, which should result with a similar result.
 * \return The resulting Polygons object.
 */
[[nodiscard]] static Polygons safe_offset_inc(const Polygons& me, coord_t distance, const Polygons& collision, coord_t safe_step_size, coord_t last_step_offset_without_check, size_t min_amount_offset)
{
    bool do_final_difference = last_step_offset_without_check == 0;
    Polygons ret = safe_union(me); // ensure sane input

    // Trim the collision polygons with the region of interest for diff() efficiency.
    // An empty window is also a valid result. The first window includes
    // the full offset distance, so later steps cannot reach new obstacles.
    std::optional<Polygons> collision_trimmed_buffer;
    auto collision_trimmed = [&collision_trimmed_buffer, &collision, &ret, distance]() -> const Polygons& {
        if (collision.empty())
            return collision;
        if (!collision_trimmed_buffer)
            collision_trimmed_buffer = ClipperUtils::clip_clipper_polygons_with_subject_bbox(collision, get_extents(ret).inflated(std::max((coord_t)0, distance) + SCALED_EPSILON));
        return *collision_trimmed_buffer;
    };

    if (distance == 0)
        return do_final_difference ? diff(ret, collision_trimmed()) : union_(ret);
    if (safe_step_size < 0 || last_step_offset_without_check < 0) {
        BOOST_LOG_TRIVIAL(warning) << "Offset increase got invalid parameter!";
        tree_supports_show_error("Negative offset distance... How did you manage this ?"sv, true);
        return do_final_difference ? diff(ret, collision_trimmed()) : union_(ret);
    }

    coord_t step_size = safe_step_size;
    int     steps = distance > last_step_offset_without_check ? (distance - last_step_offset_without_check) / step_size : 0;
    if (distance - steps * step_size > last_step_offset_without_check) {
        if ((steps + 1) * step_size <= distance)
            // This will be the case when last_step_offset_without_check >= safe_step_size
            ++ steps;
        else
            do_final_difference = true;
    }
    if (steps + (distance < last_step_offset_without_check || (distance % step_size) != 0) < int(min_amount_offset) && min_amount_offset > 1) {
        // yes one can add a bool as the standard specifies that a result from compare operators has to be 0 or 1
        // reduce the stepsize to ensure it is offset the required amount of times
        step_size = distance / min_amount_offset;
        if (step_size >= safe_step_size) {
            // effectivly reduce last_step_offset_without_check
            step_size = safe_step_size;
            steps = min_amount_offset;
        } else
            steps = distance / step_size;
    }
    // offset in steps
    for (int i = 0; i < steps; ++ i) {
        ret = diff(offset(ret, step_size, jtRound, scaled<float>(0.01)), collision_trimmed());
        if (ret.empty())
            return {};
        // ensure that if many offsets are done the performance does not suffer extremely by the new vertices of jtRound.
        if (i % 10 == 7)
            ret = polygons_simplify(ret, scaled<double>(0.015));
    }
    // offset the remainder
    float last_offset = distance - steps * step_size;
    if (last_offset > SCALED_EPSILON)
        ret = offset(ret, distance - steps * step_size, jtRound, scaled<float>(0.01));
    ret = polygons_simplify(ret, scaled<double>(0.015));

    return do_final_difference ? diff(ret, collision_trimmed()) : union_(ret);
}

static coordf_t organic_interface_xy_clearance(const PrintObject &object, const SupportParameters &params, bool contact_wall)
{
    if (params.gap_xy <= EPSILON)
        return 0.;
    const Flow &flow = params.support_material_interface_flow;
    // Interface walls are inset by half the extrusion width. An unwalled
    // fill needs the additional difference between width and spacing.
    const coordf_t fill_margin = contact_wall ? 0. : 0.5 * (flow.width() - flow.spacing());
    return params.gap_xy + object.print()->config().resolution.value + fill_margin;
}

static bool organic_bed_contact_has_wall_clearance(const SupportParameters &params, size_t layer_idx)
{
    // The shallow roof can bear directly on the plate or on a tip in the
    // first layer above it. Deeper roofs retain clearance for trunk infill.
    return params.top_contact_wall_count > 0 && layer_idx <= params.num_top_interface_layers + 1;
}

class RichInterfacePlacer : public InterfacePlacer {
public:
    RichInterfacePlacer(
        const InterfacePlacer        &interface_placer,
        const TreeModelVolumes       &volumes,
        const PrintObject            &print_object,
        bool                          force_tip_to_roof,
        size_t                        num_support_layers,
        std::vector<SupportElements> &move_bounds)
    :
        InterfacePlacer(interface_placer),
        volumes(volumes), force_tip_to_roof(force_tip_to_roof), move_bounds(move_bounds),
        m_print_object(print_object), m_interface_masks(num_support_layers), m_roof_masks(num_support_layers)
    {
        m_already_inserted.assign(num_support_layers, {});
        this->min_xy_dist = this->config.xy_distance > this->config.xy_min_distance;
        m_base_radius = scaled<coord_t>(0.01);
        m_base_circle = Polygon{ make_circle(m_base_radius, SUPPORT_TREE_CIRCLE_RESOLUTION) };

    }
    const TreeModelVolumes                             &volumes;
    // Radius of the tree tip is large enough to be covered by an interface.
    const bool                                          force_tip_to_roof;
    bool                                                min_xy_dist;

    const Polygons &interface_collision(size_t layer_idx) const
    {
        const size_t raft_layers = config.raft_layers.size();
        if (layer_idx < raft_layers)
            return volumes.getCollision(0, layer_idx, false);

        InterfaceMask &mask = m_interface_masks[layer_idx];
        std::call_once(mask.initialized, [&] {
            const size_t model_layer = layer_idx - raft_layers;
            const coordf_t xy_distance = model_layer == 0 ? m_print_object.config().support_object_first_layer_gap.value :
                unscaled<coordf_t>(config.xy_distance);
            mask.polygons = to_polygons(TreeSupportInternal::interface_collision(
                m_print_object, model_layer, xy_distance, slicing_parameters.gap_support_object));
            const auto &blockers = volumes.support_blockers();
            if (layer_idx < blockers.size())
                append(mask.polygons, blockers[layer_idx]);
        });
        return mask.polygons;
    }

    Polygons model_contact_collision(size_t layer_idx, size_t model_layer, bool contact_wall) const
    {
        Polygons keepout = this->interface_collision(layer_idx);
        if (!support_parameters.independent_top_contact_layer_height)
            return keepout;

        const coordf_t cap = m_print_object.get_layer(model_layer)->bottom_z() - slicing_parameters.gap_support_object;
        const coordf_t clearance = organic_interface_xy_clearance(m_print_object, support_parameters, contact_wall);
        for (size_t i = layer_idx + 1; i < model_layer; ++i) {
            const Layer &layer = *m_print_object.get_layer(i);
            if (layer.bottom_z() >= cap - EPSILON)
                break;
            append(keepout, clearance > EPSILON ? offset(layer.lslices, scale_(clearance)) : to_polygons(layer.lslices));
        }
        return keepout;
    }

    const Polygons &roof_forbidden(size_t layer_idx) const
    {
        InterfaceMask &mask = m_roof_masks[layer_idx];
        std::call_once(mask.initialized, [&] {
            const coord_t radius = config.getRadius(0);
            const Polygons &collision = config.support_rests_on_model ?
                volumes.getCollision(radius, layer_idx, min_xy_dist) :
                volumes.getAvoidance(radius, layer_idx, TreeModelVolumes::AvoidanceType::Fast, false, min_xy_dist);
            // Use the same rounding margin wherever a roof on this layer is planned.
            mask.polygons = offset(union_ex(collision), scaled<float>(0.005), jtMiter, 1.2);
        });
        return mask.polygons;
    }

    struct PendingRoof {
        Polygons                     polygons;
        size_t                       layer_idx;
        size_t                       dtt_roof;
    };
    struct PendingTip {
        std::pair<Point, LineStatus> point;
        LayerIndex                   insert_layer;
        size_t                       dont_move_until;
        bool                         roof;
        size_t                       roof_recovery_dtt;
        bool                         skip_ovalisation;
    };
    // Roofs and tips of one overhang layer. Overhang layers are processed in parallel and a tip may be dropped
    // in favor of a nearby one inserted earlier, so they are collected here and committed in overhang layer order
    // to keep the result independent of thread timing.
    struct Placement {
        std::vector<PendingRoof>     roofs;
        std::vector<PendingTip>      tips;

        void append_roofs(std::vector<Polygons> &&layers, size_t top_layer)
        {
            for (size_t idx = 0; idx < layers.size(); ++idx)
                if (!layers[idx].empty())
                    roofs.push_back({ std::move(layers[idx]), top_layer - idx, idx });
        }
    };

    void commit(Placement placement)
    {
        for (PendingRoof &roof : placement.roofs)
            this->add_roof_unguarded(std::move(roof.polygons), roof.layer_idx, roof.dtt_roof);
        for (const PendingTip &tip : placement.tips)
            add_point_as_influence_area(tip);
    }

public:
    // called by sample_overhang_area()
    void add_points_along_lines(
        Placement           &placement,
        // Insert points (tree tips or top contact interfaces) along these lines.
        LineInformations    lines,
        // Start at this layer.
        LayerIndex          insert_layer_idx,
        // Insert this number of interface layers.
        size_t              roof_tip_layers,
        // True if an interface is already generated above these lines.
        size_t              supports_roof_layers,
        // The element tries to not move until this dtt is reached.
        size_t              dont_move_until)
    {
        validate_range(lines);
        // Add tip area as roof (happens when minimum roof area > minimum tip area) if possible
        size_t dtt_roof_tip;
        for (dtt_roof_tip = 0; dtt_roof_tip < roof_tip_layers && insert_layer_idx - dtt_roof_tip >= 1; ++ dtt_roof_tip) {
            size_t this_layer_idx = insert_layer_idx - dtt_roof_tip;
            const size_t roof_recovery_depth = dtt_roof_tip + supports_roof_layers;
            auto evaluateRoofWillGenerate = [&](const std::pair<Point, LineStatus> &p) {
                //FIXME Vojtech: The circle is just shifted, it has a known size, the infill should fit all the time!
    #if 0
                Polygon roof_circle;
                for (Point corner : base_circle)
                    roof_circle.points.emplace_back(p.first + corner * config.min_radius);
                return !generate_support_infill_lines({ roof_circle }, config, true, insert_layer_idx - dtt_roof_tip, config.support_roof_line_distance).empty();
    #else
                return true;
    #endif
            };

            {
                std::pair<LineInformations, LineInformations> split =
                    // keep all lines that are still valid on the next layer
                    split_lines(lines, [this, this_layer_idx](const std::pair<Point, LineStatus> &p)
                        { return evaluate_point_for_next_layer_function(volumes, config, this_layer_idx, p); });
                LineInformations points = std::move(split.second);
                // Not all roofs are guaranteed to actually generate lines, so filter these out and add them as points.
                split = split_lines(split.first, evaluateRoofWillGenerate);
                lines = std::move(split.first);
                append(points, split.second);
                // add all points that would not be valid
                for (const LineInformation &line : points)
                    for (const std::pair<Point, LineStatus> &point_data : line)
                        placement.tips.push_back({ point_data, LayerIndex(this_layer_idx),
                            // don't move until
                            roof_tip_layers - dtt_roof_tip,
                            // supports roof
                            roof_recovery_depth > 0,
                            // recovered roof/contact depth for this slice
                            roof_recovery_depth,
                            // disable ovalization
                            false });
            }

            // add all tips as roof to the roof storage
            Polygons new_roofs;
            for (const LineInformation &line : lines)
                // Join neighbouring tips once their physical contact planes are known.
                for (const std::pair<Point, LineStatus> &p : line) {
                    Polygon roof_circle{ m_base_circle };
                    roof_circle.scale(config.min_radius / m_base_radius);
                    roof_circle.translate(p.first);
                    new_roofs.emplace_back(std::move(roof_circle));
                }
            placement.roofs.push_back({ std::move(new_roofs), this_layer_idx, roof_recovery_depth });
        }

        const size_t roof_recovery_depth = dtt_roof_tip + supports_roof_layers;
        for (const LineInformation &line : lines) {
            // If a line consists of enough tips, the assumption is that it is not a single tip, but part of a simulated support pattern.
            // Ovalisation should be disabled for these to improve the quality of the lines when tip_diameter=line_width
            bool disable_ovalistation = config.min_radius < 3 * config.support_line_width && roof_tip_layers == 0 && dtt_roof_tip == 0 && line.size() > 5;
            for (const std::pair<Point, LineStatus> &point_data : line)
                placement.tips.push_back({ point_data, insert_layer_idx - LayerIndex(dtt_roof_tip),
                    // don't move until
                    dont_move_until > dtt_roof_tip ? dont_move_until - dtt_roof_tip : 0,
                    // supports roof
                    roof_recovery_depth > 0,
                    // recovered roof/contact depth for this slice
                    roof_recovery_depth,
                    disable_ovalistation });
        }
    }

private:
    // called by this->commit()
    void add_point_as_influence_area(const PendingTip &tip)
    {
        const Point &position = tip.point.first;
        const LineStatus status = tip.point.second;
        bool to_bp = status == LineStatus::TO_BP || status == LineStatus::TO_BP_SAFE;
        bool gracious = to_bp || status == LineStatus::TO_MODEL_GRACIOUS || status == LineStatus::TO_MODEL_GRACIOUS_SAFE;
        bool safe_radius = status == LineStatus::TO_BP_SAFE || status == LineStatus::TO_MODEL_GRACIOUS_SAFE;
        if (! config.support_rests_on_model && ! to_bp) {
            BOOST_LOG_TRIVIAL(warning) << "Tried to add an invalid support point";
            tree_supports_show_error("Unable to add tip. Some overhang may not be supported correctly."sv, true);
            return;
        }
        // normalize the point a bit to also catch points which are so close that inserting it would achieve nothing
        if (m_already_inserted[tip.insert_layer].emplace(position / ((config.min_radius + 1) / 10)).second) {
            Polygons circle{ m_base_circle };
            circle.front().translate(position);
            static constexpr const size_t dtt = 0;
            SupportElementState state;
            state.target_height = tip.insert_layer;
            state.target_position = position;
            state.next_position = position;
            state.layer_idx = tip.insert_layer;
            state.effective_radius_height = dtt;
            state.to_buildplate = to_bp;
            state.distance_to_top = dtt;
            state.result_on_layer = position;
            assert(state.result_on_layer_is_set());
            state.increased_to_model_radius = 0;
            state.to_model_gracious = gracious;
            state.elephant_foot_increases = 0;
            state.use_min_xy_dist = min_xy_dist;
            state.supports_roof = tip.roof;
            state.dont_move_until = tip.dont_move_until;
            state.can_use_safe_radius = safe_radius;
            state.set_pending_roof_recovery(force_tip_to_roof ? tip.dont_move_until : 0, tip.roof_recovery_dtt);
            state.skip_ovalisation = tip.skip_ovalisation;
            move_bounds[tip.insert_layer].emplace_back(state, std::move(circle));
        }
    }

    // Outputs
    std::vector<SupportElements>                       &move_bounds;

    // Temps
    const PrintObject &m_print_object;
    struct InterfaceMask {
        std::once_flag initialized;
        Polygons polygons;
    };
    mutable std::vector<InterfaceMask> m_interface_masks;
    mutable std::vector<InterfaceMask> m_roof_masks;
    coord_t m_base_radius;
    Polygon                                       m_base_circle;

    std::vector<std::unordered_set<Point, PointHash>>   m_already_inserted;
};

int generate_raft_contact(
    const PrintObject               &print_object,
    const TreeSupportSettings       &config,
    InterfacePlacer                 &interface_placer)
{
    int raft_contact_layer_idx = -1;
    if (print_object.has_raft() && print_object.layer_count() > 0) {
        // Produce raft contact layer outside of the tree support loop, so that no trees will be generated for the raft contact layer.
        // Raft layers supporting raft contact interface will be produced by the classic raft generator.
        // Find the raft contact layer.
        raft_contact_layer_idx = int(config.raft_layers.size()) - 1;
        while (raft_contact_layer_idx > 0 && config.raft_layers[raft_contact_layer_idx] > print_object.slicing_parameters().raft_contact_top_z + EPSILON)
            -- raft_contact_layer_idx;
        // Create the raft contact layer.
        const auto &object_config = print_object.config();
        const ExPolygons footprint = build_raft_first_layer_footprint(
            print_object.get_layer(0)->lslices, {}, object_config.raft_generate_bounding_box,
            object_config.raft_ignore_internal_contours);
        const double expansion = object_config.raft_expansion.value;
        interface_placer.add_roof_unguarded(expansion > 0 ? expand(footprint, scaled<float>(expansion)) : to_polygons(footprint), raft_contact_layer_idx, 0);
    }
    return raft_contact_layer_idx;
}

void finalize_raft_contact(
    const PrintObject               &print_object,
    const int                        raft_contact_layer_idx,
    SupportGeneratorLayersPtr       &top_contacts,
    std::vector<SupportElements>    &move_bounds)
{
    if (raft_contact_layer_idx >= 0) {
        const size_t first_tree_layer = print_object.slicing_parameters().raft_layers() - 1;
        // Remove tree tips that start below the raft contact,
        // remove interface layers below the raft contact.
        for (size_t i = 0; i < first_tree_layer; ++i) {
            top_contacts[i] = nullptr;
            move_bounds[i].clear();
        }
        if (raft_contact_layer_idx >= 0 && print_object.config().raft_expansion.value > 0) {
            // If any tips at first_tree_layer now are completely inside the expanded raft layer, remove them as well before they are propagated to the ground.
            Polygons &raft_polygons = top_contacts[raft_contact_layer_idx]->polygons;
            EdgeGrid::Grid grid(get_extents(raft_polygons).inflated(SCALED_EPSILON));
            grid.create(raft_polygons, Polylines{}, coord_t(scale_(10.)));
            SupportElements &first_layer_move_bounds = move_bounds[first_tree_layer];
            double threshold = scaled<double>(print_object.config().raft_expansion.value) * 2.;
            first_layer_move_bounds.erase(std::remove_if(first_layer_move_bounds.begin(), first_layer_move_bounds.end(),
                [&grid, threshold](const SupportElement &el) {
                    coordf_t dist;
                    if (grid.signed_distance_edges(el.state.result_on_layer, threshold, dist)) {
                        assert(std::abs(dist) < threshold + SCALED_EPSILON);
                        // Support point is inside the expanded raft, remove it.
                        return dist < - 0.;
                    }
                    return false;
                }), first_layer_move_bounds.end());
    #if 0
            // Remove the remaining tips from the raft: Closing operation on tip circles.
            if (! first_layer_move_bounds.empty()) {
                const double eps = 0.1;
                // All tips supporting this layer are expected to have the same radius.
                double       radius = support_element_radius(config, first_layer_move_bounds.front());
                // Connect the tips with the following closing radius.
                double       closing_distance = radius;
                Polygon      circle = make_circle(radius + closing_distance, eps);
                Polygons     circles;
                circles.reserve(first_layer_move_bounds.size());
                for (const SupportElement &el : first_layer_move_bounds) {
                    circles.emplace_back(circle);
                    circles.back().translate(el.state.result_on_layer);
                }
                raft_polygons = diff(raft_polygons, offset(union_(circles), - closing_distance));
            }
    #endif
        }
    }
}

// Project the Slim roof envelope through the organic support layers. A layer may
// grow by half a bead, with a real overlap to the layer carrying it.
static Polygons project_supported_interface(
    const Polygons &envelope, const Polygons &lower, size_t layer_idx, float advance,
    const RichInterfacePlacer &placer)
{
    const Polygons reachable = intersection(envelope, advance > 0 ? offset(lower, advance, jtRound) : lower);
    if (reachable.empty())
        return {};
    ExPolygons clipped = diff_ex(reachable, placer.interface_collision(layer_idx));
    if (advance > 0)
        clipped.erase(std::remove_if(clipped.begin(), clipped.end(), [&](const ExPolygon &part) {
            return area(intersection_ex(part, lower)) <= tiny_area_threshold();
        }), clipped.end());
    return to_polygons(std::move(clipped));
}

static Polygons tip_footprint(const LineInformations &tips, coord_t radius)
{
    size_t count = 0;
    for (const LineInformation &line : tips)
        count += line.size();
    if (count == 0)
        return {};
    const Polygon outline = make_circle(radius, SUPPORT_TREE_CIRCLE_RESOLUTION);
    Polygons footprint;
    footprint.reserve(count);
    for (const LineInformation &line : tips)
        for (const auto &tip : line) {
            Points &points = footprint.emplace_back().points;
            points.reserve(outline.size());
            for (const Point &point : outline.points)
                points.emplace_back(point + tip.first);
        }
    return union_(footprint);
}

// Called by generate_initial_areas(), used in parallel by multiple layers.
// Produce
// 1) Maximum num_support_roof_layers roof (top interface & contact) layers.
// 2) Tree tips supporting either the roof layers or the object itself.
// num_support_roof_layers should always be respected:
// If the requested roof/contact stack cannot be generated directly, the affected tree tips
// carry explicit pending roof recovery metadata so the sliced branch geometry can later be
// promoted back to top contacts / interfaces at the correct contact depth.
void sample_overhang_area(
    // Area to support
    Polygons                           &&overhang_area,
    // If true, then the overhang_area is likely large and wide, thus it is worth to try
    // to cover it with continuous interfaces supported by zig-zag patterned tree tips.
    const bool                           large_horizontal_roof,
    // Index of the top suport layer generated by this function.
    const size_t                         layer_idx,
    // Maximum number of roof (contact, interface) layers between the overhang and tree tips to be generated.
    const size_t                         num_support_roof_layers,
    //
    const coord_t                        connect_length,
    // Configuration classes
    const TreeSupportMeshGroupSettings& mesh_group_settings,
    // Configuration
    RichInterfacePlacer& interface_placer,
    // Output
    RichInterfacePlacer::Placement& placement,
    const Polygons *interface_envelope = nullptr)
{
    // Assumption is that roof will support roof further up to avoid a lot of unnecessary branches. Each layer down it is checked whether the roof area
    // is still large enough to be a roof and aborted as soon as it is not. This part was already reworked a few times, and there could be an argument
    // made to change it again if there are actual issues encountered regarding supporting roofs.
    // Main problem is that some patterns change each layer, so just calculating points and checking if they are still valid an layer below is not useful,
    // as the pattern may be different one layer below. Same with calculating which points are now no longer being generated as result from
    // a decreasing roof, as there is no guarantee that a line will be above these points. Implementing a separate roof support behavior
    // for each pattern harms maintainability as it very well could be >100 LOC
    auto generate_roof_lines = [&interface_placer, &mesh_group_settings](const Polygons &area, LayerIndex layer_idx) -> Polylines {
        return generate_support_infill_lines(area, interface_placer.support_parameters, true, layer_idx, mesh_group_settings.support_roof_line_distance);
    };

    LineInformations        overhang_lines;
    std::vector<Polygons>     added_roofs;
    // Track how many top contact / interface layers were already generated.
    size_t                  dtt_roof             = 0;
    size_t                  layer_generation_dtt = 0;

    if (large_horizontal_roof) {
        assert(num_support_roof_layers > 0);
        // Sometimes roofs could be empty as the pattern does not generate lines if the area is narrow enough (i am looking at you, concentric infill).
        // To catch these cases the added roofs are saved to be evaluated later.
        added_roofs.resize(num_support_roof_layers);
        Polygons                last_overhang = overhang_area;
        for (dtt_roof = 0; dtt_roof < num_support_roof_layers && layer_idx - dtt_roof >= 1; ++ dtt_roof) {
            // here the roof is handled. If roof can not be added the branches will try to not move instead
            Polygons overhang_area_next = diff(overhang_area, interface_placer.roof_forbidden(layer_idx - dtt_roof - 1));
            if (area(overhang_area_next) < mesh_group_settings.minimum_roof_area) {
                // Next layer down the roof area would be to small so we have to insert our roof support here.
                if (dtt_roof > 0) {
                    size_t dtt_before = dtt_roof - 1;
                    // Produce support head points supporting an interface layer: First produce the interface lines, then sample them.
                    overhang_lines = split_lines(
                        convert_lines_to_internal(interface_placer.volumes, interface_placer.config,
                            ensure_maximum_distance_polyline(generate_roof_lines(last_overhang, layer_idx - dtt_before), connect_length, 1), layer_idx - dtt_before),
                        [&interface_placer, layer_idx, dtt_before](const std::pair<Point, LineStatus> &p)
                            { return evaluate_point_for_next_layer_function(interface_placer.volumes, interface_placer.config, layer_idx - dtt_before, p); })
                        .first;
                }
                break;
            }
            added_roofs[dtt_roof] = overhang_area;
            last_overhang   = std::move(overhang_area);
            overhang_area = std::move(overhang_area_next);
        }

        layer_generation_dtt = std::max(dtt_roof, size_t(1)) - 1; // 1 inside max and -1 outside to avoid underflow. layer_generation_dtt=dtt_roof-1 if dtt_roof!=0;
        // if the roof should be valid, check that the area does generate lines. This is NOT guaranteed.
        if (overhang_lines.empty() && dtt_roof != 0 && generate_roof_lines(overhang_area, layer_idx - layer_generation_dtt).empty())
            for (size_t idx = 0; idx < dtt_roof; idx++) {
                // check for every roof area that it has resulting lines. Remember idx 1 means the 2. layer of roof => higher idx == lower layer
                if (generate_roof_lines(added_roofs[idx], layer_idx - idx).empty()) {
                    dtt_roof = idx;
                    layer_generation_dtt = std::max(dtt_roof, size_t(1)) - 1;
                    break;
                }
            }
        added_roofs.erase(added_roofs.begin() + dtt_roof, added_roofs.end());
    }

    if (overhang_lines.empty()) {
        // support_line_width to form a line here as otherwise most will be unsupported. Technically this violates branch distance, but not only is this the only reasonable choice,
        // but it ensures consistant behaviour as some infill patterns generate each line segment as its own polyline part causing a similar line forming behaviour.
        // This is not doen when a roof is above as the roof will support the model and the trees only need to support the roof
        bool supports_roof = dtt_roof > 0;
        bool continuous_tips = !supports_roof && large_horizontal_roof;
        Polylines polylines = ensure_maximum_distance_polyline(
            generate_support_infill_lines(overhang_area, interface_placer.support_parameters, supports_roof, layer_idx - layer_generation_dtt,
                supports_roof ? mesh_group_settings.support_roof_line_distance : mesh_group_settings.support_tree_branch_distance),
            continuous_tips ? interface_placer.config.min_radius / 2 : connect_length, 1);
        size_t point_count = 0;
        for (const Polyline &poly : polylines)
            point_count += poly.size();
        const size_t min_support_points = std::max(coord_t(1), std::min(coord_t(3), coord_t(total_length(overhang_area) / connect_length)));
        if (point_count <= min_support_points) {
            // add the outer wall (of the overhang) to ensure it is correct supported instead. Try placing the support points in a way that they fully support the outer wall, instead of just the with half of the support line width.
            // I assume that even small overhangs are over one line width wide, so lets try to place the support points in a way that the full support area generated from them
            // will support the overhang (if this is not done it may only be half). This WILL NOT be the case when supporting an angle of about < 60 degrees so there is a fallback,
            // as some support is better than none.
            Polygons reduced_overhang_area = offset(union_ex(overhang_area), -interface_placer.config.support_line_width / 2.2, jtMiter, 1.2);
            polylines = ensure_maximum_distance_polyline(
                to_polylines(
                    ! reduced_overhang_area.empty() &&
                        area(offset(diff_ex(overhang_area, reduced_overhang_area), std::max(interface_placer.config.support_line_width, connect_length), jtMiter, 1.2)) < sqr(scaled<double>(0.001)) ?
                    reduced_overhang_area :
                    overhang_area),
                connect_length, min_support_points);
        }
        overhang_lines = convert_lines_to_internal(interface_placer.volumes, interface_placer.config, polylines, layer_idx - dtt_roof);
    }

    if (!added_roofs.empty()) {
        if (interface_envelope && !interface_envelope->empty()) {
            const float advance = 0.5f * interface_placer.config.support_roof_line_width;
            const size_t depth = added_roofs.size();
            const Polygons tip_area = depth == 1 ? tip_footprint(overhang_lines, interface_placer.config.min_radius) : Polygons{};
            for (size_t count = depth; count > 0; --count) {
                const size_t idx = count - 1;
                if (count == depth && tip_area.empty())
                    continue;
                const Polygons &lower = count == depth ? tip_area : added_roofs[count];
                Polygons extension = project_supported_interface(*interface_envelope, lower,
                    layer_idx - idx, count == depth ? 0.f : advance, interface_placer);
                if (!extension.empty()) {
                    append(added_roofs[idx], std::move(extension));
                    added_roofs[idx] = union_(added_roofs[idx]);
                }
            }
        }
        placement.append_roofs(std::move(added_roofs), layer_idx);
    }

    assert(dtt_roof <= layer_idx);
    if (dtt_roof >= layer_idx && large_horizontal_roof)
        // Reached buildplate when generating contact, interface and base interface layers.
        placement.roofs.push_back({ std::move(overhang_area), 0, std::min(dtt_roof, interface_placer.support_parameters.num_top_interface_layers) });
    else {
        // normal trees have to be generated
        const bool roof_enabled = num_support_roof_layers > 0;
        interface_placer.add_points_along_lines(
            placement,
            // Sample along these lines
            overhang_lines,
            // First layer index to insert the tree tips or interfaces.
            layer_idx - dtt_roof,
            // Remaining roof tip layers.
            interface_placer.force_tip_to_roof ? num_support_roof_layers - dtt_roof : 0,
            // Supports roof already? How many roof layers were already produced above these tips?
            dtt_roof,
            // Don't move until the following distance to top is reached.
            roof_enabled ? num_support_roof_layers - dtt_roof : 0);
    }
}

// A thin roof can fit in an opening above a full-sized tree tip. Plan the
// stack against the surface clearance and place the tip at its bottom.
struct RoofAboveTips
{
    std::vector<Polygons> layers;
    LineInformations tips;

    void place(RichInterfacePlacer &placer, RichInterfacePlacer::Placement &placement, size_t top_layer) &&
    {
        const size_t depth = layers.size();
        placement.append_roofs(std::move(layers), top_layer);
        if (!tips.empty())
            placer.add_points_along_lines(placement, std::move(tips), top_layer - depth, 0, depth, 0);
    }
};

enum class RoofLayout { LowerTips, SteppedContactEnvelope };

static std::optional<RoofAboveTips> plan_roof_above_tips(
    const Polygons &envelope, size_t layer_idx, coord_t connect_length,
    const TreeSupportMeshGroupSettings &settings, RichInterfacePlacer &placer,
    RoofLayout layout = RoofLayout::LowerTips)
{
    const TreeSupportSettings &config = placer.config;
    const bool stepped_contact = layout == RoofLayout::SteppedContactEnvelope;
    const bool reaches_bed = stepped_contact && layer_idx <= settings.support_roof_layers;
    const size_t depth = reaches_bed ? layer_idx + 1 : settings.support_roof_layers;
    assert(depth > 0 && (reaches_bed || layer_idx > depth));
    const float advance = 0.5f * config.support_roof_line_width;
    // The stack can follow a slope half a bead per layer. Reserve this
    // reach below its contact envelope before choosing the tree tips.
    std::vector<Polygons> stack_envelopes;
    if (stepped_contact) {
        stack_envelopes.reserve(depth);
        stack_envelopes.push_back(envelope);
        for (size_t dtt = 1; dtt < depth; ++dtt)
            stack_envelopes.emplace_back(offset(envelope, dtt * advance, jtRound));
    }
    const Polygons &anchor_domain = stepped_contact ? stack_envelopes.back() : envelope;
    LineInformations tips;
    Polygons bearing;
    if (reaches_bed) {
        bearing = diff_clipped(intersection(anchor_domain, placer.volumes.m_bed_area),
            placer.interface_collision(0));
    } else {
        const LayerIndex tip_layer = layer_idx - depth;
        const Polygons candidate_centers = stepped_contact && config.min_radius > advance ?
            offset(anchor_domain, config.min_radius - advance, jtRound) : anchor_domain;
        const Polygons tip_centers = diff_clipped(candidate_centers, placer.volumes.getCollision(config.min_radius, tip_layer, false));
        if (tip_centers.empty())
            return {};
        Polylines lines = generate_support_infill_lines(tip_centers, placer.support_parameters, true,
            tip_layer, settings.support_roof_line_distance);
        if (lines.empty())
            lines = to_polylines(tip_centers);
        // Neighboring footprints must share at least a full bead at the handoff.
        const coord_t tip_pitch = stepped_contact ? std::min(connect_length,
            std::max(config.min_radius, 2 * config.min_radius - config.support_roof_line_width)) :
            std::min(connect_length, config.min_radius);
        auto sample_tips = [&](const Polylines &paths) {
            return split_lines(convert_lines_to_internal(placer.volumes, config,
                ensure_maximum_distance_polyline(paths, tip_pitch, 1), tip_layer),
                [&](const std::pair<Point, LineStatus> &point) {
                    return evaluate_point_for_next_layer_function(placer.volumes, config, tip_layer, point);
                }).first;
        };
        tips = sample_tips(lines);
        bearing = tip_footprint(tips, config.min_radius);
        // Infill sampling can stop short of the ends of the anchor domain.
        const Polylines exposed_rim = diff_pl(offset(tip_centers, -scaled<float>(0.005), jtMiter, 1.2), bearing);
        if (!exposed_rim.empty()) {
            LineInformations rim_tips = sample_tips(exposed_rim);
            if (!rim_tips.empty()) {
                append(bearing, tip_footprint(rim_tips, config.min_radius));
                bearing = union_(bearing);
                append(tips, std::move(rim_tips));
            }
        }
    }
    if (bearing.empty())
        return {};

    std::vector<Polygons> roofs(depth);
    for (size_t n = depth; n > 0; --n) {
        const size_t dtt = n - 1;
        Polygons &roof = roofs[dtt];
        const Polygons &lower = n == depth ? bearing : roofs[n];
        const Polygons &layer_envelope = stepped_contact ? stack_envelopes[dtt] : envelope;
        roof = project_supported_interface(layer_envelope, lower, layer_idx - dtt, n == depth ? 0.f : advance, placer);
        if (settings.minimum_support_area > 0)
            remove_small(roof, settings.minimum_roof_area);
        if (roof.empty())
            return {};
    }

    return RoofAboveTips{std::move(roofs), std::move(tips)};
}

static Polygons place_model_contact(
    const ExPolygons &parts, const ExPolygons &model_slice, const Polygons &keepout, size_t layer_idx, coord_t connect_length,
    const TreeSupportMeshGroupSettings &settings, RichInterfacePlacer &placer, RichInterfacePlacer::Placement &placement, Polygons &planned,
    Polygons *planned_roof = nullptr)
{
    const TreeSupportSettings &config = placer.config;
    const float half_width = 0.5f * config.support_roof_line_width;
    ExPolygons contact = intersection_ex(parts, model_slice);
    if (planned_roof) {
        // Like the slim tree's enforcers, give the painted strip a printable
        // width before applying model clearance. Clipping the thin projection
        // first can leave isolated tips even when a roof fits beside the edge.
        const float reach = std::clamp(float(config.min_radius), half_width, 2.f * half_width);
        contact = offset_ex(contact, reach, jtRound);
    }
    const ExPolygons demand = diff_ex(contact, keepout);
    Polygons completed;
    bool fully_covered = !demand.empty();
    for (const ExPolygon &patch : demand) {
        const Polygons envelope = diff_clipped(offset(patch, config.support_roof_line_width, jtRound), keepout);
        auto stack = plan_roof_above_tips(envelope, layer_idx, connect_length, settings, placer, RoofLayout::SteppedContactEnvelope);
        if (!stack) {
            fully_covered = false;
            continue;
        }
        // Keep the portions that fit a continuous bead beside the model. An
        // obstructed end of one strip must not turn every strip into tip disks.
        const ExPolygons cores = offset_ex(union_ex(stack->layers.front()), -half_width);
        Polygons printable;
        for (const ExPolygon &core : cores) {
            const Point span = core.contour.bounding_box().size();
            if (std::max(span.x(), span.y()) >= config.support_roof_line_width)
                append(printable, offset(core, half_width, jtRound));
        }
        Polygons served = intersection(to_polygons(patch), printable);
        if (served.empty()) {
            fully_covered = false;
            continue;
        }
        fully_covered &= patch.area() - area(served) <= tiny_area_threshold();
        append(completed, offset(served, half_width, jtRound));
        append(planned, std::move(served));
        if (planned_roof)
            append(*planned_roof, stack->layers.front());
        std::move(*stack).place(placer, placement, layer_idx);
    }
    return fully_covered ? Polygons{} : diff(to_polygons(parts), completed);
}

/*!
 * \brief Creates the initial influence areas (that can later be propagated down) by placing them below the overhang.
 *
 * Generates Points where the Model should be supported and creates the areas where these points have to be placed.
 *
 * \param mesh[in] The mesh that is currently processed.
 * \param move_bounds[out] Storage for the influence areas.
 * \param storage[in] Background storage, required for adding roofs.
 */
static void generate_initial_areas(
    const PrintObject               &print_object,
    const TreeSupport               &tree_support,
    const TreeModelVolumes          &volumes,
    const TreeSupportSettings       &config,
    const std::vector<Polygons>     &overhangs,
    std::vector<SupportElements>    &move_bounds,
    InterfacePlacer                 &interface_placer,
    std::vector<Polygons>           &painted_contact_roofs,
    std::function<void()>            throw_on_cancel)
{
    using                           AvoidanceType = TreeModelVolumes::AvoidanceType;
    TreeSupportMeshGroupSettings    mesh_group_settings(print_object);

    // To ensure z_distance_top_layers are left empty between the overhang (zeroth empty layer), the support has to be added z_distance_top_layers+1 layers below
    const size_t z_distance_delta = config.z_distance_top_layers + 1;

    const bool min_xy_dist = config.xy_distance > config.xy_min_distance;

#if 0
    if (mesh.overhang_areas.size() <= z_distance_delta)
        return;
#endif

    const coord_t connect_length = (config.support_line_width * 100. / mesh_group_settings.support_tree_top_rate) + std::max(2. * config.min_radius - 1.0 * config.support_line_width, 0.0);
    // As r*r=x*x+y*y (circle equation): If a circle with center at (0,0) the top most point is at (0,r) as in y=r.
    // This calculates how far one has to move on the x-axis so that y=r-support_line_width/2.
    // In other words how far does one need to move on the x-axis to be support_line_width/2 away from the circle line.
    // As a circle is round this length is identical for every axis as long as the 90 degrees angle between both remains.
    const coord_t circle_length_to_half_linewidth_change = config.min_radius < config.support_line_width ?
        config.min_radius / 2 :
        scale_(sqrt(sqr(unscale<double>(config.min_radius)) - sqr(unscale<double>(config.min_radius - config.support_line_width / 2))));
    // Extra support offset to compensate for larger tip radiis. Also outset a bit more when z overwrites xy, because supporting something with a part of a support line is better than not supporting it at all.
    //FIXME Vojtech: This is not sufficient for support enforcers to work.
    //FIXME There is no account for the support overhang angle.
    //FIXME There is no account for the width of the collision regions.
    // Not reduced without min_xy_dist: the lag insertion below that made up for it is disabled.
    const coord_t extra_outset = std::max(coord_t(0), config.min_radius - config.support_line_width / 2) + config.support_line_width / 2
        //FIXME this is a heuristic value for support enforcers to work.
//        + 10 * config.support_line_width;
        ;
    const size_t  num_support_roof_layers = mesh_group_settings.support_roof_layers;
    const bool    roof_enabled        = num_support_roof_layers > 0;
    const bool    force_tip_to_roof   = roof_enabled && (interface_placer.support_parameters.zero_gap_interface_top || sqr<double>(config.min_radius) * M_PI > mesh_group_settings.minimum_roof_area);
    // cap for how much layer below the overhang a new support point may be added, as other than with regular support every new inserted point
    // may cause extra material and time cost.  Could also be an user setting or differently calculated. Idea is that if an overhang
    // does not turn valid in double the amount of layers a slope of support angle would take to travel xy_distance, nothing reasonable will come from it.
    // The 2*z_distance_delta is only a catch for when the support angle is very high.
    // Used only if not min_xy_dist.
    coord_t max_overhang_insert_lag = 0;
    if (config.z_distance_top_layers > 0) {
        max_overhang_insert_lag = 2 * config.z_distance_top_layers;

    //FIXME
        if (mesh_group_settings.support_angle > EPSILON && mesh_group_settings.support_angle < 0.5 * M_PI - EPSILON) {
            //FIXME mesh_group_settings.support_angle does not apply to enforcers and also it does not apply to automatic support angle (by half the external perimeter width).
            //used by max_overhang_insert_lag, only if not min_xy_dist.
            const auto max_overhang_speed  = coord_t(tan(mesh_group_settings.support_angle) * config.layer_height);
            max_overhang_insert_lag = std::max(max_overhang_insert_lag, round_up_divide(config.xy_distance, max_overhang_speed / 2));
        }
    }

    size_t                                          num_support_layers;
    int                                             raft_contact_layer_idx;
    // Layers with their overhang regions.
    std::vector<std::pair<size_t, const Polygons*>>  raw_overhangs;
    const SupportParameters &support_parameters = interface_placer.support_parameters;
    const SlicingParameters &slicing_parameters = interface_placer.slicing_parameters;
    const bool planar_contacts = roof_enabled && config.raft_layers.empty() && volumes.m_belt_floor.empty();
    const bool plan_slope_contacts = planar_contacts && is_auto(print_object.config().support_type.value) &&
        config.support_rests_on_model &&
        tree_support.m_vertical_enforcer_points.empty();
    const auto &painted_masks = tree_support.manual_contact_masks();
    const bool plan_painted_contacts = planar_contacts && std::any_of(painted_masks.begin(), painted_masks.end(),
        [](const ExPolygons &mask) { return !mask.empty(); });

    {
        const size_t num_raft_layers     = config.raft_layers.size();
        const bool first_contact_above_bed = (plan_slope_contacts || plan_painted_contacts) &&
            support_parameters.independent_top_contact_layer_height &&
            z_distance_delta < print_object.layer_count() &&
            print_object.get_layer(z_distance_delta)->bottom_z() - slicing_parameters.gap_support_object >=
                slicing_parameters.first_print_layer_height + slicing_parameters.min_layer_height - EPSILON;
        const size_t first_support_layer = first_contact_above_bed ? 0 :
            std::max(int(num_raft_layers) - int(z_distance_delta), 1);
        num_support_layers  = size_t(std::max(0, int(print_object.layer_count()) + int(num_raft_layers) - int(z_distance_delta)));
        raft_contact_layer_idx = generate_raft_contact(print_object, config, interface_placer);
        // Enumerate layers for which the support tips may be generated from overhangs above.
        raw_overhangs.reserve(num_support_layers);
        for (size_t layer_idx = first_support_layer; layer_idx < num_support_layers; ++ layer_idx)
            if (const size_t overhang_idx = layer_idx + z_distance_delta; ! overhangs[overhang_idx].empty())
                raw_overhangs.push_back({ layer_idx, &overhangs[overhang_idx] });
    }

    RichInterfacePlacer rich_interface_placer{ interface_placer, volumes, print_object,
        force_tip_to_roof, num_support_layers, move_bounds };
    const double contact_width = support_parameters.support_material_interface_flow.width();
    const double contact_span = contact_width + (support_parameters.top_contact_fill_pattern == ipConcentric ?
        support_parameters.top_contact_spacing : 0.0);
    const float contact_inset = scaled<float>(0.5 * contact_span);
    std::vector<Polygons> slope_contact_demands((plan_slope_contacts || plan_painted_contacts) ? num_support_layers : 0);
    painted_contact_roofs.resize(plan_painted_contacts ? num_support_layers : 0);
    std::vector<RichInterfacePlacer::Placement> placements(raw_overhangs.size());

    tbb::parallel_for(tbb::blocked_range<size_t>(0, raw_overhangs.size()),
        [&print_object, &volumes, &config, &raw_overhangs, &mesh_group_settings, z_distance_delta, contact_inset,
         min_xy_dist, roof_enabled, num_support_roof_layers, extra_outset, circle_length_to_half_linewidth_change, connect_length,
         plan_slope_contacts, plan_painted_contacts, &support_parameters, &painted_masks, &tree_support,
         &slope_contact_demands, &painted_contact_roofs, &placements,
         &rich_interface_placer, &throw_on_cancel](const tbb::blocked_range<size_t> &range) {
        for (size_t raw_overhang_idx = range.begin(); raw_overhang_idx < range.end(); ++ raw_overhang_idx) {
            size_t           layer_idx    = raw_overhangs[raw_overhang_idx].first;
            const Polygons  *overhang = raw_overhangs[raw_overhang_idx].second;
            auto &placement = placements[raw_overhang_idx];
            Polygons unfinished_paint;
            Polygons remaining;
            if (plan_slope_contacts || plan_painted_contacts) {
                const size_t model_idx = layer_idx + z_distance_delta;
                const Layer &model_layer = *print_object.get_layer(model_idx);
                const ExPolygons &painted = painted_masks[model_idx];
                Polygons &planned = slope_contact_demands[layer_idx];
                if (plan_painted_contacts && !painted.empty()) {
                    // Plan each painted patch before the enlarged enforcer
                    // regions are used to sample the remaining branches.
                    // The widened strip can contain infill as well as a wall.
                    const Polygons keepout = rich_interface_placer.model_contact_collision(layer_idx, model_idx, false);
                    Polygons &roofs = painted_contact_roofs[layer_idx];
                    place_model_contact(painted, model_layer.lslices, keepout, layer_idx,
                        connect_length, mesh_group_settings, rich_interface_placer, placement, planned, &roofs);
                    if (!roofs.empty()) {
                        unfinished_paint = diff_clipped(*overhang, roofs);
                        overhang = &unfinished_paint;
                    }
                }
                if (plan_slope_contacts && !overhang->empty()) {
                    ExPolygons painted_and_detected;
                    if (!painted.empty()) {
                        // The enlarged enforcer contours guide tip placement.
                        // Printed roofs use the model and the painted surface.
                        Polygons contact_regions = to_polygons(painted);
                        for (const ExPolygon &part : model_layer.loverhangs)
                            if (tree_support.overhang_types.at(&part) != TreeSupport::Enforced)
                                append(contact_regions, to_polygons(part));
                        painted_and_detected = intersection_ex(model_layer.lslices, contact_regions);
                    }
                    const ExPolygons &model_slice = painted.empty() ? model_layer.lslices : painted_and_detected;
                    const Polygons keepout = rich_interface_placer.model_contact_collision(layer_idx, model_idx,
                        organic_bed_contact_has_wall_clearance(support_parameters, layer_idx));
                    for (ExPolygon &part : union_ex(*overhang)) {
                        if (part.area() >= sqr<double>(config.support_roof_line_width) / 2)
                            append(remaining, place_model_contact({part}, model_slice, keepout, layer_idx,
                                connect_length, mesh_group_settings, rich_interface_placer, placement, planned));
                        else
                            append(remaining, to_polygons(std::move(part)));
                    }
                    if (!planned.empty())
                        overhang = &remaining;
                }
            }
            const Polygons &overhang_raw = *overhang;
            if (layer_idx == 0 || overhang_raw.empty())
                continue;

            const Polygons &relevant_forbidden = rich_interface_placer.roof_forbidden(layer_idx);

            // every overhang has saved if a roof should be generated for it. This can NOT be done in the for loop as an area may NOT have a roof
            // even if it is larger than the minimum_roof_area when it is only larger because of the support horizontal expansion and
            // it would not have a roof if the overhang is offset by support roof horizontal expansion instead. (At least this is the current behavior of the regular support)
            Polygons overhang_regular;
            {
                // When support_offset = 0 safe_offset_inc will only be the difference between overhang_raw and relevant_forbidden, that has to be calculated anyway.
                overhang_regular = safe_offset_inc(overhang_raw, mesh_group_settings.support_offset, relevant_forbidden, config.min_radius * 1.75 + config.xy_min_distance, 0, 1);
                //check_self_intersections(overhang_regular, "overhang_regular1");

                // offset ensures that areas that could be supported by a part of a support line, are not considered unsupported overhang
                Polygons remaining_overhang = intersection(
                    diff(mesh_group_settings.support_offset == 0 ?
                            overhang_raw :
                            offset(union_ex(overhang_raw), mesh_group_settings.support_offset, jtMiter, 1.2),
                         offset(union_ex(overhang_regular), config.support_line_width * 0.5, jtMiter, 1.2)),
                    relevant_forbidden);

                // Offset the area to compensate for large tip radiis. Offset happens in multiple steps to ensure the tip is as close to the original overhang as possible.
                //+config.support_line_width / 80  to avoid calculating very small (useless) offsets because of rounding errors.
                //FIXME likely a better approach would be to find correspondences between the full overhang and the trimmed overhang
                // and if there is no correspondence, project the missing points to the clipping curve.
                for (coord_t extra_total_offset_acc = 0; ! remaining_overhang.empty() && extra_total_offset_acc + config.support_line_width / 8 < extra_outset; ) {
                    const coord_t offset_current_step = std::min(
                        extra_total_offset_acc + 2 * config.support_line_width > config.min_radius ?
                            config.support_line_width / 8 :
                            circle_length_to_half_linewidth_change,
                        extra_outset - extra_total_offset_acc);
                    extra_total_offset_acc += offset_current_step;
                    const Polygons &raw_collision = volumes.getCollision(0, layer_idx, true);
                    const coord_t   offset_step   = config.xy_min_distance + config.support_line_width;
                    // Reducing the remaining overhang by the areas already supported.
                    //FIXME 1.5 * extra_total_offset_acc seems to be too much, it may remove some remaining overhang without being supported at all.
                    remaining_overhang = diff(remaining_overhang, safe_offset_inc(overhang_regular, 1.5 * extra_total_offset_acc, raw_collision, offset_step, 0, 1));
                    // Extending the overhangs by the inflated remaining overhangs.
                    overhang_regular   = union_(overhang_regular, diff(safe_offset_inc(remaining_overhang, extra_total_offset_acc, raw_collision, offset_step, 0, 1), relevant_forbidden));
                    //check_self_intersections(overhang_regular, "overhang_regular2");
                }
#if 0
                // If the xy distance overrides the z distance, some support needs to be inserted further down.
                //=> Analyze which support points do not fit on this layer and check if they will fit a few layers down (while adding them an infinite amount of layers down would technically be closer the setting description, it would not produce reasonable results. )
                if (! min_xy_dist) {
                    LineInformations overhang_lines;
                    {
                        //Vojtech: Generate support heads at support_tree_branch_distance spacing by producing a zig-zag infill at support_tree_branch_distance spacing,
                        // which is then resmapled
                        // support_line_width to form a line here as otherwise most will be unsupported. Technically this violates branch distance,
                        // mbut not only is this the only reasonable choice, but it ensures consistent behavior as some infill patterns generate
                        // each line segment as its own polyline part causing a similar line forming behavior. Also it is assumed that
                        // the area that is valid a layer below is to small for support roof.
                        Polylines polylines = ensure_maximum_distance_polyline(
                            generate_support_infill_lines(remaining_overhang, support_params, false, layer_idx, mesh_group_settings.support_tree_branch_distance),
                            config.min_radius, 1);
                        if (polylines.size() <= 3)
                            // add the outer wall to ensure it is correct supported instead
                            polylines = ensure_maximum_distance_polyline(to_polylines(remaining_overhang), connect_length, 3);
                        for (const auto &line : polylines) {
                            LineInformation res_line;
                            for (Point p : line)
                                res_line.emplace_back(p, LineStatus::INVALID);
                            overhang_lines.emplace_back(res_line);
                        }
                        validate_range(overhang_lines);
                    }
                    for (size_t lag_ctr = 1; lag_ctr <= max_overhang_insert_lag && !overhang_lines.empty() && layer_idx - coord_t(lag_ctr) >= 1; lag_ctr++) {
                        // get least restricted avoidance for layer_idx-lag_ctr
                        const Polygons &relevant_forbidden_below = config.support_rests_on_model ?
                            volumes.getCollision(config.getRadius(0), layer_idx - lag_ctr, min_xy_dist) :
                            volumes.getAvoidance(config.getRadius(0), layer_idx - lag_ctr, AvoidanceType::Fast, false, min_xy_dist);
                        // it is not required to offset the forbidden area here as the points wont change: If points here are not inside the forbidden area neither will they be later when placing these points, as these are the same points.
                        auto evaluatePoint = [&](std::pair<Point, LineStatus> p) { return contains(relevant_forbidden_below, p.first); };

                        std::pair<LineInformations, LineInformations> split = split_lines(overhang_lines, evaluatePoint); // keep all lines that are invalid
                        overhang_lines = split.first;
                        // Set all now valid lines to their correct LineStatus. Easiest way is to just discard Avoidance information for each point and evaluate them again.
                        LineInformations fresh_valid_points = convert_lines_to_internal(volumes, config, convert_internal_to_lines(split.second), layer_idx - lag_ctr);
                        validate_range(fresh_valid_points);

                        rich_interface_placer.add_points_along_lines(placement, fresh_valid_points, (force_tip_to_roof && lag_ctr <= num_support_roof_layers) ? num_support_roof_layers : 0, layer_idx - lag_ctr, false, roof_enabled ? num_support_roof_layers : 0);
                    }
                }
#endif
            }

            throw_on_cancel();

            if (roof_enabled) {
                // Try to support the overhangs by dense interfaces for num_support_roof_layers, cover the bottom most interface with tree tips.
                static constexpr const coord_t support_roof_offset = 0;
                Polygons overhang_roofs = safe_offset_inc(overhang_raw, support_roof_offset, relevant_forbidden, config.min_radius * 2 + config.xy_min_distance, 0, 1);
                if (mesh_group_settings.minimum_support_area > 0)
                    remove_small(overhang_roofs, mesh_group_settings.minimum_roof_area);
                overhang_regular = diff(overhang_regular, overhang_roofs, ApplySafetyOffset::Yes);
                //check_self_intersections(overhang_regular, "overhang_regular3");
                Polygons interface_envelope;
                if (!overhang_roofs.empty() && config.support_rests_on_model)
                    for (const ExPolygon &part : union_ex(overhang_raw))
                        append(interface_envelope, to_polygons(TreeSupportInternal::overhang_interface_envelope(part, config.xy_distance)));
                for (ExPolygon &roof_part : union_ex(overhang_roofs)) {
                    sample_overhang_area(to_polygons(std::move(roof_part)), true, layer_idx, num_support_roof_layers, connect_length,
                        mesh_group_settings, rich_interface_placer, placement, &interface_envelope);
                    throw_on_cancel();
                }
                if (layer_idx > num_support_roof_layers &&
                    area(overhang_raw) > area(overhang_roofs) + tiny_area_threshold()) {
                    // Expanded enforcer and sharp-tail outlines can extend beyond the actual contact surface.
                    const size_t model_layer = layer_idx + z_distance_delta - config.raft_layers.size();
                    const ExPolygons &model_slice = print_object.get_layer(model_layer)->lslices;
                    ExPolygons printable_roofs = diff_ex(intersection_ex(overhang_raw, model_slice),
                        rich_interface_placer.interface_collision(layer_idx));
                    Polygons lower_tip_roofs;
                    for (ExPolygon &part : printable_roofs) {
                        if ((mesh_group_settings.minimum_support_area > 0 &&
                             part.area() < mesh_group_settings.minimum_roof_area) ||
                            offset(part, -contact_inset).empty() ||
                            !intersection_ex(part, overhang_roofs).empty())
                            continue;
                        // A full-sized tip may already be able to reach this roof from the side.
                        if (!diff(offset(part, config.min_radius, jtRound),
                            volumes.getCollision(config.min_radius, layer_idx, false)).empty())
                            continue;
                        const Polygons envelope = config.support_rests_on_model ?
                            to_polygons(TreeSupportInternal::overhang_interface_envelope(part, config.xy_distance)) :
                            to_polygons(part);
                        if (auto roof = plan_roof_above_tips(envelope, layer_idx, connect_length,
                                mesh_group_settings, rich_interface_placer)) {
                            append(lower_tip_roofs, roof->layers.front());
                            std::move(*roof).place(rich_interface_placer, placement, layer_idx);
                        }
                        throw_on_cancel();
                    }
                    if (!lower_tip_roofs.empty())
                        overhang_regular = diff(overhang_regular, lower_tip_roofs, ApplySafetyOffset::Yes);
                }
            }
            // Either the roof is not enabled, then these are all the overhangs to be supported,
            // or roof is enabled and these are the thin overhangs at object slopes (not horizontal overhangs).
            if (mesh_group_settings.minimum_support_area > 0)
                remove_small(overhang_regular, mesh_group_settings.minimum_support_area);

            for (ExPolygon &support_part : union_ex(overhang_regular)) {
                sample_overhang_area(to_polygons(std::move(support_part)),
                    false, layer_idx, num_support_roof_layers, connect_length,
                    mesh_group_settings, rich_interface_placer, placement);
                throw_on_cancel();
            }
        }
    });

    for (RichInterfacePlacer::Placement &placement : placements)
        rich_interface_placer.commit(std::move(placement));
    const PrintObjectConfig &object_config = print_object.config();
    if (plan_slope_contacts && !object_config.support_critical_regions_only.value &&
        !(object_config.bridge_no_support.value && object_config.max_bridge_length.value > 0)) {
        // Continue neighboring strips through a missed plane where the actual
        // model face matches. Read the original plans so a new strip cannot
        // propagate through several planes with no detected support.
        std::vector<Polygons> continuations(slope_contact_demands.size());
        std::optional<std::vector<Polygons>> painted_blockers;
        const coord_t reach = config.support_roof_line_width;
        for (size_t i = 1; i + 1 < slope_contact_demands.size(); ++i) {
            const Polygons &below = slope_contact_demands[i - 1];
            const Polygons &above = slope_contact_demands[i + 1];
            const size_t model_idx = i + z_distance_delta;
            if (below.empty() || above.empty() || overhangs[model_idx].empty())
                continue;
            const Polygons overlap = intersection(offset(below, reach, jtRound), offset(above, reach, jtRound));
            const Polygons missing = diff_clipped(overlap, offset(slope_contact_demands[i], reach, jtRound));
            if (missing.empty())
                continue;
            const Layer &model = *print_object.get_layer(model_idx);
            Polygons keepout = rich_interface_placer.model_contact_collision(i, model_idx,
                organic_bed_contact_has_wall_clearance(support_parameters, i));
            const auto &blockers = volumes.support_blockers();
            if (model_idx < blockers.size())
                append(keepout, blockers[model_idx]);
            if (!painted_blockers) {
                painted_blockers.emplace();
                print_object.project_and_append_custom_facets(false, EnforcerBlockerType::BLOCKER, *painted_blockers);
            }
            if (model_idx < painted_blockers->size())
                append(keepout, (*painted_blockers)[model_idx]);
            RichInterfacePlacer::Placement continuation;
            for (const ExPolygon &patch : diff_ex(intersection_ex(missing, model.lslices), keepout))
                place_model_contact({patch}, model.lslices, keepout, i, connect_length,
                    mesh_group_settings, rich_interface_placer, continuation, continuations[i]);
            rich_interface_placer.commit(std::move(continuation));
            throw_on_cancel();
        }
        for (size_t i = 0; i < continuations.size(); ++i)
            append(slope_contact_demands[i], std::move(continuations[i]));
    }

    SupportGeneratorLayersPtr &top_contacts = interface_placer.top_contacts_mutable();
    for (size_t i = 0; i < slope_contact_demands.size(); ++i)
        if (!slope_contact_demands[i].empty()) {
            assert(top_contacts[i] != nullptr);
            top_contacts[i]->overhang_polygons = std::make_unique<Polygons>(std::move(slope_contact_demands[i]));
        }

    finalize_raft_contact(print_object, raft_contact_layer_idx, interface_placer.top_contacts_mutable(), move_bounds);
}

static unsigned int move_inside(const Polygons &polygons, Point &from, int distance = 0, int64_t maxDist2 = std::numeric_limits<int64_t>::max())
{
    Point  ret = from;
    double bestDist2 = std::numeric_limits<double>::max();
    auto   bestPoly = static_cast<unsigned int>(-1);
    bool   is_already_on_correct_side_of_boundary = false; // whether [from] is already on the right side of the boundary
    for (unsigned int poly_idx = 0; poly_idx < polygons.size(); ++ poly_idx) {
        const Polygon &poly = polygons[poly_idx];
        if (poly.size() < 2)
            continue;
        Point p0 = poly[poly.size() - 2];
        Point p1 = poly.back();
        // because we compare with vSize2 here (no division by zero), we also need to compare by vSize2 inside the loop
        // to avoid integer rounding edge cases
        bool projected_p_beyond_prev_segment = (p1 - p0).cast<int64_t>().dot((from - p0).cast<int64_t>()) >= (p1 - p0).cast<int64_t>().squaredNorm();
        for (const Point& p2 : poly) {
            // X = A + Normal(B-A) * (((B-A) dot (P-A)) / VSize(B-A));
            //   = A +       (B-A) *  ((B-A) dot (P-A)) / VSize2(B-A);
            // X = P projected on AB
            const Point& a = p1;
            const Point& b = p2;
            const Point& p = from;
            Vec2i64 ab = (b - a).cast<int64_t>();
            Vec2i64 ap = (p - a).cast<int64_t>();
            int64_t ab_length2 = ab.squaredNorm();
            if (ab_length2 <= 0) { //A = B, i.e. the input polygon had two adjacent points on top of each other.
                p1 = p2; //Skip only one of the points.
                continue;
            }
            int64_t dot_prod = ab.dot(ap);
            if (dot_prod <= 0) { // x is projected to before ab
                if (projected_p_beyond_prev_segment) {
                    //  case which looks like:   > .
                    projected_p_beyond_prev_segment = false;
                    Point& x = p1;

                    auto dist2 = (x - p).cast<int64_t>().squaredNorm();
                    if (dist2 < bestDist2) {
                        bestDist2 = dist2;
                        bestPoly = poly_idx;
                        if (distance == 0)
                            ret = x;
                        else {
                            Vec2d  abd   = ab.cast<double>();
                            Vec2d  p1p2  = (p1 - p0).cast<double>();
                            double lab   = abd.norm();
                            double lp1p2 = p1p2.norm();
                            // inward direction irrespective of sign of [distance]
                            Vec2d inward_dir = perp(abd * (scaled<double>(10.0) / lab) + p1p2 * (scaled<double>(10.0) / lp1p2));
                            // MM2INT(10.0) to retain precision for the eventual normalization
                            ret = x + (inward_dir * (distance / inward_dir.norm())).cast<coord_t>();
                            is_already_on_correct_side_of_boundary = inward_dir.dot((p - x).cast<double>()) * distance >= 0;
                        }
                    }
                } else {
                    projected_p_beyond_prev_segment = false;
                    p0 = p1;
                    p1 = p2;
                    continue;
                }
            } else if (dot_prod >= ab_length2) {
                // x is projected to beyond ab
                projected_p_beyond_prev_segment = true;
                p0 = p1;
                p1 = p2;
                continue;
            } else {
                // x is projected to a point properly on the line segment (not onto a vertex). The case which looks like | .
                projected_p_beyond_prev_segment = false;
                Point x = a + (ab.cast<double>() * (double(dot_prod) / double(ab_length2))).cast<coord_t>();
                auto dist2 = (p - x).cast<int64_t>().squaredNorm();
                if (dist2 < bestDist2) {
                    bestDist2 = dist2;
                    bestPoly = poly_idx;
                    if (distance == 0)
                        ret = x;
                    else {
                        Vec2d abd = ab.cast<double>();
                        Vec2d inward_dir = perp(abd * (distance / abd.norm())); // inward or outward depending on the sign of [distance]
                        ret = x + inward_dir.cast<coord_t>();
                        is_already_on_correct_side_of_boundary = inward_dir.dot((p - x).cast<double>()) >= 0;
                    }
                }
            }
            p0 = p1;
            p1 = p2;
        }
    }
    // when the best point is already inside and we're moving inside, or when the best point is already outside and we're moving outside
    if (is_already_on_correct_side_of_boundary) {
        if (bestDist2 < distance * distance)
            from = ret;
        else {
            // from = from; // original point stays unaltered. It is already inside by enough distance
        }
        return bestPoly;
    } else if (bestDist2 < maxDist2) {
        from = ret;
        return bestPoly;
    }
    return -1;
}

static Point move_inside_if_outside(const Polygons &polygons, Point from, int distance = 0, int64_t maxDist2 = std::numeric_limits<int64_t>::max())
{
    if (! contains(polygons, from))
        move_inside(polygons, from);
    return from;
}

/*!
 * \brief Checks if an influence area contains a valid subsection and returns the corresponding metadata and the new Influence area.
 *
 * Calculates an influence areas of the layer below, based on the influence area of one element on the current layer.
 * Increases every influence area by maximum_move_distance_slow. If this is not enough, as in we would change our gracious or to_buildplate status the influence areas are instead increased by maximum_move_distance_slow.
 * Also ensures that increasing the radius of a branch, does not cause it to change its status (like to_buildplate ). If this were the case, the radius is not increased instead.
 *
 * Warning: The used format inside this is different as the SupportElement does not have a valid area member. Instead this area is saved as value of the dictionary. This was done to avoid not needed heap allocations.
 *
 * \param settings[in] Which settings have to be used to check validity.
 * \param layer_idx[in] Number of the current layer.
 * \param parent[in] The metadata of the parents influence area.
 * \param relevant_offset[in] The maximal possible influence area. No guarantee regarding validity with current layer collision required, as it is ensured in-function!
 * \param to_bp_data[out] The part of the Influence area that can reach the buildplate.
 * \param to_model_data[out] The part of the Influence area that do not have to reach the buildplate. This has overlap with new_layer_data.
 * \param increased[out]  Area than can reach all further up support points. No assurance is made that the buildplate or the model can be reached in accordance to the user-supplied settings.
 * \param overspeed[in] How much should the already offset area be offset again. Usually this is 0.
 * \param mergelayer[in] Will the merge method be called on this layer. This information is required as some calculation can be avoided if they are not required for merging.
 * \return A valid support element for the next layer regarding the calculated influence areas. Empty if no influence are can be created using the supplied influence area and settings.
 */
[[nodiscard]] static std::optional<SupportElementState> increase_single_area(
    const TreeModelVolumes      &volumes,
    const TreeSupportSettings   &config,
    const AreaIncreaseSettings  &settings,
    const LayerIndex             layer_idx,
    const SupportElement        &parent,
    const Polygons              &relevant_offset,
    Polygons                    &to_bp_data,
    Polygons                    &to_model_data,
    Polygons                    &increased,
    const coord_t                overspeed,
    const bool                   mergelayer)
{
    SupportElementState current_elem{ SupportElementState::propagate_down(parent.state) };
    Polygons check_layer_data;
    if (settings.increase_radius)
        current_elem.effective_radius_height += 1;
    coord_t radius = support_element_collision_radius(config, current_elem);

    const auto _tiny_area_threshold = tiny_area_threshold();
    if (settings.move) {
        increased = relevant_offset;
        if (overspeed > 0) {
            coord_t safe_movement_distance =
                (current_elem.use_min_xy_dist ? config.xy_min_distance : config.xy_distance) +
                (std::min(config.z_distance_top_layers, config.z_distance_bottom_layers) > 0 ? config.min_feature_size : 0);
            // Orca:
            // safe_movement_distance is used as the safe_offset_inc() step, so keep it non-zero
            // to preserve branch movement with zero-clearance support settings.
            if (safe_movement_distance == 0)
                safe_movement_distance = scaled<coord_t>(0.1);
            // The difference to ensure that the result not only conforms to wall_restriction, but collision/avoidance is done later.
            // The higher last_safe_step_movement_distance comes exactly from the fact that the collision will be subtracted later.
            increased = safe_offset_inc(increased, overspeed, volumes.getWallRestriction(support_element_collision_radius(config, parent.state), layer_idx, parent.state.use_min_xy_dist),
                safe_movement_distance, safe_movement_distance + radius, 1);
        }
        if (settings.no_error && settings.move)
            // as jtRound has to be used for offsets this simplify is VERY important for performance.
            polygons_simplify(increased, scaled<float>(0.025));
    } else
        // if no movement is done the areas keep parent area as no move == offset(0)
        increased = parent.influence_area;

    if (mergelayer || current_elem.to_buildplate) {
        to_bp_data = safe_union(diff_clipped(increased, volumes.getAvoidance(radius, layer_idx - 1, settings.type, false, settings.use_min_distance)));
        if (! current_elem.to_buildplate && area(to_bp_data) > _tiny_area_threshold) {
            // mostly happening in the tip, but with merges one should check every time, just to be sure.
            current_elem.to_buildplate = true; // sometimes nodes that can reach the buildplate are marked as cant reach, tainting subtrees. This corrects it.
            BOOST_LOG_TRIVIAL(debug) << "Corrected taint leading to a wrong to model value on layer " << layer_idx - 1 << " targeting " <<
                current_elem.target_height << " with radius " << radius;
        }
    }
    if (config.support_rests_on_model) {
        if (mergelayer || current_elem.to_model_gracious)
            to_model_data = safe_union(diff_clipped(increased, volumes.getAvoidance(radius, layer_idx - 1, settings.type, true, settings.use_min_distance)));

        if (!current_elem.to_model_gracious) {
            if (mergelayer && area(to_model_data) >= _tiny_area_threshold) {
                current_elem.to_model_gracious = true;
                BOOST_LOG_TRIVIAL(debug) << "Corrected taint leading to a wrong non gracious value on layer " << layer_idx - 1 << " targeting " <<
                    current_elem.target_height << " with radius " << radius;
            } else
                // Cannot route to gracious areas. Push the tree away from object and route it down anyways.
                to_model_data = safe_union(diff_clipped(increased, volumes.getCollision(radius, layer_idx - 1, settings.use_min_distance)));
        }
    }

    check_layer_data = current_elem.to_buildplate ? to_bp_data : to_model_data;

    if (settings.increase_radius && area(check_layer_data) > _tiny_area_threshold) {
        auto validWithRadius = [&](coord_t next_radius) {
            if (volumes.ceilRadius(next_radius, settings.use_min_distance) <= volumes.ceilRadius(radius, settings.use_min_distance))
                return true;

            Polygons to_bp_data_2;
            if (current_elem.to_buildplate)
                // regular union as output will not be used later => this area should always be a subset of the safe_union one (i think)
                to_bp_data_2 = diff_clipped(increased, volumes.getAvoidance(next_radius, layer_idx - 1, settings.type, false, settings.use_min_distance));
            Polygons to_model_data_2;
            if (config.support_rests_on_model && !current_elem.to_buildplate)
                to_model_data_2 = diff_clipped(increased,
                    current_elem.to_model_gracious ?
                        volumes.getAvoidance(next_radius, layer_idx - 1, settings.type, true, settings.use_min_distance) :
                        volumes.getCollision(next_radius, layer_idx - 1, settings.use_min_distance));
            Polygons check_layer_data_2 = current_elem.to_buildplate ? to_bp_data_2 : to_model_data_2;
            return area(check_layer_data_2) > _tiny_area_threshold;
        };
        coord_t ceil_radius_before = volumes.ceilRadius(radius, settings.use_min_distance);

        if (support_element_collision_radius(config, current_elem) < config.increase_radius_until_radius && support_element_collision_radius(config, current_elem) < support_element_radius(config, current_elem)) {
            coord_t target_radius = std::min(support_element_radius(config, current_elem), config.increase_radius_until_radius);
            coord_t current_ceil_radius = volumes.getRadiusNextCeil(radius, settings.use_min_distance);

            while (current_ceil_radius < target_radius && validWithRadius(volumes.getRadiusNextCeil(current_ceil_radius + 1, settings.use_min_distance)))
                current_ceil_radius = volumes.getRadiusNextCeil(current_ceil_radius + 1, settings.use_min_distance);
            size_t resulting_eff_dtt = current_elem.effective_radius_height;
            while (resulting_eff_dtt + 1 < current_elem.distance_to_top &&
                config.getRadius(resulting_eff_dtt + 1, current_elem.elephant_foot_increases) <= current_ceil_radius &&
                config.getRadius(resulting_eff_dtt + 1, current_elem.elephant_foot_increases) <= support_element_radius(config, current_elem))
                ++ resulting_eff_dtt;
            current_elem.effective_radius_height = resulting_eff_dtt;
        }
        radius = support_element_collision_radius(config, current_elem);

        const coord_t foot_radius_increase = std::max(config.bp_radius_increase_per_layer - config.branch_radius_increase_per_layer, 0.0);
        // Is nearly all of the time 1, but sometimes an increase of 1 could cause the radius to become bigger than recommendedMinRadius,
        // which could cause the radius to become bigger than precalculated.
        double planned_foot_increase = std::min(1.0, double(config.recommendedMinRadius(layer_idx - 1) - support_element_radius(config, current_elem)) / foot_radius_increase);
//FIXME
        bool increase_bp_foot = planned_foot_increase > 0 && current_elem.to_buildplate;
//        bool increase_bp_foot = false;

        if (increase_bp_foot && support_element_radius(config, current_elem) >= config.branch_radius && support_element_radius(config, current_elem) >= config.increase_radius_until_radius)
            if (validWithRadius(config.getRadius(current_elem.effective_radius_height, current_elem.elephant_foot_increases + planned_foot_increase))) {
                current_elem.elephant_foot_increases += planned_foot_increase;
                radius = support_element_collision_radius(config, current_elem);
            }

        if (ceil_radius_before != volumes.ceilRadius(radius, settings.use_min_distance)) {
            if (current_elem.to_buildplate)
                to_bp_data = safe_union(diff_clipped(increased, volumes.getAvoidance(radius, layer_idx - 1, settings.type, false, settings.use_min_distance)));
            if (config.support_rests_on_model && (!current_elem.to_buildplate || mergelayer))
                to_model_data = safe_union(diff_clipped(increased,
                    current_elem.to_model_gracious ?
                        volumes.getAvoidance(radius, layer_idx - 1, settings.type, true, settings.use_min_distance) :
                        volumes.getCollision(radius, layer_idx - 1, settings.use_min_distance)
                ));
            check_layer_data = current_elem.to_buildplate ? to_bp_data : to_model_data;
            if (area(check_layer_data) < _tiny_area_threshold) {
                BOOST_LOG_TRIVIAL(debug) << "Lost area by doing catch up from " << ceil_radius_before << " to radius " <<
                    volumes.ceilRadius(support_element_collision_radius(config, current_elem), settings.use_min_distance);
                tree_supports_show_error("Area lost catching up radius. May not cause visible malformation."sv, true);
            }
        }
    }

    return area(check_layer_data) > _tiny_area_threshold ? std::optional<SupportElementState>(current_elem) : std::optional<SupportElementState>();
}

struct SupportElementInfluenceAreas {
    // All influence areas: both to build plate and model.
    Polygons                        influence_areas;
    // Influence areas just to build plate.
    Polygons                        to_bp_areas;
    // Influence areas just to model.
    Polygons                        to_model_areas;

    void clear() {
        this->influence_areas.clear();
        this->to_bp_areas.clear();
        this->to_model_areas.clear();
    }
};

struct SupportElementMerging {
    struct Expansion {
        coord_t delta;
        std::optional<Polygons> to_buildplate;
        std::optional<Polygons> to_model;
        std::optional<Polygons> influence;
    };

    SupportElementState                     state;
    /*!
     * \brief All elements in the layer above the current one that are supported by this element
     */
    SupportElement::ParentIndices           parents;

    SupportElementInfluenceAreas            areas;
    // Reuse an expansion while the branch is tried against other neighbours
    // at this height. A successful merge replaces its geometry.
    std::unique_ptr<Expansion>              expansion;
    // Bounding box of all influence areas.
    Eigen::AlignedBox<coord_t, 2>           bbox_data;

    const Eigen::AlignedBox<coord_t, 2>&    bbox() const { return bbox_data;}
    const Point                             centroid() const { return (bbox_data.min() + bbox_data.max()) / 2; }
    void                                    set_bbox(const BoundingBox& abbox)
        { Point eps { coord_t(SCALED_EPSILON), coord_t(SCALED_EPSILON) }; bbox_data = { abbox.min - eps, abbox.max + eps }; }

    // Called by the AABBTree builder to get an index into the vector of source elements.
    // Not needed, thus zero is returned.
    static size_t                           idx() { return 0; }
};

/*!
 * \brief Increases influence areas as far as required.
 *
 * Calculates influence areas of the layer below, based on the influence areas of the current layer.
 * Increases every influence area by maximum_move_distance_slow. If this is not enough, as in it would change the gracious or to_buildplate status, the influence areas are instead increased by maximum_move_distance.
 * Also ensures that increasing the radius of a branch, does not cause it to change its status (like to_buildplate ). If this were the case, the radius is not increased instead.
 *
 * Warning: The used format inside this is different as the SupportElement does not have a valid area member. Instead this area is saved as value of the dictionary. This was done to avoid not needed heap allocations.
 *
 * \param to_bp_areas[out] Influence areas that can reach the buildplate
 * \param to_model_areas[out] Influence areas that do not have to reach the buildplate. This has overlap with new_layer_data, as areas that can reach the buildplate are also considered valid areas to the model.
 * This redundancy is required if a to_buildplate influence area is allowed to merge with a to model influence area.
 * \param influence_areas[out] Area than can reach all further up support points. No assurance is made that the buildplate or the model can be reached in accordance to the user-supplied settings.
 * \param bypass_merge_areas[out] Influence areas ready to be added to the layer below that do not need merging.
 * \param last_layer[in] Influence areas of the current layer.
 * \param layer_idx[in] Number of the current layer.
 * \param mergelayer[in] Will the merge method be called on this layer. This information is required as some calculation can be avoided if they are not required for merging.
 */
static void increase_areas_one_layer(
    const TreeModelVolumes              &volumes,
    const TreeSupportSettings           &config,
    // New areas at the layer below layer_idx
    std::vector<SupportElementMerging>  &merging_areas,
    // Layer above merging_areas.
    const LayerIndex                     layer_idx,
    // Layer elements above merging_areas.
    SupportElements                     &layer_elements,
    // If false, the merging_areas will not be merged for performance reasons.
    const bool                           mergelayer,
    std::function<void()>                throw_on_cancel)
{
    using AvoidanceType = TreeModelVolumes::AvoidanceType;

    tbb::parallel_for(tbb::blocked_range<size_t>(0, merging_areas.size(), 1),
        [&](const tbb::blocked_range<size_t> &range) {
        for (size_t merging_area_idx = range.begin(); merging_area_idx < range.end(); ++ merging_area_idx) {
            SupportElementMerging   &merging_area   = merging_areas[merging_area_idx];
            assert(merging_area.parents.size() == 1);
            SupportElement          &parent         = layer_elements[merging_area.parents.front()];
            SupportElementState      elem           = SupportElementState::propagate_down(parent.state);
            const Polygons          &wall_restriction =
                // Abstract representation of the model outline. If an influence area would move through it, it could teleport through a wall.
                volumes.getWallRestriction(support_element_collision_radius(config, parent.state), layer_idx, parent.state.use_min_xy_dist);


            Polygons to_bp_data, to_model_data;
            coord_t radius = support_element_collision_radius(config, elem);

            // When the radius increases, the outer "support wall" of the branch will have been moved farther away from the center (as this is the definition of radius).
            // As it is not specified that the support_tree_angle has to be one of the center of the branch, it is here seen as the smaller angle of the outer wall of the branch, to the outer wall of the same branch one layer above.
            // As the branch may have become larger the distance between these 2 walls is smaller than the distance of the center points.
            // These extra distance is added to the movement distance possible for this layer.

            coord_t extra_speed = 5; // The extra speed is added to both movement distances. Also move 5 microns faster than allowed to avoid rounding errors, this may cause issues at VERY VERY small layer heights.
            coord_t extra_slow_speed = 0; // Only added to the slow movement distance.
            const coord_t ceiled_parent_radius = volumes.ceilRadius(support_element_collision_radius(config, parent.state), parent.state.use_min_xy_dist);
            coord_t projected_radius_increased = config.getRadius(parent.state.effective_radius_height + 1, parent.state.elephant_foot_increases);
            coord_t projected_radius_delta = projected_radius_increased - support_element_collision_radius(config, parent.state);

            // When z distance is more than one layer up and down the Collision used to calculate the wall restriction will always include the wall (and not just the xy_min_distance) of the layer above and below like this (d = blocked area because of z distance):
            /*
             *  layer z+1:dddddiiiiiioooo
             *  layer z+0:xxxxxdddddddddd
             *  layer z-1:dddddxxxxxxxxxx
             *  For more detailed visualisation see calculateWallRestrictions
             */
            coord_t safe_movement_distance =
                (elem.use_min_xy_dist ? config.xy_min_distance : config.xy_distance) +
                (std::min(config.z_distance_top_layers, config.z_distance_bottom_layers) > 0 ? config.min_feature_size : 0);

            // safe_movement_distance is used as a divisor and as the safe_offset_inc() step,
            // so keep it non-zero to avoid division by zero and preserve branch movement.
            if (safe_movement_distance == 0)
                safe_movement_distance = scaled<coord_t>(0.1);

            if (ceiled_parent_radius == volumes.ceilRadius(projected_radius_increased, parent.state.use_min_xy_dist) ||
                projected_radius_increased < config.increase_radius_until_radius)
                // If it is guaranteed possible to increase the radius, the maximum movement speed can be increased, as it is assumed that the maximum movement speed is the one of the slower moving wall
                extra_speed += projected_radius_delta;
            else
                // if a guaranteed radius increase is not possible, only increase the slow speed
                // Ensure that the slow movement distance can not become larger than the fast one.
                extra_slow_speed += std::min(projected_radius_delta, (config.maximum_move_distance + extra_speed) - (config.maximum_move_distance_slow + extra_slow_speed));

            if (config.layer_start_bp_radius > layer_idx &&
                config.recommendedMinRadius(layer_idx - 1) < config.getRadius(elem.effective_radius_height + 1, elem.elephant_foot_increases)) {
                // can guarantee elephant foot radius increase
                if (ceiled_parent_radius == volumes.ceilRadius(config.getRadius(parent.state.effective_radius_height + 1, parent.state.elephant_foot_increases + 1), parent.state.use_min_xy_dist))
                    extra_speed += config.bp_radius_increase_per_layer;
                else
                    extra_slow_speed += std::min(coord_t(config.bp_radius_increase_per_layer),
                                                 config.maximum_move_distance - (config.maximum_move_distance_slow + extra_slow_speed));
            }

            const coord_t fast_speed = config.maximum_move_distance + extra_speed;
            const coord_t slow_speed = config.maximum_move_distance_slow + extra_speed + extra_slow_speed;

            Polygons offset_slow, offset_fast;

            bool add = false;
            bool bypass_merge = false;
            constexpr bool increase_radius = true, no_error = true, use_min_radius = true, move = true; // aliases for better readability

            // Determine in which order configurations are checked if they result in a valid influence area. Check will stop if a valid area is found
            std::vector<AreaIncreaseSettings> order;
            auto insertSetting = [&](AreaIncreaseSettings settings, bool back) {
                if (std::find(order.begin(), order.end(), settings) == order.end()) {
                    if (back)
                        order.emplace_back(settings);
                    else
                        order.insert(order.begin(), settings);
                }
            };

            const bool parent_moved_slow = elem.last_area_increase.increase_speed < config.maximum_move_distance;
            const bool avoidance_speed_mismatch = parent_moved_slow && elem.last_area_increase.type != AvoidanceType::Slow;
            if (elem.last_area_increase.move && elem.last_area_increase.no_error && elem.can_use_safe_radius && !mergelayer &&
                !avoidance_speed_mismatch && (elem.distance_to_top >= config.tip_layers || parent_moved_slow)) {
                // assume that the avoidance type that was best for the parent is best for me. Makes this function about 7% faster.
                insertSetting({ elem.last_area_increase.type, elem.last_area_increase.increase_speed < config.maximum_move_distance ? slow_speed : fast_speed,
                    increase_radius, elem.last_area_increase.no_error, !use_min_radius, elem.last_area_increase.move }, true);
                insertSetting({ elem.last_area_increase.type, elem.last_area_increase.increase_speed < config.maximum_move_distance ? slow_speed : fast_speed,
                    !increase_radius, elem.last_area_increase.no_error, !use_min_radius, elem.last_area_increase.move }, true);
            }
            // branch may still go though a hole, so a check has to be done whether the hole was already passed, and the regular avoidance can be used.
            if (!elem.can_use_safe_radius) {
                // if the radius until which it is always increased can not be guaranteed, move fast. This is to avoid holes smaller than the real branch radius.
                // This does not guarantee the avoidance of such holes, but ensures they are avoided if possible.
                // order.emplace_back(AvoidanceType::Slow,!increase_radius,no_error,!use_min_radius,move);
                insertSetting({ AvoidanceType::Slow, slow_speed, increase_radius, no_error, !use_min_radius, !move }, true); // did we go through the hole
                // in many cases the definition of hole is overly restrictive, so to avoid unnecessary fast movement in the tip, it is ignored there for a bit.
                // This CAN cause a branch to go though a hole it otherwise may have avoided.
                if (elem.distance_to_top < round_up_divide(config.tip_layers, size_t(2)))
                    insertSetting({ AvoidanceType::Fast, slow_speed, increase_radius, no_error, !use_min_radius, !move }, true);
                insertSetting({ AvoidanceType::FastSafe, fast_speed, increase_radius, no_error, !use_min_radius, !move }, true); // did we manage to avoid the hole
                insertSetting({ AvoidanceType::FastSafe, fast_speed, !increase_radius, no_error, !use_min_radius, move }, true);
                insertSetting({ AvoidanceType::Fast, fast_speed, !increase_radius, no_error, !use_min_radius, move }, true);
            } else {
                insertSetting({ AvoidanceType::Slow, slow_speed, increase_radius, no_error, !use_min_radius, move }, true);
                // while moving fast to be able to increase the radius (b) may seems preferable (over a) this can cause the a sudden skip in movement,
                // which looks similar to a layer shift and can reduce stability.
                // as such idx have chosen to only use the user setting for radius increases as a friendly recommendation.
                insertSetting({ AvoidanceType::Slow, slow_speed, !increase_radius, no_error, !use_min_radius, move }, true); // a
                if (elem.distance_to_top < config.tip_layers)
                    insertSetting({ AvoidanceType::FastSafe, slow_speed, increase_radius, no_error, !use_min_radius, move }, true);
                insertSetting({ AvoidanceType::FastSafe, fast_speed, increase_radius, no_error, !use_min_radius, move }, true); // b
                insertSetting({ AvoidanceType::FastSafe, fast_speed, !increase_radius, no_error, !use_min_radius, move }, true);
            }

            if (elem.use_min_xy_dist) {
                std::vector<AreaIncreaseSettings> new_order;
                // if the branch currently has to use min_xy_dist check if the configuration would also be valid
                // with the regular xy_distance before checking with use_min_radius (Only happens when Support Distance priority is z overrides xy )
                for (AreaIncreaseSettings settings : order) {
                    new_order.emplace_back(settings);
                    new_order.push_back({ settings.type, settings.increase_speed, settings.increase_radius, settings.no_error, use_min_radius, settings.move });
                }
                order = new_order;
            }
            if (elem.to_buildplate || (elem.to_model_gracious && intersection(parent.influence_area, volumes.getPlaceableAreas(radius, layer_idx, throw_on_cancel)).empty())) {
                // error case
                // it is normal that we wont be able to find a new area at some point in time if we wont be able to reach layer 0 aka have to connect with the model
                insertSetting({ AvoidanceType::Fast, fast_speed, !increase_radius, !no_error, elem.use_min_xy_dist, move }, true);
            }
            if (elem.distance_to_top < elem.dont_move_until && elem.can_use_safe_radius) // only do not move when holes would be avoided in every case.
                // Only do not move when already in a no hole avoidance with the regular xy distance.
                insertSetting({ AvoidanceType::Slow, 0, increase_radius, no_error, !use_min_radius, !move }, false);

            Polygons inc_wo_collision;
            // Check whether it is faster to calculate the area increased with the fast speed independently from the slow area, or time could be saved by reusing the slow area to calculate the fast one.
            // Calculated by comparing the steps saved when calcualting idependently with the saved steps when not.
            bool offset_independant_faster = radius / safe_movement_distance - int(config.maximum_move_distance + extra_speed < radius + safe_movement_distance) >
                                             round_up_divide((extra_speed + extra_slow_speed + config.maximum_move_distance_slow), safe_movement_distance);
            for (const AreaIncreaseSettings &settings : order) {
                if (settings.move) {
                    if (offset_slow.empty() && (settings.increase_speed == slow_speed || ! offset_independant_faster)) {
                        // offsetting in 2 steps makes our offsetted area rounder preventing (rounding) errors created by to pointy areas. At this point one can see that the Polygons class
                        // was never made for precision in the single digit micron range.
                        offset_slow = safe_offset_inc(parent.influence_area, extra_speed + extra_slow_speed + config.maximum_move_distance_slow,
                            wall_restriction, safe_movement_distance, offset_independant_faster ? safe_movement_distance + radius : 0, 2);
                    }
                    if (offset_fast.empty() && settings.increase_speed != slow_speed) {
                        if (offset_independant_faster)
                            offset_fast = safe_offset_inc(parent.influence_area, extra_speed + config.maximum_move_distance,
                                wall_restriction, safe_movement_distance, offset_independant_faster ? safe_movement_distance + radius : 0, 1);
                        else {
                            const coord_t delta_slow_fast = config.maximum_move_distance - (config.maximum_move_distance_slow + extra_slow_speed);
                            offset_fast = safe_offset_inc(offset_slow, delta_slow_fast, wall_restriction, safe_movement_distance, safe_movement_distance + radius, offset_independant_faster ? 2 : 1);
                        }
                    }
                }
                std::optional<SupportElementState> result;
                inc_wo_collision.clear();
                if (!settings.no_error) {
                    // ERROR CASE
                    // if the area becomes for whatever reason something that clipper sees as a line, offset would stop working, so ensure that even if it would be a line wrongly, it still actually has an area that can be increased
                    Polygons lines_offset = offset(to_polylines(parent.influence_area), scaled<float>(0.005), jtMiter, 1.2);
                    Polygons base_error_area = union_(parent.influence_area, lines_offset);
                    result = increase_single_area(volumes, config, settings, layer_idx, parent,
                        base_error_area, to_bp_data, to_model_data, inc_wo_collision, (config.maximum_move_distance + extra_speed) * 1.5, mergelayer);
                    BOOST_LOG_TRIVIAL(debug) << "Retrying organic branch growth at layer " << layer_idx - 1
                                             << " with an expanded search radius " << radius;
                } else
                    result = increase_single_area(volumes, config, settings, layer_idx, parent,
                        settings.increase_speed == slow_speed ? offset_slow : offset_fast, to_bp_data, to_model_data, inc_wo_collision, 0, mergelayer);

                if (result) {
                    elem = *result;
                    radius = support_element_collision_radius(config, elem);
                    elem.last_area_increase = settings;
                    add = true;
                    // do not merge if the branch should not move or the priority has to be to get farther away from the model.
                    bypass_merge = !settings.move || (settings.use_min_distance && elem.distance_to_top < config.tip_layers);
                    if (settings.move)
                        elem.dont_move_until = 0;
                    else
                        elem.result_on_layer = parent.state.result_on_layer;

                    elem.can_use_safe_radius = settings.type != AvoidanceType::Fast;

                    if (!settings.use_min_distance)
                        elem.use_min_xy_dist = false;
                    if (!settings.no_error)
                        BOOST_LOG_TRIVIAL(info) << "Organic branch recovered at layer " << layer_idx - 1;
                    break;
                } else if (!settings.no_error) {
                    BOOST_LOG_TRIVIAL(warning) << "Organic branch recovery failed at layer " << layer_idx - 1;
                    tree_supports_show_error("Potentially lost branch!"sv, true);
                }
            }

            if (add) {
                // Union seems useless, but some rounding errors somewhere can cause to_bp_data to be slightly bigger than it should be.
                assert(! inc_wo_collision.empty() || ! to_bp_data.empty() || ! to_model_data.empty());
                Polygons max_influence_area = safe_union(
                    diff_clipped(inc_wo_collision, volumes.getCollision(radius, layer_idx - 1, elem.use_min_xy_dist)),
                    safe_union(to_bp_data, to_model_data));
                merging_area.state = elem;
                assert(!max_influence_area.empty());
                merging_area.set_bbox(get_extents(max_influence_area));
                merging_area.areas.influence_areas = std::move(max_influence_area);
                if (! bypass_merge) {
                    if (elem.to_buildplate)
                        merging_area.areas.to_bp_areas = std::move(to_bp_data);
                    if (config.support_rests_on_model)
                        merging_area.areas.to_model_areas = std::move(to_model_data);
                }
            } else {
                // If the bottom most point of a branch is set, later functions will assume that the position is valid, and ignore it.
                // But as branches connecting with the model that are to small have to be culled, the bottom most point has to be not set.
                // A point can be set on the top most tip layer (maybe more if it should not move for a few layers).
                parent.state.result_on_layer_reset();
                parent.state.to_model_gracious = false;
#ifdef TREE_SUPPORTS_TRACK_LOST
                parent.state.verylost = true;
#endif // TREE_SUPPORTS_TRACK_LOST
            }

            throw_on_cancel();
        }
    }, tbb::simple_partitioner());
}

[[nodiscard]] static SupportElementState merge_support_element_states(
    const SupportElementState &first, const SupportElementState &second, const Point &next_position, const coord_t layer_idx,
    const TreeSupportSettings &config)
{
    SupportElementState out;
    out.next_position   = next_position;
    out.layer_idx       = layer_idx;
    out.use_min_xy_dist = first.use_min_xy_dist || second.use_min_xy_dist;
    out.supports_roof   = first.supports_roof || second.supports_roof;
    out.dont_move_until = std::max(first.dont_move_until, second.dont_move_until);
    out.can_use_safe_radius = first.can_use_safe_radius || second.can_use_safe_radius;
    // Preserve the deepest outstanding roof recovery request across merged sub-branches.
    out.set_pending_roof_recovery(
        std::max(first.missing_roof_layers, second.missing_roof_layers),
        std::max(first.roof_recovery_dtt, second.roof_recovery_dtt));
    out.skip_ovalisation = false;
    if (first.target_height > second.target_height) {
        out.target_height   = first.target_height;
        out.target_position = first.target_position;
    } else {
        out.target_height   = second.target_height;
        out.target_position = second.target_position;
    }
    out.effective_radius_height = std::max(first.effective_radius_height, second.effective_radius_height);
    out.distance_to_top = std::max(first.distance_to_top, second.distance_to_top);

    out.to_buildplate = first.to_buildplate && second.to_buildplate;
    out.to_model_gracious = first.to_model_gracious && second.to_model_gracious; // valid as we do not merge non-gracious with gracious

    out.elephant_foot_increases = 0;
    if (config.bp_radius_increase_per_layer > 0) {
        coord_t foot_increase_radius = std::abs(std::max(support_element_collision_radius(config, second), support_element_collision_radius(config, first)) - support_element_collision_radius(config, out));
        // elephant_foot_increases has to be recalculated, as when a smaller tree with a larger elephant_foot_increases merge with a larger branch
        // the elephant_foot_increases may have to be lower as otherwise the radius suddenly increases. This results often in a non integer value.
        out.elephant_foot_increases = foot_increase_radius / (config.bp_radius_increase_per_layer - config.branch_radius_increase_per_layer);
    }

    // set last settings to the best out of both parents. If this is wrong, it will only cause a small performance penalty instead of weird behavior.
    out.last_area_increase = {
        std::min(first.last_area_increase.type, second.last_area_increase.type),
        std::min(first.last_area_increase.increase_speed, second.last_area_increase.increase_speed),
        first.last_area_increase.increase_radius || second.last_area_increase.increase_radius,
        first.last_area_increase.no_error || second.last_area_increase.no_error,
        first.last_area_increase.use_min_distance && second.last_area_increase.use_min_distance,
        first.last_area_increase.move || second.last_area_increase.move };

    return out;
}

static bool merge_influence_areas_two_elements(
    const TreeModelVolumes &volumes, const TreeSupportSettings &config, const LayerIndex layer_idx,
    SupportElementMerging &dst, SupportElementMerging &src)
{
    // Don't merge gracious with a non gracious area as bad placement could negatively impact reliability of the whole subtree.
    const bool merging_gracious_and_non_gracious = dst.state.to_model_gracious != src.state.to_model_gracious;
    // Could cause some issues with the increase of one area, as it is assumed that if the smaller is increased
    // by the delta to the larger it is engulfed by it already. But because a different collision
    // may be removed from the in draw_area() generated circles, this assumption could be wrong.
    const bool merging_min_and_regular_xy        = dst.state.use_min_xy_dist != src.state.use_min_xy_dist;

    if (merging_gracious_and_non_gracious || merging_min_and_regular_xy)
        return false;

    const bool dst_radius_bigger = support_element_collision_radius(config, dst.state) > support_element_collision_radius(config, src.state);
    SupportElementMerging &smaller_rad = dst_radius_bigger ? src : dst;
    const SupportElementMerging &bigger_rad  = dst_radius_bigger ? dst : src;
    const coord_t real_radius_delta = std::abs(support_element_radius(config, bigger_rad.state) - support_element_radius(config, smaller_rad.state));
    {
        // Testing intersection of bounding boxes.
        // Expand the smaller radius branch bounding box to match the lambda intersect_small_with_bigger() below.
        // Because the lambda intersect_small_with_bigger() applies a rounded offset, a snug offset of the bounding box
        // is sufficient. On the other side, if a mitered offset was used by the lambda,
        // the bounding box expansion would have to account for the mitered extension of the sharp corners.
        Eigen::AlignedBox<coord_t, 2> smaller_bbox = smaller_rad.bbox();
        smaller_bbox.min() -= Point{ real_radius_delta, real_radius_delta };
        smaller_bbox.max() += Point{ real_radius_delta, real_radius_delta };
        if (! smaller_bbox.intersects(bigger_rad.bbox()))
            return false;
    }

    // Accumulator of a radius increase of a "to model" branch by merging in a "to build plate" branch.
    coord_t increased_to_model_radius = 0;
    const bool merging_to_bp                     = dst.state.to_buildplate && src.state.to_buildplate;
    if (! merging_to_bp) {
        // Get the real radius increase as the user does not care for the collision model.
        if (dst.state.to_buildplate != src.state.to_buildplate) {
            // Merging a "to build plate" branch with a "to model" branch.
            // Don't allow merging a thick "to build plate" branch into a thinner "to model" branch.
            const coord_t rdst = support_element_radius(config, dst.state);
            const coord_t rsrc = support_element_radius(config, src.state);
            if (dst.state.to_buildplate) {
                if (rsrc < rdst)
                    increased_to_model_radius = src.state.increased_to_model_radius + rdst - rsrc;
            } else {
                if (rsrc > rdst)
                    increased_to_model_radius = dst.state.increased_to_model_radius + rsrc - rdst;
            }
            if (increased_to_model_radius > config.max_to_model_radius_increase)
                return false;
        }
        // if a merge could place a stable branch on unstable ground, would be increasing the radius further
        // than allowed to when merging to model and to_bp trees or would merge to model before it is known
        // they will even been drawn the merge is skipped
        if (! dst.state.supports_roof && ! src.state.supports_roof &&
            std::max(src.state.distance_to_top, dst.state.distance_to_top) < config.min_dtt_to_model)
            return false;
    }

    // Area of the bigger radius is used to ensure correct placement regarding the relevant avoidance,
    // so if that would change an invalid area may be created.
    if (! bigger_rad.state.can_use_safe_radius && smaller_rad.state.can_use_safe_radius)
        return false;

    // the bigger radius is used to verify that the area is still valid after the increase with the delta.
    // If there were a point where the big influence area could be valid with can_use_safe_radius
    // the element would already be can_use_safe_radius.
    // the smaller radius, which gets increased by delta may reach into the area where use_min_xy_dist is no longer required.
    const bool use_min_radius = bigger_rad.state.use_min_xy_dist && smaller_rad.state.use_min_xy_dist;

    // The idea is that the influence area with the smaller collision radius is increased by the radius difference.
    // If this area has any intersections with the influence area of the larger collision radius, a branch (of the larger collision radius) placed in this intersection, has already engulfed the branch of the smaller collision radius.
    // Because of this a merge may happen even if the influence areas (that represent possible center points of branches) do not intersect yet.
    // Remember that collision radius <= real radius as otherwise this assumption would be false.
    if (!smaller_rad.expansion || smaller_rad.expansion->delta != real_radius_delta)
        smaller_rad.expansion = std::make_unique<SupportElementMerging::Expansion>(
            SupportElementMerging::Expansion{real_radius_delta, {}, {}, {}});
    auto intersect_small_with_bigger = [&](std::optional<Polygons> &expanded, const Polygons &small, const Polygons &bigger) {
        if (!expanded) {
            const coord_t radius = support_element_collision_radius(config, smaller_rad.state);
            const Polygons &collision = volumes.getCollision(radius, layer_idx - 1, use_min_radius);
            // -3 avoids possible rounding errors.
            expanded = safe_offset_inc(small, real_radius_delta, collision,
                2 * (config.xy_distance + radius - 3), 0, 0);
        }
        return intersection(*expanded, bigger);
    };
//#define TREES_MERGE_RATHER_LATER
    Polygons intersect =
#ifdef TREES_MERGE_RATHER_LATER
        intersection(
#else
        intersect_small_with_bigger(
        merging_to_bp ? smaller_rad.expansion->to_buildplate : smaller_rad.expansion->to_model,
#endif
        merging_to_bp ? smaller_rad.areas.to_bp_areas : smaller_rad.areas.to_model_areas,
        merging_to_bp ? bigger_rad.areas.to_bp_areas : bigger_rad.areas.to_model_areas);

    const auto _tiny_area_threshold = tiny_area_threshold();
    // dont use empty as a line is not empty, but for this use-case it very well may be (and would be one layer down as union does not keep lines)
    // check if the overlap is large enough (Small ares tend to attract rounding errors in clipper).
    if (area(intersect) <= _tiny_area_threshold)
        return false;

    // While 0.025 was guessed as enough, i did not have reason to change it.
    if (area(offset(intersect, scaled<float>(-0.025), jtMiter, 1.2)) <= _tiny_area_threshold)
        return false;

#ifdef TREES_MERGE_RATHER_LATER
    intersect =
        intersect_small_with_bigger(
            merging_to_bp ? smaller_rad.expansion->to_buildplate : smaller_rad.expansion->to_model,
            merging_to_bp ? smaller_rad.areas.to_bp_areas : smaller_rad.areas.to_model_areas,
            merging_to_bp ? bigger_rad.areas.to_bp_areas : bigger_rad.areas.to_model_areas);
#endif

    // Do the actual merge now that the branches are confirmed to be able to intersect.
    // calculate which point is closest to the point of the last merge (or tip center if no merge above it has happened)
    // used at the end to estimate where to best place the branch on the bottom most layer
    // could be replaced with a random point inside the new area
    Point new_pos = move_inside_if_outside(intersect, dst.state.next_position);

    SupportElementState new_state = merge_support_element_states(dst.state, src.state, new_pos, layer_idx - 1, config);
    new_state.increased_to_model_radius = increased_to_model_radius == 0 ?
        // increased_to_model_radius was not set yet. Propagate maximum.
        std::max(dst.state.increased_to_model_radius, src.state.increased_to_model_radius) :
        increased_to_model_radius;

    // Rather unioning with "intersect" due to some rounding errors.
    Polygons influence_areas = safe_union(
        intersect_small_with_bigger(smaller_rad.expansion->influence,
            smaller_rad.areas.influence_areas, bigger_rad.areas.influence_areas),
        intersect);

    Polygons to_model_areas;
    if (merging_to_bp && config.support_rests_on_model)
        to_model_areas = new_state.to_model_gracious ?
            // Rather unioning with "intersect" due to some rounding errors.
            safe_union(
                intersect_small_with_bigger(smaller_rad.expansion->to_model,
                    smaller_rad.areas.to_model_areas, bigger_rad.areas.to_model_areas),
                intersect) :
            influence_areas;

    dst.parents.insert(dst.parents.end(), src.parents.begin(), src.parents.end());
    dst.state = new_state;
    dst.expansion.reset();
    dst.areas.influence_areas = std::move(influence_areas);
    dst.areas.to_bp_areas.clear();
    dst.areas.to_model_areas.clear();
    if (merging_to_bp) {
        dst.areas.to_bp_areas = std::move(intersect);
        if (config.support_rests_on_model)
            dst.areas.to_model_areas = std::move(to_model_areas);
    } else
        dst.areas.to_model_areas = std::move(intersect);
    // Update the bounding box.
    BoundingBox bbox(get_extents(dst.areas.influence_areas));
    bbox.merge(get_extents(dst.areas.to_bp_areas));
    bbox.merge(get_extents(dst.areas.to_model_areas));
    dst.set_bbox(bbox);
    // Clear the source data.
    src.areas.clear();
    src.expansion.reset();
    src.parents.clear();
    return true;
}

/*!
 * \brief Merges Influence Areas if possible.
 *
 * Branches which do overlap have to be merged. This helper merges all elements in input with the elements into reduced_new_layer.
 * Elements in input_aabb are merged together if possible, while elements reduced_new_layer_aabb are not checked against each other.
 *
 * \param reduced_aabb[in,out] The already processed elements.
 * \param input_aabb[in] Not yet processed elements
 * \param to_bp_areas[in] The Elements of the current Layer that will reach the buildplate. Value is the influence area where the center of a circle of support may be placed.
 * \param to_model_areas[in] The Elements of the current Layer that do not have to reach the buildplate. Also contains main as every element that can reach the buildplate is not forced to.
 * Value is the influence area where the center of a circle of support may be placed.
 * \param influence_areas[in] The influence areas without avoidance removed.
 * \param insert_bp_areas[out] Elements to be inserted into the main dictionary after the Helper terminates.
 * \param insert_model_areas[out] Elements to be inserted into the secondary dictionary after the Helper terminates.
 * \param insert_influence[out] Elements to be inserted into the dictionary containing the largest possibly valid influence area (ignoring if the area may not be there because of avoidance)
 * \param erase[out] Elements that should be deleted from the above dictionaries.
 * \param layer_idx[in] The Index of the current Layer.
 */

static SupportElementMerging* merge_influence_areas_leaves(
    const TreeModelVolumes &volumes, const TreeSupportSettings &config, const LayerIndex layer_idx,
    SupportElementMerging * const dst_begin, SupportElementMerging *dst_end)
{
    // Merging at the lowest level of the AABB tree. Checking one against each other, O(n^2).
    assert(dst_begin < dst_end);
    for (SupportElementMerging *i = dst_begin; i + 1 < dst_end;) {
        for (SupportElementMerging *j = i + 1; j != dst_end;)
            if (merge_influence_areas_two_elements(volumes, config, layer_idx, *i, *j)) {
                // i was merged with j, j is empty.
                if (j != -- dst_end)
                    *j = std::move(*dst_end);
                goto merged;
            } else
                ++ j;
        // not merged
        ++ i;
    merged:
        ;
    }
    return dst_end;
}

static SupportElementMerging* merge_influence_areas_two_sets(
    const TreeModelVolumes &volumes, const TreeSupportSettings &config, const LayerIndex layer_idx,
    SupportElementMerging * const dst_begin, SupportElementMerging *       dst_end,
    SupportElementMerging *       src_begin, SupportElementMerging * const src_end)
{
    // Merging src into dst.
    // Areas of src should not overlap with areas of another elements of src.
    // Areas of dst should not overlap with areas of another elements of dst.
    // The memory from dst_begin to src_end is reserved for the merging operation,
    // src follows dst.
    assert(src_begin < src_end);
    assert(dst_begin < dst_end);
    assert(dst_end <= src_begin);

    // Keep the original merge order. Bounds over blocks of slots let distant
    // groups skip candidate checks even after an element moves to fill a hole.
    using Box = Eigen::AlignedBox<coord_t, 2>;
    constexpr size_t block_size = 16;
    const auto expanded_bounds = [&config](const SupportElementMerging &element) {
        const coord_t radius = support_element_radius(config, element.state);
        const Point pad(radius, radius);
        return Box(element.bbox().min() - pad, element.bbox().max() + pad);
    };
    const size_t dst_count = size_t(dst_end - dst_begin);
    std::vector<Box> blocks(dst_count >= 2 * block_size ? (dst_count + block_size - 1) / block_size : 0);
    const auto update_block = [&](const SupportElementMerging *slot) {
        if (blocks.empty())
            return;
        const size_t index = size_t(slot - dst_begin) / block_size;
        Box &box = blocks[index];
        box.setEmpty();
        const size_t begin = index * block_size;
        const size_t end = std::min(begin + block_size, size_t(dst_end - dst_begin));
        for (size_t i = begin; i < end; ++i)
            box.extend(expanded_bounds(dst_begin[i]));
    };
    for (size_t i = 0; i < blocks.size(); ++i)
        update_block(dst_begin + i * block_size);

    const auto find_merge = [&](SupportElementMerging *begin, const SupportElementMerging &fixed, auto &&try_merge) {
        if (blocks.empty() || begin == dst_end)
            return std::find_if(begin, dst_end, try_merge);
        const Box query = expanded_bounds(fixed);
        while (begin != dst_end) {
            const size_t index = size_t(begin - dst_begin);
            const size_t count = std::min(block_size - index % block_size, size_t(dst_end - begin));
            SupportElementMerging *end = begin + count;
            if (query.intersects(blocks[index / block_size]))
                if (SupportElementMerging *match = std::find_if(begin, end, try_merge); match != end)
                    return match;
            begin = end;
        }
        return dst_end;
    };

    for (SupportElementMerging *src = src_begin; src != src_end; ++ src) {
        SupportElementMerging *merged = find_merge(dst_begin, *src, [&](SupportElementMerging &dst) {
            return merge_influence_areas_two_elements(volumes, config, layer_idx, dst, *src);
        });
        if (merged == dst_end)
            continue;
        if (src != src_begin)
            *src = std::move(*src_begin);
        ++src_begin;

        SupportElementMerging *dst = merged + 1;
        const auto merge_into_existing = [&](SupportElementMerging &other) {
            return merge_influence_areas_two_elements(volumes, config, layer_idx, *merged, other);
        };
        while ((dst = find_merge(dst, *merged, merge_into_existing)) != dst_end) {
            if (dst != --dst_end)
                *dst = std::move(*dst_end);
            update_block(dst);
        }
        update_block(merged);
    }
    // Compactify src elements that were not merged with dst to the end of dst.
    assert(dst_end <= src_begin);
    if (dst_end == src_begin)
        dst_end = src_end;
    else
        while (src_begin != src_end)
            *dst_end ++ = std::move(*src_begin ++);

    return dst_end;
}

/*!
 * \brief Merges Influence Areas at one layer if possible.
 *
 * Branches which do overlap have to be merged. This manages the helper and uses a divide and conquer approach to parallelize this problem. This parallelization can at most accelerate the merging by a factor of 2.
 *
 * \param to_bp_areas[in] The Elements of the current Layer that will reach the buildplate.
 *  Value is the influence area where the center of a circle of support may be placed.
 * \param to_model_areas[in] The Elements of the current Layer that do not have to reach the buildplate. Also contains main as every element that can reach the buildplate is not forced to.
 *  Value is the influence area where the center of a circle of support may be placed.
 * \param influence_areas[in] The Elements of the current Layer without avoidances removed. This is the largest possible influence area for this layer.
 *  Value is the influence area where the center of a circle of support may be placed.
 * \param layer_idx[in] The current layer.
 */
static void merge_influence_areas(
    const TreeModelVolumes             &volumes,
    const TreeSupportSettings          &config,
    const LayerIndex                    layer_idx,
    std::vector<SupportElementMerging> &influence_areas,
    std::function<void()>               throw_on_cancel)
{
    const size_t input_size = influence_areas.size();
    if (input_size == 0)
        return;

    // Merging by divide & conquer.
    // The majority of time is consumed by Clipper polygon operations, intersection is accelerated by bounding boxes.
    // Sorting input into an AABB tree helps to perform most of the intersections at first iterations,
    // thus reducing computation when merging larger subtrees.
    // The actual merge logic is found in merge_influence_areas_two_sets.

    // Build an AABB tree over the influence areas.
    //FIXME A full tree does not need to be built, the lowest level branches will be always bucketed.
    // However the additional time consumed is negligible.
    AABBTreeIndirect::Tree<2, coord_t> tree;
    // Sort influence_areas in place.
    tree.build_modify_input(influence_areas);

    throw_on_cancel();

    // Prepare the initial buckets as ranges of influence areas. The initial buckets contain power of 2 influence areas to follow
    // the branching of the AABB tree.
    // Vectors of ranges of influence areas, following the branching of the AABB tree:
    std::vector<std::pair<SupportElementMerging*, SupportElementMerging*>> buckets;
    // Initial number of buckets for 1st round of merging.
    size_t num_buckets_initial;
    {
        // How many buckets per first merge iteration?
        // Fixed at 4: merging is not associative, so sizing buckets off max_concurrency() made
        // results depend on the core count of the slicing machine.
        const size_t bucket_size     = 4;
        num_buckets_initial          = (input_size + 2) / 4;
        // Fill in the buckets.
        SupportElementMerging *it = influence_areas.data();
        // Reserve one more bucket to keep a single influence area which will not be merged in the first iteration.
        buckets.reserve(num_buckets_initial + 1);
        for (size_t i = 0; i < num_buckets_initial; ++ i, it += bucket_size)
            buckets.emplace_back(std::make_pair(it, it + bucket_size));
        SupportElementMerging *it_end = influence_areas.data() + influence_areas.size();
        if (buckets.back().second >= it_end) {
            // Last bucket is less than size 4, but bigger than size 1.
            buckets.back().second = std::min(buckets.back().second, it_end);
        } else {
            // Last bucket is size 1, it will not be merged in the first iteration.
            assert(it + 1 == it_end);
            buckets.emplace_back(std::make_pair(it, it_end));
        }
    }

    // 1st merge iteration, merge one with each other.
    tbb::parallel_for(tbb::blocked_range<size_t>(0, num_buckets_initial),
        [&](const tbb::blocked_range<size_t> &range) {
        for (size_t idx = range.begin(); idx < range.end(); ++ idx) {
            // Merge bucket_count adjacent to each other, merging uneven bucket numbers into even buckets
            buckets[idx].second = merge_influence_areas_leaves(volumes, config, layer_idx, buckets[idx].first, buckets[idx].second);
            throw_on_cancel();
        }
    });

    // Further merge iterations, merging one AABB subtree with another one, hopefully minimizing intersections between the elements
    // of each of the subtree.
    while (buckets.size() > 1) {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, buckets.size() / 2),
            [&](const tbb::blocked_range<size_t> &range) {
            for (size_t idx = range.begin(); idx < range.end(); ++ idx) {
                const size_t bucket_pair_idx = idx * 2;
                // Merge bucket_count adjacent to each other, merging uneven bucket numbers into even buckets
                buckets[bucket_pair_idx].second = merge_influence_areas_two_sets(volumes, config, layer_idx,
                    buckets[bucket_pair_idx].first, buckets[bucket_pair_idx].second,
                    buckets[bucket_pair_idx + 1].first, buckets[bucket_pair_idx + 1].second);
                throw_on_cancel();
            }
        });
        // Remove odd buckets, which were merged into even buckets.
        size_t new_size = (buckets.size() + 1) / 2;
        for (size_t i = 1; i < new_size; ++ i)
            buckets[i] = std::move(buckets[i * 2]);
        buckets.erase(buckets.begin() + new_size, buckets.end());
    }
}

/*!
 * \brief Propagates influence downwards, and merges overlapping ones.
 *
 * \param move_bounds[in,out] All currently existing influence areas
 */
static void create_layer_pathing(const TreeModelVolumes &volumes, const TreeSupportSettings &config, std::vector<SupportElements> &move_bounds, std::function<void()> throw_on_cancel)
{
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
    const double data_size_inverse = 1 / double(move_bounds.size());
    double progress_total = TREE_PROGRESS_PRECALC_AVO + TREE_PROGRESS_PRECALC_COLL + TREE_PROGRESS_GENERATE_NODES;
#endif // SLIC3R_TREESUPPORTS_PROGRESS

    auto dur_inc   = std::chrono::duration_values<std::chrono::nanoseconds>::zero();
    auto dur_total = std::chrono::duration_values<std::chrono::nanoseconds>::zero();

    LayerIndex last_merge_layer_idx = move_bounds.size();
    bool new_element = false;
    const auto _tiny_area_threshold = tiny_area_threshold();

    // Ensures at least one merge operation per 3mm height, 50 layers, 1 mm movement of slow speed or 5mm movement of fast speed (whatever is lowest). Values were guessed.
    size_t max_merge_every_x_layers = std::min(std::min(5000 / (std::max(config.maximum_move_distance, coord_t(100))), 1000 / std::max(config.maximum_move_distance_slow, coord_t(20))), 3000 / config.layer_height);
    size_t merge_every_x_layers = 1;
    // Calculate the influence areas for each layer below (Top down)
    // This is done by first increasing the influence area by the allowed movement distance, and merging them with other influence areas if possible
    for (int layer_idx = int(move_bounds.size()) - 1; layer_idx > 0; -- layer_idx)
        if (SupportElements &prev_layer = move_bounds[layer_idx]; ! prev_layer.empty()) {
            // merging is expensive and only parallelized to a max speedup of 2. As such it may be useful in some cases to only merge every few layers to improve performance.
            bool had_new_element = new_element;
            const bool merge_this_layer = had_new_element || size_t(last_merge_layer_idx - layer_idx) >= merge_every_x_layers;
            if (had_new_element)
                merge_every_x_layers = 1;
            const auto ta               = std::chrono::high_resolution_clock::now();

            // ### Increase the influence areas by the allowed movement distance
            std::vector<SupportElementMerging> influence_areas;
            influence_areas.reserve(prev_layer.size());
            for (int32_t element_idx = 0; element_idx < int32_t(prev_layer.size()); ++ element_idx) {
                SupportElement &el = prev_layer[element_idx];
                assert(!el.influence_area.empty());
                SupportElement::ParentIndices parents;
                parents.emplace_back(element_idx);
                influence_areas.push_back({ el.state, parents });
            }
            increase_areas_one_layer(volumes, config, influence_areas, layer_idx, prev_layer, merge_this_layer, throw_on_cancel);

            // Place already fully constructed elements to the output, remove them from influence_areas.
            SupportElements &this_layer = move_bounds[layer_idx - 1];
            influence_areas.erase(std::remove_if(influence_areas.begin(), influence_areas.end(),
                [&this_layer, &_tiny_area_threshold, layer_idx](SupportElementMerging &elem) {
                    if (elem.areas.influence_areas.empty())
                        // This area was removed completely due to collisions.
                        return true;
                    if (elem.areas.to_bp_areas.empty() && elem.areas.to_model_areas.empty()) {
                        if (area(elem.areas.influence_areas) < _tiny_area_threshold) {
                            BOOST_LOG_TRIVIAL(warning) << "Insert Error of Influence area bypass on layer " << layer_idx - 1;
                            tree_supports_show_error("Insert error of area after bypassing merge.\n"sv, true);
                        }
                        // Move the area to output.
                        this_layer.emplace_back(elem.state, std::move(elem.parents), std::move(elem.areas.influence_areas));
                        return true;
                    }
                    // Keep the area.
                    return false;
                }),
                influence_areas.end());

            dur_inc += std::chrono::high_resolution_clock::now() - ta;
            new_element = ! move_bounds[layer_idx - 1].empty();
            if (merge_this_layer) {
                bool reduced_by_merging = false;
                if (size_t count_before_merge = influence_areas.size(); count_before_merge > 1) {
                    // ### Calculate which influence areas overlap, and merge them into a new influence area (simplified: an intersection of influence areas that have such an intersection)
                    merge_influence_areas(volumes, config, layer_idx, influence_areas, throw_on_cancel);
                    reduced_by_merging = count_before_merge > influence_areas.size();
                }
                last_merge_layer_idx = layer_idx;
                if (! reduced_by_merging && ! had_new_element)
                    merge_every_x_layers = std::min(max_merge_every_x_layers, merge_every_x_layers + 1);
            }

            dur_total += std::chrono::high_resolution_clock::now() - ta;

            // Save calculated elements to output, and allocate Polygons on heap, as they will not be changed again.
            for (SupportElementMerging &elem : influence_areas)
                if (! elem.areas.influence_areas.empty()) {
                    Polygons new_area = safe_union(elem.areas.influence_areas);
                    if (area(new_area) < _tiny_area_threshold) {
                        BOOST_LOG_TRIVIAL(warning) << "Insert Error of Influence area on layer " << layer_idx - 1 << ". Origin of " << elem.parents.size() << " areas. Was to bp " << elem.state.to_buildplate;
                        tree_supports_show_error("Insert error of area after merge.\n"sv, true);
                    }
                    this_layer.emplace_back(elem.state, std::move(elem.parents), std::move(new_area));
                }

    #ifdef SLIC3R_TREESUPPORTS_PROGRESS
            progress_total += data_size_inverse * TREE_PROGRESS_AREA_CALC;
            Progress::messageProgress(Progress::Stage::SUPPORT, progress_total * m_progress_multiplier + m_progress_offset, TREE_PROGRESS_TOTAL);
    #endif
            throw_on_cancel();
        }

    BOOST_LOG_TRIVIAL(info) << "Time spent with creating influence areas' subtasks: Increasing areas " << dur_inc.count() / 1000000 <<
        " ms merging areas: " << (dur_total - dur_inc).count() / 1000000 << " ms";
}

/*!
 * \brief Sets the result_on_layer for all parents based on the SupportElement supplied.
 *
 * \param elem[in] The SupportElements, which parent's position should be determined.
 */
static void set_points_on_areas(const SupportElement &elem, SupportElements *layer_above)
{
    assert(!elem.state.deleted);
    assert(layer_above != nullptr || elem.parents.empty());

    // Based on the branch center point of the current layer, the point on the next (further up) layer is calculated.
    if (! elem.state.result_on_layer_is_set()) {
        BOOST_LOG_TRIVIAL(warning) << "Uninitialized support element";
        tree_supports_show_error("Uninitialized support element. A branch may be missing.\n"sv, true);
        return;
    }

    if (layer_above)
        for (int32_t next_elem_idx : elem.parents) {
            assert(next_elem_idx >= 0);
            SupportElement &next_elem = (*layer_above)[next_elem_idx];
            assert(! next_elem.state.deleted);
            // if the value was set somewhere else it it kept. This happens when a branch tries not to move after being unable to create a roof.
            if (! next_elem.state.result_on_layer_is_set()) {
                // Move inside has edgecases (see tests) so DONT use Polygons.inside to confirm correct move, Error with distance 0 is <= 1
                // it is not required to check if how far this move moved a point as is can be larger than maximum_movement_distance.
                // While this seems like a problem it may for example occur after merges.
                next_elem.state.result_on_layer = move_inside_if_outside(next_elem.influence_area, elem.state.result_on_layer);
                // do not call recursive because then amount of layers would be restricted by the stack size
            }
            // Mark the parent element as accessed from a valid child element.
            next_elem.state.marked = true;
        }
}

static void set_to_model_contact_simple(SupportElement &elem)
{
    const Point best = move_inside_if_outside(elem.influence_area, elem.state.next_position);
    elem.state.result_on_layer = best;
    BOOST_LOG_TRIVIAL(debug) << "Added NON gracious Support On Model Point (" << best.x() << "," << best.y() << "). The current layer is " << elem.state.layer_idx;
}

/*!
 * \brief Get the best point to connect to the model and set the result_on_layer of the relevant SupportElement accordingly.
 *
 * \param move_bounds[in,out] All currently existing influence areas
 * \param first_elem[in,out] SupportElement that did not have its result_on_layer set meaning that it does not have a child element.
 * \param layer_idx[in] The current layer.
 */
static void set_to_model_contact_to_model_gracious(
    const TreeModelVolumes          &volumes,
    const TreeSupportSettings       &config,
    std::vector<SupportElements>    &move_bounds,
    SupportElement                  &first_elem,
    std::function<void()>            throw_on_cancel)
{
    SupportElement *last_successfull_layer = nullptr;

    // check for every layer upwards, up to the point where this influence area was created (either by initial insert or merge) if the branch could be placed on it, and highest up layer index.
    {
        SupportElement *elem = &first_elem;
        for (LayerIndex layer_check = elem->state.layer_idx;
            ! intersection(elem->influence_area, volumes.getPlaceableAreas(support_element_collision_radius(config, elem->state), layer_check, throw_on_cancel)).empty();
            elem = &move_bounds[++ layer_check][elem->parents.front()]) {
            assert(elem->state.layer_idx == layer_check);
            assert(! elem->state.deleted);
            assert(elem->state.to_model_gracious);
            last_successfull_layer = elem;
            if (elem->parents.size() != 1)
                // Reached merge point.
                break;
        }
    }

    // Could not find valid placement, even though it should exist => error handling
    if (last_successfull_layer == nullptr) {
        BOOST_LOG_TRIVIAL(warning) << "No valid placement found for to model gracious element on layer " << first_elem.state.layer_idx;
        tree_supports_show_error("Could not fine valid placement on model! Just placing it down anyway. Could cause floating branches."sv, true);
        first_elem.state.to_model_gracious = false;
        set_to_model_contact_simple(first_elem);
    } else {
        // Found a gracious area above first_elem. Remove all below last_successfull_layer.
        {
            LayerIndex parent_layer_idx = first_elem.state.layer_idx;
            for (SupportElement *elem = &first_elem; elem != last_successfull_layer; elem = &move_bounds[++ parent_layer_idx][elem->parents.front()]) {
                assert(! elem->state.deleted);
                elem->state.deleted = true;
            }
        }
        // Guess a point inside the influence area, in which the branch will be placed in.
        const Point best = move_inside_if_outside(last_successfull_layer->influence_area, last_successfull_layer->state.next_position);
        last_successfull_layer->state.result_on_layer = best;
        BOOST_LOG_TRIVIAL(debug) << "Added gracious Support On Model Point (" << best.x() << "," << best.y() << "). The current layer is " << last_successfull_layer;
    }
}

// Remove elements marked as "deleted", update indices to parents.
static void remove_deleted_elements(std::vector<SupportElements> &move_bounds)
{
    std::vector<int32_t> map_parents;
    std::vector<int32_t> map_current;
    for (LayerIndex layer_idx = LayerIndex(move_bounds.size()) - 1; layer_idx >= 0; -- layer_idx) {
        SupportElements &layer = move_bounds[layer_idx];
        map_current.clear();
        for (int32_t i = 0; i < int32_t(layer.size());) {
            SupportElement &element = layer[i];
            if (element.state.deleted) {
                if (map_current.empty()) {
                    // Initialize with identity map.
                    map_current.assign(layer.size(), 0);
                    std::iota(map_current.begin(), map_current.end(), 0);
                }
                // Delete all "deleted" elements from the end of the layer vector.
                while (i < int32_t(layer.size()) && layer.back().state.deleted) {
                    layer.pop_back();
                    // Mark as deleted in the map.
                    map_current[layer.size()] = -1;
                }
                assert(i == layer.size() || i + 1 < layer.size());
                if (i + 1 < int32_t(layer.size())) {
                    element = std::move(layer.back());
                    layer.pop_back();
                    // Mark the current element as deleted.
                    map_current[i] = -1;
                    // Mark the moved element as moved to index i.
                    map_current[layer.size()] = i;
                }
            } else {
                // Current element is not deleted. Update its parent indices.
                if (! map_parents.empty())
                    for (int32_t &parent_idx : element.parents)
                        parent_idx = map_parents[parent_idx];
                ++ i;
            }
        }
        std::swap(map_current, map_parents);
    }
}

/*!
 * \brief Set the result_on_layer point for all influence areas
 *
 * \param move_bounds[in,out] All currently existing influence areas
 */
static void create_nodes_from_area(
    const TreeModelVolumes       &volumes,
    const TreeSupportSettings    &config,
    std::vector<SupportElements> &move_bounds,
    std::function<void()>         throw_on_cancel)
{
    // Initialize points on layer 0, with a "random" point in the influence area.
    // Point is chosen based on an inaccurate estimate where the branches will split into two, but every point inside the influence area would produce a valid result.
    {
        SupportElements *layer_above = move_bounds.size() > 1 ? &move_bounds[1] : nullptr;
        if (layer_above) {
            for (SupportElement &elem : *layer_above)
                elem.state.marked = false;
        }
        for (SupportElement &init : move_bounds.front()) {
            init.state.result_on_layer = move_inside_if_outside(init.influence_area, init.state.next_position);
            // Also set the parent nodes, as these will be required for the first iteration of the loop below and mark the parent nodes.
            set_points_on_areas(init, layer_above);
        }
    }

    throw_on_cancel();

    for (LayerIndex layer_idx = 1; layer_idx < LayerIndex(move_bounds.size()); ++ layer_idx) {
        auto &layer       = move_bounds[layer_idx];
        auto *layer_above = layer_idx + 1 < LayerIndex(move_bounds.size()) ? &move_bounds[layer_idx + 1] : nullptr;
        if (layer_above)
            for (SupportElement &elem : *layer_above)
                elem.state.marked = false;
        for (SupportElement &elem : layer) {
            assert(! elem.state.deleted);
            assert(elem.state.layer_idx == layer_idx);
            // check if the resulting center point is not yet set
            if (! elem.state.result_on_layer_is_set()) {
                if (elem.state.to_buildplate || (elem.state.distance_to_top < config.min_dtt_to_model && ! elem.state.supports_roof)) {
                    if (elem.state.to_buildplate) {
                        BOOST_LOG_TRIVIAL(warning) << "Uninitialized Influence area targeting " << elem.state.target_position.x() << "," << elem.state.target_position.y()
                                                   << ") "
                            "at target_height: " << elem.state.target_height << " layer: " << layer_idx;
                        tree_supports_show_error("Uninitialized support element! A branch could be missing or exist partially."sv, true);
                    }
                    // we dont need to remove yet the parents as they will have a lower dtt and also no result_on_layer set
                    elem.state.deleted = true;
                } else {
                    // set the point where the branch will be placed on the model
                    if (elem.state.to_model_gracious)
                        set_to_model_contact_to_model_gracious(volumes, config, move_bounds, elem, throw_on_cancel);
                    else
                        set_to_model_contact_simple(elem);
                }
            }
            if (! elem.state.deleted && ! elem.state.marked && elem.state.target_height == layer_idx)
                // Just a tip surface with no supporting element.
                elem.state.deleted = true;
            if (elem.state.deleted) {
                for (int32_t parent_idx : elem.parents)
                    // When the roof was not able to generate downwards enough, the top elements may have not moved, and have result_on_layer already set.
                    // As this branch needs to be removed => all parents result_on_layer have to be invalidated.
                    (*layer_above)[parent_idx].state.result_on_layer_reset();
            }
            if (! elem.state.deleted) {
                // Element is valid now setting points in the layer above and mark the parent nodes.
                set_points_on_areas(elem, layer_above);
            }
        }
        throw_on_cancel();
    }

#ifndef NDEBUG
    // Verify the tree connectivity including the branch slopes.
    for (LayerIndex layer_idx = 0; layer_idx + 1 < LayerIndex(move_bounds.size()); ++ layer_idx) {
        auto &layer = move_bounds[layer_idx];
        auto &above = move_bounds[layer_idx + 1];
        for (SupportElement &elem : layer)
            if (! elem.state.deleted) {
                for (int32_t iparent : elem.parents) {
                    SupportElement &parent = above[iparent];
                    assert(! parent.state.deleted);
                    assert(elem.state.result_on_layer_is_set() == parent.state.result_on_layer_is_set());
                    if (elem.state.result_on_layer_is_set()) {
                        double radius_increase = support_element_radius(config, elem) - support_element_radius(config, parent);
                        assert(radius_increase >= 0);
                        double shift = (elem.state.result_on_layer - parent.state.result_on_layer).cast<double>().norm();
                        //FIXME this assert fails a lot. Is it correct?
//                        assert(shift < radius_increase + 2. * config.maximum_move_distance_slow);
                    }
                }
            }
        }
#endif // NDEBUG

    remove_deleted_elements(move_bounds);

#ifndef NDEBUG
    // Verify the tree connectivity including the branch slopes.
    for (LayerIndex layer_idx = 0; layer_idx + 1 < LayerIndex(move_bounds.size()); ++ layer_idx) {
        auto &layer = move_bounds[layer_idx];
        auto &above = move_bounds[layer_idx + 1];
        for (SupportElement &elem : layer) {
            assert(! elem.state.deleted);
            for (int32_t iparent : elem.parents) {
                SupportElement &parent = above[iparent];
                assert(! parent.state.deleted);
                assert(elem.state.result_on_layer_is_set() == parent.state.result_on_layer_is_set());
                if (elem.state.result_on_layer_is_set()) {
                    double radius_increase = support_element_radius(config, elem) - support_element_radius(config, parent);
                    assert(radius_increase >= 0);
                    double shift = (elem.state.result_on_layer - parent.state.result_on_layer).cast<double>().norm();
                    //FIXME this assert fails a lot. Is it correct?
//                    assert(shift < radius_increase + 2. * config.maximum_move_distance_slow);
                }
            }
        }
    }
#endif // NDEBUG
}

template<bool flip_normals>
void triangulate_fan(indexed_triangle_set &its, int ifan, int ibegin, int iend)
{
    // at least 3 vertices, increasing order.
    assert(ibegin + 3 <= iend);
    assert(ibegin >= 0 && iend <= its.vertices.size());
    assert(ifan >= 0 && ifan < its.vertices.size());
    int num_faces = iend - ibegin;
    its.indices.reserve(its.indices.size() + num_faces * 3);
    for (int v = ibegin, u = iend - 1; v < iend; u = v ++) {
        if (flip_normals)
            its.indices.push_back({ ifan, u, v });
        else
            its.indices.push_back({ ifan, v, u });
    }
}

static void triangulate_strip(indexed_triangle_set &its, int ibegin1, int iend1, int ibegin2, int iend2)
{
    // at least 3 vertices, increasing order.
    assert(ibegin1 + 3 <= iend1);
    assert(ibegin1 >= 0 && iend1 <= its.vertices.size());
    assert(ibegin2 + 3 <= iend2);
    assert(ibegin2 >= 0 && iend2 <= its.vertices.size());
    int n1 = iend1 - ibegin1;
    int n2 = iend2 - ibegin2;
    its.indices.reserve(its.indices.size() + (n1 + n2) * 3);

    // For the first vertex of 1st strip, find the closest vertex on the 2nd strip.
    int istart2 = ibegin2;
    {
        const Vec3f &p1    = its.vertices[ibegin1];
        auto         d2min = std::numeric_limits<float>::max();
        for (int i = ibegin2; i < iend2; ++ i) {
            const Vec3f &p2 = its.vertices[i];
            const float d2  = (p2 - p1).squaredNorm();
            if (d2 < d2min) {
                d2min = d2;
                istart2 = i;
            }
        }
    }

    // Now triangulate the strip zig-zag fashion taking always the shortest connection if possible.
    for (int u = ibegin1, v = istart2; n1 > 0 || n2 > 0;) {
        bool take_first;
        int u2, v2;
        auto update_u2 = [&u2, u, ibegin1, iend1]() {
            u2 = u;
            if (++ u2 == iend1)
                u2 = ibegin1;
        };
        auto update_v2 = [&v2, v, ibegin2, iend2]() {
            v2 = v;
            if (++ v2 == iend2)
                v2 = ibegin2;
        };
        if (n1 == 0) {
            take_first = false;
            update_v2();
        } else if (n2 == 0) {
            take_first = true;
            update_u2();
        } else {
            update_u2();
            update_v2();
            float l1 = (its.vertices[u2] - its.vertices[v]).squaredNorm();
            float l2 = (its.vertices[v2] - its.vertices[u]).squaredNorm();
            take_first = l1 < l2;
        }
        if (take_first) {
            its.indices.push_back({ u, u2, v });
            -- n1;
            u = u2;
        } else {
            its.indices.push_back({ u, v2, v });
            -- n2;
            v = v2;
        }
    }
}

// Discretize 3D circle, append to output vector, return ranges of indices of the points added.
static std::pair<int, int> discretize_circle(const Vec3f &center, const Vec3f &normal, const float radius, const float eps, std::vector<Vec3f> &pts)
{
    // Calculate discretization step and number of steps.
    float angle_step = 2. * acos(1. - eps / radius);
    auto  nsteps     = int(ceil(2 * M_PI / angle_step));
    angle_step = 2 * M_PI / nsteps;

    // Prepare coordinate system for the circle plane.
    Vec3f x = normal.cross(Vec3f(0.f, -1.f, 0.f)).normalized();
    Vec3f y = normal.cross(x).normalized();
    assert(std::abs(x.cross(y).dot(normal) - 1.f) < EPSILON);

    // Discretize the circle.
    int begin = int(pts.size());
    pts.reserve(pts.size() + nsteps);
    float angle = 0;
    x *= radius;
    y *= radius;
    for (int i = 0; i < nsteps; ++ i) {
        pts.emplace_back(center + x * cos(angle) + y * sin(angle));
        angle += angle_step;
    }
    return { begin, int(pts.size()) };
}

// A fork may move up only as far as *all* of its incoming limbs allow.
// Keep the established XY corridors, tip positions, model seats and feet.
// Lifting a fork replaces parallel lengths of its arms by one shared stem.
using ForkLifts = std::unordered_map<const SupportElement *, double>;

static ForkLifts raise_organic_forks(
    const PrintObject &object, const TreeSupport &support, const TreeSupportSettings &cfg,
    const SupportParameters &params, const SupportGeneratorLayersPtr &caps, const SupportGeneratorLayersPtr &interfaces,
    const std::vector<std::pair<SupportElement *, int>> &nodes, const std::vector<size_t> &offsets,
    const std::vector<bool> &rooted, const std::function<void()> &cancel)
{
    ForkLifts result;
    if (nodes.empty() || !cfg.raft_layers.empty() || cfg.maximum_move_distance <= cfg.maximum_move_distance_slow ||
        cfg.maximum_move_distance_slow <= 0 || cfg.layer_height <= 0 || cfg.support_line_width <= 0)
        return result;

    const auto &sp = object.slicing_parameters();
    const double pitch = unscaled<double>(cfg.layer_height);
    // Both limits are in internal XY units per mm of vertical drop.
    const double slope = cfg.maximum_move_distance / pitch;
    const double taper = cfg.branch_radius_increase_per_layer / pitch;
    const double stretch = double(cfg.maximum_move_distance_slow) / cfg.maximum_move_distance;
    const auto &model = object.layers();
    // Do not treat ordinal indices of adaptive layers as physical heights.
    for (size_t i = 0; i < model.size(); ++i)
        if (std::abs(model[i]->print_z - layer_z(sp, cfg, i)) > EPSILON)
            return result;

    // Index occupied XY cells by height. Cover every touched boundary
    // cell, then fill each row by parity. Do not connect distant edges of
    // a concave part across an open corridor.
    const double cell = std::max({ double(cfg.branch_radius), 2. * cfg.support_line_width, 0.5 * double(cfg.xy_distance) });
    const auto bin = [cell](double x) { return int(std::floor(x / cell)); };
    struct Range { LayerIndex first, last; };
    std::unordered_map<Point, std::vector<Range>, PointHash> occupied;
    const auto mark = [&](const Polygon &poly, LayerIndex layer) {
        if (poly.empty())
            return;
        const BoundingBox box = get_extents(poly);
        const int first = bin(box.min.y());
        std::vector<std::vector<double>> crossings(size_t(bin(box.max.y()) - first + 1));
        const auto span = [&](int y, double left, double right) {
            for (int x = bin(left); x <= bin(right); ++x) {
                auto &column = occupied[Point(x, y)];
                if (column.empty() || column.back().last + 1 < layer)
                    column.push_back({layer, layer});
                else
                    column.back().last = layer;
            }
        };
        Point a = poly.points.back();
        for (const Point &b : poly.points) {
            const Point &lo = a.y() < b.y() ? a : b, &hi = a.y() < b.y() ? b : a;
            const double dx = double(hi.x()) - lo.x(), dy = double(hi.y()) - lo.y();
            const auto x_at = [&](double y) { return lo.x() + dx * ((y - lo.y()) / dy); };
            double x = lo.x();
            for (int y = bin(lo.y()); y <= bin(hi.y()); ++y) {
                const double end = (y + 1.) * cell < hi.y() ? x_at((y + 1.) * cell) : hi.x();
                span(y, std::min(x, end), std::max(x, end));
                const double mid = (y + .5) * cell;
                if (lo.y() <= mid && mid < hi.y())
                    crossings[size_t(y - first)].push_back(x_at(mid));
                x = end;
            }
            a = b;
        }
        for (size_t j = 0; j < crossings.size(); ++j) {
            auto &row = crossings[j];
            std::sort(row.begin(), row.end());
            for (size_t k = 1; k < row.size(); k += 2)
                span(first + int(j), row[k - 1], row[k]);
        }
    };
    const auto &blockers = support.contact_blockers();
    for (size_t i = 0; i < std::max(model.size(), offsets.size() - 1); ++i) {
        cancel();
        if (i < model.size())
            for (const ExPolygon &p : model[i]->lslices)
                mark(p.contour, LayerIndex(i));
        if (i < blockers.size())
            for (const Polygon &p : blockers[i])
                mark(p, LayerIndex(i));
        for (const auto *group : {&caps, &interfaces})
            if (i < group->size() && (*group)[i])
                for (const Polygon &p : (*group)[i]->polygons)
                    mark(p, LayerIndex(i));
    }

    // Reserve a bead on either side of a joint and a full interface
    // stack above and below the entire branch envelope.
    const double collar = double(cfg.xy_distance) + 2. * cfg.support_line_width;
    const double pad = std::max(sp.gap_object_support, sp.gap_support_object) +
        (2 + std::max(params.num_top_interface_layers, params.num_bottom_interface_layers)) * pitch;
    std::vector<double> lift(nodes.size());
    std::vector<double> z(offsets.size() - 1);
    for (size_t i = 0; i < z.size(); ++i)
        z[i] = layer_z(sp, cfg, LayerIndex(i));

    // Propagate the available vertical distance from each tip towards the
    // plate. No segment can use more than its actual lateral headroom.
    for (size_t i = z.size(); i-- > 1;) {
        cancel();
        for (size_t j = offsets[i]; j < offsets[i + 1]; ++j) {
            const SupportElement &node = *nodes[j].first;
            const auto &state = node.state;
            if (!rooted[j] || node.parents.empty() || state.clipped_profile || state.use_min_xy_dist ||
                state.distance_to_top <= cfg.tip_layers || state.has_pending_roof_recovery())
                continue;
            const coord_t radius = support_element_radius(cfg, node);
            if (radius < cfg.branch_radius)
                continue;
            double room = std::min(z[i] - z.front(), z.back() - z[i]);
            for (int32_t parent : node.parents) {
                const size_t k = offsets[i + 1] + parent;
                const SupportElement &arm = *nodes[k].first;
                const double reach = (state.result_on_layer - arm.state.result_on_layer).cast<double>().norm();
                const double growth = std::max(0., double(radius) - support_element_radius(cfg, arm));
                const double height = z[i + 1] - z[i];
                // Lifting the fork also reduces radial growth. Charge for
                // both effects, retaining at least half the original pitch.
                const double spare = (height * slope + growth - reach) / (slope + taper);
                room = std::min(room, lift[k] + std::clamp(spare, 0., height * 0.5));
            }
            if (room <= EPSILON)
                continue;
            const double dz = unscaled<double>(radius) + pad;
            const double width = radius + collar;
            const Point &p = state.result_on_layer;
            const LayerIndex lowest = layer_idx_floor(sp, cfg, z[i] - dz);
            for (int y = bin(p.y() - width); y <= bin(p.y() + width) && room > EPSILON; ++y)
                for (int x = bin(p.x() - width); x <= bin(p.x() + width) && room > EPSILON; ++x) {
                    const auto it = occupied.find(Point(x, y));
                    if (it == occupied.end())
                        continue;
                    const auto &levels = it->second;
                    const auto above = std::lower_bound(levels.begin(), levels.end(), lowest,
                        [](const Range &r, LayerIndex lo) { return r.last < lo; });
                    if (above != levels.end())
                        room = std::min(room, layer_z(sp, cfg, above->first) - dz - z[i]);
                }
            lift[j] = std::max(0., room);
        }
    }
    // Limit expansion towards each fixed anchor on the return pass.
    // A shared node gets one physical position for every incident tube.
    for (size_t i = 1; i < z.size(); ++i) {
        cancel();
        for (size_t j = offsets[i]; j < offsets[i + 1]; ++j) {
            if (lift[j] <= EPSILON || nodes[j].second < 0)
                continue;
            const size_t below = offsets[i - 1] + nodes[j].second;
            lift[j] = std::min(lift[j], lift[below] + (z[i] - z[i - 1]) * stretch);
            result.emplace(nodes[j].first, lift[j]);
        }
    }
    return result;
}

// Returns Z span of the generated mesh.
static std::pair<float, float> extrude_branch(
    const std::vector<const SupportElement*>&path,
    const TreeSupportSettings               &config,
    const SlicingParameters                 &slicing_params,
    const ForkLifts                         &lifts,
    bool                                     has_root,
    indexed_triangle_set                    &result)
{
    Vec3d p1, p2, p3;
    Vec3d v1, v2;
    Vec3d nprev;
    Vec3d ncurrent;
    assert(path.size() >= 2);
    static constexpr const float eps = 0.015f;
    std::pair<int, int> prev_strip;
    float zmin = 0;
    float zmax = 0;
    const auto lift = [&](const SupportElement &node) {
        const auto it = lifts.find(&node);
        return it == lifts.end() ? 0. : it->second;
    };
    const auto position = [&](const SupportElement &node) {
        return to_3d(unscaled<double>(node.state.result_on_layer), layer_z(slicing_params, config, node.state.layer_idx) + lift(node));
    };
    const auto tube_radius = [&](const SupportElement &node) {
        const coord_t radius = support_element_radius(config, node);
        const double rise = lift(node);
        if (rise <= 0.)
            return unscaled<float>(radius);
        // Radius growth depends on the physical drop from the tip.
        return unscaled<float>(coord_t(std::max(double(config.branch_radius),
            radius - rise * config.branch_radius_increase_per_layer / slicing_params.layer_height)));
    };

    for (size_t ipath = 1; ipath < path.size(); ++ ipath) {
        const SupportElement &prev    = *path[ipath - 1];
        const SupportElement &current = *path[ipath];
        assert(prev.state.layer_idx + 1 == current.state.layer_idx);
        p1 = position(prev);
        p2 = position(current);
        v1 = (p2 - p1).normalized();
        if (ipath == 1) {
            nprev = v1;
            float radius     = tube_radius(prev);
            if (has_root && prev.state.layer_idx == 0) {
                // Orca: Buildplate roots need a flat foot. A rounded cap can extend far
                // below the bed and make the first layer slice cut unrelated trunk geometry.
                const Vec3f normal(0.f, 0.f, 1.f);
                const Vec3f bottom_center(float(p1.x()), float(p1.y()), 0.f);
                const Vec3f top_center(float(p1.x()), float(p1.y()), float(p1.z()));
                int ifan = int(result.vertices.size());
                result.vertices.emplace_back(bottom_center);
                std::pair<int, int> bottom_strip = discretize_circle(bottom_center, normal, radius, eps, result.vertices);
                triangulate_fan<false>(result, ifan, bottom_strip.first, bottom_strip.second);
                prev_strip = discretize_circle(top_center, normal, radius, eps, result.vertices);
                triangulate_strip(result, bottom_strip.first, bottom_strip.second, prev_strip.first, prev_strip.second);
                zmin = 0.f;
            } else {
                // Extrude the bottom half sphere.
                float angle_step = 2. * acos(1. - eps / radius);
                auto  nsteps     = int(ceil(M_PI / (2. * angle_step)));
                angle_step       = M_PI / (2. * nsteps);
                int   ifan       = int(result.vertices.size());
                result.vertices.emplace_back((p1 - nprev * radius).cast<float>());
                zmin = result.vertices.back().z();
                float angle = angle_step;
                for (int i = 1; i < nsteps; ++ i, angle += angle_step) {
                    std::pair<int, int> strip = discretize_circle((p1 - nprev * radius * cos(angle)).cast<float>(), nprev.cast<float>(), radius * sin(angle), eps, result.vertices);
                    if (i == 1)
                        triangulate_fan<false>(result, ifan, strip.first, strip.second);
                    else
                        triangulate_strip(result, prev_strip.first, prev_strip.second, strip.first, strip.second);

                    prev_strip = strip;
                }
            }
        }
        if (ipath + 1 == path.size()) {
            // End of the tube.
            ncurrent = v1;
            // Extrude the top half sphere.
            float radius = tube_radius(current);
            float angle_step = 2. * acos(1. - eps / radius);
            auto  nsteps = int(ceil(M_PI / (2. * angle_step)));
            angle_step = M_PI / (2. * nsteps);
            auto angle = float(M_PI / 2.);
            for (int i = 0; i < nsteps; ++ i, angle -= angle_step) {
                std::pair<int, int> strip = discretize_circle((p2 + ncurrent * radius * cos(angle)).cast<float>(), ncurrent.cast<float>(), radius * sin(angle), eps, result.vertices);
                triangulate_strip(result, prev_strip.first, prev_strip.second, strip.first, strip.second);
//                sprintf(fname, "d:\\temp\\meshes\\tree-partial-%d.obj", ++ irun);
//                its_write_obj(result, fname);
                prev_strip = strip;
            }
            int ifan = int(result.vertices.size());
            result.vertices.emplace_back((p2 + ncurrent * radius).cast<float>());
            zmax = result.vertices.back().z();
            triangulate_fan<true>(result, ifan, prev_strip.first, prev_strip.second);
//            sprintf(fname, "d:\\temp\\meshes\\tree-partial-%d.obj", ++ irun);
//            its_write_obj(result, fname);
        } else {
            const SupportElement &next = *path[ipath + 1];
            assert(current.state.layer_idx + 1 == next.state.layer_idx);
            p3 = position(next);
            v2 = (p3 - p2).normalized();
            ncurrent = (v1 + v2).normalized();
            float radius = tube_radius(current);
            std::pair<int, int> strip = discretize_circle(p2.cast<float>(), ncurrent.cast<float>(), radius, eps, result.vertices);
            triangulate_strip(result, prev_strip.first, prev_strip.second, strip.first, strip.second);
            prev_strip = strip;
//            sprintf(fname, "d:\\temp\\meshes\\tree-partial-%d.obj", ++irun);
//            its_write_obj(result, fname);
        }
#if 0
        if (circles_intersect(p1, nprev, support_element_radius(settings, prev), p2, ncurrent, support_element_radius(settings, current))) {
            // Cannot connect previous and current slice using a simple zig-zag triangulation,
            // because the two circles intersect.

        } else {
            // Continue with chaining.

        }
#endif
    }

    return std::make_pair(zmin, zmax);
}


#ifdef TREE_SUPPORT_ORGANIC_NUDGE_NEW

// New version using per layer AABB trees of lines for nudging spheres away from an object.
static void organic_smooth_branches_avoid_collisions(
    const PrintObject                                   &print_object,
    const TreeModelVolumes                              &volumes,
    const TreeSupportSettings                           &config,
    std::vector<SupportElements>                        &move_bounds,
    const std::vector<std::pair<SupportElement*, int>>  &elements_with_link_down,
    const std::vector<size_t>                           &linear_data_layers,
    std::function<void()>                                throw_on_cancel)
{
    struct LayerCollisionCache {
        std::vector<Linef> lines;
        AABBTreeIndirect::Tree<2, double> aabbtree_lines;
        bool             empty() const { return this->lines.empty(); }
    };
    if (elements_with_link_down.empty())
        return;
    std::vector<LayerCollisionCache> layer_collision_cache(elements_with_link_down.back().first->state.layer_idx + 1);
    const SlicingParameters &slicing_params = print_object.slicing_parameters();
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layer_collision_cache.size()),
        [&](const tbb::blocked_range<size_t> &range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                if (linear_data_layers[layer_idx] == linear_data_layers[layer_idx + 1])
                    continue;
                const auto collision = volumes.get_collision_lower_bound_area(LayerIndex(layer_idx), 0);
                assert(collision.has_value());
                LayerCollisionCache &layer = layer_collision_cache[layer_idx];
                const Lines lines = to_lines(collision->second.get());
                layer.lines.reserve(lines.size());
                for (const Line &line : lines)
                    layer.lines.push_back({ unscaled<double>(line.a), unscaled<double>(line.b) });
                layer.aabbtree_lines = AABBTreeLines::build_aabb_tree_over_indexed_lines(layer.lines);
                throw_on_cancel();
            }
        });

    struct CollisionSphere {
        const SupportElement& element;
        int                   element_below_id;
        const bool            locked;
        coord_t               scaled_radius;
        float                 radius;
        float                 z;
        // The collision geometry is fixed throughout smoothing.
        Vec2f                 collision_origin{Vec2f::Constant(std::numeric_limits<float>::quiet_NaN())};
        Vec2f                 last_collision;
        double                last_collision_depth;
        // Minimum Z for which the sphere collision will be evaluated.
        // Limited by the minimum sloping angle and by the bottom of the tree.
        float                 min_z{ -std::numeric_limits<float>::max() };
        // Maximum Z for which the sphere collision will be evaluated.
        // Limited by the minimum sloping angle and by the tip of the current branch.
        float                 max_z{ std::numeric_limits<float>::max() };
        uint32_t              layer_begin;
        uint32_t              layer_end;
    };

    std::vector<CollisionSphere> collision_spheres;
    collision_spheres.reserve(elements_with_link_down.size());
    std::vector<Vec2f> positions;
    positions.reserve(elements_with_link_down.size());
    for (const std::pair<SupportElement*, int> &element_with_link : elements_with_link_down) {
        const SupportElement &element   = *element_with_link.first;
        const int             link_down = element_with_link.second;
        const coord_t         radius = support_element_radius(config, element);
        collision_spheres.push_back({
            element,
            link_down,
            // locked
            element.parents.empty() || (link_down == -1 && element.state.layer_idx > 0),
            radius, unscaled<float>(radius),
            float(layer_z(slicing_params, config, element.state.layer_idx))
        });
        positions.emplace_back(unscaled<float>(element.state.result_on_layer));
        // Update min_z coordinate to min_z of the tree below.
        CollisionSphere &collision_sphere = collision_spheres.back();
        if (link_down != -1) {
            const size_t offset_below = linear_data_layers[element.state.layer_idx - 1];
            collision_sphere.min_z = collision_spheres[offset_below + link_down].min_z;
        } else
            collision_sphere.min_z = collision_sphere.z;
    }
    // Update max_z by propagating max_z from the tips of the branches.
    for (int collision_sphere_id = int(collision_spheres.size()) - 1; collision_sphere_id >= 0; -- collision_sphere_id) {
        CollisionSphere &collision_sphere = collision_spheres[collision_sphere_id];
        if (collision_sphere.element.parents.empty())
            // Tip
            collision_sphere.max_z = collision_sphere.z;
        else {
            // Below tip
            const size_t offset_above = linear_data_layers[collision_sphere.element.state.layer_idx + 1];
            for (auto iparent : collision_sphere.element.parents) {
                float parent_z = collision_spheres[offset_above + iparent].max_z;
//                    collision_sphere.max_z = collision_sphere.max_z == std::numeric_limits<float>::max() ? parent_z : std::max(collision_sphere.max_z, parent_z);
                collision_sphere.max_z = std::min(collision_sphere.max_z, parent_z);
            }
        }
    }
    // Update min_z / max_z to limit the search Z span of a given sphere for collision detection.
    for (CollisionSphere &collision_sphere : collision_spheres) {
        //FIXME limit the collision span by the tree slope.
        collision_sphere.min_z = std::max(collision_sphere.min_z, collision_sphere.z - collision_sphere.radius);
        collision_sphere.max_z = std::min(collision_sphere.max_z, collision_sphere.z + collision_sphere.radius);
        collision_sphere.layer_begin = std::min(collision_sphere.element.state.layer_idx, layer_idx_ceil(slicing_params, config, collision_sphere.min_z));
        assert(collision_sphere.layer_begin < layer_collision_cache.size());
        collision_sphere.layer_end   = std::min(LayerIndex(layer_collision_cache.size()), std::max(collision_sphere.element.state.layer_idx, layer_idx_floor(slicing_params, config, collision_sphere.max_z)) + 1);
    }

    throw_on_cancel();

    static constexpr const double collision_extra_gap = 0.1;
    static constexpr const double max_nudge_collision_avoidance = 0.5;
    static constexpr const double max_nudge_smoothing = 0.2;
    static constexpr const size_t num_iter = 100; // 1000;

    // Orca:
    // Collision and Laplacian smoothing run iteratively; keep each candidate reachable from linked upper/lower layers to avoid accumulated drift.
    auto limit_candidate_to_linked_layers = [&collision_spheres, &linear_data_layers, &config, &positions](
            size_t collision_sphere_id, const Vec2d &current_pos, Vec2d candidate) {
        auto constrain_to_anchor = [](Vec2d candidate, const Vec2d &current_pos, const Vec2d &anchor, double allowed_shift) {
            const Vec2d delta = candidate - anchor;
            const double candidate_dist = delta.norm();
            const double current_dist   = (current_pos - anchor).norm();
            allowed_shift = std::max(allowed_shift, current_dist);
            return candidate_dist > allowed_shift && candidate_dist > EPSILON ?
                anchor + delta * (allowed_shift / candidate_dist) :
                candidate;
        };

        const CollisionSphere &sphere = collision_spheres[collision_sphere_id];
        const LayerIndex layer_idx = sphere.element.state.layer_idx;
        const double current_radius = double(sphere.scaled_radius);
        const double maximum_move_distance_slow = double(config.maximum_move_distance_slow);

        if (sphere.element_below_id != -1 && layer_idx > 0) {
            const size_t lower_id = linear_data_layers[layer_idx - 1] + size_t(sphere.element_below_id);
            if (lower_id < collision_spheres.size()) {
                const CollisionSphere &lower = collision_spheres[lower_id];
                const double lower_radius = double(lower.scaled_radius);
                const double allowed_shift = unscaled<double>(std::max(0., lower_radius - current_radius) + maximum_move_distance_slow);
                candidate = constrain_to_anchor(candidate, current_pos, positions[lower_id].cast<double>(), allowed_shift);
            }
        }

        const LayerIndex upper_layer_idx = layer_idx + 1;
        if (!sphere.element.parents.empty() && upper_layer_idx < LayerIndex(linear_data_layers.size())) {
            const size_t upper_offset = linear_data_layers[upper_layer_idx];
            for (int32_t parent_idx : sphere.element.parents) {
                const size_t upper_id = upper_offset + size_t(parent_idx);
                if (upper_id >= collision_spheres.size())
                    continue;
                const CollisionSphere &upper = collision_spheres[upper_id];
                const double upper_radius = double(upper.scaled_radius);
                const double allowed_shift = unscaled<double>(std::max(0., current_radius - upper_radius) + maximum_move_distance_slow);
                candidate = constrain_to_anchor(candidate, current_pos, positions[upper_id].cast<double>(), allowed_shift);
            }
        }

        return candidate;
    };

    // Read all neighbours from the same iteration. Each worker writes only
    // its own XY pair; locked anchors stay fixed in both buffers.
    std::vector<Vec2f> next_positions = positions;
    enum SmoothingResult : unsigned { CollisionPending = 1, PositionChanged = 2 };
    for (size_t iter = 0; iter < num_iter; ++ iter) {
        const unsigned result = tbb::parallel_reduce(tbb::blocked_range<size_t>(0, collision_spheres.size()), 0u,
            [&](const tbb::blocked_range<size_t> &range, unsigned status) {
            for (size_t collision_sphere_id = range.begin(); collision_sphere_id < range.end(); ++ collision_sphere_id)
                if (CollisionSphere &collision_sphere = collision_spheres[collision_sphere_id]; ! collision_sphere.locked) {
                    const Vec2f position = positions[collision_sphere_id];
                    Vec2f updated = position;
                    if (position != collision_sphere.collision_origin) {
                        collision_sphere.collision_origin = position;
                        collision_sphere.last_collision_depth = -std::numeric_limits<double>::max();
                        const Vec2d center = position.cast<double>();
                        for (uint32_t layer_id = collision_sphere.layer_begin; layer_id != collision_sphere.layer_end; ++layer_id) {
                            double dz = (layer_id - collision_sphere.element.state.layer_idx) * slicing_params.layer_height;
                            if (double r2 = sqr(collision_sphere.radius) - sqr(dz); r2 > 0) {
                                if (const LayerCollisionCache &layer = layer_collision_cache[layer_id]; !layer.empty()) {
                                    size_t hit_idx_out;
                                    Vec2d hit_point_out;
                                    if (double dist = sqrt(AABBTreeLines::squared_distance_to_indexed_lines(
                                        layer.lines, layer.aabbtree_lines, center, hit_idx_out, hit_point_out, r2)); dist >= 0.) {
                                        const double collision_depth = sqrt(r2) - dist;
                                        if (collision_depth > collision_sphere.last_collision_depth) {
                                            collision_sphere.last_collision_depth = collision_depth;
                                            collision_sphere.last_collision = hit_point_out.cast<float>();
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (collision_sphere.last_collision_depth > 0) {
                        // Collision detected to be removed.
                        // Nudge the circle center away from the collision.
                        if (collision_sphere.last_collision_depth > EPSILON)
                            // a little bit of hysteresis to detect end of
                            status |= CollisionPending;
                        // Limit collision-avoidance nudge per iteration.
                        double nudge_dist = std::min(std::max(0., collision_sphere.last_collision_depth + collision_extra_gap), max_nudge_collision_avoidance);
                        Vec2d nudge_vector = (position - collision_sphere.last_collision).cast<double>().normalized() * nudge_dist;
                        Vec2d candidate = position.cast<double>() + nudge_vector * nudge_dist;
                        updated = limit_candidate_to_linked_layers(collision_sphere_id, position.cast<double>(), candidate).cast<float>();
                    }
                    // Laplacian smoothing
                    Vec2d avg{ 0, 0 };
                    //const SupportElements &above = move_bounds[collision_sphere.element.state.layer_idx + 1];
                    const size_t           offset_above = linear_data_layers[collision_sphere.element.state.layer_idx + 1];
                    double weight = 0.;
                    for (auto iparent : collision_sphere.element.parents) {
                        double w = collision_sphere.radius;
                        avg += w * positions[offset_above + iparent].cast<double>();
                        weight += w;
                    }
                    if (collision_sphere.element_below_id != -1) {
                        const size_t offset_below = linear_data_layers[collision_sphere.element.state.layer_idx - 1];
                        const double w = weight; //  support_element_radius(config, move_bounds[element.state.layer_idx - 1][below]);
                        avg += w * positions[offset_below + collision_sphere.element_below_id].cast<double>();
                        weight += w;
                    }
                    avg /= weight;
                    static constexpr const double smoothing_factor = 0.5;
                    Vec2d old_pos = updated.cast<double>();
                    Vec2d new_pos = (1. - smoothing_factor) * old_pos + smoothing_factor * avg;
                    Vec2d shift   = new_pos - old_pos;
                    double nudge_dist_max = shift.norm();
                    // Limit Laplacian smoothing nudge per iteration.
                    double nudge_dist = std::min(std::max(0., nudge_dist_max), max_nudge_smoothing);
                    if (nudge_dist > 0.) {
                        Vec2d candidate = old_pos + shift * (nudge_dist / nudge_dist_max);
                        updated = limit_candidate_to_linked_layers(collision_sphere_id, old_pos, candidate).cast<float>();
                    }

                    next_positions[collision_sphere_id] = updated;
                    if (position != updated)
                        status |= PositionChanged;
                    throw_on_cancel();
                }
            return status;
        }, std::bit_or<unsigned>{});
        positions.swap(next_positions);
        // Once every node is stationary, repeating the same step cannot move it.
        if (result != (CollisionPending | PositionChanged))
            break;
    }

    for (size_t i = 0; i < collision_spheres.size(); ++ i)
        elements_with_link_down[i].first->state.result_on_layer = scaled<coord_t>(positions[i]);
}
#else // TREE_SUPPORT_ORGANIC_NUDGE_NEW
// Old version using OpenVDB, works but it is extremely slow for complex meshes.
static void organic_smooth_branches_avoid_collisions(
    const PrintObject                                   &print_object,
    const TreeModelVolumes                              &volumes,
    const TreeSupportSettings                           &config,
    std::vector<SupportElements>                        &move_bounds,
    const std::vector<std::pair<SupportElement*, int>>  &elements_with_link_down,
    const std::vector<size_t>                           &linear_data_layers,
    std::function<void()>                                throw_on_cancel)
{
    TriangleMesh mesh = print_object.model_object()->raw_mesh();
    mesh.transform(print_object.trafo_centered());
    double scale = 10.;
    openvdb::FloatGrid::Ptr grid = mesh_to_grid(mesh.its, openvdb::math::Transform{}, scale, 0., 0.);
    std::unique_ptr<openvdb::tools::ClosestSurfacePoint<openvdb::FloatGrid>> closest_surface_point = openvdb::tools::ClosestSurfacePoint<openvdb::FloatGrid>::create(*grid);
    std::vector<openvdb::Vec3R> pts, prev, projections;
    std::vector<float> distances;
    for (const std::pair<SupportElement*, int>& element : elements_with_link_down) {
        Vec3d pt = to_3d(unscaled<double>(element.first->state.result_on_layer), layer_z(print_object.slicing_parameters(), config, element.first->state.layer_idx)) * scale;
        pts.push_back({ pt.x(), pt.y(), pt.z() });
    }

    const double collision_extra_gap = 1. * scale;
    const double max_nudge_collision_avoidance = 2. * scale;
    const double max_nudge_smoothing = 1. * scale;

    static constexpr const size_t num_iter = 100; // 1000;
    for (size_t iter = 0; iter < num_iter; ++ iter) {
        prev = pts;
        projections = pts;
        distances.assign(pts.size(), std::numeric_limits<float>::max());
        closest_surface_point->searchAndReplace(projections, distances);
        size_t num_moved = 0;
        for (size_t i = 0; i < projections.size(); ++ i) {
            const SupportElement &element = *elements_with_link_down[i].first;
            const int            below    = elements_with_link_down[i].second;
            const bool           locked   = (below == -1 && element.state.layer_idx > 0) || element.state.locked();
            if (! locked && pts[i] != projections[i]) {
                // Nudge the circle center away from the collision.
                Vec3d v{ projections[i].x() - pts[i].x(), projections[i].y() - pts[i].y(), projections[i].z() - pts[i].z() };
                double depth = v.norm();
                assert(std::abs(distances[i] - depth) < EPSILON);
                double radius = unscaled<double>(support_element_radius(config, element)) * scale;
                if (depth < radius) {
                    // Collision detected to be removed.
                    ++ num_moved;
                    double dxy = sqrt(sqr(radius) - sqr(v.z()));
                    double nudge_dist_max = dxy - std::hypot(v.x(), v.y())
                        //FIXME 1mm gap
                        + collision_extra_gap;
                    // Shift by maximum 2mm.
                    double nudge_dist = std::min(std::max(0., nudge_dist_max), max_nudge_collision_avoidance);
                    Vec2d nudge_v = to_2d(v).normalized() * (- nudge_dist);
                    pts[i].x() += nudge_v.x();
                    pts[i].y() += nudge_v.y();
                }
            }
            // Laplacian smoothing
            if (! locked && ! element.parents.empty()) {
                Vec2d avg{ 0, 0 };
                const SupportElements &above = move_bounds[element.state.layer_idx + 1];
                const size_t           offset_above = linear_data_layers[element.state.layer_idx + 1];
                double weight = 0.;
                for (auto iparent : element.parents) {
                    double w = support_element_radius(config, above[iparent]);
                    avg.x() += w * prev[offset_above + iparent].x();
                    avg.y() += w * prev[offset_above + iparent].y();
                    weight += w;
                }
                size_t cnt = element.parents.size();
                if (below != -1) {
                    const size_t offset_below = linear_data_layers[element.state.layer_idx - 1];
                    const double w = weight; //  support_element_radius(config, move_bounds[element.state.layer_idx - 1][below]);
                    avg.x() += w * prev[offset_below + below].x();
                    avg.y() += w * prev[offset_below + below].y();
                    ++ cnt;
                    weight += w;
                }
                //avg /= double(cnt);
                avg /= weight;
                static constexpr const double smoothing_factor = 0.5;
                Vec2d old_pos{ pts[i].x(), pts[i].y() };
                Vec2d new_pos = (1. - smoothing_factor) * old_pos + smoothing_factor * avg;
                Vec2d shift = new_pos - old_pos;
                double nudge_dist_max = shift.norm();
                // Shift by maximum 1mm, less than the collision avoidance factor.
                double nudge_dist = std::min(std::max(0., nudge_dist_max), max_nudge_smoothing);
                Vec2d nudge_v = shift.normalized() * nudge_dist;
                pts[i].x() += nudge_v.x();
                pts[i].y() += nudge_v.y();
            }
        }
//            printf("iteration: %d, moved: %d\n", int(iter), int(num_moved));
        if (num_moved == 0)
            break;
    }

    for (size_t i = 0; i < projections.size(); ++ i) {
        elements_with_link_down[i].first->state.result_on_layer.x() = scaled<coord_t>(pts[i].x()) / scale;
        elements_with_link_down[i].first->state.result_on_layer.y() = scaled<coord_t>(pts[i].y()) / scale;
    }
}
#endif // TREE_SUPPORT_ORGANIC_NUDGE_NEW

/*!
 * \brief Create the areas that need support.
 *
 * These areas are stored inside the given SliceDataStorage object.
 * \param storage The data storage where the mesh data is gotten from and
 * where the resulting support areas are stored.
 */
// Tree nodes are solved on the topology grid. Contact surfaces and extrusion
// slabs are placed on the physical support grid after the branch silhouettes
// have been assembled, before any extrusion paths are generated.
static void place_organic_support_slabs(
    const PrintObject &object, const TreeSupport &tree_support, const TreeSupportSettings &config,
    const SupportParameters &params, size_t source_count, SupportGeneratorLayerStorage &storage,
    const std::vector<Polygons> &painted_contact_roofs,
    SupportGeneratorLayersPtr &top, SupportGeneratorLayersPtr &bottom, SupportGeneratorLayersPtr &interfaces,
    SupportGeneratorLayersPtr &base_interfaces, SupportGeneratorLayersPtr &body,
    const std::function<void()> &throw_on_cancel)
{
    const SlicingParameters &sp = object.slicing_parameters();
    BeltFloorContext belt_floor;
    const bool belt_mode = belt_floor.init_local(sp, object.print()->config(), object.belt_global_z_offset());
    const size_t raft_count = config.raft_layers.size();
    const auto source_grid = OrganicSupportLayerPlan::legacy(sp, config, source_count);
    enum { Top, Bottom, Interface, BaseInterface, Body, GroupCount };
    const std::array<SupportGeneratorLayersPtr *, GroupCount> groups{ &top, &bottom, &interfaces, &base_interfaces, &body };

    struct Contact {
        coordf_t       anchor;
        size_t         source;
        size_t         model;
        bool           tip;
        bool           wall_clearance;
        Polygons       polygons;
    };
    std::vector<Contact> roofs, landings;
    std::vector<LayerIndex> keep_source;
    std::vector<bool> slope_source(source_count, false);
    std::array<SupportGeneratorLayersPtr, GroupCount> source;
    SupportGeneratorLayersPtr fixed_raft_contacts;
    for (size_t group = 0; group < groups.size(); ++group) {
        source[group].resize(source_count, nullptr);
        for (SupportGeneratorLayer *layer : *groups[group]) {
            if (layer == nullptr || layer->polygons.empty())
                continue;
            const LayerIndex slot = source_grid.find_exact(layer->print_z);
            if (slot < 0 || (group == Top && size_t(slot) < raft_count)) {
                if (group == Top)
                    fixed_raft_contacts.push_back(layer);
                continue;
            }
            source[group][slot] = layer;
            // Keep the thinner source resolution at an interface stack, even
            // when the intervening trunk may use the maximum support height.
            if (group == Interface || group == BaseInterface)
                keep_source.push_back(slot);
        }
    }

    const auto &tip_masks = tree_support.tip_contact_masks();
    const size_t roof_offset = config.z_distance_top_layers + 1;
    const coordf_t tip_z_gap = unscaled<coordf_t>(config.support_tip_z_distance);
    const coordf_t tip_xy_gap = unscaled<coordf_t>(config.support_tip_xy_distance);
    const bool local_tips = (config.support_tip_xy_distance != config.xy_distance ||
        std::abs(tip_z_gap - sp.gap_support_object) > EPSILON);

    // Reuse the same clearance masks for selecting the contact Z and
    // for clipping the physical slabs that intersect each model layer.
    struct ModelClearance {
        std::array<std::once_flag, 6> ready;
        std::array<Polygons, 6> masks;
    };
    std::vector<ModelClearance> clearance(object.layer_count());
    // Account for roads whose center is inset by half the spacing and for
    // the configured path fitting error when applying ordinary XY clearance.
    const Flow &interface_flow = params.support_material_interface_flow;
    const coordf_t road_margin = 0.5 * (interface_flow.width() - interface_flow.spacing()) +
        object.print()->config().resolution.value;
    const coordf_t ordinary_clearance = organic_interface_xy_clearance(object, params, false);
    const coordf_t wall_clearance = organic_interface_xy_clearance(object, params, true);
    auto model_mask = [&](size_t idx, size_t kind) -> const Polygons & {
        auto &entry = clearance[idx];
        std::call_once(entry.ready[kind], [&] {
            // A reinforced carrier may grow towards the model by the
            // bearing allowance. Leave room for the deposited bead, even
            // across a height split just outside the object's slab.
            const double reserve = road_margin + organic_bearing_fraction * interface_flow.width();
            const coordf_t xy = kind == 0 ? 0. : kind == 4 ? reserve :
                idx == 0 ? params.gap_xy_first_layer :
                kind == 5 ? std::min<coordf_t>(tip_xy_gap, params.gap_xy) + reserve :
                kind == 2 ? tip_xy_gap : kind == 3 ? wall_clearance : ordinary_clearance;
            const ExPolygons &outline = object.get_layer(idx)->lslices;
            entry.masks[kind] = xy <= EPSILON ? to_polygons(outline) :
                to_polygons(offset_ex(outline, scale_(xy)));
        });
        return entry.masks[kind];
    };

    for (size_t slot = raft_count; slot < source_count; ++slot) {
        if (const auto *layer = source[Top][slot]) {
            const bool slope_contact = bool(layer->overhang_polygons);
            const bool model_contact_wall = slope_contact && organic_bed_contact_has_wall_clearance(params, slot);
            if (slope_contact)
                std::fill(slope_source.begin() + (slot > params.num_top_interface_layers ? slot - params.num_top_interface_layers : 0),
                    slope_source.begin() + slot + 1, true);
            const size_t model = std::min(slot + roof_offset - raft_count, object.layer_count() - 1);
            const Layer &model_layer = *object.get_layer(model);
            coordf_t model_bottom = model_layer.bottom_z();
            if (params.independent_top_contact_layer_height) {
                const BoundingBox roof_bounds = get_extents(layer->polygons);
                // A bridge can extrude deeper than its nominal model layer.
                // Measure only bridges that lie directly over this roof.
                auto check_bridge = [&](const ExtrusionPath &path) {
                    if (!is_bridge(path.role()) || path.z_contoured || path.is_force_no_extrusion() ||
                        model_layer.print_z - path.height >= model_bottom - EPSILON)
                        return;
                    BoundingBox bounds;
                    for (const Point3 &point : path.polyline.points)
                        bounds.merge(point.to_point());
                    if (bounds.defined && roof_bounds.overlap(bounds.inflated(scale_(0.5 * path.width))) &&
                        !intersection_clipped(layer->polygons, path.polygons_covered_by_width()).empty())
                        model_bottom = model_layer.print_z - path.height;
                };
                for (const LayerRegion *region : model_layer.regions()) {
                    for_each_extrusion_path(region->perimeters, check_bridge);
                    for_each_extrusion_path(region->fills, check_bridge);
                }
            }
            const bool exact_cap = params.independent_top_contact_layer_height && (slot > 0 || slope_contact);
            coordf_t cap = exact_cap ?
                model_bottom - sp.gap_support_object : layer->print_z;
            Polygons tip, ordinary = layer->polygons;
            if (local_tips && model < tip_masks.size() && !tip_masks[model].empty()) {
                const auto width = params.support_material_interface_flow.scaled_width();
                const Polygons domain = offset(tip_masks[model], width / 2, jtRound, scale_(0.005));
                tip = intersection(ordinary, domain);
                if (!tip.empty()) {
                    // A smaller tip clearance may expose more of the same
                    // supported roof next to the model. Limit the extension
                    // to this tip's domain and the original roof's reach.
                    const coord_t extra = std::min<coord_t>(width / 3,
                        std::max<coord_t>(0, config.xy_distance - config.support_tip_xy_distance));
                    if (extra > 0)
                        tip = intersection(offset(tip, extra, jtRound, scale_(0.005)), domain);
                    ordinary = diff(ordinary, tip);
                    const coordf_t tip_cap = exact_cap ?
                        model_bottom - tip_z_gap : source_grid[std::min<size_t>(source_count - 1,
                            source_grid.at_or_below(model_bottom - tip_z_gap))].print_z;
                    roofs.push_back({ std::max(source_grid[0].print_z, tip_cap), slot, model, true, false, std::move(tip) });
                }
            }
            if (slot < painted_contact_roofs.size() && !painted_contact_roofs[slot].empty()) {
                Polygons painted = intersection(ordinary, painted_contact_roofs[slot]);
                if (!painted.empty()) {
                    ordinary = diff_clipped(ordinary, painted);
                    roofs.push_back({ std::max(source_grid[0].print_z, cap), slot, model, false, false, std::move(painted) });
                }
            }
            if (!ordinary.empty() && layer->overhang_polygons && cap > layer->print_z + EPSILON) {
                // If moving the contact up crosses a wider model slice, the
                // nominal gap can leave no printable support under the overhang.
                // Keep the nearest lower plane where the contact still works.
                Polygons reachable = intersection(ordinary, *layer->overhang_polygons);
                for (size_t i = slot - raft_count + 1; i < object.layer_count() && !reachable.empty(); ++i) {
                    const Layer &slice = *object.get_layer(i);
                    if (slice.bottom_z() >= cap - EPSILON)
                        break;
                    if (slice.print_z > layer->print_z + EPSILON)
                        reachable = diff_clipped(reachable, model_mask(i, model_contact_wall ? 3 : 1));
                }
                // Other printable parts of this cap can retain their gap.
                if (reachable.empty())
                    cap = layer->print_z;
            }
            if (!ordinary.empty())
                roofs.push_back({ std::max(source_grid[0].print_z, cap), slot, model, false, model_contact_wall, std::move(ordinary) });
        }
        if (const auto *layer = source[Bottom][slot]) {
            const coordf_t reference = layer->bottom_z - unscaled<coordf_t>(config.z_distance_bottom_layers * config.layer_height);
            const auto &object_layers = object.layers();
            const auto it = std::lower_bound(object_layers.begin(), object_layers.end(), reference - EPSILON,
                [](const Layer *object_layer, coordf_t z) { return object_layer->print_z < z; });
            const bool touches_model = it != object_layers.end() && std::abs((*it)->print_z - reference) <= EPSILON &&
                !intersection_clipped(layer->polygons, to_polygons((*it)->lslices)).empty();
            const coordf_t floor = params.organic_independent_layer_height && touches_model ?
                (*it)->print_z + sp.gap_object_support : layer->bottom_z;
            landings.push_back({ floor, slot, touches_model ? size_t(it - object_layers.begin()) : size_t(-1), false, false, layer->polygons });
        }
    }

    auto output_grid = source_grid;
    const bool independent = params.independent_top_contact_layer_height;
    const auto &blockers = tree_support.contact_blockers();
    const float branch_width = params.support_material_flow.scaled_width();
    const float foot_width = interface_flow.scaled_width();
    struct LandingPier {
        size_t   floor;
        coordf_t bottom, ledge, top;
        Polygons target, foot;
    };
    std::vector<LandingPier> piers;
    auto free_section = [&](Polygons section, size_t i) {
        section = diff_clipped(section, model_mask(i, 1));
        if (i < blockers.size() && !blockers[i].empty())
            section = diff_clipped(section, blockers[i]);
        return section;
    };

    // A bottom contact can rest partly on a ledge and partly over a pocket.
    // Keep its outline intact. Intersect the available cross-sections down
    // to a printable model floor so a pier never starts in mid-air.
    auto find_piers = [&](const Contact &landing) {
        const size_t model = landing.model;
        if (model == size_t(-1) || model == 0 || model + 1 >= object.layer_count())
            return;
        const coordf_t ledge = object.get_layer(model)->print_z;
        const Polygons &surface = model_mask(model, 0);
        for (const ExPolygon &part : union_ex(landing.polygons)) {
            Polygons shape = free_section(to_polygons(part), model + 1);
            if (intersection_clipped(shape, surface).empty())
                continue;
            Polygons overhang = diff_clipped(shape, surface);
            if (offset(overhang, -0.5f * foot_width).empty())
                continue;
            // Leave a quarter bead beyond the load for the rounded wall ends.
            Polygons target = offset(overhang, 0.25f * branch_width, jtRound);
            Polygons shaft = free_section(target, model);
            for (size_t layer = model; layer > 0 && !shaft.empty(); --layer) {
                throw_on_cancel();
                if (offset(shaft, -0.5f * foot_width).empty())
                    break;
                const size_t i = layer - 1;
                Polygons foot = intersection_clipped(shaft, model_mask(i, 0));
                if (!offset(foot, -0.5f * foot_width).empty()) {
                    const coordf_t bottom_z = object.get_layer(i)->print_z + sp.gap_object_support;
                    if (ledge - bottom_z >= sp.min_layer_height - EPSILON)
                        piers.push_back({i, bottom_z, ledge, landing.anchor, std::move(target), std::move(foot)});
                    break;
                }
                shaft = free_section(std::move(shaft), i);
            }
        }
    };

    if (independent && !belt_mode) {
        std::stable_sort(roofs.begin(), roofs.end(), [](const Contact &a, const Contact &b) { return a.anchor < b.anchor; });
        std::vector<coordf_t> exact_roofs;
        exact_roofs.reserve(roofs.size());
        for (Contact &roof : roofs) {
            // Two caps closer than the minimum printable height share the
            // lower plane. This preserves the minimum model separation.
            if (!exact_roofs.empty() && roof.anchor < exact_roofs.back() + sp.min_layer_height - EPSILON)
                roof.anchor = exact_roofs.back();
            else
                exact_roofs.push_back(roof.anchor);
        }
        // Keep a physical floor anchor only for an actual model landing,
        // and only if it fits alongside the roof caps. Other support slabs
        // continue on the normal independent grid.
        std::vector<coordf_t> landing_planes, floors;
        for (const Contact &landing : landings)
            if (params.organic_independent_layer_height && landing.model != size_t(-1))
                landing_planes.push_back(landing.anchor);
        std::sort(landing_planes.begin(), landing_planes.end());
        for (coordf_t z : landing_planes) {
            const auto next = std::lower_bound(exact_roofs.begin(), exact_roofs.end(), z);
            const bool near_roof = (next != exact_roofs.end() && *next - z < sp.min_layer_height - EPSILON) ||
                (next != exact_roofs.begin() && z - *std::prev(next) < sp.min_layer_height - EPSILON);
            if (!near_roof && (floors.empty() || z - floors.back() >= sp.min_layer_height - EPSILON))
                floors.push_back(z);
        }
        std::string reason;
        if (auto plan = OrganicSupportLayerPlan::independent(sp, config, source_count, exact_roofs,
                keep_source, !params.organic_independent_layer_height, reason, floors)) {
            output_grid = std::move(*plan);
            if (config.support_rests_on_model && params.organic_independent_layer_height &&
                params.num_bottom_interface_layers > 0 && sp.gap_object_support >= sp.min_layer_height - EPSILON) {
                for (const Contact &landing : landings)
                    if (output_grid.find_exact(landing.anchor) >= 0)
                        find_piers(landing);
            }
            if (!piers.empty()) {
                // Original floors and caps take precedence. Extra planes may
                // subdivide the grid, never displace an existing contact.
                for (const LandingPier &pier : piers) {
                    floors.push_back(pier.bottom);
                    floors.push_back(pier.ledge);
                }
                if (auto refined = OrganicSupportLayerPlan::independent(sp, config, source_count, exact_roofs,
                        keep_source, false, reason, floors))
                    output_grid = std::move(*refined);
                else
                    piers.clear();
            }
        } else {
            BOOST_LOG_TRIVIAL(warning) << "Organic support Z grid: " << reason;
            for (Contact &roof : roofs)
                roof.anchor = source_grid[roof.source].print_z;
            for (Contact &landing : landings)
                landing.anchor = source_grid[landing.source].bottom_z;
        }
    } else if (belt_mode) {
        for (Contact &roof : roofs)
            roof.anchor = source_grid[roof.source].print_z;
        for (Contact &landing : landings)
            landing.anchor = source_grid[landing.source].bottom_z;
    }

    struct Output {
        Polygons        caps, wall_caps, tips, feet, roof_stack, foot_stack, exclude, pier;
        size_t          cap_model{size_t(-1)}, foot_model{size_t(-1)};
        coordf_t        foot_bottom{std::numeric_limits<coordf_t>::lowest()};
        bool            slope_contact{false};
    };
    std::vector<Output> output(output_grid.size());
    for (Contact &roof : roofs) {
        const LayerIndex idx = output_grid.find_exact(roof.anchor);
        if (idx < 0)
            continue;
        const auto &slab = source_grid[roof.source];
        for (LayerIndex i = idx - 1; i >= 0 && output_grid[i].print_z > slab.bottom_z + EPSILON; --i)
            append(output[i].roof_stack, roof.polygons);
        auto &out = output[idx];
        append(roof.tip ? out.tips : roof.wall_clearance ? out.wall_caps : out.caps, std::move(roof.polygons));
        output[idx].cap_model = roof.model;
        output[idx].slope_contact |= slope_source[roof.source];
    }
    for (Contact &landing : landings) {
        const auto &slab = source_grid[landing.source];
        size_t idx = size_t(output_grid.at_or_below(slab.print_z));
        const coordf_t first_printable_z = landing.anchor + sp.min_layer_height;
        if (independent && !belt_mode && landing.model != size_t(-1)) {
            // Only the landing's own extrusion starts at this clearance
            // plane. The rest of the print does not need a separate layer.
            idx = size_t(output_grid.at_or_below(first_printable_z));
            if (output_grid[idx].print_z < first_printable_z - EPSILON && idx + 1 < output.size())
                ++idx;
        }
        if (landing.model == size_t(-1))
            landing.anchor = output_grid[idx].bottom_z;
        if (output_grid[idx].print_z <= landing.anchor + EPSILON)
            continue;
        for (size_t i = idx + 1; i < output.size() && output_grid[i].bottom_z < slab.print_z - EPSILON; ++i)
            append(output[i].foot_stack, landing.polygons);
        // Reserve only material that would intrude into the landing's own
        // slab. The preceding plane may be the landing's bearing surface.
        for (size_t i = idx; i > 0 && output_grid[i - 1].print_z > landing.anchor + EPSILON; --i)
            append(output[i - 1].exclude, landing.polygons);
        append(output[idx].feet, std::move(landing.polygons));
        output[idx].foot_model = landing.model;
        output[idx].foot_bottom = std::max(output[idx].foot_bottom, landing.anchor);
    }

    const auto pattern = object.config().support_base_pattern.value;
    const bool hollow = pattern == smpNone || pattern == smpDefault;
    const float max_step = float((1. - 2. * organic_bearing_fraction) * std::min(foot_width, branch_width));
    for (LandingPier &pier : piers) {
        const LayerIndex start = output_grid.find_exact(pier.bottom);
        const LayerIndex end = output_grid.find_exact(pier.top);
        const LayerIndex ledge = output_grid.find_exact(pier.ledge);
        if (start < 0 || ledge <= start || end <= ledge)
            continue;
        const Output &first = output[start + 1];
        if (!first.feet.empty() && (first.foot_model != pier.floor || !is_approx(first.foot_bottom, pier.bottom)))
            continue;

        // Grow from the floor. Only the slab above the ledge can flare
        // towards the original bottom contact without violating XY clearance.
        Polygons section = std::move(pier.foot);
        std::vector<Polygons> stack;
        stack.reserve(end - start);
        const auto &layers = object.layers();
        for (LayerIndex j = start + 1; j <= end; ++j) {
            throw_on_cancel();
            const auto &slab = output_grid[j];
            if (j > start + 1)
                section = intersection_clipped(pier.target, offset(section, max_step, jtRound));
            auto it = std::upper_bound(layers.begin(), layers.end(), slab.bottom_z + EPSILON,
                [](coordf_t z, const Layer *layer) { return z < layer->print_z; });
            for (; it != layers.end() && (*it)->bottom_z() < slab.print_z - EPSILON && !section.empty(); ++it)
                section = free_section(std::move(section), size_t(it - layers.begin()));
            const bool is_interface = stack.size() < params.num_bottom_interface_layers;
            Polygons walls = offset(section, -0.5f * (is_interface ? foot_width : branch_width));
            if (walls.empty() || !intersection_clipped(section, output[j].exclude).empty())
                break;
            // Hollow organic walls take centrelines. Patterned supports and
            // interfaces inset the footprint themselves when drawing walls.
            stack.push_back(hollow && !is_interface ? std::move(walls) : section);
        }
        if (stack.size() != size_t(end - start))
            continue;
        for (size_t i = 0; i < stack.size(); ++i) {
            Output &out = output[start + 1 + i];
            if (i == 0) {
                append(out.feet, std::move(stack[i]));
                out.foot_bottom = pier.bottom;
                out.foot_model = pier.floor;
            } else {
                append(i < params.num_bottom_interface_layers ? out.foot_stack : out.pier, std::move(stack[i]));
            }
        }
    }

    for (auto *group : groups)
        group->assign(output.size(), nullptr);

    // Tip centres from different overhang samples may share one physical roof.
    // Join them on that plane, before applying model clearances and reserving
    // the roof for the lower branches. Rounded joins keep the neck printable.
    const float join_radius = std::min(config.min_radius, 2 * config.support_roof_line_width);
    auto join_roof = [&](Polygons &regions, size_t model, size_t object_layer) {
        if (regions.size() < 2 || join_radius <= 0)
            return false;
        Polygons joined = closing(union_(regions), join_radius, jtRound, scale_(0.005));
        for (size_t i : {model, object_layer})
            if (i < blockers.size() && !blockers[i].empty())
                joined = diff_clipped(joined, blockers[i]);
        // Add only the connections. Keep the original contact outline even at
        // rounded corners and where an explicit enforcer overrides a blocker.
        append(joined, std::move(regions));
        regions = union_(joined);
        return true;
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, output.size()), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t idx = range.begin(); idx < range.end(); ++idx) {
            const auto &slab = output_grid[idx];
            const size_t slot = std::min<size_t>(layer_idx_ceil(sp, config, 0.5 * (slab.bottom_z + slab.print_z)), source_count - 1);
            Output &out = output[idx];
            std::array<Polygons, GroupCount> sections;
            sections[Top] = std::move(out.caps);
            sections[Bottom] = std::move(out.feet);
            for (size_t group : { Interface, BaseInterface, Body })
                if (const auto *layer = source[group][slot])
                    sections[group] = layer->polygons;
            append(sections[Body], std::move(out.pier));
            const auto *original_interface = source[Interface][slot];
            const bool bottom_interface = out.roof_stack.empty() && (!out.foot_stack.empty() ||
                (original_interface && original_interface->layer_type == SupporLayerType::BottomInterface));
            append(sections[Interface], std::move(out.roof_stack));
            bool joined_roof = false;
            if (params.num_top_interface_layers > 0 && slot >= raft_count) {
                // Do not combine ordinary contacts with local tips, wall caps
                // or bottom interfaces: their XY and Z clearances may differ.
                joined_roof |= join_roof(sections[Top], out.cap_model, slot - raft_count);
                joined_roof |= join_roof(out.wall_caps, out.cap_model, slot - raft_count);
                joined_roof |= join_roof(out.tips, out.cap_model, slot - raft_count);
                if (!bottom_interface && (idx > 0 || raft_count > 0 || belt_mode))
                    joined_roof |= join_roof(sections[Interface], out.cap_model, slot - raft_count);
            }
            append(sections[Interface], std::move(out.foot_stack));
            if (idx == 0 && raft_count == 0 && !belt_mode) {
                // Use the support-base pattern on the build plate, as Slim
                // does. A projected roof on this plane belongs to its base.
                append(sections[Body], std::move(sections[Interface]));
                append(sections[Body], std::move(sections[BaseInterface]));
            }
            if (!out.exclude.empty()) {
                const Polygons exclusion = union_(out.exclude);
                for (size_t group : { Interface, BaseInterface, Body })
                    sections[group] = diff(sections[group], exclusion);
            }

            auto clip_model = [&](Polygons &polys, size_t kind, coordf_t bottom_z) {
                if (polys.empty())
                    return;
                const auto &layers = object.layers();
                // A layer boundary can fall inside the clearance band even
                // when the two deposited volumes are on different Z planes.
                const double below = independent ? sp.gap_object_support : 0.;
                const double above = independent ? std::min<double>(tip_z_gap, sp.gap_support_object) : 0.;
                auto it = std::upper_bound(layers.begin(), layers.end(), bottom_z - below + EPSILON,
                    [](coordf_t z, const Layer *layer) { return z < layer->print_z; });
                for (; it != layers.end() && (*it)->bottom_z() < slab.print_z + above - EPSILON && !polys.empty(); ++it) {
                    const bool side = (*it)->print_z > bottom_z + EPSILON && (*it)->bottom_z() < slab.print_z - EPSILON;
                    const Polygons &mask = model_mask(size_t(it - layers.begin()), side ? kind : 4);
                    if ((side && kind < 4) || !intersection_clipped(polys, mask).empty())
                        polys = diff_clipped(polys, mask);
                }
            };
            for (size_t group = 0; group < groups.size(); ++group) {
                // Base expansion already trims the plate footprint to the
                // first layer gap. Insetting the original seed here as well
                // can strand the shallow contact rows directly above it.
                if (group == Body && (!independent || slab.bottom_z <= EPSILON) &&
                    is_approx(slab.print_z, source_grid[slot].print_z) &&
                    is_approx(slab.bottom_z, source_grid[slot].bottom_z))
                    continue;
                clip_model(sections[group], group == Body ? (independent ? 5 : 0) : 1, group == Bottom ? out.foot_bottom : slab.bottom_z);
            }
            clip_model(out.tips, 2, slab.bottom_z);
            clip_model(out.wall_caps, 3, slab.bottom_z);
            append(sections[Top], std::move(out.wall_caps));
            append(sections[Top], std::move(out.tips));

            Polygons reserved;
            const std::array types{ SupporLayerType::TopContact, SupporLayerType::BottomContact,
                bottom_interface ? SupporLayerType::BottomInterface : SupporLayerType::TopInterface,
                SupporLayerType::TopInterface, SupporLayerType::Base };
            for (size_t group = 0; group < groups.size(); ++group) {
                if (sections[group].empty())
                    continue;
                Polygons polygons;
                if (reserved.empty()) {
                    polygons = union_(sections[group]);
                } else if (group == Body && (joined_roof || slope_source[slot] || out.slope_contact)) {
                    // A joined roof also needs room for its neighbouring trunk.
                    // Reserve the bearing allowance before generating either wall.
                    const Flow &base_flow = params.support_material_flow;
                    const coordf_t fit = road_margin + 0.5 * (base_flow.width() - base_flow.spacing());
                    const coordf_t margin = (joined_roof ? std::max<coordf_t>(fit, organic_bearing_fraction * interface_flow.width()) : fit) +
                        object.print()->config().resolution.value;
                    polygons = diff(sections[group], offset(reserved, scale_(margin), jtRound));
                } else {
                    polygons = diff(sections[group], reserved);
                }
                if (polygons.empty())
                    continue;
                if (group != Body)
                    append(reserved, polygons);
                SupportGeneratorLayer &layer = storage.allocate(types[group]);
                output_grid.initialize(layer, idx);
                layer.polygons = std::move(polygons);
                if (group == Top)
                    layer.idx_object_layer_above = out.cap_model;
                if (group == Bottom) {
                    layer.idx_object_layer_below = out.foot_model;
                    layer.bottom_z = out.foot_bottom;
                    layer.height = slab.print_z - out.foot_bottom;
                }
                (*groups[group])[idx] = &layer;
            }
            throw_on_cancel();
        }
    }, tbb::simple_partitioner{});

    if (!belt_mode) {
        // The physical grid now describes the final height and footprint of
        // each branch section. Allocate a landing inside the preceding branch
        // wherever its hollow or sparse section carries a roof. The same
        // branch will print this region with its own width and material.
        const float bearing_reach = params.support_material_flow.scaled_width();
        tbb::parallel_for(size_t(1), output.size(), [&](size_t upper) {
            SupportGeneratorLayer *lower = body[upper - 1];
            if (!lower)
                return;
            // These layer polygons are immutable during the landing pass.
            // Borrow a single roof and materialize only a combined or clipped one.
            const Polygons *roof = nullptr;
            Polygons combined;
            if (params.num_top_interface_layers > 0 && top[upper] && !top[upper]->polygons.empty())
                roof = &top[upper]->polygons;
            if (const SupportGeneratorLayer *roof_layer = interfaces[upper]) {
                const size_t interface_layers = roof_layer->layer_type == SupporLayerType::BottomInterface ?
                    params.num_bottom_interface_layers : params.num_top_interface_layers;
                if (interface_layers > 0 && !roof_layer->polygons.empty()) {
                    if (roof) {
                        combined.reserve(roof->size() + roof_layer->polygons.size());
                        append(combined, *roof);
                        append(combined, roof_layer->polygons);
                        roof = &combined;
                    } else {
                        roof = &roof_layer->polygons;
                    }
                }
            }
            if (roof) {
                // Only the roof within offset distance of this branch can
                // create a landing. Dissolve the shared cap and stack edges
                // before offsetting them as a single material region.
                const BoundingBox window = get_extents(lower->polygons).inflated(bearing_reach + 4 * SCALED_EPSILON);
                const BoundingBox bounds = get_extents(*roof);
                if (!window.overlap(bounds)) {
                    throw_on_cancel();
                    return;
                }
                const bool combine_contacts = !combined.empty();
                if (!window.contains(bounds)) {
                    combined = ClipperUtils::clip_clipper_polygons_with_subject_bbox(*roof, window);
                    roof = &combined;
                }
                Polygons extended = combine_contacts ? offset_union(*roof, bearing_reach, jtRound) :
                    offset(*roof, bearing_reach, jtRound);
                Polygons landing = intersection_clipped(extended, lower->polygons);
                if (!landing.empty())
                    lower->organic_bearing = std::make_unique<Polygons>(std::move(landing));
            }
            throw_on_cancel();
        }, tbb::simple_partitioner{});
    }
    for (auto *group : groups)
        group->erase(std::remove(group->begin(), group->end(), nullptr), group->end());
    top.insert(top.begin(), fixed_raft_contacts.begin(), fixed_raft_contacts.end());
}

static void draw_organic_branch_sections(
    PrintObject &print_object, const TreeSupport &tree_support, TreeModelVolumes &volumes, const TreeSupportSettings &config,
    const std::vector<Polygons> &overhangs,
    std::vector<SupportElements> &move_bounds, SupportGeneratorLayersPtr &bottom_contacts,
    SupportGeneratorLayersPtr &top_contacts, InterfacePlacer &interface_placer,
    SupportGeneratorLayersPtr &intermediate_layers, SupportGeneratorLayerStorage &layer_storage,
    std::function<void()> throw_on_cancel);

static std::optional<BoundingBox> rectangular_support_bed_interior(const Polygon &bed)
{
    if (bed.points.size() != 4)
        return {};
    const BoundingBox bounds = get_extents(bed);
    std::array<bool, 4> corners{};
    for (const Point &point : bed.points) {
        size_t corner = 0;
        while (corner < corners.size() && bounds[corner] != point)
            ++corner;
        if (corner == corners.size() || corners[corner])
            return {};
        corners[corner] = true;
    }
    if (!bounds.defined || std::abs(bed.area()) != bounds.area())
        return {};
    return bounds.inflated(-4 * SCALED_EPSILON);
}

// A small detached model island can fall between the last rows of an
// otherwise printable roof. Grow a single contact row from the deposited
// interface below it, using the actual support heights and the object's gap.
static void seat_organic_model_islands(PrintObject &object, const TreeSupport &tree, const SupportParameters &params)
{
    const SlicingParameters &sp = object.slicing_parameters();
    auto &layers = object.support_layers();
    if (!params.independent_top_contact_layer_height || !params.organic_independent_layer_height ||
        !is_auto(object.config().support_type.value) || layers.empty() || sp.raft_layers() ||
        std::abs(sp.belt_floor_shear_factor) > EPSILON || !params.has_top_contacts)
        return;
    const Flow &flow = params.support_material_interface_flow;
    const coord_t width = flow.scaled_width();
    const coord_t guard = scaled<coord_t>(0.008);
    const auto &blockers = tree.contact_blockers();
    const auto before_z = [](const Layer *layer, double z) { return layer->print_z < z; };
    const auto &model = object.layers();
    bool inserted = false;
    for (size_t i = 1; i < model.size(); ++i) {
        if (object.print()->canceled())
            throw CanceledException();
        const Layer &layer = *model[i];
        const double top = layer.bottom_z() - sp.gap_support_object;
        if (top < sp.first_print_layer_height + sp.min_layer_height - EPSILON)
            continue;
        // A sharp tip of the sliced polygon can extend past the actual
        // corner of a narrow perimeter. Use its swept, printable footprint.
        std::vector<Polygons> starts;
        for (const LayerRegion *region : layer.regions())
            for_each_extrusion_path(region->perimeters, [&](const ExtrusionPath &path) {
                if (!is_external_perimeter(path.role()) || path.width <= 0 || path.z_contoured ||
                    !path.polyline.is_valid() || path.is_force_no_extrusion() ||
                    (path.first_point() - path.last_point()).cast<double>().squaredNorm() > sqr(0.25 * width))
                    return;
                const Polyline outline = organic_support_deposited_polyline(path.polyline);
                if (outline.points.size() >= 2 && get_extents(outline.points).size().maxCoeff() <= 4 * width)
                    starts.emplace_back(offset(outline, float(0.5 * scale_(path.width)), jtRound, scale_(0.001), etOpenRound));
            });
        for (const Polygons &island : starts) {
            const BoundingBox box = get_extents(island);
            if (!box.defined)
                continue;
            // Only reach from an existing interface. An intentionally bare
            // overhang or an unsupported cavity must not seed a new tree.
            const BoundingBox window = box.inflated(2 * width + scaled<coord_t>(params.gap_xy));
            // A polygon retained by slicing can be too narrow to produce
            // a single bead. Such a remnant cannot carry the next perimeter.
            const auto model_roads = [&](const Layer &slice) {
                Polygons roads;
                const auto project = [&](const ExtrusionPath &p) {
                    if (p.is_force_no_extrusion() || p.width <= 0. || !p.polyline.is_valid()) return;
                    const Polyline line = organic_support_deposited_polyline(p.polyline);
                    if (line.points.size() >= 2 && get_extents(line.points).overlap(window))
                        append(roads, offset(line, float(0.5 * scale_(p.width)), jtRound, scale_(0.001), etOpenRound));
                };
                for (const LayerRegion *region : slice.regions()) {
                    for_each_extrusion_path(region->perimeters, project);
                    for_each_extrusion_path(region->fills, project);
                }
                return union_(roads);
            };
            if (!intersection_clipped(island, model_roads(*model[i - 1])).empty())
                continue;
            auto first = std::lower_bound(layers.begin(), layers.end(), top - sp.max_suport_layer_height - EPSILON, before_z);
            std::map<double, Polygons, std::greater<double>> seats;
            Polygons occupied;
            bool supported = false;
            for (auto it = first; it != layers.end() && (*it)->print_z < layer.print_z - EPSILON; ++it) {
                const double z = (*it)->print_z;
                for_each_extrusion_path((*it)->support_fills, [&](const ExtrusionPath &p) {
                    if (supported || p.z_contoured || p.width <= 0 || !is_support(p.role()) ||
                        z - p.height >= top - EPSILON)
                        return;
                    const Polyline line = organic_support_deposited_polyline(p.polyline);
                    if (line.points.size() < 2 || !get_extents(line.points).overlap(window))
                        return;
                    const double r = 0.5 * scale_(p.width);
                    if (z >= top - EPSILON) {
                        const Polygons swept = offset(line, float(r), jtRound, scale_(0.001), etOpenRound);
                        if (!intersection_clipped(swept, island).empty())
                            supported = true;
                    } else if (p.role() == erSupportMaterialInterface && top - z >= sp.min_layer_height - EPSILON) {
                        const float reach = float(r + (0.5 - organic_bearing_fraction) * width - guard);
                        append(seats[z], offset(line, reach, jtRound, scale_(0.001), etOpenRound));
                    }
                });
                if (supported) break;
            }
            if (supported || seats.empty())
                continue;

            for (auto &[bottom, seat] : seats) {
                // A cap at a new independent height must avoid *every* bead
                // whose vertical interval intersects it, not just its peers.
                occupied.clear();
                for (auto it = first; it != layers.end() && (*it)->print_z < top + sp.max_suport_layer_height; ++it) {
                    const double z = (*it)->print_z;
                    if (z <= bottom + EPSILON) continue;
                    for_each_extrusion_path((*it)->support_fills, [&](const ExtrusionPath &p) {
                        if (z - p.height >= top - EPSILON || p.width <= 0.f) return;
                        const Polyline line = organic_support_deposited_polyline(p.polyline);
                        if (line.points.size() >= 2 && get_extents(line.points).overlap(window)) {
                            const double pitch = is_approx(z, top) && p.role() == erSupportMaterialInterface ?
                                0.5 * (width + scale_(p.width)) - std::max(0., double(width) - scale_(params.top_contact_spacing)) :
                                0.5 * (width + scale_(p.width));
                            append(occupied, offset(line, float(pitch + guard),
                                jtRound, scale_(0.001), etOpenRound));
                        }
                    });
                }
                Polygons excluded = support_exclusion_areas_for_layers(object, {{bottom, top}}, true).front();
                if (i < blockers.size()) append(excluded, blockers[i]);
                if (!excluded.empty()) append(occupied, offset(union_(excluded), 0.5f * width + guard));
                for (size_t n = i; n-- > 0 && model[n]->print_z > bottom - sp.gap_object_support + EPSILON; ) {
                    const double clearance = model[n]->print_z > bottom + EPSILON ? params.gap_xy : 0.;
                    append(occupied, offset(model_roads(*model[n]), float(0.5 * width + scale_(clearance) + guard)));
                }
                const Polygons domain = diff(intersection(union_(seat), offset(island, float((0.5 - organic_bearing_fraction) * width - guard))), union_(occupied));
                Polyline row;
                double longest = 0.;
                for (const ExPolygon &part : union_ex(domain)) {
                    // Choose one continuous chord within the bearing domain.
                    const BoundingBox b = get_extents(part);
                    for (int axis : {0, 1})
                        for (int k = 1; k < 8; ++k) {
                            Point from = b.min, to = b.max;
                            from[axis] = to[axis] = b.min[axis] + b.size()[axis] * k / 8;
                            if (from == to) continue;
                            for (Polyline &line : intersection_pl(Polylines{Polyline{Points{from, to}}}, part))
                                if (const double length = line.length(); length > longest) {
                                    row = std::move(line);
                                    longest = length;
                                }
                        }
                }
                if (longest < 0.5 * width) continue;
                const Flow cap = flow.with_height(float(top - bottom));
                auto path = std::make_unique<ExtrusionPath>(erSupportMaterialInterface, cap.mm3_per_mm(), cap.width(), cap.height());
                const Polygons bead = offset(row, float(0.5 * width), jtRound, scale_(0.001), etOpenRound);
                path->polyline = Polyline3(std::move(row));
                path->overhang_degree = organic_support_template_marker;
                auto dst = std::lower_bound(layers.begin(), layers.end(), top - EPSILON, before_z);
                if (dst == layers.end() || (*dst)->print_z > top + EPSILON) {
                    const size_t id = size_t(dst - layers.begin());
                    dst = object.insert_support_layer(dst, id, (*first)->interface_id(), top - bottom, top, -1.);
                    inserted = true;
                }
                (*dst)->height = std::min((*dst)->height, top - bottom);
                (*dst)->support_islands = union_ex((*dst)->support_islands, bead);
                (*dst)->support_fills.entities.push_back(path.get());
                path.release();
                break;
            }
        }
    }
    if (inserted)
        for (size_t i = 0; i < layers.size(); ++i)
            layers[i]->set_id(i);
}

static void generate_support_areas(Print &print, TreeSupport* tree_support, const BuildVolume &build_volume, const std::vector<size_t> &print_object_ids, std::function<void()> throw_on_cancel)
{
    // Settings with the indexes of meshes that use these settings.
    std::vector<std::pair<TreeSupportSettings, std::vector<size_t>>> grouped_meshes = group_meshes(print, print_object_ids);
    if (grouped_meshes.empty())
        return;

    size_t counter = 0;

    // Process every mesh group. These groups can not be processed parallel, as the processing in each group is parallelized, and nested parallelization is disables and slow.
    for (std::pair<TreeSupportSettings, std::vector<size_t>> &processing : grouped_meshes)
    {
        // process each combination of meshes
        // this struct is used to easy retrieve setting. No other function except those in TreeModelVolumes and generate_initial_areas() have knowledge of the existence of multiple meshes being processed.
        //FIXME this is a copy
        // Contains config settings to avoid loading them in every function. This was done to improve readability of the code.
        const TreeSupportSettings &config = processing.first;
        BOOST_LOG_TRIVIAL(info) << "Processing support tree mesh group " << counter + 1 << " of " << grouped_meshes.size() << " containing " << grouped_meshes[counter].second.size() << " meshes.";
        auto t_start = std::chrono::high_resolution_clock::now();
#if 0
        std::vector<Polygons> exclude(num_support_layers);
        // get all already existing support areas and exclude them
        tbb::parallel_for(tbb::blocked_range<size_t>(0, num_support_layers),
            [&](const tbb::blocked_range<size_t> &range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                Polygons exlude_at_layer;
                append(exlude_at_layer, storage.support.supportLayers[layer_idx].support_bottom);
                append(exlude_at_layer, storage.support.supportLayers[layer_idx].support_roof);
                for (auto part : storage.support.supportLayers[layer_idx].support_infill_parts)
                    append(exlude_at_layer, part.outline);
                exclude[layer_idx] = union_(exlude_at_layer);
            }
        });
#endif
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
        m_progress_multiplier = 1.0 / double(grouped_meshes.size());
        m_progress_offset = counter == 0 ? 0 : TREE_PROGRESS_TOTAL * (double(counter) * m_progress_multiplier);
#endif // SLIC3R_TREESUPPORT_PROGRESS
        PrintObject &print_object = *print.get_object(processing.second.front());
        const size_t num_raft_layers_for_exclusions = config.raft_layers.size();
        std::vector<std::pair<coordf_t, coordf_t>> tree_layer_z_ranges;
        tree_layer_z_ranges.reserve(num_raft_layers_for_exclusions + print_object.layer_count());
        coordf_t previous_z = 0.;
        for (const coordf_t print_z : config.raft_layers) {
            tree_layer_z_ranges.emplace_back(previous_z, print_z);
            previous_z = print_z;
        }
        for (const Layer *layer : print_object.layers()) {
            tree_layer_z_ranges.emplace_back(layer->print_z - layer->height, layer->print_z);
        }
        // A tree is one continuous structure while "current filament" may
        // alternate between base and interface nozzles from layer to layer.
        // Planning against both masks prevents a locally valid layer from
        // forcing a branch through another possible nozzle's exclusion volume.
        std::vector<Polygons> exclusion_areas =
            support_exclusion_areas_for_layers(print_object, tree_layer_z_ranges, false);
        const bool tree_uses_interface_material = !config.raft_layers.empty() ||
            print_object.config().support_interface_top_layers.value > 0 ||
            number_of_support_interface_bottom_layers(print_object.config()) > 0;
        if (tree_uses_interface_material) {
            const std::vector<Polygons> interface_exclusion_areas =
                support_exclusion_areas_for_layers(print_object, tree_layer_z_ranges, true);
            for (size_t layer_idx = 0; layer_idx < exclusion_areas.size(); ++layer_idx) {
                append(exclusion_areas[layer_idx], interface_exclusion_areas[layer_idx]);
                exclusion_areas[layer_idx] = union_(exclusion_areas[layer_idx]);
            }
        }

        // Generator for model collision, avoidance and internal guide volumes.
        TreeModelVolumes volumes{ print_object, build_volume, config.maximum_move_distance, config.maximum_move_distance_slow, processing.second.front(),
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
            m_progress_multiplier, m_progress_offset,
#endif // SLIC3R_TREESUPPORTS_PROGRESS
            exclusion_areas };

        //FIXME generating overhangs just for the first mesh of the group.
        assert(processing.second.size() == 1);

#if 1
        // use smart overhang detection
        std::vector<Polygons>        overhangs;
        tree_support->detect_overhangs();
        const int       num_raft_layers = int(config.raft_layers.size());
        const int       num_layers = int(print_object.layer_count()) + num_raft_layers;
        overhangs.resize(num_layers);
        const size_t contact_layer_offset = config.z_distance_top_layers + 1;
        const auto &tip_contact_masks = tree_support->tip_contact_masks();
        for (size_t i = 0; i < print_object.layer_count(); i++) {
            const Layer &layer = *print_object.get_layer(i);
            std::optional<ExPolygons> interface_collision;
            for (const ExPolygon &overhang : layer.loverhangs) {
                if (tree_support->overhang_types.at(&overhang) != TreeSupport::SharpTail) {
                    append(overhangs[i + num_raft_layers], to_polygons(overhang));
                    continue;
                }

                if (i > contact_layer_offset) {
                    // Long, very thin slice differences can be classified as
                    // sharp tails. Test the model footprint before expanding
                    // the tail for the branch tip. Otherwise the expansion
                    // can create a roof entirely beside the model.
                    if (!interface_collision)
                        interface_collision = TreeSupportInternal::interface_collision(
                            print_object, i - contact_layer_offset, unscaled<coordf_t>(config.xy_distance),
                            print_object.slicing_parameters().gap_support_object);
                    const ExPolygons contact = intersection_ex(ExPolygons{overhang}, layer.lslices);
                    const bool sharp_tip_contact = i < tip_contact_masks.size() &&
                        overlaps(contact, tip_contact_masks[i]);
                    if (!sharp_tip_contact && diff_ex(contact, *interface_collision).empty())
                        continue;
                }
                append(overhangs[i + num_raft_layers], offset(overhang, scale_(0.2)));
            }
        }
        // add vertical enforcer points
        std::vector<float> zs = zs_from_layers(print_object.layers());
        Polygon            base_circle = make_circle(scale_(0.5), SUPPORT_TREE_CIRCLE_RESOLUTION);
        for (auto &pt_and_normal :tree_support->m_vertical_enforcer_points) {
            auto pt     = pt_and_normal.first;
            auto normal = pt_and_normal.second; // normal seems useless
            auto iter   = std::lower_bound(zs.begin(), zs.end(), pt.z());
            if (iter != zs.end()) {
                size_t layer_nr = iter - zs.begin();
                if (layer_nr > 0 && layer_nr < print_object.layer_count()) {
                    Polygon circle = base_circle;
                    circle.translate(to_2d(pt).cast<coord_t>());
                    overhangs[layer_nr + num_raft_layers].emplace_back(std::move(circle));
                }
            }
        }
#else
        std::vector<Polygons>        overhangs = generate_overhangs(config, *print.get_object(processing.second.front()), throw_on_cancel);
#endif
        // ### Precalculate avoidances, collision etc.
        size_t num_support_layers = precalculate(print, overhangs, processing.first, processing.second, volumes, throw_on_cancel);
        bool   has_support = num_support_layers > 0;
        bool   has_raft    = config.raft_layers.size() > 0;
        num_support_layers = std::max(num_support_layers, config.raft_layers.size());

        if (num_support_layers == 0)
            continue;

        SupportParameters            support_params(print_object);
        support_params.with_sheath = true;
// Don't override the support density of tree supports, as the support density is used for raft.
// The trees will have the density zeroed in tree_supports_generate_paths()
//        support_params.support_density = 0;


        SupportGeneratorLayerStorage layer_storage;
        SupportGeneratorLayersPtr    top_contacts;
        SupportGeneratorLayersPtr    bottom_contacts;
        SupportGeneratorLayersPtr    interface_layers;
        SupportGeneratorLayersPtr    base_interface_layers;
        SupportGeneratorLayersPtr    intermediate_layers(num_support_layers, nullptr);
        if (support_params.has_top_contacts || has_raft)
            top_contacts.assign(num_support_layers, nullptr);
        if (support_params.has_bottom_contacts)
            bottom_contacts.assign(num_support_layers, nullptr);
        if (support_params.has_interfaces() || has_raft)
            interface_layers.assign(num_support_layers, nullptr);
        if (support_params.has_base_interfaces() || has_raft)
            base_interface_layers.assign(num_support_layers, nullptr);

        auto remove_undefined_layers = [&bottom_contacts, &top_contacts, &interface_layers, &base_interface_layers, &intermediate_layers]() {
            auto doit = [](SupportGeneratorLayersPtr& layers) {
                layers.erase(std::remove_if(layers.begin(), layers.end(), [](const SupportGeneratorLayer* ptr) { return ptr == nullptr; }), layers.end());
            };
            doit(bottom_contacts);
            doit(top_contacts);
            doit(interface_layers);
            doit(base_interface_layers);
            doit(intermediate_layers);
        };

        InterfacePlacer              interface_placer{
            print_object.slicing_parameters(), support_params, config,
            // Outputs
            layer_storage, top_contacts, interface_layers, base_interface_layers };
        interface_placer.use_topology_grid();
        std::vector<Polygons> painted_contact_roofs;

        if (has_support) {
            auto t_precalc = std::chrono::high_resolution_clock::now();

            // value is the area where support may be placed. As this is calculated in CreateLayerPathing it is saved and reused in draw_areas
            std::vector<SupportElements> move_bounds(num_support_layers);

            // ### Place tips of the support tree
            for (size_t mesh_idx : processing.second)
                generate_initial_areas(*print.get_object(mesh_idx), *tree_support, volumes, config, overhangs,
                    move_bounds, interface_placer, painted_contact_roofs, throw_on_cancel);
            auto t_gen = std::chrono::high_resolution_clock::now();


            // ### Propagate the influence areas downwards. This is an inherently serial operation.
            print.set_status(60, _L("Generating support"));
            create_layer_pathing(volumes, config, move_bounds, throw_on_cancel);
            auto t_path = std::chrono::high_resolution_clock::now();

            // ### Set a point in each influence area
            create_nodes_from_area(volumes, config, move_bounds, throw_on_cancel);
            auto t_place = std::chrono::high_resolution_clock::now();

            // ### draw these points as circles
            // this new function give correct result when raft is also enabled
            draw_organic_branch_sections(
                *print.get_object(processing.second.front()), *tree_support, volumes, config, overhangs, move_bounds,
                bottom_contacts, top_contacts, interface_placer, intermediate_layers, layer_storage,
                throw_on_cancel);

            //tree_support->move_bounds_to_contact_nodes(move_bounds, print_object, config);

            remove_undefined_layers();

            std::tie(interface_layers, base_interface_layers) = generate_interface_layers(print_object.config(), support_params,
                bottom_contacts, top_contacts, interface_layers, base_interface_layers, intermediate_layers, layer_storage);

            auto t_draw = std::chrono::high_resolution_clock::now();
            auto dur_pre_gen = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_precalc - t_start).count();
            auto dur_gen = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_gen - t_precalc).count();
            auto dur_path = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_path - t_gen).count();
            auto dur_place = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_place - t_path).count();
            auto dur_draw = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_draw - t_place).count();
            auto dur_total = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_draw - t_start).count();
            BOOST_LOG_TRIVIAL(info) <<
                "Total time used creating Tree support for the currently grouped meshes: " << dur_total << " ms. "
                "Different subtasks:\nCalculating Avoidance: " << dur_pre_gen << " ms "
                "Creating inital influence areas: " << dur_gen << " ms "
                "Influence area creation: " << dur_path << "ms "
                "Placement of Points in InfluenceAreas: " << dur_place << "ms "
                "Drawing result as support " << dur_draw << " ms";
    //        if (config.branch_radius==2121)
    //            BOOST_LOG_TRIVIAL(error) << "Why ask questions when you already know the answer twice.\n (This is not a real bug, please dont report it.)";

            move_bounds.clear();
        } else if (generate_raft_contact(print_object, config, interface_placer) >= 0) {
            remove_undefined_layers();
        } else
            // No raft.
            continue;

        SupportGeneratorLayersPtr raft_layers = generate_raft_base(print_object, support_params, print_object.slicing_parameters(), top_contacts, interface_layers, base_interface_layers, intermediate_layers, layer_storage);
        if (has_support)
            place_organic_support_slabs(print_object, *tree_support, config, support_params, num_support_layers, layer_storage,
                painted_contact_roofs, top_contacts, bottom_contacts, interface_layers, base_interface_layers, intermediate_layers, throw_on_cancel);
        trim_support_layers_by_exclusion_volumes(
            print_object, raft_layers, bottom_contacts, top_contacts, intermediate_layers,
            interface_layers, base_interface_layers);
        SupportGeneratorLayersPtr layers_sorted = generate_support_layers(print_object, raft_layers, bottom_contacts, top_contacts, intermediate_layers, interface_layers, base_interface_layers);

        // BBS: This is a hack to avoid the support being generated outside the bed area. See #4769.
        const auto bed_interior = rectangular_support_bed_interior(volumes.m_bed_area);
        tbb::parallel_for_each(layers_sorted.begin(), layers_sorted.end(), [&](SupportGeneratorLayer *layer) {
            if (layer && !layer->polygons.empty() &&
                (!bed_interior || !bed_interior->contains(get_extents(layer->polygons))))
                layer->polygons = intersection(layer->polygons, volumes.m_bed_area);
        });

        // Belt floor: clip ALL organic support layers (including intermediate/base
        // fill) against the belt surface.  The branch slices were already clipped
        // in organic_draw_branches(), but intermediate layers generated between
        // branches and the build plate need clipping too.
        // Compute the belt floor polygon directly from each layer's print_z
        // rather than mapping to a layer index (avoids index mismatch issues).
        {
            const auto &sp   = print_object.slicing_parameters();
            const auto &pcfg = print_object.print()->config();
            BeltFloorContext ctx;
            ctx.init_local(sp, pcfg, print_object.belt_global_z_offset());
            if (ctx.is_active()) {
                tbb::parallel_for_each(layers_sorted.begin(), layers_sorted.end(), [&](SupportGeneratorLayer *layer) {
                    if (!layer || layer->polygons.empty())
                        return;
                    layer->polygons = diff(layer->polygons, ctx.surface_polygon(layer->print_z));
                });
            }
        }

        print.set_status(69, _L("Generating support"));
        generate_support_toolpaths(print_object.support_layers(), print_object.config(), support_params, print_object.slicing_parameters(),
            raft_layers, bottom_contacts, top_contacts, intermediate_layers, interface_layers, base_interface_layers);
        if (has_support)
            seat_organic_model_islands(print_object, *tree_support, support_params);

        auto t_end = std::chrono::high_resolution_clock::now();
        BOOST_LOG_TRIVIAL(info) << "Total time of organic tree support: " << 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_start).count() << " ms";
 #if 0
//#ifdef SLIC3R_DEBUG
        {
            static int iRun = 0;
            ++ iRun;
            size_t layer_id = 0;
            for (int i = 0; i < int(layers_sorted.size());) {
                // Find the last layer with roughly the same print_z, find the minimum layer height of all.
                // Due to the floating point inaccuracies, the print_z may not be the same even if in theory they should.
                int j = i + 1;
                coordf_t zmax = layers_sorted[i]->print_z + EPSILON;
                bool empty = layers_sorted[i]->polygons.empty();
                for (; j < layers_sorted.size() && layers_sorted[j]->print_z <= zmax; ++j)
                    if (!layers_sorted[j]->polygons.empty())
                        empty = false;
                if (!empty) {
                    export_print_z_polygons_to_svg(
                        debug_out_path("support-%d-%lf.svg", iRun, layers_sorted[i]->print_z).c_str(),
                        layers_sorted.data() + i, j - i);
                    export_print_z_polygons_and_extrusions_to_svg(
                        debug_out_path("support-w-fills-%d-%lf.svg", iRun, layers_sorted[i]->print_z).c_str(),
                        layers_sorted.data() + i, j - i,
                        *print_object.support_layers()[layer_id]);
                    ++layer_id;
                }
                i = j;
            }
        }
#endif /* SLIC3R_DEBUG */

        ++ counter;
    }

//   storage.support.generated = true;
}

static void recover_pending_branch_roofs(
    InterfacePlacer        &interface_placer,
    const std::vector<const SupportElement*> &branch_path,
    const LayerIndex        layer_begin,
    std::vector<Polygons>  &slices)
{
    if (! interface_placer.support_parameters.has_top_contacts)
        return;

    for (auto it = branch_path.rbegin(); it != branch_path.rend(); ++ it) {
        const SupportElement &el = **it;
        if (! el.state.has_pending_roof_recovery())
            break;

        const LayerIndex slice_idx = el.state.layer_idx - layer_begin;
        if (slice_idx < 0 || slice_idx >= LayerIndex(slices.size()))
            continue;
        if (slices[size_t(slice_idx)].empty())
            continue;
        if (el.state.roof_recovery_dtt > interface_placer.support_parameters.num_top_interface_layers)
            continue;

        interface_placer.add_roof(std::move(slices[size_t(slice_idx)]), el.state.layer_idx, el.state.roof_recovery_dtt);
    }
}

static Polygons conform_top_contact_to_supported_overhang(
    const Polygons &contact, const Polygons &overhang,
    const Polygons &previous_interface, const Polygons &collision)
{
    const Polygons supported = diff(intersection(overhang, previous_interface), collision);
    if (supported.empty())
        return {};

    Polygons combined = contact;
    append(combined, supported);
    ExPolygons components = union_ex(combined);
    Polygons conformed;
    const BoundingBox contact_bounds = get_extents(contact);
    for (ExPolygon &component : components) {
        // Grow existing contact patches along the model where an interface
        // already exists below. Disconnected parts need their own tree tip.
        if (contact_bounds.overlap(component.contour.bounding_box()) &&
            !intersection_ex(component, contact).empty())
            append(conformed, to_polygons(std::move(component)));
    }
    if (diff(conformed, contact).empty())
        return {};
    return conformed;
}

// Clip independent cross-section groups separately. Overlapping bounds also
// keep every hole in the same group as its enclosing contour.
static Polygons union_organic_branch_sections(Polygons &&sections)
{
    if (sections.size() < 32)
        return union_(sections);

    using Tree = AABBTreeIndirect::Tree<2, coord_t>;
    const size_t count = sections.size();
    std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
    std::vector<Tree::BoundingBox> bounds;
    boxes.reserve(count);
    bounds.reserve(count);
    for (const Polygon &section : sections) {
        const BoundingBox box = get_extents(section);
        boxes.emplace_back(bounds.size(), box);
        bounds.emplace_back(box.min, box.max);
    }
    Tree tree;
    tree.build_modify_input(boxes);
    std::vector<size_t> roots(count);
    std::iota(roots.begin(), roots.end(), size_t(0));
    const auto root = [&roots](size_t index) {
        while (roots[index] != index) {
            roots[index] = roots[roots[index]];
            index = roots[index];
        }
        return index;
    };
    size_t num_groups = count;
    // Dense layers are better served by one sweep through the original input.
    size_t remaining_pairs = 12 * count;
    for (size_t index = 0; index < count && remaining_pairs > 0 && num_groups > 1; ++index) {
        const Tree::BoundingBox &window = bounds[index];
        AABBTreeIndirect::traverse(tree,
            [&window](const Tree::Node &node) { return node.bbox.intersects(window); },
            [&](const Tree::Node &node) {
                if (node.idx <= index)
                    return true;
                size_t first = root(index), second = root(node.idx);
                if (first != second) {
                    roots[std::max(first, second)] = std::min(first, second);
                    --num_groups;
                }
                return --remaining_pairs > 0 && num_groups > 1;
            });
    }
    if (remaining_pairs == 0 || num_groups == 1)
        return union_(sections);

    std::vector<size_t> counts(count);
    for (size_t index = 0; index < count; ++index)
        ++counts[root(index)];
    std::vector<Polygons> groups(count);
    for (size_t index = 0; index < count; ++index)
        groups[index].reserve(counts[index]);
    for (size_t index = 0; index < count; ++index)
        groups[root(index)].emplace_back().points.swap(sections[index].points);

    Polygons result;
    result.reserve(count);
    for (const Polygons &group : groups)
        if (!group.empty())
            append_support_polygons(result, union_(group));
    return result;
}

// Organic specific: Smooth branches and produce one cumulative mesh to be sliced.
static void draw_organic_branch_sections(
    PrintObject                     &print_object,
    const TreeSupport               &tree_support,
    TreeModelVolumes                &volumes,
    const TreeSupportSettings       &config,
    const std::vector<Polygons>     &overhangs,
    std::vector<SupportElements>    &move_bounds,

    // I/O:
    SupportGeneratorLayersPtr       &bottom_contacts,
    SupportGeneratorLayersPtr       &top_contacts,
    InterfacePlacer                 &interface_placer,

    // Output:
    SupportGeneratorLayersPtr       &intermediate_layers,
    SupportGeneratorLayerStorage    &layer_storage,

    std::function<void()>            throw_on_cancel)
{
    // All SupportElements are put into a layer independent storage to improve parallelization.
    std::vector<std::pair<SupportElement*, int>> elements_with_link_down;
    std::vector<size_t>                          linear_data_layers;
    std::vector<bool>                            reaches_plate;
    {
        std::vector<std::pair<SupportElement*, int>> map_downwards_old;
        std::vector<std::pair<SupportElement*, int>> map_downwards_new;
        linear_data_layers.emplace_back(0);
        for (LayerIndex layer_idx = 0; layer_idx < LayerIndex(move_bounds.size()); ++ layer_idx) {
            SupportElements *layer_above = layer_idx + 1 < LayerIndex(move_bounds.size()) ? &move_bounds[layer_idx + 1] : nullptr;
            map_downwards_new.clear();
            std::sort(map_downwards_old.begin(), map_downwards_old.end(), [](auto& l, auto& r) { return l.first < r.first;  });
            SupportElements &layer = move_bounds[layer_idx];
            for (size_t elem_idx = 0; elem_idx < layer.size(); ++ elem_idx) {
                SupportElement &elem = layer[elem_idx];
                int child = -1;
                if (layer_idx > 0) {
                    auto it = std::lower_bound(map_downwards_old.begin(), map_downwards_old.end(), &elem, [](auto& l, const SupportElement* r) { return l.first < r; });
                    if (it != map_downwards_old.end() && it->first == &elem) {
                        child = it->second;
                        // Only one link points to a node above from below.
                        assert(!(++it != map_downwards_old.end() && it->first == &elem));
                    }
#ifndef NDEBUG
                    {
                        const SupportElement *pchild = child == -1 ? nullptr : &move_bounds[layer_idx - 1][child];
                        assert(pchild ? pchild->state.result_on_layer_is_set() : elem.state.target_height > layer_idx);
                    }
#endif // NDEBUG
                }
                for (int32_t parent_idx : elem.parents) {
                    SupportElement &parent = (*layer_above)[parent_idx];
                    if (parent.state.result_on_layer_is_set())
                        map_downwards_new.emplace_back(&parent, elem_idx);
                }

                elements_with_link_down.push_back({ &elem, int(child) });
                // The routing flag only predicts reachability. Carry actual
                // plate connectivity up the final links, once per node.
                reaches_plate.push_back(layer_idx == 0 ||
                    (child >= 0 && reaches_plate[linear_data_layers[layer_idx - 1] + child]));
            }
            std::swap(map_downwards_old, map_downwards_new);
            linear_data_layers.emplace_back(elements_with_link_down.size());
        }
    }

    throw_on_cancel();

    organic_smooth_branches_avoid_collisions(print_object, volumes, config, move_bounds, elements_with_link_down, linear_data_layers, throw_on_cancel);

    const ForkLifts lifts = volumes.m_belt_floor.empty() ?
        raise_organic_forks(print_object, tree_support, config, interface_placer.support_parameters, top_contacts,
            interface_placer.top_interfaces_mutable(), elements_with_link_down, linear_data_layers, reaches_plate, throw_on_cancel) :
        ForkLifts{};

    // Reduce memory footprint. After this point only finalize_interface_and_support_areas() will use volumes and from that only collisions with zero radius will be used.
    volumes.clear_all_but_object_collision();

    // Unmark all nodes.
    for (SupportElements &elements : move_bounds)
        for (SupportElement &element : elements)
            element.state.marked = false;

    // Traverse all nodes, generate tubes.
    // Traversal stack with nodes and their current parent

    struct Branch {
        std::vector<const SupportElement*> path;
        bool                               has_root{ false };
        bool                               has_tip { false };
    };

    struct Slice {
        Polygons polygons;
        Polygons bottom_contacts;
        size_t   num_branches{ 0 };

        void add(Polygons &&body, Polygons &&contacts, size_t branches = 1)
        {
            append_support_polygons(polygons, std::move(body));
            append_support_polygons(bottom_contacts, std::move(contacts));
            num_branches += branches;
        }

        void unite()
        {
            if (!polygons.empty())
                polygons = union_organic_branch_sections(std::move(polygons));
            if (!bottom_contacts.empty())
                bottom_contacts = union_organic_branch_sections(std::move(bottom_contacts));
            num_branches = 1;
        }
    };

    struct BranchSections {
        std::vector<Slice> slices;
        LayerIndex first_layer_id{-1};

        void include(LayerIndex begin, LayerIndex end)
        {
            const LayerIndex first = slices.empty() ? begin : std::min(first_layer_id, begin);
            const LayerIndex last = slices.empty() ? end : std::max(first_layer_id + LayerIndex(slices.size()), end);
            const size_t count = size_t(last - first);
            const size_t prepend = slices.empty() ? 0 : size_t(first_layer_id - first);
            if (prepend > 0 && slices.capacity() < count) {
                std::vector<Slice> expanded;
                expanded.reserve(count);
                expanded.resize(prepend);
                append(expanded, std::move(slices));
                slices.swap(expanded);
            } else if (prepend > 0) {
                slices.insert(slices.begin(), prepend, Slice{});
            }
            slices.resize(count);
            first_layer_id = first;
        }
    };

    struct Tree {
        std::vector<Branch> branches;
        BranchSections sections;
    };

    std::vector<Tree>        trees;

    struct TreeVisitor {
        static void visit_recursive(std::vector<SupportElements> &move_bounds, SupportElement &start_element, Tree &out) {
            assert(! start_element.state.marked && ! start_element.parents.empty());
            // Collect elements up to a bifurcation above.
            start_element.state.marked = true;
            // For each branch bifurcating from this point:
            //SupportElements &layer       = move_bounds[start_element.state.layer_idx];
            SupportElements &layer_above = move_bounds[start_element.state.layer_idx + 1];
            bool root = out.branches.empty();
            for (size_t parent_idx = 0; parent_idx < start_element.parents.size(); ++ parent_idx) {
                Branch branch;
                branch.path.emplace_back(&start_element);
                // Traverse each branch until it branches again.
                SupportElement &first_parent = layer_above[start_element.parents[parent_idx]];
                assert(! first_parent.state.marked);
                assert(branch.path.back()->state.layer_idx + 1 == first_parent.state.layer_idx);
                branch.path.emplace_back(&first_parent);
                if (first_parent.parents.size() < 2)
                    first_parent.state.marked = true;
                SupportElement *next_branch = nullptr;
                if (first_parent.parents.size() == 1) {
                    for (SupportElement *parent = &first_parent;;) {
                        assert(parent->state.marked);
                        SupportElement &next_parent = move_bounds[parent->state.layer_idx + 1][parent->parents.front()];
                        assert(! next_parent.state.marked);
                        assert(branch.path.back()->state.layer_idx + 1 == next_parent.state.layer_idx);
                        branch.path.emplace_back(&next_parent);
                        if (next_parent.parents.size() > 1) {
                            // Branching point was reached.
                            next_branch = &next_parent;
                            break;
                        }
                        next_parent.state.marked = true;
                        if (next_parent.parents.size() == 0)
                            // Tip is reached.
                            break;
                        parent = &next_parent;
                    }
                } else if (first_parent.parents.size() > 1)
                    // Branching point was reached.
                    next_branch = &first_parent;
                assert(branch.path.size() >= 2);
                assert(next_branch == nullptr || ! next_branch->state.marked);
                branch.has_root = root;
                branch.has_tip  = ! next_branch;
                out.branches.emplace_back(std::move(branch));
                if (next_branch)
                    visit_recursive(move_bounds, *next_branch, out);
            }
        }
    };

    for (LayerIndex layer_idx = 0; layer_idx + 1 < LayerIndex(move_bounds.size()); ++ layer_idx) {
//        int ielement;
        for (SupportElement& start_element : move_bounds[layer_idx]) {
            if (!start_element.state.marked && !start_element.parents.empty()) {
#if 0
                int found = 0;
                if (layer_idx > 0) {
                    for (auto& el : move_bounds[layer_idx - 1]) {
                        for (auto iparent : el.parents)
                            if (iparent == ielement)
                                ++found;
                    }
                    if (found != 0)
                        printf("Found: %d\n", found);
                }
#endif
                trees.push_back({});
                TreeVisitor::visit_recursive(move_bounds, start_element, trees.back());
                assert(!trees.back().branches.empty());
                //FIXME debugging
#if 0
                if (start_element.state.lost) {
                }
                else if (start_element.state.verylost) {
                } else
                    trees.pop_back();
#endif
            }
//            ++ ielement;
        }
    }

    const SlicingParameters &slicing_params = print_object.slicing_parameters();
    MeshSlicingParams mesh_slicing_params;
    mesh_slicing_params.mode = MeshSlicingParams::SlicingMode::Positive;

    struct BranchCollision {
        std::once_flag initialized;
        OrganicSupportPolygonGeometry geometry;
    };
    std::vector<std::array<BranchCollision, 2>> collision_masks(move_bounds.size());
    const auto trim_branch = [&](const Polygons &section, LayerIndex layer_idx, bool min_xy_dist) -> Polygons {
        if (section.empty())
            return {};
        if (layer_idx < 0 || size_t(layer_idx) >= collision_masks.size())
            return diff_clipped(section, volumes.getCollision(0, layer_idx, min_xy_dist), ApplySafetyOffset::Yes);
        BranchCollision &mask = collision_masks[size_t(layer_idx)][min_xy_dist];
        std::call_once(mask.initialized, [&] {
            mask.geometry = OrganicSupportPolygonGeometry(volumes.getCollision(0, layer_idx, min_xy_dist));
        });
        const BoundingBox bounds = get_extents(section).inflated(SCALED_EPSILON);
        return diff(section, organic_support_clipped_candidates(bounds, mask.geometry), ApplySafetyOffset::Yes);
    };

    struct BranchBatch {
        const std::vector<Branch> &branches;
        size_t begin;
        size_t end;
        BranchSections sections;
    };
    // Branches in a large tree share several layers. Limit each job by the
    // length of its branch paths and keep the original traversal order.
    constexpr size_t path_layers_per_batch = 1024;
    std::vector<BranchBatch> batches;
    std::vector<size_t> batch_offsets;
    batch_offsets.reserve(trees.size() + 1);
    for (const Tree &tree : trees) {
        batch_offsets.push_back(batches.size());
        size_t begin = 0;
        size_t path_layers = 0;
        for (size_t i = 0; i < tree.branches.size(); ++i) {
            path_layers += tree.branches[i].path.size();
            if (path_layers >= path_layers_per_batch && i + 1 < tree.branches.size()) {
                batches.push_back({ tree.branches, begin, i + 1, {} });
                begin = i + 1;
                path_layers = 0;
            }
        }
        batches.push_back({ tree.branches, begin, tree.branches.size(), {} });
    }
    batch_offsets.push_back(batches.size());

    const auto bed_interior = rectangular_support_bed_interior(volumes.m_bed_area);

    // A lost root may run out of full-radius positions near a sloping wall.
    // Steer the remaining drop into a nearby trunk within the branch angle.
    const auto rejoin_trunk = [&](LayerIndex first, std::vector<Polygons> &descent) {
        // Keep the normal landing region under any neighbouring contacts.
        // Only bend the extra length that would otherwise be a straight drop.
        const Polygons &start = descent.back();
        const coord_t step = std::min(config.maximum_move_distance, config.support_line_width / 2);
        if (step <= 0 || start.size() != 1)
            return false;
        const Point origin = get_extents(start).center();
        // An intact core and a half-line step guarantee a printable overlap
        // between consecutive copies. Reject clipped routes as a whole.
        if (!contains(offset(start, -config.support_line_width), origin))
            return false;
        double radius2 = 0.;
        for (const Point &p : start.front().points)
            radius2 = std::max(radius2, (p - origin).cast<double>().squaredNorm());
        const double required_radius = std::sqrt(radius2) + 0.5 * config.support_line_width;
        const double min_area = area(start) - tiny_area_threshold();
        const auto &blockers = tree_support.contact_blockers();
        // Bound the search by the local landing depth, never the part height.
        const LayerIndex depth = std::min(first - 1 - LayerIndex(config.raft_layers.size()), 2 * LayerIndex(descent.size()));
        for (LayerIndex count = 1; count <= depth; ++count) {
            throw_on_cancel();
            const LayerIndex layer = first - count;
            const double reach = double(count) * step;
            double best = std::numeric_limits<double>::max();
            const SupportElement *receiver = nullptr;
            for (size_t idx = linear_data_layers[layer]; idx < linear_data_layers[layer + 1]; ++idx) {
                const SupportElement *node = elements_with_link_down[idx].first;
                if (!reaches_plate[idx] || node->parents.empty() || !node->state.result_on_layer_is_set())
                    continue;
                const double d2 = (node->state.result_on_layer - origin).cast<double>().squaredNorm();
                if (d2 <= reach * reach && d2 < best && support_element_radius(config, *node) >= required_radius) {
                    receiver = node;
                    best = d2;
                }
            }
            if (!receiver)
                continue;

            // Stage the whole connection. A failed route must not strand the
            // upper contact or leave a partial spur on a different branch.
            const Vec2d delta = (receiver->state.result_on_layer - origin).cast<double>() / count;
            std::vector<Polygons> route;
            route.reserve(count);
            for (LayerIndex j = 1; j <= count; ++j) {
                const LayerIndex at = first - j;
                Polygons section = start;
                translate(section, Point((delta * j).cast<coord_t>()));
                section = trim_branch(section, at, false);
                if (section.empty())
                    break;
                if (!bed_interior || !bed_interior->contains(get_extents(section)))
                    section = intersection(section, volumes.m_bed_area, ApplySafetyOffset::Yes);
                const size_t model = size_t(at) - config.raft_layers.size();
                if (section.size() != 1 || area(section) < min_area ||
                    (model < blockers.size() && !blockers[model].empty() && !intersection_clipped(section, blockers[model]).empty()))
                    break;
                route.emplace_back(std::move(section));
            }
            if (route.size() == size_t(count)) {
                append(descent, std::move(route));
                return true;
            }
        }
        return false;
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, batches.size()),
        [&](const tbb::blocked_range<size_t> &range) {
            indexed_triangle_set    partial_mesh;
            std::vector<float>      slice_z;
            std::vector<Polygons>   bottom_contacts;
            for (size_t batch_id = range.begin(); batch_id < range.end(); ++batch_id) {
                BranchBatch &batch = batches[batch_id];
                for (size_t branch_id = batch.begin; branch_id < batch.end; ++branch_id) {
                    const Branch &branch = batch.branches[branch_id];
                    // Triangulate the tube.
                    partial_mesh.clear();
                    std::pair<float, float> zspan = extrude_branch(branch.path, config, slicing_params, lifts, branch.has_root, partial_mesh);
                    LayerIndex layer_begin = branch.has_root ?
                        branch.path.front()->state.layer_idx :
                        std::min(branch.path.front()->state.layer_idx, layer_idx_ceil(slicing_params, config, zspan.first));
                    LayerIndex layer_end   = (branch.has_tip ?
                        branch.path.back()->state.layer_idx :
                        std::max(branch.path.back()->state.layer_idx, layer_idx_floor(slicing_params, config, zspan.second))) + 1;
                    slice_z.clear();
                    for (LayerIndex layer_idx = layer_begin; layer_idx < layer_end; ++ layer_idx) {
                        const double print_z  = layer_z(slicing_params, config, layer_idx);
                        const double bottom_z = layer_idx > 0 ? layer_z(slicing_params, config, layer_idx - 1) : 0.;
                        slice_z.emplace_back(float(0.5 * (bottom_z + print_z)));
                    }

                    std::vector<Polygons> slices = slice_mesh(partial_mesh, slice_z, mesh_slicing_params, throw_on_cancel);

                    // ORCA: guard against empty slices from meshing.
                    if (slices.empty())
                        continue;

                    bottom_contacts.clear();
                    // ORCA: trim tiny fragments to reduce degenerate polygon booleans.
                    const double tiny_area = tiny_area_threshold();
                    //FIXME parallelize?
                    for (LayerIndex i = 0; i < LayerIndex(slices.size()); ++i) {
                        // ORCA: safety offset when trimming collision/bed to improve robustness.
                        slices[i] = trim_branch(slices[i], layer_begin + i, true);
                        if (!slices[i].empty() && (!bed_interior || !bed_interior->contains(get_extents(slices[i]))))
                            slices[i] = intersection(slices[i], volumes.m_bed_area, ApplySafetyOffset::Yes);
                        // Belt floor: clip branch slices against the belt surface plane.
                        LayerIndex belt_idx = layer_begin + i;
                        if (belt_idx < LayerIndex(volumes.m_belt_floor.size()) && !volumes.m_belt_floor[belt_idx].empty())
                            slices[i] = diff(slices[i], volumes.m_belt_floor[belt_idx]);
                        remove_small(slices[i], tiny_area);
                    }

                    size_t num_empty = 0;

                    if (slices.front().empty()) {
                        // Some of the initial layers are empty.
                        num_empty = std::find_if(slices.begin(), slices.end(), [](auto &s) { return !s.empty(); }) - slices.begin();
                    }

                    // ORCA: trim leading empty slices to keep layer indices aligned.
                    if (num_empty >= slices.size())
                        continue;

                    if (num_empty > 0) {
                        slices.erase(slices.begin(), slices.begin() + num_empty);
                        layer_begin += LayerIndex(num_empty);
                    }

                    if (branch.has_root) {
                        const Polygons &slice_front_contact = slices.front();
                        size_t prepended_layers = 0;
                        bool joined_trunk = false;
                        if (branch.path.front()->state.to_model_gracious) {
                            if (config.settings.support_floor_layers > 0) {
                                // If bottom Z gap is non-zero, keep bottom contacts even when not touching the model.
                                Polygons contacts;

                                // ORCA: non-zero bottom Z should not be clipped by placeable areas.
                                if (config.support_rests_on_model && config.z_distance_bottom_layers > 0 && layer_begin > 0)
                                    contacts = slice_front_contact;
                                else {
                                    const Polygons &placeable = volumes.getPlaceableAreas(0, layer_begin, [] {});
                                    contacts = intersection_clipped(slice_front_contact, placeable, ApplySafetyOffset::Yes);
                                }

                                remove_small(contacts, tiny_area);

                                // ORCA: ensure bottom contacts exist if clipping removed them.
                                if (contacts.empty() && config.support_rests_on_model && layer_begin > 0 && !slice_front_contact.empty())
                                    contacts = slice_front_contact;
                                if (!contacts.empty())
                                    bottom_contacts.emplace_back(std::move(contacts));
                            }
                        } else if (layer_begin > 0 && (volumes.m_belt_floor.empty() || num_empty == 0)) {
                            // Belt-floor clipping makes initial slices empty often; without this
                            // gate, "verylost" branches propagate rest_support down to layer 0 and
                            // OOM on tall belt prints.
                            // Drop down areas that do rest non - gracefully on the model to ensure the branch actually rests on something.
                            std::vector<Polygons>            bottom_extra_slices;
                            coord_t                         bottom_radius = support_element_radius(config, *branch.path.front());
                            // Belt printer (GeneratorOnly belt floor): the tilted belt surface is the
                            // build surface, so a branch should terminate ON the belt with a thin tip,
                            // not stamp its full footprint straight down to Z=0 and weld neighbouring
                            // branches into a solid floor slab. m_belt_floor is only populated in that
                            // mode, so it doubles as the gate (no effect on other printer types).
                            const bool                      belt_mode = !volumes.m_belt_floor.empty();
                            const LayerIndex layers_propagate_max = std::max<LayerIndex>(1, 5 * bottom_radius / config.layer_height);
                            const bool lost_root = branch.path.front()->state.verylost && !belt_mode;
                            const LayerIndex layer_bottommost = lost_root ? 0 : std::max(0, layer_begin - layers_propagate_max);
                            double                          support_area_min_radius = M_PI * sqr(double(config.branch_radius));
                            double                          support_area_stop = std::max(0.2 * M_PI * sqr(double(bottom_radius)), 0.5 * support_area_min_radius);
                             // Only propagate until the rest area is smaller than this threshold.
                            //double                          support_area_min = 0.1 * support_area_min_radius;
                            for (LayerIndex layer_idx = layer_begin - 1; layer_idx >= layer_bottommost; -- layer_idx) {
                                LayerIndex collision_layer = (layer_idx == layer_begin - 1) ? layer_begin : layer_idx;
                                const Polygons &above = bottom_extra_slices.empty() ? slice_front_contact : bottom_extra_slices.back();
                                Polygons rest_support = trim_branch(above, collision_layer, false);
                                // Belt floor: clip propagated support at belt surface.
                                bool belt_cut = false;
                                if (layer_idx < LayerIndex(volumes.m_belt_floor.size()) && !volumes.m_belt_floor[layer_idx].empty()) {
                                    double area_before = area(rest_support);
                                    rest_support = diff(rest_support, volumes.m_belt_floor[layer_idx]);
                                    // The belt counts as "reached" only when it actually removes part
                                    // of this branch's footprint. The belt half-plane is non-empty at
                                    // every near-belt layer, so testing non-emptiness alone would
                                    // terminate a laterally-distant branch ~1 layer above true contact,
                                    // leaving a gap. Require a real area reduction instead.
                                    belt_cut = belt_mode && area(rest_support) < area_before - tiny_area;
                                }
                                remove_small(rest_support, tiny_area);
                                double rest_support_area = area(rest_support);
                                if (rest_support_area < support_area_stop)
                                    // Don't propagate a fraction of the tree contact surface.
                                    break;
                                bottom_extra_slices.push_back(std::move(rest_support));
                                // Only reroute roots that would exceed the normal
                                // model landing search. Keep short landings intact.
                                if (lost_root && layer_idx > 0 && LayerIndex(bottom_extra_slices.size()) == layers_propagate_max &&
                                    rejoin_trunk(layer_idx, bottom_extra_slices)) {
                                    joined_trunk = true;
                                    break;
                                }
                                // Belt mode: once the belt surface actually starts cutting this branch
                                // it has reached the belt — keep this last (belt-clipped) slice as the
                                // contact and stop, rather than stamping the footprint further down.
                                if (belt_cut)
                                    break;
                            }
                            // Belt mode: no solid support-floor pad under these branches — it is what
                            // welds neighbouring belt-terminating branches into the dense Z=0 slab.
                            // They simply taper out onto the tilted belt as distributed thin contacts.
                            if (!joined_trunk && !belt_mode && config.settings.support_floor_layers > 0) {
                                Polygons contacts;
                                if (!bottom_extra_slices.empty()) {
                                    const Polygons &lowest = bottom_extra_slices.back();
                                    // ORCA: non-zero bottom Z should not be clipped by placeable areas.
                                    if (config.support_rests_on_model && config.z_distance_bottom_layers > 0 && layer_begin > 0)
                                        contacts = intersection_clipped(lowest, Polygons{volumes.m_bed_area}, ApplySafetyOffset::Yes);
                                    else {
                                        const Polygons &placeable = volumes.getPlaceableAreas(0, layer_begin, [] {});
                                        contacts = intersection_clipped(lowest, placeable, ApplySafetyOffset::Yes);
                                    }
                                } else {
                                    // Fallback: use the current contact slice when no propagation happened.
                                    if (config.support_rests_on_model && config.z_distance_bottom_layers > 0 && layer_begin > 0)
                                        contacts = slice_front_contact;
                                    else {
                                        const Polygons &placeable = volumes.getPlaceableAreas(0, layer_begin, [] {});
                                        contacts = intersection_clipped(slice_front_contact, placeable, ApplySafetyOffset::Yes);
                                    }
                                }

                                remove_small(contacts, tiny_area);

                                if (!contacts.empty())
                                    bottom_contacts.emplace_back(std::move(contacts));

                                // ORCA: ensure bottom contacts exist if clipping removed them.
                                if (bottom_contacts.empty() && config.support_rests_on_model && layer_begin > 0 && !slice_front_contact.empty())
                                    bottom_contacts.emplace_back(slice_front_contact);
                            }
                            prepended_layers = bottom_extra_slices.size();
                            layer_begin -= LayerIndex(prepended_layers);
                            slices.insert(slices.begin(), prepended_layers, {});
                            auto it_dst = slices.begin();
                            for (auto it_src = bottom_extra_slices.rbegin(); it_src != bottom_extra_slices.rend(); ++ it_src)
                                *it_dst ++ = std::move(*it_src);
                        }

                        // ORCA: retain bottom contacts even when no placeable areas intersect.
                        // Skipped in belt mode (m_belt_floor populated) so we don't re-introduce a
                        // solid floor pad for branches that terminate on the tilted belt surface.
                        if (!joined_trunk && volumes.m_belt_floor.empty() &&
                            config.support_rests_on_model && branch.path.front()->state.layer_idx > 0 &&
                            config.settings.support_floor_layers > 0 && config.z_distance_bottom_layers > 0 &&
                            bottom_contacts.empty() && !slices[prepended_layers].empty())
                            bottom_contacts.emplace_back(slices[prepended_layers]);

                    }
                    // ORCA: bottom contacts provide the footprint; interface layers are built later.

                    recover_pending_branch_roofs(interface_placer, branch.path, layer_begin, slices);

                    while (! slices.empty() && slices.back().empty()) {
                        slices.pop_back();
                    }

                    // ORCA: recompute layer_end after trimming trailing empty slices.
                    layer_end = layer_begin + LayerIndex(slices.size());

                    if (layer_begin < layer_end) {
                        batch.sections.include(layer_begin, layer_end);
                        for (LayerIndex i = layer_begin; i != layer_end; ++ i) {
                            const size_t j = size_t(i - layer_begin);
                            const bool has_bottom_contacts = j < bottom_contacts.size() && !bottom_contacts[j].empty();
                            if (!slices[j].empty() || has_bottom_contacts)
                                batch.sections.slices[i - batch.sections.first_layer_id].add(std::move(slices[j]),
                                    has_bottom_contacts ? std::move(bottom_contacts[j]) : Polygons{});
                        }
                    }
                }
                // Keep each branch's outer contours and holes together. A
                // local union shrinks the input to the final union of a dense tree.
                if (batch.begin > 0 || batch.end < batch.branches.size())
                    for (Slice &slice : batch.sections.slices)
                        if (slice.num_branches > 1 && slice.polygons.size() + slice.bottom_contacts.size() >= 32)
                            slice.unite();
                throw_on_cancel();
            }
        });

    tbb::parallel_for(tbb::blocked_range<size_t>(0, trees.size()),
        [&](const tbb::blocked_range<size_t> &range) {
            for (size_t tree_id = range.begin(); tree_id < range.end(); ++tree_id) {
                const size_t first_batch = batch_offsets[tree_id];
                BranchSections &tree = trees[tree_id].sections;
                tree = std::move(batches[first_batch].sections);
                for (size_t i = first_batch + 1; i < batch_offsets[tree_id + 1]; ++i) {
                    BranchSections &batch = batches[i].sections;
                    if (batch.slices.empty())
                        continue;
                    tree.include(batch.first_layer_id, batch.first_layer_id + LayerIndex(batch.slices.size()));
                    size_t offset = size_t(batch.first_layer_id - tree.first_layer_id);
                    for (Slice &slice : batch.slices) {
                        if (slice.num_branches > 0)
                            tree.slices[offset].add(std::move(slice.polygons), std::move(slice.bottom_contacts), slice.num_branches);
                        ++offset;
                    }
                }
                throw_on_cancel();
            }
        });

    // A large tree may occupy most of the print height. Its cross-sections
    // can be united independently and then combined in the original order.
    std::vector<Slice *> branched_slices;
    for (Tree &tree : trees)
        for (Slice &slice : tree.sections.slices)
            if (slice.num_branches > 1)
                branched_slices.push_back(&slice);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, branched_slices.size()),
        [&](const tbb::blocked_range<size_t> &range) {
            for (size_t i = range.begin(); i < range.end(); ++i) {
                branched_slices[i]->unite();
                throw_on_cancel();
            }
        });

    size_t num_layers = 0;
    for (const Tree &tree : trees)
        if (tree.sections.first_layer_id >= 0)
            num_layers = std::max(num_layers, size_t(tree.sections.first_layer_id) + tree.sections.slices.size());

    std::vector<Slice> slices(num_layers, Slice{});
    for (Tree &tree : trees) {
        BranchSections &sections = tree.sections;
        if (sections.first_layer_id >= 0) {
            size_t i = size_t(sections.first_layer_id);
            for (Slice &src : sections.slices) {
                if (!src.polygons.empty() || !src.bottom_contacts.empty())
                    slices[i].add(std::move(src.polygons), std::move(src.bottom_contacts));
                ++i;
            }
        }
    }

    if (!move_bounds.empty() && config.raft_layers.empty()) {
        // A roof tip on the build plate may have no upper node to form a mesh with.
        Polygons first_layer_tips;
        for (const SupportElement &element : move_bounds.front()) {
            if (!element.parents.empty() || !element.state.to_buildplate ||
                !element.state.supports_roof || !element.state.result_on_layer_is_set())
                continue;
            const coord_t radius = support_element_radius(config, element);
            if (radius <= 0)
                continue;
            Polygon tip = make_circle_num_segments(radius, SUPPORT_TREE_CIRCLE_RESOLUTION);
            tip.translate(element.state.result_on_layer);
            first_layer_tips.emplace_back(std::move(tip));
        }
        if (!first_layer_tips.empty()) {
            first_layer_tips = diff_clipped(union_(first_layer_tips), volumes.getCollision(0, 0, true), ApplySafetyOffset::No);
            first_layer_tips = intersection(first_layer_tips, volumes.m_bed_area);
            if (!first_layer_tips.empty()) {
                if (slices.empty())
                    slices.emplace_back();
                append(slices.front().polygons, std::move(first_layer_tips));
                ++slices.front().num_branches;
            }
        }
    }

    const size_t layer_count = std::min(move_bounds.size(), slices.size());
    std::vector<Polygons> conformed_contacts(layer_count);
    struct BedContact {
        bool planned{false};
        Polygons demand;
    };
    const bool plan_bed_contacts = config.raft_layers.empty() && volumes.m_belt_floor.empty() &&
        config.support_rests_on_model && is_auto(print_object.config().support_type.value) &&
        tree_support.m_vertical_enforcer_points.empty();
    std::vector<BedContact> bed_contacts(plan_bed_contacts ?
        std::min(layer_count, interface_placer.support_parameters.num_top_interface_layers + 1) : 0);
    const auto &tip_masks = tree_support.tip_contact_masks();
    const SupportGeneratorLayersPtr &top_interfaces = interface_placer.top_interfaces_mutable();
    const size_t overhang_layer_offset = config.z_distance_top_layers + 1;
    const size_t first_model_layer = std::max<size_t>(1, config.raft_layers.size());
    const size_t last_contact_layer = overhangs.size() > overhang_layer_offset ?
        std::min(layer_count, overhangs.size() - overhang_layer_offset) : 0;
    if (!top_contacts.empty() && first_model_layer < last_contact_layer) {
        // Use the original lower interfaces throughout this pass so an
        // extension on one layer cannot authorize another extension above it.
        tbb::parallel_for(tbb::blocked_range<size_t>(first_model_layer, last_contact_layer),
            [&](const tbb::blocked_range<size_t> &range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                    const SupportGeneratorLayer *contact = top_contacts[layer_idx];
                    const Polygons &overhang = overhangs[layer_idx + overhang_layer_offset];
                    if (contact == nullptr || contact->polygons.empty() || contact->overhang_polygons || overhang.empty())
                        continue;

                    if (layer_idx < bed_contacts.size()) {
                        const size_t model_idx = layer_idx + overhang_layer_offset;
                        const Layer &model_layer = *print_object.get_layer(model_idx);
                        const bool has_local_tip = model_idx < tip_masks.size() && !tip_masks[model_idx].empty();
                        const bool has_enforcer = std::any_of(model_layer.loverhangs.begin(), model_layer.loverhangs.end(),
                            [&](const ExPolygon &part) {
                                const auto kind = tree_support.overhang_types.find(&part);
                                return kind != tree_support.overhang_types.end() && kind->second == TreeSupport::Enforced;
                            });
                        if (!has_local_tip && !has_enforcer) {
                            const ExPolygons collision = TreeSupportInternal::interface_collision(print_object, layer_idx,
                                unscaled<coordf_t>(config.xy_distance), slicing_params.gap_support_object);
                            const ExPolygons demand = diff_ex(intersection_ex(union_ex(overhang), model_layer.lslices), collision);
                            BedContact &planned = bed_contacts[layer_idx];
                            planned.planned = true;
                            if (demand.empty())
                                continue;
                            ExPolygons envelope;
                            for (const ExPolygon &part : demand)
                                append(envelope, TreeSupportInternal::overhang_interface_envelope(part, config.xy_distance));
                            const Polygons roof_band = offset(envelope, config.support_roof_line_width, jtRound);
                            append(envelope, union_ex(contact->polygons));
                            // Close seams along the overhang. Limit the roof to
                            // its envelope and one line of structural overlap.
                            const ExPolygons shaped = intersection_ex(
                                diff_ex(closing_ex(envelope, config.support_roof_line_width), collision), roof_band);
                            const BoundingBox demand_bounds = get_extents(demand);
                            for (const ExPolygon &part : shaped) {
                                if (demand_bounds.overlap(part.contour.bounding_box()) &&
                                    !intersection_ex(part, demand).empty() && !intersection_ex(part, contact->polygons).empty())
                                    append(conformed_contacts[layer_idx], to_polygons(part));
                            }
                            if (!conformed_contacts[layer_idx].empty())
                                planned.demand = to_polygons(demand);
                            continue;
                        }
                    }

                    const size_t below = layer_idx - 1;
                    Polygons previous_interface;
                    for (const SupportGeneratorLayer *previous : {
                             top_contacts[below], top_interfaces.empty() ? nullptr : top_interfaces[below] })
                        if (previous != nullptr && is_approx(previous->print_z, contact->bottom_z))
                            append(previous_interface, previous->polygons);
                    if (!previous_interface.empty()) {
                        const Polygons &collision = volumes.getCollision(0, layer_idx, false);
                        conformed_contacts[layer_idx] = conform_top_contact_to_supported_overhang(
                            contact->polygons, overhang, previous_interface, collision);
                    }
                    throw_on_cancel();
                }
            });
    }
    // Plan a short foundation for each joined contact. Commit its geometry
    // together only when the clearance-checked stack reaches the build plate.
    if (!top_contacts.empty()) {
        std::vector<std::optional<Polygons>> foundation_keepouts(bed_contacts.size());
        for (size_t layer_idx = 1; layer_idx < bed_contacts.size(); ++layer_idx) {
            if (bed_contacts[layer_idx].demand.empty())
                continue;
            Polygons rooted_contacts;
            for (ExPolygon &patch : union_ex(conformed_contacts[layer_idx])) {
                Polygons contact = to_polygons(std::move(patch));
                const Polygons foundation = offset(contact, config.min_radius / 2, jtRound);
                std::vector<Polygons> stack(layer_idx);
                const Polygons *above = &contact;
                for (size_t lower = layer_idx; lower-- > 0;) {
                    auto &keepout = foundation_keepouts[lower];
                    if (!keepout) {
                        const double xy = lower == 0 ? print_object.config().support_object_first_layer_gap.value :
                            unscaled<coordf_t>(config.xy_distance);
                        keepout = to_polygons(TreeSupportInternal::interface_collision(
                            print_object, lower, xy, slicing_params.gap_support_object));
                    }
                    ExPolygons sections = diff_ex(foundation, *keepout);
                    for (ExPolygon &part : sections)
                        if (!intersection_ex(part, *above).empty())
                            append(stack[lower], to_polygons(std::move(part)));
                    if (stack[lower].empty())
                        break;
                    above = &stack[lower];
                }
                if (stack.front().empty())
                    continue;
                append(rooted_contacts, std::move(contact));
                for (size_t lower = 0; lower < layer_idx; ++lower) {
                    append(slices[lower].polygons, std::move(stack[lower]));
                    ++slices[lower].num_branches;
                }
                throw_on_cancel();
            }
            conformed_contacts[layer_idx] = std::move(rooted_contacts);
        }
    }

    tbb::parallel_for(tbb::blocked_range<size_t>(0, layer_count, 1),
        [&print_object, &config, &slices, &bottom_contacts, &top_contacts, &conformed_contacts, &bed_contacts,
         &intermediate_layers, &layer_storage, &throw_on_cancel](const tbb::blocked_range<size_t> &range) {
        for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
            Slice &slice = slices[layer_idx];
            assert(intermediate_layers[layer_idx] == nullptr);
            // ORCA: avoid union_ on empty inputs.
            Polygons base_layer_polygons = slice.polygons.empty() ? Polygons{} :
                union_organic_branch_sections(std::move(slice.polygons));
            Polygons bottom_contact_polygons = slice.bottom_contacts.empty() ? Polygons{} :
                (slice.num_branches > 1 ? union_organic_branch_sections(std::move(slice.bottom_contacts)) :
                    std::move(slice.bottom_contacts));

            if (! base_layer_polygons.empty()) {
                base_layer_polygons = smooth_outward(std::move(base_layer_polygons), config.support_line_width);
                base_layer_polygons = polygons_simplify(base_layer_polygons, std::min(scaled<double>(0.03), double(config.resolution)));
            }

            // Subtract top contact layer polygons from support base.
            SupportGeneratorLayer *top_contact_layer = top_contacts.empty() ? nullptr : top_contacts[layer_idx];
            const bool planned_bed_contact = layer_idx < bed_contacts.size() && bed_contacts[layer_idx].planned;
            if (planned_bed_contact || !conformed_contacts[layer_idx].empty())
                top_contact_layer->polygons = std::move(conformed_contacts[layer_idx]);
            if (planned_bed_contact && !bed_contacts[layer_idx].demand.empty())
                top_contact_layer->overhang_polygons = std::make_unique<Polygons>(std::move(bed_contacts[layer_idx].demand));
            if (top_contact_layer && ! top_contact_layer->polygons.empty() && ! base_layer_polygons.empty()) {
                base_layer_polygons = diff(base_layer_polygons, top_contact_layer->polygons);
                if (! bottom_contact_polygons.empty())
                    //FIXME it may be better to clip bottom contacts with top contacts first after they are propagated to produce interface layers.
                    bottom_contact_polygons = diff(bottom_contact_polygons, top_contact_layer->polygons);
            }
            if (! bottom_contact_polygons.empty()) {
                base_layer_polygons = diff(base_layer_polygons, bottom_contact_polygons);
                SupportGeneratorLayer *bottom_contact_layer = bottom_contacts[layer_idx] = &layer_allocate(
                    layer_storage, SupporLayerType::BottomContact, print_object.slicing_parameters(), config, layer_idx);
                bottom_contact_layer->polygons = std::move(bottom_contact_polygons);
            }
            if (! base_layer_polygons.empty()) {
                SupportGeneratorLayer *base_layer = intermediate_layers[layer_idx] = &layer_allocate(
                    layer_storage, SupporLayerType::Base, print_object.slicing_parameters(), config, layer_idx);
                base_layer->polygons = union_organic_branch_sections(std::move(base_layer_polygons));
            }

            throw_on_cancel();
        }
    }, tbb::simple_partitioner());
}

} // namespace TreeSupport3D

void generate_tree_support_3D(PrintObject &print_object, TreeSupport* tree_support, std::function<void()> throw_on_cancel)
{
    size_t idx = 0;
    for (const PrintObject *po : print_object.print()->objects()) {
        if (po == &print_object)
            break;
        ++idx;
    }

    Points bedpts = tree_support->m_machine_border.contour.points;
    Pointfs bedptsf;
    std::transform(bedpts.begin(), bedpts.end(), std::back_inserter(bedptsf), [](const Point &p) { return unscale(p); });
    BuildVolume build_volume{ bedptsf, tree_support->m_print_config->printable_height, {}, {} };

    TreeSupport3D::generate_support_areas(*print_object.print(), tree_support, build_volume, { idx }, throw_on_cancel);
}

} // namespace Slic3r
