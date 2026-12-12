#pragma once

#include "LibVGCodeWrapper.hpp"

namespace libvgcode {

// For completed, reloadable plates only. Unlike convert(), this may release
// result.moves once all real path vertices have been transferred. The caller
// must finish reading the moves first and hold the result lock throughout.
std::optional<GCodeInputData> transfer_compact_preview(Slic3r::GCodeProcessorResult &result,
    const std::vector<std::string> &tool_colors, const std::vector<std::string> &print_colors,
    size_t simultaneous_vertices, const Slic3r::Transform3d *belt_xform);

} // namespace libvgcode
