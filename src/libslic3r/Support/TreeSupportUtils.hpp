#ifndef slic3r_TreeSupportUtils_hpp_
#define slic3r_TreeSupportUtils_hpp_

#include "../ExPolygon.hpp"
#include "../Flow.hpp"

namespace Slic3r { class PrintObject; }

namespace Slic3r::TreeSupportInternal {

ExPolygons overhang_interface_envelope(const ExPolygon &overhang, coord_t xy_distance);
ExPolygons interface_collision(const PrintObject &object, size_t model_layer, coordf_t xy_distance,
    coordf_t top_gap, const std::vector<ExPolygons> *layer_outlines = nullptr);

// Returns true only for non-printable Roof1stLayer dust created outside the
// original manual-enforcer contact region.
bool should_discard_manual_roof_fragment(
    bool from_manual_contact,
    const ExPolygon &fragment,
    const ExPolygons &original_contact_regions,
    const Flow &flow);

} // namespace Slic3r::TreeSupportInternal

#endif // slic3r_TreeSupportUtils_hpp_
