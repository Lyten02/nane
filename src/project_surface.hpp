#pragma once

#include "nane_snow_cover.hpp"
#include <glm/vec2.hpp>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <span>

namespace nane {
struct Precipitation {
    float snow{}, blizzard{}, rain{};
};

// Distance from the first sample, in units of the fine spacing. The central
// 192 cells retain contact detail. Each outer band doubles the spacing on
// that axis. The two directions are independent, so there are no T junctions.
struct WideSnowGrid {
    static constexpr int width = 385;
    static constexpr int count = width * width;
    static constexpr int middle = width / 2;
    static constexpr int extent = 384;
    static constexpr int offset(int index) noexcept {
        const int x = index - middle;
        const int r = x < 0 ? -x : x;
        const int d = r <= 96 ? r : r <= 144 ? 96 + 2*(r-96) : 192 + 4*(r-144);
        return extent + (x < 0 ? -d : d);
    }
    static float coordinate(float units) noexcept {
        const float x = units - extent;
        const float d = std::abs(x);
        const float r = d <= 96 ? d : d <= 192 ? 96 + (d-96)*.5F : 144 + (d-192)*.25F;
        return middle + std::copysign(r,x);
    }
};

// A local, world-aligned bed for the existing snow draw. Rows run towards
// -Z. A partial update supplies complete rows of the current bed.
struct SnowTile {
    using Sample = SnowPrint;
    static constexpr int width = 257;
    static constexpr int count = width * width;
    glm::vec2 corner{};
    float spacing{};
    int first_row{};
    std::span<const Sample> samples{};
    bool wide{}; // WideSnowGrid, spacing is measured in the central band
    [[nodiscard]] bool valid() const noexcept {
        const int n = wide ? WideSnowGrid::width : width;
        return samples.empty() || (first_row >= 0 && first_row < n &&
            samples.size() <= static_cast<std::size_t>((n-first_row)*n) &&
            samples.size()%n == 0 && spacing >= .02F && spacing <= .25F &&
            std::abs(corner.x) <= 100000.F && std::abs(corner.y) <= 100000.F);
    }
};

// Project-owned std430 block at lighting binding 20. Both spans are copied
// synchronously. An omitted tail retains the previous tail at the same offset.
// Empty data clears the entire block and removes the optional snow tile.
struct SurfaceData {
    static constexpr std::size_t capacity = 1024U * 1024U;
    std::span<const std::byte> header{}, tail{};
    [[nodiscard]] bool valid() const noexcept {
        return header.size() <= capacity && tail.size() <= capacity - header.size() &&
               header.size() % 4 == 0 && (!header.empty() || tail.empty());
    }
};
} // namespace nane
