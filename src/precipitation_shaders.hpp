#pragma once
#include <array>
#include <string_view>

namespace nane {
// Optional project stages in the surface family. Absent stages use the
// engine shaders. Overrides must preserve the corresponding pipeline ABI.
inline constexpr std::array<std::string_view, 4> precipitation_shader_files{
    "snowfall.vert.spv", "snowfall.frag.spv", "rain.vert.spv", "rain.frag.spv"};
}
