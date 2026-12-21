#pragma once

#include "nane_snow_cover.hpp"
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <array>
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

// Optional finer centre for contact-heavy tiles. Reuse the wide strip and
// vertex allocation. At half spacing the physical extent stays unchanged.
struct ContactSnowGrid : WideSnowGrid {
    static constexpr int extent = 768;
    static constexpr int offset(int index) noexcept {
        const int x = index - middle;
        const int r = x < 0 ? -x : x;
        const int d = r <= 96 ? r : r <= 144 ? 96 + 2*(r-96) :
                      r <= 160 ? 192 + 4*(r-144) : r <= 176 ? 256 + 8*(r-160) : 384 + 24*(r-176);
        return extent + (x < 0 ? -d : d);
    }
    static float coordinate(float units) noexcept {
        const float x = units - extent;
        const float d = std::abs(x);
        const float r = d <= 96 ? d : d <= 192 ? 96 + (d-96)*.5F :
                        d <= 256 ? 144 + (d-192)*.25F : d <= 384 ? 160 + (d-256)*.125F : 176 + (d-384)/24.F;
        return middle + std::copysign(r,x);
    }
};

struct SnowLayers;
// A local, world-aligned bed for the existing snow draw. Rows run towards
// -Z. A partial update supplies complete rows of the current bed.
struct SnowTile {
    using Sample = SnowPrint;
    static constexpr int width = 257;
    static constexpr int count = width * width;
    glm::vec2 corner{};
    float spacing{};
    int first_row{};
    // Layer submissions borrow a descriptor instead of a grid span. Existing
    // callers always supply nonnegative rows and keep their binary layout.
    static constexpr int layer_update = -0x534E, mesh_update = -0x534D, compute_update = -0x534C, work_update = -0x534B;
    union {
        std::span<const Sample> samples{};
        const SnowLayers* layers;
    };
    bool wide{}; // WideSnowGrid, spacing is measured in the central band
    bool fine_center{}; // ContactSnowGrid, same dimensions as WideSnowGrid
    [[nodiscard]] bool valid() const noexcept {
        if (first_row == layer_update || first_row == mesh_update || first_row == compute_update ||
            first_row == work_update) return layers != nullptr;
        const int n = wide ? WideSnowGrid::width : width;
        return samples.empty() || ((!fine_center || wide) && first_row >= 0 && first_row < n &&
            samples.size() <= static_cast<std::size_t>((n-first_row)*n) &&
            samples.size()%n == 0 && spacing >= .02F && spacing <= .25F &&
            std::abs(corner.x) <= 100000.F && std::abs(corner.y) <= 100000.F);
    }
};

// Each independent grid runs left to right, then front to back, like
// SnowTile. Normals are unit length. The sign of Y permits closed shells.
// The two batches have independent lifetimes and upload revisions.
struct SnowPatch {
    static constexpr unsigned side = 7, count = side * side;
    static constexpr unsigned fixed_limit = 2048, moving_limit = 256;
    struct Vertex { glm::vec3 position; glm::vec2 normal_xz; bool downward{}; };
    std::array<Vertex, count> vertices;
};
// Optional replacement strip for a wide bed. Indices first address the
// unchanged grid, then the supplemental vertices. UINT32_MAX ends a strip.
// Borrow all three spans only until the synchronous set_snow_tile call.
struct SnowTopology {
    static constexpr unsigned vertex_limit = 48000, index_limit = 1024*1024;
    struct Vertex {
        glm::vec3 position;
        glm::vec2 normal_xz;
        std::uint8_t compaction{}, soil{};
    };
    std::span<const Vertex> extra{};
    std::span<const std::uint32_t> indices{};
};
// Borrowed input for the optional project snow_work.comp shader. The grid,
// fixed and moving packet revisions are independent. A patch workgroup
// produces one 7x7 vertex grid in the corresponding frame-local buffer.
struct SnowWork {
    static constexpr std::array<std::size_t,3> capacity{1536*1024,4*1024*1024,256*1024};
    std::array<std::span<const std::byte>,3> packets{};
    unsigned fixed{},moving{};
    bool update_contacts{};
};
struct SnowLayers {
    SnowTile bed{};
    std::span<const SnowPatch> fixed{}, moving{};
    bool update_bed{}, update_fixed{}, update_moving{};
    const SnowTopology* topology{}; // optional, only read for mesh_update
    const SnowWork* work{}; // only read for work_update
    [[nodiscard]] SnowTile submission() const & noexcept {
        SnowTile result{};
        result.first_row = topology && update_bed ? SnowTile::mesh_update : SnowTile::layer_update;
        result.layers = this;
        return result;
    }
    SnowTile submission() const && = delete;
    // Request GPU meshing of a ContactSnowGrid. The tile owner keeps the
    // physical field and marks samples needing extra near-field detail.
    [[nodiscard]] SnowTile computed_submission() const & noexcept {
        auto result=submission();
        if (update_bed && !topology && bed.fine_center && !bed.samples.empty())
            result.first_row=SnowTile::compute_update;
        return result;
    }
    SnowTile computed_submission() const && = delete;
    [[nodiscard]] SnowTile work_submission() const & noexcept {
        auto result=submission();
        result.first_row=SnowTile::work_update;
        return result;
    }
    SnowTile work_submission() const && = delete;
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
