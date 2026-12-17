#pragma once
#include "impostor.hpp"
#include <cstddef>

namespace nane {
inline constexpr float min_lod_error_pixels = 0.1F;
inline constexpr float max_lod_error_pixels = 8.0F;
[[nodiscard]] constexpr bool valid_lod_error_pixels(double value) noexcept {
    return value >= 0.1 && value <= 8.0;
}
// Projected diameter at the midpoint of the tree mesh-to-impostor transition.
inline constexpr float default_impostor_diameter_pixels = 48.F;
inline constexpr float min_impostor_diameter_pixels = 8.F;
inline constexpr float max_impostor_diameter_pixels = 256.F;
[[nodiscard]] constexpr bool valid_impostor_diameter_pixels(double value) noexcept {
    return value >= min_impostor_diameter_pixels && value <= max_impostor_diameter_pixels;
}

inline constexpr std::size_t model_lod_count = 6U;
} // namespace nane
