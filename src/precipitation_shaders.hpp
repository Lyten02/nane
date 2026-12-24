#pragma once
#include <array>
#include <string_view>

namespace nane {
// Optional project stages in the surface family. Absent stages use the
// engine shaders. Overrides must preserve the corresponding pipeline ABI.
// Optional pair. Set 0 binding 25 is a frame-local SSBO starting with a
// VkDrawIndirectCommand initialized to {3,0,0,0}, followed by 64 bytes per
// candidate. Local size 64. The first uint push constant is the candidate
// count. Append at most one triangle per invocation, keeping firstInstance=0.
// Instance zero of the direct shader still draws the distant atmosphere.
inline constexpr std::string_view snowfall_cull = "snowfall.comp.spv";
inline constexpr std::string_view snowfall_draw = "snowfall_indirect.vert.spv";
inline constexpr std::array<std::string_view, 6> precipitation_shader_files{
    "snowfall.vert.spv", "snowfall.frag.spv", "rain.vert.spv", "rain.frag.spv",
    snowfall_cull, snowfall_draw};
}
