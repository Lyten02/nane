#pragma once
#include "model_lod_limits.hpp"
#include "gpu_buffer.hpp"
#include "scene_visibility.hpp"
#include <glm/glm.hpp>
#include <array>
#include <cstdint>
#include <vector>

namespace nane {
inline constexpr std::uint32_t max_shadow_draw_groups = 4096U;

// Four aggregates, the per-level histogram, then impostors, suppressed alternatives and impostor triangles.
inline constexpr VkDeviceSize visibility_header_bytes = (7U + model_lod_count) * sizeof(std::uint32_t);

struct alignas(16) VisibilitySource {
    glm::vec3 center{};
    // 19 bits for the draw group, 10 for detail in 1/128 steps, 3 for the last mesh LOD.
    std::uint32_t group_lod{};
    glm::vec4 extent{};
    static constexpr unsigned group_mask = (1U << 19U) - 1U;
};
struct alignas(16) VisibilityGroup {
    glm::uvec4 range{};
    std::array<std::uint32_t, model_lod_count> counts{};
    std::array<std::uint32_t, model_lod_count> firsts{};
    std::array<float, model_lod_count> errors{};
    std::uint64_t weather_cells{};
    glm::vec4 lod_sphere{}, impostor_sphere{};
};
struct alignas(16) WeatherVisibility {
    glm::vec4 fog{};    // density, base elevation, height falloff, clear start
    glm::vec4 limits{}; // max range, min fog transmission, snow extinction, shelter width (-1 disables rejection)
    friend bool operator==(const WeatherVisibility&, const WeatherVisibility&) = default;
};
struct alignas(16) VisibilityUniforms {
    glm::mat4 view_projection{1};
    glm::mat4 hiz_view_projection{1};
    std::array<glm::vec4, 6> planes{};
    glm::vec4 camera_pixels{};
    glm::vec4 guard_error{};
    glm::vec4 hiz_params{};
    glm::uvec4 flags{};
    std::array<float, OcclusionGrid::width * OcclusionGrid::height> grid{};
    glm::vec4 cover_center{}, cover_extent{};
    WeatherVisibility weather{};
};
struct alignas(16) ShadowVisibilityUniforms {
    std::array<glm::vec4, 24> cascade_planes{};
    glm::vec4 cascade_pixels_per_meter{};
    glm::uvec4 config{}; // x: source_count, y: group_count, z: cascade_mask, w: lod_enabled
    glm::vec4 params{};  // x: lod_pixel_error
};
static_assert(sizeof(VisibilitySource) == 32 && offsetof(VisibilityGroup, lod_sphere) == 96 && offsetof(VisibilityGroup, impostor_sphere) == 112 && sizeof(VisibilityGroup) == 128);
static_assert(offsetof(VisibilityUniforms, grid) == 288);
static_assert(offsetof(VisibilityGroup, weather_cells) == 88 && sizeof(WeatherVisibility) == 32);
static_assert(sizeof(ShadowVisibilityUniforms) == 432);
struct GpuVisibilityFrame {
    VkDeviceAddress mesh_view_address = 0;
    GpuBuffer visible, indirect, metadata, groups, uniform, staging, readback;
    GpuBuffer shadow_indirect, shadow_uniform;
    GpuBuffer cluster_nodes, cluster_groups;
    GpuBuffer batch_vertices, batch_indices, batch_lookup, batch_commands;
    VkDescriptorSet batch_set = VK_NULL_HANDLE;
    VkBuffer batch_vb = VK_NULL_HANDLE, batch_ib = VK_NULL_HANDLE;
    std::uint64_t batch_revision = 0;
    std::array<GpuBuffer, 5> cluster_outputs;
    std::array<VkDescriptorSet, 5> cluster_sets{};
    VkDescriptorSet descriptor = VK_NULL_HANDLE;
    VkDescriptorSet shadow_descriptor = VK_NULL_HANDLE;
    std::uint64_t scene_revision = 0;
    std::uint64_t skin_palette_revision = 0;
    std::uint64_t view_revision = 0;
    bool statistics_valid = false;
    std::uint32_t statistics_sources = 0, statistics_groups = 0;
    std::vector<std::uint32_t> dirty_records;
    std::vector<std::uint8_t> dirty_flags;
};
} // namespace nane
