#pragma once

#include <cstdint>

namespace nane {
// The LOD transition token reserves 18 bits for the source draw record.
inline constexpr std::uint32_t default_scene_draw_capacity = 100'001;
inline constexpr std::uint32_t max_scene_draw_capacity = 1U << 18;
}
