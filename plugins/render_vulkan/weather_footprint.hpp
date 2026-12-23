#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nane {
// Each bit covers one vertical column of the local bounding box. Mark the
// entire rectangle touched by each triangle, including its interior and
// both sides of a grid boundary. False positives only retain extra draws.
inline std::uint64_t weather_triangle_cells(float x0, float z0, float x1, float z1) noexcept {
    if (!std::isfinite(x0) || !std::isfinite(z0) || !std::isfinite(x1) || !std::isfinite(z1) ||
        x1 < x0 || z1 < z0) return ~std::uint64_t{};
    const auto cell = [](float x) {
        return static_cast<unsigned>(std::clamp(x, 0.F, 7.F));
    };
    const unsigned left = cell(x0 - .0001F), right = cell(x1 + .0001F);
    const unsigned first = cell(z0 - .0001F), last = cell(z1 + .0001F);
    const auto row = (std::uint64_t{2} << right) - (std::uint64_t{1} << left);
    std::uint64_t cells = 0;
    for (unsigned z = first; z <= last; ++z) cells |= row << (8U * z);
    return cells;
}
} // namespace nane
