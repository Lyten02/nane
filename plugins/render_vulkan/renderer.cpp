#include "startup_trace.hpp"
#include "job_system.hpp"
#include "water_acoustics.hpp"
#include "vulkan_renderer.hpp"
#include "weather_footprint.hpp"
#include "gpu_grass.hpp"
#include "ocean_shader.hpp"
#include "surface_shader.hpp"
#include "precipitation_shaders.hpp"
#include "ocean_bathymetry.hpp"
#include "camera_projection.hpp"
#include "image_barrier.hpp"

#include "pbr_material.hpp"
#include "model_lod.hpp"
#include "packed_model_vertex.hpp"
#include <meshoptimizer.h>
#include "terrain_height.hpp"
#include "texture_bc_formats.hpp"
#include "texture_compression.hpp"
#include "vulkan_common.hpp"

#include <SDL3/SDL.h>
#include "game_host_path.hpp"

#include <array>
#include <algorithm>
#include <bit>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/matrix_access.hpp>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/mat3x3.hpp>



namespace nane {
namespace {
GrassWindUniform project_wind(const NaneVegetationV1* provider, const GrassWindSettings& settings) noexcept {
    if (!provider || !provider->wind || !settings.enabled) return {};
    const auto wind = provider->wind(settings.direction_degrees, settings.wavelength, settings.speed,
                                     settings.bend, settings.sheen);
    GrassWindUniform result{};
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(wind.wave[i]) || !std::isfinite(wind.response[i])) return {};
        result.wave[i] = wind.wave[i];
        result.response[i] = wind.response[i];
    }
    return result;
}
} // namespace

namespace {

#if NANE_EDITOR_ENABLED
// lodKeep uses 4x4 or 8x8 ordered dithering. Retain the low pixel bits
// when moving the viewport over a tiny, private depth and ID target.
constexpr std::int32_t pick_tile_size = 8;
constexpr VkOffset2D pick_tile_pixel(VkOffset2D pixel) noexcept {
    return {pixel.x % pick_tile_size, pixel.y % pick_tile_size};
}
#endif

struct Vertex {
    float position[3];
    float normal[3];
};

[[nodiscard]] std::filesystem::path sdl_base_directory() {
    if (auto host = game_host_directory(); !host.empty()) return host;
    const char* const base_path = SDL_GetBasePath();
    if (base_path == nullptr) {
        fatal(SDL_GetError());
    }
    const std::string_view sv(base_path);
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(sv.data()), sv.size()));
}

[[nodiscard]] std::filesystem::path resolve_engine_shader_path(
    const std::filesystem::path& base_dir,
    const std::filesystem::path& relative_path) {
    std::error_code ec;
    const std::filesystem::path direct = base_dir / "shaders" / relative_path;
    if (std::filesystem::is_regular_file(direct, ec) && !ec) {
        return direct;
    }
    ec.clear();
    const std::filesystem::path bundled =
        base_dir / "engine" / "shaders" / relative_path;
    if (std::filesystem::is_regular_file(bundled, ec) && !ec) {
        return bundled;
    }
    return direct;
}

[[nodiscard]] std::filesystem::path resolve_engine_core_asset_path(
    const std::filesystem::path& base_dir,
    const std::filesystem::path& relative_path) {
    std::error_code ec;
    const std::filesystem::path direct = base_dir / "assets" / relative_path;
    if (std::filesystem::exists(direct, ec) && !ec) {
        return direct;
    }
    ec.clear();
    const std::filesystem::path bundled =
        base_dir / "engine" / "assets" / relative_path;
    if (std::filesystem::exists(bundled, ec) && !ec) {
        return bundled;
    }
    return direct;
}

#if NANE_EDITOR_ENABLED
struct ParticlePush {
    glm::vec4 world_x, world_y, world_z, projection;
    glm::vec4 color, end_tint, animation, motion;
};
static_assert(sizeof(ParticlePush) == 128);

glm::vec4 particle_seed(const unsigned index, const VfxSettings& s) noexcept {
    const auto random = [](std::uint32_t seed) {
        seed ^= seed >> 16;
        seed *= 0x7feb352dU;
        seed ^= seed >> 15;
        return static_cast<float>((seed * 0x846ca68bU) >> 8) / 16777216.F;
    };
    const auto seed = (index + static_cast<unsigned>(s.seed) * 4096U) * 5U + 1U;
    const float angle = random(seed + 1) * 6.283185F;
    const float spread = std::sqrt(random(seed + 2));
    return {std::cos(angle) * spread, 0.5F + random(seed + 3), std::sin(angle) * spread, random(seed)};
}

static_assert(max_scene_draw_capacity == lod_visibility_source_mask + 1ULL);
#endif


// This flag exists only in prepared draw packets. The high 16 bits carry the authored cutoff.
constexpr std::uint32_t foliage_card_bit = 1U << 15U;

[[nodiscard]] constexpr std::uint32_t foliage_draw_coverage(std::uint32_t coverage, FoliageAlphaMode mode) noexcept {
    if ((coverage & foliage_card_bit) == 0U || mode == FoliageAlphaMode::distance) return coverage;
    // Retain the card marker when fully opaque so filtering still uses the authored leaf UVs.
    return mode == FoliageAlphaMode::off ? coverage & ~material_coverage_alpha_mask_bit : coverage & ~foliage_card_bit;
}

struct alignas(16) FrameUniforms {
    glm::mat4 view_projection{1.0F};
    glm::mat4 inverse_view_projection{1.0F};
    glm::vec4 global_rotation{0.0F, 0.0F, 0.0F, 1.0F};
    glm::vec4 camera_position{0.0F, 0.0F, 0.0F, 1.0F};
    // The panorama sun is centered near (u=0.855, v=0.25). A 0.246-turn
    // texture yaw maps it to this exact world-space light direction.
    glm::vec4 sun_direction_intensity{
        sun_direction_x,
        sun_direction_y,
        sun_direction_z,
        1.0F};
    glm::vec4 sun_color_sky_yaw{1.0F, 0.91F, 0.74F, 0.246F};
    glm::vec4 sky_ambient{0.42F, 0.58F, 0.82F, 0.32F};
    glm::mat4 light_view_projection{1.0F};
    // XY: inverse shadow-map extent. Z: slope-scaled receiver bias.
    // W: minimum receiver bias.
    glm::vec4 shadow_map_parameters{0.0F};
    glm::mat4 unjittered_view_projection{1.0F};
    glm::mat4 previous_unjittered_view_projection{1.0F};
    // X: world water level; Y: speed-integrated time; Z: wave height; W: size / 18.
    glm::vec4 ocean_parameters{0.0F};
    glm::vec4 ocean_color_depth{0.0F};
    // XY: rotation from the original wave spectrum; Z: transparency.
    glm::vec4 ocean_direction_transparency{0.0F};
    alignas(16) float surface_seconds = 0.0F;
    float ocean_foam = 0.0F;
    float water_seconds = 0.0F;
    float previous_water_seconds = 0.0F;
    alignas(16) glm::vec3 ocean_phase{}; // current and prior dispersion time, prior unscaled bend time
    float foliage_alpha_distance_squared = 0.F;
};

struct alignas(16) InstanceData {
    glm::vec4 translation{0.0F};
    glm::vec4 rotation{0.0F, 0.0F, 0.0F, 1.0F};
    glm::vec4 scale{1.0F};
    glm::vec4 color{1.0F};
};

struct alignas(16) PbrInstanceData {
    glm::vec4 translation{0.0F};
    glm::vec4 rotation{0.0F, 0.0F, 0.0F, 1.0F};
    glm::vec4 scale{1.0F};
    PbrMaterial material{};
};



static_assert(offsetof(FrameUniforms, ocean_phase) == 480);
static_assert(offsetof(FrameUniforms, foliage_alpha_distance_squared) == 492);
static_assert(sizeof(FrameUniforms) == 496);
// Shaders which only read the legacy prefix retain their existing offsets.
constexpr auto ocean_spectrum_offset = sizeof(FrameUniforms) + sizeof(SceneWaterBody) * max_inland_waters;
static_assert(ocean_spectrum_offset == 6640); // explicit std140 offset in water_frame.glsl
constexpr auto ocean_bathymetry_offset = ocean_spectrum_offset + 2 * sizeof(OceanSpectrum);
// Append after the optional water payload so all existing frame offsets stay stable.
constexpr auto wind_frame_offset = ocean_bathymetry_offset + sizeof(OceanBathymetry);
static_assert(wind_frame_offset == 15312); // std140 NANE_WIND_FRAME in grass_vertex.glsl
struct alignas(16) WindFrame {
    glm::vec4 forcing, previous_forcing, pixel_plane, previous_pixel_plane;
};
constexpr auto spot_visibility_offset = wind_frame_offset + sizeof(WindFrame);
static_assert(spot_visibility_offset == 15376 && offsetof(SpotVisibility, mask) == 16);
static_assert(sizeof(SpotVisibility) == 16 + 32 * 16); // std140 vec4 + uvec4[32] in point_volume.vert
// Append the raster-to-display scale without moving the water, wind or spot payloads.
constexpr auto material_scale_offset = spot_visibility_offset + sizeof(SpotVisibility);
static_assert(material_scale_offset == 15904); // std140 in surface_lighting_common.glsl
constexpr auto motion_offset = material_scale_offset + sizeof(glm::vec4);
static_assert(motion_offset == 15920);
struct alignas(16) CameraReprojection { glm::mat4 previous_clip; glm::vec4 jitter; };
constexpr auto frame_uniform_bytes = motion_offset + sizeof(CameraReprojection);
static_assert(frame_uniform_bytes <= 16384); // Vulkan minimum maxUniformBufferRange
constexpr unsigned inland_grid_vertices = 6 * 16 * 64;
static_assert(offsetof(FrameUniforms, surface_seconds) == 464);
static_assert(offsetof(FrameUniforms, ocean_parameters) == 416);
static_assert(offsetof(FrameUniforms, ocean_color_depth) == 432);
static_assert(offsetof(FrameUniforms, ocean_direction_transparency) == 448);
static_assert(sizeof(InstanceData) == 64);
static_assert(sizeof(PbrInstanceData) == 96);
static_assert(offsetof(PbrInstanceData, material) == 48U);
static_assert(sizeof(TerrainVertex) == 16);

inline constexpr VkFormat aa_color_format =
    VK_FORMAT_R16G16B16A16_SFLOAT;
inline constexpr VkFormat aa_motion_format =
    VK_FORMAT_R16G16_SFLOAT;
inline constexpr VkFormat motion_tile_format =
    VK_FORMAT_R16G16B16A16_SFLOAT;
inline constexpr std::uint32_t motion_tile_size = 16U;

[[nodiscard]] constexpr std::size_t msaa_index(
    const AntiAliasingMethod method) noexcept {
    return method == AntiAliasingMethod::msaa4x ? 1U : 0U;
}

[[nodiscard]] constexpr VkSampleCountFlagBits vk_msaa_samples(
    const AntiAliasingMethod method) noexcept {
    return method == AntiAliasingMethod::msaa4x
        ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_2_BIT;
}
inline constexpr VkFormat smaa_edges_format =
    VK_FORMAT_R8G8_UNORM;
inline constexpr VkFormat smaa_weights_format =
    VK_FORMAT_R8G8B8A8_UNORM;
inline constexpr VkDeviceSize exposure_histogram_bytes =
    exposure_histogram_bins * sizeof(std::uint32_t);
inline constexpr VkDeviceSize exposure_state_bytes =
    exposure_histogram_bytes + sizeof(ExposureGpuReadback);
inline constexpr std::uint32_t display_push_constant_bytes = 64U;

struct alignas(16) FogPushConstants {
    glm::vec4 color_density{};
    glm::vec4 height_distance{};
    glm::vec4 viewport_opacity{};
    glm::vec4 sun_phase{};
};
static_assert(sizeof(FogPushConstants) == display_push_constant_bytes);
static_assert(offsetof(FogPushConstants, sun_phase) == 48U);
static_assert(offsetof(FogPushConstants, height_distance) == 16U);
static_assert(offsetof(FogPushConstants, viewport_opacity) == 32U);

struct alignas(16) ExposurePushConstants {
    float inverse_resolution[2];
    std::uint32_t exposure_mode;
    std::uint32_t sample_stride;
    std::uint32_t source_width;
    std::uint32_t source_height;
    std::uint32_t metering;
    std::uint32_t reset;
    float delta_seconds;
    float compensation_ev;
    float minimum_ev;
    float maximum_ev;
    float low_percentile;
    float high_percentile;
    float brighten_seconds;
    float darken_seconds;
};
static_assert(sizeof(ExposurePushConstants) == 64U);
static_assert(offsetof(ExposurePushConstants, inverse_resolution) == 0U);
static_assert(offsetof(ExposurePushConstants, exposure_mode) == 8U);
static_assert(offsetof(ExposurePushConstants, sample_stride) == 12U);
static_assert(offsetof(ExposurePushConstants, source_width) == 16U);
static_assert(offsetof(ExposurePushConstants, source_height) == 20U);
static_assert(offsetof(ExposurePushConstants, metering) == 24U);
static_assert(offsetof(ExposurePushConstants, reset) == 28U);
static_assert(offsetof(ExposurePushConstants, delta_seconds) == 32U);
static_assert(offsetof(ExposurePushConstants, compensation_ev) == 36U);
static_assert(offsetof(ExposurePushConstants, minimum_ev) == 40U);
static_assert(offsetof(ExposurePushConstants, maximum_ev) == 44U);
static_assert(offsetof(ExposurePushConstants, low_percentile) == 48U);
static_assert(offsetof(ExposurePushConstants, high_percentile) == 52U);
static_assert(offsetof(ExposurePushConstants, brighten_seconds) == 56U);
static_assert(offsetof(ExposurePushConstants, darken_seconds) == 60U);

struct alignas(16) SubsurfacePushConstants {
    glm::vec4 depth_parameters{};
    glm::uvec2 render_extent{};
    glm::uvec2 padding{};
};
static_assert(sizeof(SubsurfacePushConstants) == 32U);
static_assert(offsetof(SubsurfacePushConstants, depth_parameters) == 0U);
static_assert(offsetof(SubsurfacePushConstants, render_extent) == 16U);

glm::mat4 create_sun_light_view_projection() {
    const glm::vec3 scene_center(0.0F, 1.5F, -7.0F);
    const glm::vec3 light_direction =
        glm::normalize(glm::vec3(
            sun_direction_x,
            sun_direction_y,
            sun_direction_z));
    const glm::mat4 light_view = glm::lookAt(
        scene_center + light_direction * 90.0F,
        scene_center,
        glm::vec3(0.0F, 1.0F, 0.0F));
    glm::mat4 light_projection =
        glm::ortho(-48.0F, 48.0F, -48.0F, 48.0F, 1.0F, 180.0F);
    light_projection[1][1] *= -1.0F;
    return light_projection * light_view;
}

struct SdlSurfaceDeleter {
    void operator()(SDL_Surface* const surface) const noexcept {
        SDL_DestroySurface(surface);
    }
};

using SdlSurface = std::unique_ptr<SDL_Surface, SdlSurfaceDeleter>;

class ImmediateSubmission final {
public:
    explicit ImmediateSubmission(VulkanContext& context)
        : context_(context) {
        VkCommandPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool_info.queueFamilyIndex =
            context_.queue_families().graphics;
        VK_CHECK(vkCreateCommandPool(
            context_.device(), &pool_info, nullptr,
            command_pool_.put(context_.device(), vkDestroyCommandPool)));

        VkCommandBufferAllocateInfo allocate_info{};
        allocate_info.sType =
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocate_info.commandPool = command_pool_.get();
        allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate_info.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(
            context_.device(), &allocate_info, &command_buffer_));

        VkFenceCreateInfo fence_info{};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VK_CHECK(vkCreateFence(
            context_.device(), &fence_info, nullptr,
            fence_.put(context_.device(), vkDestroyFence)));

        VkCommandBufferBeginInfo begin_info{};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags =
            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(command_buffer_, &begin_info));
    }

    ~ImmediateSubmission() noexcept {
        if (pending_) {
            // A failed wait may leave work pending. Try to retire it before
            // members (and the caller's staging buffer) are destroyed.
            const VkResult result = vkDeviceWaitIdle(context_.device());
            if (result != VK_SUCCESS) {
                std::fprintf(stderr, "Upload cleanup wait failed: %d\n", result);
            }
        }
    }

    ImmediateSubmission(const ImmediateSubmission&) = delete;
    ImmediateSubmission& operator=(const ImmediateSubmission&) = delete;
    ImmediateSubmission(ImmediateSubmission&&) = delete;
    ImmediateSubmission& operator=(ImmediateSubmission&&) = delete;

    [[nodiscard]] VkCommandBuffer command_buffer() const noexcept {
        return command_buffer_;
    }

    void submit_and_wait() {
        if (submitted_) {
            fatal("Immediate command buffer was submitted more than once.");
        }
        VK_CHECK(vkEndCommandBuffer(command_buffer_));
        VkCommandBufferSubmitInfo command_info{};
        command_info.sType =
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        command_info.commandBuffer = command_buffer_;
        command_info.deviceMask = 1U;
        VkSubmitInfo2 submit_info{};
        submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submit_info.commandBufferInfoCount = 1;
        submit_info.pCommandBufferInfos = &command_info;
        VK_CHECK(vkQueueSubmit2(
            context_.graphics_queue(), 1, &submit_info, fence_.get()));
        submitted_ = true;
        pending_ = true;
        const VkFence fence = fence_.get();
        VK_CHECK(vkWaitForFences(
            context_.device(), 1, &fence, VK_TRUE, UINT64_MAX));
        pending_ = false;
    }

private:
    VulkanContext& context_;
    DeviceObject<VkCommandPool> command_pool_{};
    VkCommandBuffer command_buffer_ = VK_NULL_HANDLE;
    DeviceObject<VkFence> fence_{};
    bool submitted_ = false;
    bool pending_ = false;
};

enum TimestampQuery : std::uint32_t {
    timestamp_frame_begin = 0,
    timestamp_workload_begin,
    timestamp_workload_end,
    timestamp_geometry_begin,
    timestamp_geometry_end,
    timestamp_frame_end,
    timestamp_shadow_begin,
    timestamp_shadow_end,
    timestamp_visibility_begin,
    timestamp_visibility_end,
    timestamp_postprocess_end,
    timestamp_display_begin,
    timestamp_display_end,
    timestamp_depth_prepass_end,
    timestamp_subsurface_begin,
    timestamp_subsurface_end,
    timestamp_exposure_begin,
    timestamp_exposure_end,
    timestamp_motion_blur_begin,
    timestamp_motion_blur_end,
    timestamp_hair_begin,
    timestamp_hair_end,
    timestamp_spot_begin,
    timestamp_spot_end,
    timestamp_voxel_geometry_begin,
    timestamp_voxel_geometry_end,
    timestamp_voxel_light_begin,
    timestamp_voxel_light_end,
    timestamp_local_light_begin,
    timestamp_local_light_end,
    timestamp_tressfx_begin,
    timestamp_tressfx_end,
    timestamp_query_count,
};

inline constexpr std::uint32_t workload_element_count = 262'144;

std::uint32_t hash_u32(std::uint32_t value) {
    value ^= value >> 16U;
    value *= 0x7feb352dU;
    value ^= value >> 15U;
    value *= 0x846ca68bU;
    value ^= value >> 16U;
    return value;
}

float hash_unit(const std::uint32_t value) {
    return static_cast<float>(hash_u32(value) & 0x00ff'ffffU) /
           static_cast<float>(0x00ff'ffffU);
}

// The demo uses a bounded 256 x 192 heightfield. It preserves the landscape
// silhouette while avoiding the previous 10-million-triangle brute-force
// mesh. Triangle strips retain post-transform vertex reuse.
inline constexpr std::uint32_t terrain_cell_count_x = 256U;
inline constexpr std::uint32_t terrain_cell_count_z = 192U;
inline constexpr std::uint32_t terrain_vertex_count_x =
    terrain_cell_count_x + 1U;
inline constexpr std::uint32_t terrain_vertex_count_z =
    terrain_cell_count_z + 1U;
inline constexpr std::uint32_t terrain_vertex_count =
    terrain_vertex_count_x * terrain_vertex_count_z;
inline constexpr std::uint32_t terrain_triangle_count =
    terrain_cell_count_x * terrain_cell_count_z * 2U;
inline constexpr std::uint32_t terrain_index_count =
    terrain_vertex_count_x * 2U * terrain_cell_count_z +
    (terrain_cell_count_z - 1U);
inline constexpr float terrain_extent_x = 60.0F;
inline constexpr float terrain_extent_z = 50.0F;
inline constexpr float terrain_spacing_x =
    terrain_extent_x / static_cast<float>(terrain_cell_count_x);
inline constexpr float terrain_spacing_z =
    terrain_extent_z / static_cast<float>(terrain_cell_count_z);
inline constexpr float landscape_base_height = -4.0F;
inline constexpr float landscape_near_edge_z = 18.0F;
static_assert(terrain_vertex_count == 49'601U);
static_assert(terrain_triangle_count == 98'304U);
static_assert(terrain_index_count == 98'879U);

template<std::uint32_t columns, std::uint32_t rows>
std::vector<std::uint32_t> heightfield_strip_indices() {
    static_assert(columns > 1 && rows > 1 && std::uint64_t(columns) * rows < UINT32_MAX);
    std::vector<std::uint32_t> indices;
    indices.reserve((2ULL * columns + 1) * (rows - 1) - 1);
    for (std::uint32_t row = 0; row + 1 < rows; ++row) {
        for (std::uint32_t col = 0; col < columns; ++col) {
            indices.push_back((row + 1) * columns + col);
            indices.push_back(row * columns + col);
        }
        if (row + 2 < rows) indices.push_back(UINT32_MAX);
    }
    return indices;
}

void draw_snow(VkCommandBuffer cmd, const SnowSurface& snow, VkBuffer standard, const FrameContext& frame,
               const SnowMesher& mesher, unsigned index, bool background) {
    const auto& generated=mesher.draw_slot(index,background);
    if (snow.computed()) generated.draw(cmd);
    constexpr VkDeviceSize offset=0;
    const VkBuffer vertices=frame.snow_vertices.handle();
    vkCmdBindVertexBuffers(cmd,0,1,&vertices,&offset);
    const auto& order=snow.detail().order;
    if (!order.empty()) {
        vkCmdBindIndexBuffer(cmd, frame.snow_order.handle(), 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, static_cast<std::uint32_t>(order.size()), 1, 0, 0, 0);
    }
    vkCmdBindIndexBuffer(cmd, standard, 0, VK_INDEX_TYPE_UINT32);
    if (snow.enabled() && !snow.computed() && order.empty()) vkCmdDrawIndexed(cmd, snow.draw_count(), 1, snow.first_index(), 0, 0);
    for (const auto& batch : snow.batches()) {
        if (batch.size()) vkCmdDrawIndexed(cmd, batch.size()*SnowSurface::patch_stride-1,
                                          1, SnowSurface::patch_first, batch.offset, 0);
    }
    if(snow.programmed()) generated.patches(cmd,background?&mesher.current[index]:nullptr);
}

float landscape_height(const float x, const float z) noexcept {
    return procedural_landscape_height(x, z);
}

std::int16_t pack_snorm16(const float value) noexcept {
    const float scaled =
        std::round(std::clamp(value, -1.0F, 1.0F) * 32767.0F);
    return static_cast<std::int16_t>(scaled);
}

constexpr std::array kCubeVertices{
    // +Z
    Vertex{{-1, -1,  1}, { 0,  0,  1}},
    Vertex{{ 1, -1,  1}, { 0,  0,  1}},
    Vertex{{ 1,  1,  1}, { 0,  0,  1}},
    Vertex{{-1,  1,  1}, { 0,  0,  1}},
    // -Z
    Vertex{{ 1, -1, -1}, { 0,  0, -1}},
    Vertex{{-1, -1, -1}, { 0,  0, -1}},
    Vertex{{-1,  1, -1}, { 0,  0, -1}},
    Vertex{{ 1,  1, -1}, { 0,  0, -1}},
    // +X
    Vertex{{ 1, -1,  1}, { 1,  0,  0}},
    Vertex{{ 1, -1, -1}, { 1,  0,  0}},
    Vertex{{ 1,  1, -1}, { 1,  0,  0}},
    Vertex{{ 1,  1,  1}, { 1,  0,  0}},
    // -X
    Vertex{{-1, -1, -1}, {-1,  0,  0}},
    Vertex{{-1, -1,  1}, {-1,  0,  0}},
    Vertex{{-1,  1,  1}, {-1,  0,  0}},
    Vertex{{-1,  1, -1}, {-1,  0,  0}},
    // +Y
    Vertex{{-1,  1,  1}, { 0,  1,  0}},
    Vertex{{ 1,  1,  1}, { 0,  1,  0}},
    Vertex{{ 1,  1, -1}, { 0,  1,  0}},
    Vertex{{-1,  1, -1}, { 0,  1,  0}},
    // -Y
    Vertex{{-1, -1, -1}, { 0, -1,  0}},
    Vertex{{ 1, -1, -1}, { 0, -1,  0}},
    Vertex{{ 1, -1,  1}, { 0, -1,  0}},
    Vertex{{-1, -1,  1}, { 0, -1,  0}},
};

constexpr std::array<std::uint16_t, 36> kCubeIndices{
     0,  1,  2,  2,  3,  0,
     4,  5,  6,  6,  7,  4,
     8,  9, 10, 10, 11,  8,
    12, 13, 14, 14, 15, 12,
    16, 17, 18, 18, 19, 16,
    20, 21, 22, 22, 23, 20,
};

constexpr std::array kPlaneVertices{
    Vertex{{-1, 0,  1}, {0, 1, 0}},
    Vertex{{ 1, 0,  1}, {0, 1, 0}},
    Vertex{{ 1, 0, -1}, {0, 1, 0}},
    Vertex{{-1, 0, -1}, {0, 1, 0}},
};

constexpr std::array<std::uint16_t, 6> kPlaneIndices{
    0, 1, 2, 2, 3, 0,
};

inline constexpr std::uint32_t pbr_sample_slices = 48U;
inline constexpr std::uint32_t pbr_sample_stacks = 24U;
inline constexpr std::uint32_t pbr_sample_vertex_count =
    2U + (pbr_sample_stacks - 1U) * pbr_sample_slices;
inline constexpr std::uint32_t pbr_sample_triangle_count =
    2U * pbr_sample_slices * (pbr_sample_stacks - 1U);
inline constexpr std::uint32_t pbr_sample_index_count =
    pbr_sample_triangle_count * 3U;
inline constexpr std::uint32_t pbr_sample_count = 10U;
inline constexpr std::uint32_t demo_instance_count =
    1U + 28U; // Includes capacity for the optional material chart.
inline constexpr std::uint32_t demo_ground_instance = 0U;
inline constexpr std::uint32_t demo_sample_first_instance = 1U;
static_assert(
    pbr_sample_vertex_count <=
    std::numeric_limits<std::uint16_t>::max());

struct PbrSampleMesh {
    std::vector<Vertex> vertices;
    std::vector<std::uint16_t> indices;
};

[[nodiscard]] PbrSampleMesh create_pbr_sample_mesh() {
    PbrSampleMesh mesh;
    mesh.vertices.reserve(pbr_sample_vertex_count);
    mesh.indices.reserve(pbr_sample_index_count);
    mesh.vertices.push_back(Vertex{{0.0F, 1.0F, 0.0F},
                                   {0.0F, 1.0F, 0.0F}});

    constexpr float pi = 3.14159265358979323846F;
    constexpr float two_pi = 2.0F * pi;
    for (std::uint32_t stack = 1U;
         stack < pbr_sample_stacks;
         ++stack) {
        const float polar =
            pi * static_cast<float>(stack) /
            static_cast<float>(pbr_sample_stacks);
        const float ring_radius = std::sin(polar);
        const float y = std::cos(polar);
        for (std::uint32_t slice = 0U;
             slice < pbr_sample_slices;
             ++slice) {
            const float azimuth =
                two_pi * static_cast<float>(slice) /
                static_cast<float>(pbr_sample_slices);
            const float x = ring_radius * std::cos(azimuth);
            const float z = ring_radius * std::sin(azimuth);
            mesh.vertices.push_back(
                Vertex{{x, y, z}, {x, y, z}});
        }
    }
    mesh.vertices.push_back(Vertex{{0.0F, -1.0F, 0.0F},
                                   {0.0F, -1.0F, 0.0F}});

    const auto vertex_index =
        [](const std::uint32_t stack,
           const std::uint32_t slice) noexcept {
            return static_cast<std::uint16_t>(
                1U +
                (stack - 1U) * pbr_sample_slices +
                slice % pbr_sample_slices);
        };
    for (std::uint32_t slice = 0U;
         slice < pbr_sample_slices;
         ++slice) {
        const std::uint16_t current = vertex_index(1U, slice);
        const std::uint16_t next = vertex_index(1U, slice + 1U);
        mesh.indices.push_back(0U);
        mesh.indices.push_back(next);
        mesh.indices.push_back(current);
    }
    for (std::uint32_t stack = 1U;
         stack + 1U < pbr_sample_stacks;
         ++stack) {
        for (std::uint32_t slice = 0U;
             slice < pbr_sample_slices;
             ++slice) {
            const std::uint16_t current =
                vertex_index(stack, slice);
            const std::uint16_t next =
                vertex_index(stack, slice + 1U);
            const std::uint16_t below =
                vertex_index(stack + 1U, slice);
            const std::uint16_t below_next =
                vertex_index(stack + 1U, slice + 1U);
            mesh.indices.push_back(current);
            mesh.indices.push_back(next);
            mesh.indices.push_back(below);
            mesh.indices.push_back(next);
            mesh.indices.push_back(below_next);
            mesh.indices.push_back(below);
        }
    }
    const auto bottom = static_cast<std::uint16_t>(
        mesh.vertices.size() - 1U);
    const std::uint32_t last_ring = pbr_sample_stacks - 1U;
    for (std::uint32_t slice = 0U;
         slice < pbr_sample_slices;
         ++slice) {
        const std::uint16_t current =
            vertex_index(last_ring, slice);
        const std::uint16_t next =
            vertex_index(last_ring, slice + 1U);
        mesh.indices.push_back(bottom);
        mesh.indices.push_back(current);
        mesh.indices.push_back(next);
    }
    if (mesh.vertices.size() != pbr_sample_vertex_count ||
        mesh.indices.size() != pbr_sample_index_count) {
        fatal("PBR sample sphere generation count mismatch.");
    }
    return mesh;
}

template <typename T, std::size_t FirstSize, std::size_t SecondSize>
constexpr std::array<T, FirstSize + SecondSize> concatenate(
    const std::array<T, FirstSize>& first,
    const std::array<T, SecondSize>& second) {
    std::array<T, FirstSize + SecondSize> result{};
    for (std::size_t index = 0; index < FirstSize; ++index) {
        result[index] = first[index];
    }
    for (std::size_t index = 0; index < SecondSize; ++index) {
        result[FirstSize + index] = second[index];
    }
    return result;
}

constexpr auto kGeometryVertices =
    concatenate(kCubeVertices, kPlaneVertices);
constexpr auto kGeometryIndices =
    concatenate(kCubeIndices, kPlaneIndices);

inline constexpr std::uint32_t cube_index_count =
    static_cast<std::uint32_t>(kCubeIndices.size());
inline constexpr std::uint32_t cube_triangle_count = cube_index_count / 3U;
inline constexpr std::uint32_t plane_first_index = cube_index_count;
inline constexpr std::int32_t plane_vertex_offset =
    static_cast<std::int32_t>(kCubeVertices.size());
inline constexpr std::uint32_t plane_index_count =
    static_cast<std::uint32_t>(kPlaneIndices.size());
inline constexpr std::uint32_t plane_triangle_count = plane_index_count / 3U;
inline constexpr std::uint32_t sky_triangle_count = 1U;
inline constexpr std::uint64_t scene_triangle_count =
    sky_triangle_count +
    plane_triangle_count +
    terrain_triangle_count +
    static_cast<std::uint64_t>(pbr_sample_triangle_count) *
        pbr_sample_count;
inline constexpr std::uint32_t scene_object_count =
    2U + pbr_sample_count;
static_assert(scene_triangle_count == 120'387ULL);

template <typename T, std::size_t N>
std::span<const std::byte> as_bytes(const std::array<T, N>& values) {
    return std::as_bytes(std::span{values});
}


void transition_tracked_image(
    const VkCommandBuffer command_buffer,
    const GpuTexture& texture,
    VkImageLayout& current_layout,
    const VkImageLayout new_layout,
    const VkPipelineStageFlags2 known_src_stage,
    const VkAccessFlags2 known_src_access,
    const VkPipelineStageFlags2 dst_stage,
    const VkAccessFlags2 dst_access) {
    const bool has_previous_contents =
        current_layout != VK_IMAGE_LAYOUT_UNDEFINED;
    transition_image(
        command_buffer,
        texture.image(),
        texture.aspect_mask(),
        current_layout,
        new_layout,
        has_previous_contents ? known_src_stage : VK_PIPELINE_STAGE_2_NONE,
        has_previous_contents ? known_src_access : VK_ACCESS_2_NONE,
        dst_stage,
        dst_access);
    current_layout = new_layout;
}

void transition_acquired_image(
    const VkCommandBuffer command_buffer,
    const VkImage image, VkImageLayout previous = VK_IMAGE_LAYOUT_UNDEFINED) {
    // Chain the layout transition to the acquire semaphore wait in
    // draw_frame(). Discarding contents does not remove the WSI dependency.
    transition_image(
        command_buffer, image, VK_IMAGE_ASPECT_COLOR_BIT,
        previous, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
}

[[nodiscard]] std::vector<std::byte> load_dds_payload(
    const std::filesystem::path& path,
    const std::size_t expected_payload_size) {
    constexpr std::size_t legacy_dds_header_size = 128U;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        std::cerr << "Unable to open SMAA lookup texture: " << path << '\n';
        fatal("Missing SMAA lookup texture.");
    }
    const std::streamoff file_size = input.tellg();
    if (file_size < 0 ||
        static_cast<std::uint64_t>(file_size) !=
            legacy_dds_header_size + expected_payload_size) {
        fatal("Unexpected SMAA DDS payload size.");
    }
    input.seekg(0);
    std::array<char, legacy_dds_header_size> header{};
    input.read(header.data(), static_cast<std::streamsize>(header.size()));
    if (!input ||
        header[0] != 'D' || header[1] != 'D' ||
        header[2] != 'S' || header[3] != ' ') {
        fatal("Invalid SMAA DDS header.");
    }
    std::vector<std::byte> payload(expected_payload_size);
    input.read(
        reinterpret_cast<char*>(payload.data()),
        static_cast<std::streamsize>(payload.size()));
    if (!input) {
        fatal("Unable to read SMAA DDS payload.");
    }
    return payload;
}

} // namespace

VulkanRenderer::~VulkanRenderer() {
    shutdown();
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::push_spom(VkCommandBuffer command, const EditorModelDraw& draw) const {
    const auto& settings = draw.tessellation;
    const std::array parameters{
        glm::vec4(settings.displacement_scale, settings.displacement_center,
                  static_cast<float>(settings.max_steps), (draw.coverage & material_coverage_two_sided_bit) ? 1.F : 0.F),
        glm::vec4(static_cast<float>(settings.up_facing_only), settings.normal_threshold, settings.uv_edge_fade, 0.F),
        draw.spom_uv_bounds};
    const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
        mesh_stages();
    vkCmdPushConstants(command, pipeline_layout_, stages, 80U, sizeof(parameters), parameters.data());
}

bool VulkanRenderer::record_tressfx_fibers(VkCommandBuffer command, GraphicsPipeline& pipeline,
    const EditorModelDraw& draw, VkExtent2D extent, float distance_sq) {
    const auto settings = hair_render_settings_;
    if (settings.mode != HairMode::full || settings.fiber_fraction <= 0.F) return false;
    const auto& asset = editor_model_assets_[draw.asset_index];
    const auto& t = asset.tressfx;
    const float range = t.guides?std::min(t.distance,t.fiber_distance):t.fiber_distance;
    if ((!t.fibers && t.attached.empty()) || t.guide_submesh != draw.submesh_index || !(distance_sq < range*range) ||
        !draw.uses_skinned_pool || draw.instance_count != 1U) return false;
    const auto index = find_skinned_slot_index(draw.node_id);
    if (!index) return false;
    const auto& slot = skinned_node_slots_[*index];
    if ((t.guides && !slot.hair_dispatch) || slot.asset_index != draw.asset_index ||
        slot.vertex_offset != static_cast<std::uint32_t>(draw.vertex_offset)) return false;
    const auto source = gpu_visibility_active_ ? draw.first_instance :
        lod_visibility_source(visible_indices_[draw.first_instance]);
    const auto count = t.fiber_count();
    if (!count && t.attached.empty()) return false;
    const float opacity = 1.F - glm::smoothstep(.60F,1.F,std::sqrt(distance_sq)/range);
    struct Parameters {
        std::uint32_t source, particles, group_size, fibers;
        float width, height, radius, opacity;
        std::int32_t first;
        std::uint32_t ring_stride, salt, attached;
    };
    static_assert(sizeof(Parameters)==48U);
    // Attribute 1 is the indexed vertex. The adjacent positions at 0 and
    // 2 expose its partner without requiring a storage descriptor or BDA.
    // A live slot has history space after the last vertex. For an external
    // model with no prefix omit its first segment at pool address zero.
    Parameters params{source,t.particles,t.followers+1U,count,
        float(extent.width),float(extent.height),t.fiber_radius,opacity,0,0U,0U,0U};
    pipeline.bind(command);
    const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
        mesh_stages();
    if (asset.fiber_index_buffer.handle()!=VK_NULL_HANDLE)
        vkCmdBindIndexBuffer(command,asset.fiber_index_buffer.handle(),0U,VK_INDEX_TYPE_UINT32);
    auto cursor = asset.fiber_first_index;
    // Round once over the actor. Rounding each strip independently makes
    // whole layers of one child per strip switch abruptly at 50 percent.
    // Guide prefixes cover both sides of the face in the Studio sampler.
    std::uint32_t authored=0, allocated=0;
    const auto issue = [&](std::uint32_t start, std::uint32_t strips, std::uint32_t trim=0U) {
        if (!strips) return;
        params.first = static_cast<std::int32_t>(slot.vertex_offset+start)-1;
        const auto skip = params.first < 0 ? 6U : 0U;
        const auto stride = 6U*(params.particles-1U);
        const auto size = strips*stride;
        const auto per_strip = params.fibers;
        auto low = per_strip;
        std::uint32_t extra = 0;
        if (settings.fiber_fraction < 1.F) {
            // The asset's two pair budgets bound the running total.
            authored += strips*per_strip;
            const auto next = static_cast<std::uint32_t>(
                std::lround(authored * static_cast<double>(settings.fiber_fraction)));
            low = (next-allocated)/strips;
            extra = (next-allocated)%strips;
            allocated = next;
        }
        const auto batch = [&](std::uint32_t first, std::uint32_t n, std::uint32_t children) {
            if (!n || !children) return;
            const auto left = first ? 0U : skip;
            const auto right = first+n==strips ? trim : 0U;
            if (n*stride <= left+right) return;
            params.fibers=children;
            vkCmdPushConstants(command,pipeline_layout_,stages,80U,sizeof(params),&params);
            vkCmdDrawIndexed(command,n*stride-left-right,children,cursor+first*stride+left,
                             draw.vertex_offset-1,0U);
            const auto omitted = (left==stride ? 1U : 0U)+(right==stride ? 1U : 0U);
            hair_draw_stats_.fibers += std::uint64_t{n-omitted}*children;
        };
        batch(0,extra,low+1U);
        batch(extra,strips-extra,low);
        params.fibers=per_strip;
        cursor += size;
    };
    if (t.fibers) issue(t.first_vertex,t.guides);
    params.group_size = 1U;
    for (const auto& binding : t.bindings) {
        for (const auto& band : binding.bands) {
            if (!band.rows) continue;
            params.ring_stride = band.stride;
            params.particles = band.rows;
            params.salt += 0x9e3779b9U;
            issue(binding.first_vertex+band.offset,band.strips());
        }
    }
    params.ring_stride = 0U;
    params.attached = 1U;
    for (const auto& g : t.attached) {
        params.particles = g.particles;
        params.fibers = g.fibers;
        params.radius = g.radius;
        params.salt += 0x9e3779b9U;
        // Facial-only rigs have no history backing the next-position
        // attribute. Never read one vertex past the end of the slot.
        issue(g.first_vertex,g.guides,!slot.hair_history_vertices && g.end()==slot.vertex_count?6U:0U);
    }
    return true;
}

bool VulkanRenderer::use_fast_outdoor_lighting() const noexcept {
    return lighting_settings_.dynamic &&
           lighting_uniforms_.options.x > 0.5F &&
           lighting_uniforms_.rain.x == 0.0F &&
           lighting_uniforms_.rain.y == 0.0F &&
           lighting_uniforms_.local_light_counts.x == 0U &&
           baked_probe_header_.dimensions.x == 0U &&
           mode_ != RunMode::gpu_saturation &&
           gpu_workload_iterations_ == 0U;
}

GraphicsPipeline* VulkanRenderer::model_geometry_pipeline(
    GraphicsPipeline* ordinary, const EditorModelDraw& draw) const {
    const auto& submesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
    if (is_card(submesh.impostor_type)) {
        if (!ordinary->card) fatal("Missing octahedral impostor pipeline.");
        return ordinary->card;
    }
    if (submesh.material.model == MaterialModel::gpu_grass) {
        if (!ordinary->grass) fatal("GPU grass render pass has no geometry pipeline.");
        return ordinary->grass;
    }
    if (submesh.material.model == MaterialModel::strand_hair && ordinary != model_shadow_pipeline_)
        return ordinary;
    const bool impostor_blend = submesh.impostor_sphere.w != 0.F && scene_impostors_fit_ &&
        visibility_settings_.impostor_type != ImpostorType::off && visibility_settings_.lod && lod_fade_pattern_ != LodFadePattern::off;
    if (impostor_blend && lod_fade_actual() == LodFadePattern::off) {
        // Cluster cuts do not use mesh-LOD temporal fades. Only participating
        // trees need the dither-aware depth prepass during the spatial handoff.
        if (ordinary == depth_geometry_.models) return lod_depth_model_;
        if (ordinary == depth_temporal_geometry_.models) return lod_depth_temporal_model_;
        for (std::size_t i = 0; i < depth_msaa_geometry_.size(); ++i)
            if (ordinary == depth_msaa_geometry_[i].models) return lod_depth_msaa_model_[i];
    }
    const auto coverage = foliage_draw_coverage(draw.coverage, visibility_settings_.foliage_alpha.mode);
    if (ordinary->opaque && !(coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask)) &&
        (ordinary == model_shadow_pipeline_ || (lod_fade_actual() == LodFadePattern::off && !impostor_blend))) {
        if (draw.opaque_surface == OpaqueSurface::standard && ordinary->standard) return ordinary->standard;
        if (draw.opaque_surface == OpaqueSurface::skin && ordinary->skin) return ordinary->skin;
        return ordinary->opaque;
    }
    // These variants keep the original mask, temporal dither and depth state.
    if (draw.opaque_surface == OpaqueSurface::standard && ordinary->covered_standard)
        return ordinary->covered_standard;
    if (draw.opaque_surface == OpaqueSurface::foliage && ordinary->foliage)
        return ordinary->foliage;
    return ordinary;
}
#endif

void VulkanRenderer::initialize(VulkanContext &context, SDL_Window *window,
                          const VkPresentModeKHR preferred_present_mode, const RunMode initial_mode,
                          const std::uint32_t initial_instances,
                          const std::uint32_t initial_gpu_workload,
                          const AntiAliasingSettings initial_anti_aliasing,
                          const bool enable_screenshot_capture, const bool enable_editor_output,
                          const bool enable_authored_scene, const LightingSettings lighting,
                          const RenderFixture fixture, const ModelVertexFormat model_vertices,
                          const std::filesystem::path& ocean_shader_directory, bool cluster_lod, std::uint32_t scene_draw_capacity, MeshShaderMode mesh_shaders,
                          const std::filesystem::path& surface_shader_directory, const std::optional<SolarDay>& solar_day) {
    first_present_pending_ = true;
    const auto enabled = [](const char* name) {
        const auto value = SDL_getenv(name);
        return !value || std::string_view(value) != "0";
    };
    enable_static_shadows_ = enabled("NANE_STATIC_SHADOWS");
    stabilize_shadow_cascades_ = enabled("NANE_STABLE_CASCADES");
    enable_skin_ranges_ = enabled("NANE_SKIN_RANGES");
    enable_spom_visibility_ = enabled("NANE_SPOM_VISIBILITY");
    enable_tressfx_ = enabled("NANE_TRESSFX");
    enable_tressfx_detail_ = enable_tressfx_ && enabled("NANE_TRESSFX_DETAIL");
    hair_render_settings_ = {enable_tressfx_detail_ ? HairMode::full :
                             enable_tressfx_ ? HairMode::motion : HairMode::mesh, 1.F};
    hair_draw_stats_ = {};
    const char* fixed_hair = SDL_getenv("NANE_TRESSFX_FIXED_STEP");
    fixed_tressfx_step_ = fixed_hair && std::string_view(fixed_hair) == "1";
    const char* hair_profile = SDL_getenv("NANE_PROFILE_HAIR");
    profile_hair_ = hair_profile && std::string_view(hair_profile) == "1";
    surface_shader_directory_ = surface_shader_directory;
    if (!surface_shader_directory_.empty())
        std::clog << "Project surface shaders: " << surface_shader_directory_ << '\n';
    ocean_shader_directory_ = ocean_shader_directory;
    if (!ocean_shader_directory_.empty())
        std::clog << "Project ocean shader: " << ocean_shader_directory_ << '\n';
    context_ = &context;
    window_ = window;
    lighting_settings_ = lighting;
    solar_orbit_ = solar_day ? SolarOrbit{*solar_day} : SolarOrbit{};
    fixture_ = fixture;
    pbr_sample_instance_count_ =
        fixture == RenderFixture::material_spheres ||
                fixture == RenderFixture::subsurface_profiles
            ? 28U : pbr_sample_count;
    if (!valid_lighting_settings(lighting))
        fatal("Invalid lighting settings");
#if NANE_EDITOR_ENABLED
    scene_draw_capacity_ = std::clamp(scene_draw_capacity, default_scene_draw_capacity, max_scene_draw_capacity);
    mesh_drawing_enabled_ = true;
    mesh_shader_mode_ = context.mesh_shaders_enabled() ? mesh_shaders : MeshShaderMode::off;
    use_tasks_ = mesh_shader_mode_ != MeshShaderMode::off && context.task_shaders() && enabled("NANE_TASK_SHADERS");
    cluster_lod_enabled_ = cluster_lod;
    editor_output_enabled_ = enable_editor_output;
    if (overlay_picking) {
        VkFormatProperties ids{};
        vkGetPhysicalDeviceFormatProperties(context.physical_device(),VK_FORMAT_R32_UINT,&ids);
        constexpr auto required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        overlay_picking = (ids.optimalTilingFeatures & required) == required;
    }
    editor_scene_visible_ = true;
    main_scene_rect_ = {};
    main_ui_revision_ = 0;
    authored_scene_enabled_ =
        enable_authored_scene || enable_editor_output;
    VkFormatProperties packed_properties{};
    vkGetPhysicalDeviceFormatProperties(context.physical_device(),
        VK_FORMAT_A2B10G10R10_SNORM_PACK32, &packed_properties);
    const bool supports_packed =
        (packed_properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0U;
    if (model_vertices == ModelVertexFormat::packed && !supports_packed)
        fatal("Packed model vertices require A2B10G10R10_SNORM vertex-buffer support.");
    model_vertex_format_actual_ = supports_packed && model_vertices != ModelVertexFormat::float32
        ? ModelVertexFormat::packed : ModelVertexFormat::float32;
    model_vertex_stride_ = model_vertex_format_actual_ == ModelVertexFormat::packed
        ? sizeof(PackedModelVertex) : sizeof(CookedModelVertex);
    // Both pose buffers are bound as whole storage buffers. Grow on demand,
    // within the descriptor range of this device and a bounded crowd budget.
    max_skinned_pool_vertices_ = std::min<std::uint32_t>(
        16'777'216U, context.properties().limits.maxStorageBufferRange /
                         static_cast<std::uint32_t>(model_vertex_stride_));
    if (editor_output_enabled_) {
        const std::size_t capacity = scene_draw_capacity_;
        selection_.instance_tags.reserve(capacity + 1U);
        selection_.draws.reserve(capacity * 2U);
        selection_.node_tags.resize(max_scene_nodes);
        selection_.others.reserve(max_scene_nodes);
        selection_.hierarchy.reserve(max_scene_nodes);
    }
    editor_scene_instances_.reserve(
        scene_draw_capacity_);
    local_lights_.reserve(maximum_local_lights);
    local_lights_upload_.reserve(maximum_local_lights);
    editor_model_assets_.reserve(64U);
    editor_model_asset_lookup_.reserve(64U);
    editor_texture_assets_.reserve(128U);
    editor_texture_asset_lookup_.reserve(128U);
    game_ui_pending_vertices_.reserve(game_ui_max_vertices);
    editor_model_draws_.reserve(max_scene_nodes);
    transparent_model_draw_indices_.reserve(max_scene_nodes);
    shadow_model_draw_order_.reserve(max_scene_nodes);
    opaque_model_draw_order_.reserve(max_scene_nodes);
    spom_opaque_model_draw_order_.reserve(max_scene_nodes);
    masked_model_draw_order_.reserve(max_scene_nodes);
    transparent_draw_order_.reserve(max_scene_nodes);
    editor_model_sort_scratch_.reserve(max_scene_nodes);
    scene_metadata_.reserve(scene_draw_capacity_);
    scene_packet_.reserve(scene_draw_capacity_);
    visible_model_draws_.reserve(max_scene_nodes * 3U);
    visible_indices_.reserve(scene_draw_capacity_ * 2U);
    visibility_scratch_.reserve(scene_draw_capacity_ * 2U);
    coarse_depth_keys_.reserve(scene_draw_capacity_);
    instance_lods_.reserve(scene_draw_capacity_);
    instance_lod_fades_.reserve(scene_draw_capacity_);
    instance_visibility_.reserve(scene_draw_capacity_);
    world_bounds_.reserve(scene_draw_capacity_);
    if (!world_hierarchy_.prepare_capacity(scene_draw_capacity_)) {
        std::cerr << "CPU bounds hierarchy allocation failed; using linear culling.\n";
    }
#else
    static_cast<void>(enable_editor_output);
    static_cast<void>(enable_authored_scene);
    static_cast<void>(model_vertices);
#endif
    const std::uint64_t range_capacity =
        context.properties().limits.maxStorageBufferRange /
        sizeof(InstanceData);
    if (range_capacity < 100'000ULL) {
        fatal("Storage buffer range is too small for benchmark data.");
    }
    max_instance_capacity_ = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
        range_capacity, 100'000ULL, 1'000'000ULL));
    instancing_count_ =
        std::clamp(initial_instances, 1U, max_instance_capacity_);
    gpu_workload_iterations_ = std::min(initial_gpu_workload, 4096U);
    anti_aliasing_ = initial_anti_aliasing;
    anti_aliasing_requested_method_ = initial_anti_aliasing.method;
    light_view_projection_ = create_sun_light_view_projection();
    set_mode(initial_mode);
    const char* offscreen = SDL_getenv("NANE_OFFSCREEN_CAPTURE");
    swapchain_.initialize(
        context,
        window,
        preferred_present_mode,
        enable_screenshot_capture,
        offscreen && std::string_view(offscreen) == "1" ? max_frames_in_flight : 0U,
        enable_editor_output);
#if NANE_EDITOR_ENABLED
    if (editor_output_enabled_) {
        create_editor_viewport(swapchain_.extent());
    }
#endif
    // WSI stays on the window thread. The worker exclusively owns resource
    // construction and queue submission until the batch has joined.
    run_loading_job([this] {
        trace_startup("swapchain and viewport ready");
        create_frame_contexts();
        create_present_semaphores();
        create_pipeline_cache();
        trace_startup("frames and pipeline cache ready");
        create_lighting_resources();
        trace_startup("lighting resources ready");
        create_scene_resources();
#if NANE_EDITOR_ENABLED
        create_game_ui_resources();
        create_skinning_resources();
#endif
        trace_startup("scene resources ready");
        create_display_mapping_resources();
        create_anti_aliasing_resources();
        trace_startup("display and AA resources ready");
        // Independent layouts, descriptor sets and destinations. No job submits
        // to a queue; the pipeline cache uses Vulkan's internal synchronization.
        constexpr std::array builders{&VulkanRenderer::create_pipeline,
                                      &VulkanRenderer::create_lighting_pipelines,
                                      &VulkanRenderer::create_gpu_visibility};
        parallel_for_jobs(builders.size(), [&](std::size_t i) { (this->*builders[i])(); });
        trace_startup("render, lighting and visibility pipelines ready");
        create_descriptors();
        create_anti_aliasing_descriptors();
    }, []() noexcept { SDL_PumpEvents(); });
    if (!authored_scene_enabled_) {
        render_static_shadow_map();
    }
    trace_startup("renderer ready");
    last_frame_time_ = std::chrono::steady_clock::now();
    ocean_time_seconds_ = ocean_phase_seconds_ = 0.0;
    ocean_spectra_ = {};
    surface_time_seconds_ = 0.0;
    gpu_grass_elapsed_seconds_ = 0.0;
    shadow_wind_clock_.fill(0.);
    scene_wind_ = {};
    previous_wind_forcing_ = previous_wind_pixel_plane_ = {};
    gpu_grass_wind_seconds_ = previous_gpu_grass_wind_seconds_ = 0.0F;
    gpu_grass_instances_ = 0;
    has_grass_waves_ = false;
}

void VulkanRenderer::set_studio_grid(float major_metres, float contact_radius) noexcept {
#if NANE_EDITOR_ENABLED
    if (!editor_output_enabled_ || !std::isfinite(major_metres)) major_metres = 0.F;
    const float step = major_metres > 0.F ? std::clamp(major_metres, .01F, 1000.F)
                                        : major_metres < 0.F ? -1.F : 0.F;
    const float radius = step != 0.F && std::isfinite(contact_radius)
        ? std::clamp(contact_radius, 0.F, 1000.F) : 0.F;
    if (step == studio_grid_metres_ && radius == studio_contact_radius_) return;
    studio_grid_metres_ = step;
    studio_contact_radius_ = radius;
    invalidate_temporal_history();
#else
    static_cast<void>(major_metres);
    static_cast<void>(contact_radius);
#endif
}

void VulkanRenderer::shutdown() noexcept {
    if (context_ == nullptr) {
        return;
    }
    const VkResult idle = vkDeviceWaitIdle(context_->device());
    if (idle != VK_SUCCESS) {
        std::fprintf(stderr, "Renderer cleanup wait failed: %d\n", idle);
    }
    asset_preparation_.stop();
    asset_upload_.stop();
    destroy_gpu_visibility();
    destroy_lighting();
    asset_requests_.clear();
    asset_requests_pending_ = 0;
    async_assets_ = false;
    screenshot_readback_.destroy();
    completed_screenshot_.reset();
    screenshot_requested_ = false;
    screenshot_in_flight_ = false;
    destroy_anti_aliasing_resources();
    destroy_display_mapping_resources();
#if NANE_EDITOR_ENABLED
    destroy_editor_viewport();
    selection_ = {};
    pending_pick_.reset();
    completed_pick_.reset();
    editor_scene_instances_.clear();
    model_occluders_.clear();
    clear_sky_occluders();
    skinned_bounds_draws_.clear();
    skinned_source_ranges_.clear();
    editor_model_draws_.clear();
    has_local_aa_draws_ = false;
    foliage_card_instances_ = 0;
    transparent_model_draw_indices_.clear();
    point_partition_valid_ = false;
    shadow_model_draw_order_.clear();
    opaque_model_draw_order_.clear();
    spom_opaque_model_draw_order_.clear();
    masked_model_draw_order_.clear();
    for (auto& cascade_draws : dynamic_shadow_cascade_draws_) {
        cascade_draws.clear();
    }
    editor_model_sort_scratch_.clear();
    prev_committed_runtime_revision_ = 0U;
    editor_ground_count_ = 0U;
    editor_cube_count_ = 0U;
    authored_scene_object_count_ = 0U;
    authored_scene_triangle_count_ = 0U;
    snow_surface_ = {};
    editor_terrain_visible_ = false;
    editor_sky_visible_ = false;
    scene_effects_.clear();
    particle_time_seconds_ = 0;
    particle_bursts_.clear();
    for (auto& buffer : cpu_particle_buffers_) buffer.destroy();
    particle_seeds_.clear();
    cpu_particles_.clear();
    editor_ocean_visible_ = false;
    ocean_bathymetry_.reset();
    editor_ocean_height_ = 0.0F;
    editor_ocean_ = {};
    inland_water_count_ = 0;
    editor_sun_visible_ = false;
    authored_scene_enabled_ = false;
    editor_output_enabled_ = false;
    studio_grid_metres_ = studio_contact_radius_ = 0.F;
    overlay_picking = false;
    clear_skinned_model_poses();
    destroy_skinning_resources();
#endif
    destroy_scene_resources();
    destroy_pipeline();
#if NANE_EDITOR_ENABLED
    destroy_game_ui_resources();
#endif
#if NANE_EDITOR_ENABLED
    if (editor_material_descriptor_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(
            context_->device(),
            editor_material_descriptor_set_layout_,
            nullptr);
        editor_material_descriptor_set_layout_ = VK_NULL_HANDLE;
    }
#endif
    save_pipeline_cache();
    if (pipeline_cache_ != VK_NULL_HANDLE) {
        vkDestroyPipelineCache(
            context_->device(), pipeline_cache_, nullptr);
        pipeline_cache_ = VK_NULL_HANDLE;
    }
    destroy_present_semaphores();
    destroy_frame_contexts();
    swapchain_.shutdown();
    context_ = nullptr;
    window_ = nullptr;
}

void VulkanRenderer::create_frame_contexts() {
    for (std::uint32_t index = 0; index < max_frames_in_flight; ++index) {
        auto& frame = frames_[index];
        const VkCommandPoolCreateInfo pool_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            // The entire pool is reset after its frame fence; individual
            // command-buffer reset support is unnecessary.
            .flags = 0,
            .queueFamilyIndex = context_->queue_families().graphics,
        };
        VK_CHECK(vkCreateCommandPool(
            context_->device(), &pool_info, nullptr, &frame.command_pool));

        const VkCommandBufferAllocateInfo command_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = frame.command_pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        VK_CHECK(vkAllocateCommandBuffers(
            context_->device(), &command_info, &frame.command_buffer));

        const VkFenceCreateInfo fence_info{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        };
        VK_CHECK(vkCreateFence(
            context_->device(), &fence_info, nullptr, &frame.fence));
        const VkSemaphoreCreateInfo semaphore_info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        };
        VK_CHECK(vkCreateSemaphore(
            context_->device(),
            &semaphore_info,
            nullptr,
            &frame.image_available));

        frame.uniform_buffer.create(
            *context_,
            frame_uniform_bytes,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                VMA_ALLOCATION_CREATE_MAPPED_BIT,
            "frame uniform buffer");
        frame.workload_buffer.create(
            *context_,
            static_cast<VkDeviceSize>(workload_element_count) *
                sizeof(glm::vec4),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            0,
            "per-frame workload buffer");
#if NANE_EDITOR_ENABLED
        if (authored_scene_enabled_) {
            const std::uint64_t scene_instance_capacity = scene_draw_capacity_;
            const std::uint64_t scene_buffer_bytes =
                scene_instance_capacity * sizeof(RuntimeGpuInstance);
            const std::uint64_t scene_upload_bytes =
                scene_buffer_bytes + scene_instance_capacity * 2U * sizeof(std::uint32_t);
            if (editor_output_enabled_ || overlay_picking) {
                frame.pick_ids.create_render_target(*context_, pick_tile_size, pick_tile_size, VK_FORMAT_R32_UINT,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST, "editor pick IDs");
                frame.pick_depth.create_render_target(*context_, pick_tile_size, pick_tile_size, swapchain_.depth_format(),
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_FILTER_NEAREST, "editor pick depth");
                frame.pick_readback.create(*context_, sizeof(std::uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                    "editor picked instance");
                // Picking specializes the shader to emit source indices. Binding 7
                // still needs a valid descriptor, but only highlights read the tags.
                const auto tags = editor_output_enabled_ ? scene_instance_capacity + 1U : 1U;
                frame.selection_tags.create(*context_, tags * sizeof(std::uint32_t),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
                    VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                    "editor selection tags");
            }
            frame.scene_instance_buffer.create(
                *context_,
                static_cast<VkDeviceSize>(scene_buffer_bytes),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                0,
                "editor scene instance buffer");
            frame.scene_upload_buffer.create(
                *context_,
                static_cast<VkDeviceSize>(scene_upload_bytes),
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT,
                "editor scene upload buffer");
        }
        frame.game_ui_vertex_buffer.create(
            *context_,
            static_cast<VkDeviceSize>(game_ui_max_vertices) *
                sizeof(GameUiVertex),
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                VMA_ALLOCATION_CREATE_MAPPED_BIT,
            "game overlay vertex buffer");
        frame.game_ui_vertex_count = 0U;
#endif

        if (context_->timestamp_valid_bits() > 0U) {
            const VkQueryPoolCreateInfo query_info{
                .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_TIMESTAMP,
                .queryCount = timestamp_query_count,
            };
            VK_CHECK(vkCreateQueryPool(
                context_->device(),
                &query_info,
                nullptr,
                &frame.timestamp_queries));
        }
    }
}

void VulkanRenderer::destroy_frame_contexts() noexcept {
    for (auto& frame : frames_) {
        if (frame.timestamp_queries != VK_NULL_HANDLE) {
            vkDestroyQueryPool(
                context_->device(), frame.timestamp_queries, nullptr);
        }
        if (frame.image_available != VK_NULL_HANDLE) {
            vkDestroySemaphore(context_->device(), frame.image_available, nullptr);
        }
        if (frame.fence != VK_NULL_HANDLE) {
            vkDestroyFence(context_->device(), frame.fence, nullptr);
        }
        if (frame.command_pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(context_->device(), frame.command_pool, nullptr);
        }
        frame.workload_buffer.destroy();
        frame.snow_vertices.destroy();
        frame.snow_order.destroy();
        frame.snow_detail_revision = 0;
        frame.snow_revision = 0;
        frame.snow_batch_revisions = {};
        frame.uniform_buffer.destroy();
#if NANE_EDITOR_ENABLED
        frame.game_ui_vertex_buffer.destroy();
        frame.game_ui_vertex_count = 0U;
        frame.selection_tags.destroy();
        frame.pick_ids.destroy();
        frame.pick_depth.destroy();
        frame.pick_readback.destroy();
        frame.scene_upload_buffer.destroy();
        frame.scene_instance_buffer.destroy();
#endif
        frame = {};
    }
}

void VulkanRenderer::create_present_semaphores() {
    if (!present_complete_semaphores_.empty()) {
        fatal("Present semaphores were created more than once.");
    }
    present_complete_semaphores_.resize(swapchain_.images().size());
#if NANE_EDITOR_ENABLED
    if (editor_output_enabled_) presented_ui_revisions_.assign(swapchain_.images().size(), 0);
#endif
    const VkSemaphoreCreateInfo semaphore_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    for (std::size_t index = 0;
         index < present_complete_semaphores_.size();
         ++index) {
        VK_CHECK(vkCreateSemaphore(
            context_->device(),
            &semaphore_info,
            nullptr,
            &present_complete_semaphores_[index]));
        const std::string name =
            "swapchain present semaphore " + std::to_string(index);
        context_->set_debug_name(
            VK_OBJECT_TYPE_SEMAPHORE,
            handle_value(present_complete_semaphores_[index]),
            name.c_str());
    }
}

void VulkanRenderer::destroy_present_semaphores() noexcept {
    for (const VkSemaphore semaphore : present_complete_semaphores_) {
        if (semaphore != VK_NULL_HANDLE) {
            vkDestroySemaphore(context_->device(), semaphore, nullptr);
        }
    }
    present_complete_semaphores_.clear();
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::create_editor_viewport(const VkExtent2D extent) {
    if (!editor_output_enabled_ ||
        extent.width == 0U || extent.height == 0U) {
        fatal("Cannot create an empty editor viewport.");
    }
    VkFormatProperties color_properties{};
    vkGetPhysicalDeviceFormatProperties(
        context_->physical_device(),
        swapchain_.color_format(),
        &color_properties);
    constexpr VkFormatFeatureFlags required_color_features =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((color_properties.optimalTilingFeatures &
         required_color_features) != required_color_features) {
        fatal(
            "The swapchain color format cannot be sampled by the editor "
            "viewport.");
    }
    VkFormatProperties mask_properties{};
    vkGetPhysicalDeviceFormatProperties(context_->physical_device(), VK_FORMAT_R32_UINT, &mask_properties);
    constexpr auto required_mask_features = required_color_features | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if ((mask_properties.optimalTilingFeatures & required_mask_features) != required_mask_features)
        fatal("Editor selection requires a sampled R32_UINT color attachment with transfer source support.");
    editor_viewport_.selection_mask.create_render_target(*context_, extent.width, extent.height, VK_FORMAT_R32_UINT,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
        VK_FILTER_NEAREST, "editor selection mask");
    editor_viewport_.color.create_render_target(
        *context_,
        extent.width,
        extent.height,
        swapchain_.color_format(),
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT,
        VK_FILTER_LINEAR,
        "editor scene viewport color");
    editor_viewport_.depth.create_render_target(
        *context_,
        extent.width,
        extent.height,
        swapchain_.depth_format(),
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT,
        VK_FILTER_NEAREST,
        "editor scene viewport depth");
    editor_viewport_.color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    editor_viewport_.depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    ++editor_viewport_generation_;
}

void VulkanRenderer::destroy_editor_viewport() noexcept {
    editor_viewport_.selection_mask.destroy();
    editor_viewport_.depth.destroy();
    editor_viewport_.color.destroy();
    editor_viewport_.color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    editor_viewport_.depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool VulkanRenderer::prepare_editor_viewport(VkExtent2D extent) {
    if (!editor_output_enabled_ || context_ == nullptr ||
        extent.width == 0U || extent.height == 0U) {
        return false;
    }
    constexpr std::uint32_t maximum_editor_width = 3840U;
    constexpr std::uint32_t maximum_editor_height = 2160U;
    const std::uint32_t device_limit =
        context_->properties().limits.maxImageDimension2D;
    extent.width = std::clamp(
        extent.width,
        64U,
        std::min(device_limit, maximum_editor_width));
    extent.height = std::clamp(
        extent.height,
        64U,
        std::min(device_limit, maximum_editor_height));
    if (extent.width == editor_viewport_.color.width() &&
        extent.height == editor_viewport_.color.height()) {
        return false;
    }

    // The editor coalesces live splitter changes before calling this method.
    // Waiting here covers the main swapchain plus Dear ImGui platform-window
    // submissions, whose fences are owned by the upstream backend.
    VK_CHECK(vkDeviceWaitIdle(context_->device()));
    destroy_subsurface_descriptors();
    destroy_anti_aliasing_descriptors();
    fsr3_upscaler_.shutdown();
    destroy_anti_aliasing_targets();
    destroy_editor_viewport();
    create_editor_viewport(extent);
    bind_selection_resources();
    create_anti_aliasing_targets();
    fsr3_upscaler_.initialize(*context_, extent);
    if (anti_aliasing_.method == AntiAliasingMethod::fsr3 &&
        !fsr3_upscaler_.activate()) {
        anti_aliasing_.method = AntiAliasingMethod::smaa;
    }
    create_anti_aliasing_descriptors();
    invalidate_temporal_history();
    return true;
}

void VulkanRenderer::create_editor_material_resources() {
    const auto& limits = context_->properties().limits;
    const auto alignment = std::max(limits.minUniformBufferOffsetAlignment, limits.nonCoherentAtomSize);
    const VkDeviceSize record_size = 4 * sizeof(glm::vec4) + sizeof(GrassWindUniform);
    editor_material_emissive_stride_ = (record_size + alignment - 1) / alignment * alignment;
    if (editor_material_emissive_stride_ > 16U * 1024U ||
        limits.maxPerStageDescriptorUniformBuffers < 3U ||
        limits.maxPerStageDescriptorSamplers < 8U) {
        throw std::runtime_error("Device limits cannot support material emission descriptors.");
    }
    editor_material_emissive_factors_.create(*context_,
        editor_material_emissive_stride_ * maximum_editor_material_descriptors,
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        "immutable material emission factors");
    constexpr std::array<std::uint8_t, 4U> white_pixel{
        255U, 255U, 255U, 255U};
    constexpr std::array<std::uint8_t, 4U> flat_normal_pixel{
        128U, 128U, 255U, 255U};
    editor_default_base_color_texture_.create(
        *context_,
        1U,
        1U,
        VK_FORMAT_R8G8B8A8_SRGB,
        "editor default white base-color texture");
    upload_to_device_texture(
        editor_default_base_color_texture_,
        std::as_bytes(std::span{white_pixel}),
        4U,
        "editor default white base-color texture");
    editor_default_normal_texture_.create(
        *context_,
        1U,
        1U,
        VK_FORMAT_R8G8B8A8_UNORM,
        "editor default flat normal texture");
    upload_to_device_texture(
        editor_default_normal_texture_,
        std::as_bytes(std::span{flat_normal_pixel}),
        4U,
        "editor default flat normal texture");
    editor_default_metallic_roughness_texture_.create(
        *context_,
        1U,
        1U,
        VK_FORMAT_R8G8B8A8_UNORM,
        "editor default white metallic-roughness texture");
    upload_to_device_texture(
        editor_default_metallic_roughness_texture_,
        std::as_bytes(std::span{white_pixel}),
        4U,
        "editor default white metallic-roughness texture");
    constexpr std::array<std::uint8_t, 4U> neutral_displacement_pixel{
        128U, 128U, 128U, 255U};
    editor_default_displacement_texture_.create(
        *context_,
        1U,
        1U,
        VK_FORMAT_R8G8B8A8_UNORM,
        "editor default neutral displacement texture");
    upload_to_device_texture(
        editor_default_displacement_texture_,
        std::as_bytes(std::span{neutral_displacement_pixel}),
        4U,
        "editor default neutral displacement texture");
}

void VulkanRenderer::set_texture_budget(std::uint32_t mib) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(context_->physical_device(), &properties);
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
    vmaGetHeapBudgets(context_->allocator(), budgets.data());
    VkDeviceSize largest = 0;
    for (std::uint32_t i = 0; i < properties.memoryHeapCount; ++i) {
        if ((properties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
            largest = std::max(largest, budgets[i].budget);
    }
    texture_budget_ = std::min(maximum_editor_texture_gpu_bytes, largest ? largest / 4 : maximum_editor_texture_gpu_bytes);
    if (mib) texture_budget_ = std::min(texture_budget_, VkDeviceSize(mib) << 20);
}

std::optional<std::uint32_t> VulkanRenderer::find_or_load_editor_texture(const PreparedTexture &prepared,
                                                                   std::string &error) {
    const auto &cache_key = prepared.path;
    if (const auto existing = find_editor_texture_asset_index(cache_key);
        existing.has_value()) {
        return existing;
    }
    if (editor_texture_assets_.size() >= maximum_editor_texture_assets) {
        error =
            "The editor texture cache reached its bounded 4096-asset limit.";
        return std::nullopt;
    }

    if (!prepared.texture) {
        error = "Unable to load texture '" + cache_key + "': " + prepared.error;
        return std::nullopt;
    }
    const CookedTextureAsset &texture = *prepared.texture;
    if (std::max(texture.width, texture.height) >
        context_->properties().limits.maxImageDimension2D) {
        error = "Texture exceeds the device's maximum image dimension";
        return std::nullopt;
    }
    const bool block_compressed =
        is_block_compressed_format(texture.pixel_format);
    if (texture.width == 0U || texture.height == 0U) {
        error = "Texture '" + cache_key + "' has zero dimensions.";
        return std::nullopt;
    }
    if (block_compressed) {
        if (!context_->texture_compression_bc_enabled()) {
            error = "The selected GPU does not support BC texture compression.";
            return std::nullopt;
        }
        std::vector<std::size_t> expected_offsets;
        std::uint64_t expected_bytes = 0U;
        if (!compute_bc_mip_layout(
                texture.width,
                texture.height,
                texture.mip_levels,
                texture.pixel_format,
                expected_offsets,
                expected_bytes) ||
            texture.mip_byte_offsets != expected_offsets ||
            texture.pixels.size() != expected_bytes) {
            error = "Texture '" + cache_key + "' has an invalid compressed mip layout.";
            return std::nullopt;
        }
    } else if (texture.row_stride_bytes != texture.width * 4U ||
               texture.pixels.size() !=
                   static_cast<std::size_t>(texture.row_stride_bytes) *
                       texture.height) {
        error =
            "Texture '" + cache_key +
            "' did not decode to tightly packed RGBA8 pixels.";
        return std::nullopt;
    }

    const VkFormat format = block_compressed ? static_cast<VkFormat>(ktx2_bc_format(texture.pixel_format, texture.color_space)) :
        (texture.color_space == CookedTextureColorSpace::srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM);
    if (format == VK_FORMAT_UNDEFINED) {
        error = "Unsupported color space for compressed texture '" + cache_key + "'.";
        return std::nullopt;
    }
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(
        context_->physical_device(), format, &properties);
    constexpr VkFormatFeatureFlags required_features =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((properties.optimalTilingFeatures & required_features) !=
        required_features) {
        error =
            "The selected GPU cannot sample the imported texture format.";
        return std::nullopt;
    }
    constexpr VkFormatFeatureFlags mip_features =
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const bool mipmaps_supported = block_compressed
        ? (texture.mip_levels > 1U)
        : ((properties.optimalTilingFeatures & mip_features) == mip_features);

    std::uint32_t mip_levels = block_compressed ? texture.mip_levels : 1;
    if (!block_compressed && mipmaps_supported)
        for (auto size = std::max(texture.width, texture.height); size > 1; size >>= 1) ++mip_levels;
    const bool precomputed = block_compressed || (mip_levels > 1 && !prepared.mip_chain_rgba.empty() &&
        prepared.mip_byte_offsets.size() == mip_levels);
    auto upload_pixels = !block_compressed && precomputed
        ? std::span<const std::uint8_t>(prepared.mip_chain_rgba) : std::span<const std::uint8_t>(texture.pixels);
    const auto& offsets = block_compressed ? texture.mip_byte_offsets : prepared.mip_byte_offsets;
    const auto available = std::min(maximum_single_editor_texture_gpu_bytes,
        texture_budget_ - std::min(editor_texture_gpu_bytes_, texture_budget_));
    const auto allocation_bytes = [&](std::uint32_t first_mip) {
        const auto levels = mip_levels - first_mip;
        const VkImageCreateInfo image{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = format, .extent = {std::max(1U, texture.width >> first_mip), std::max(1U, texture.height >> first_mip), 1},
            .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                (!block_compressed && levels > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0U),
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        const VkDeviceImageMemoryRequirements query{.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS,
            .pCreateInfo = &image};
        VkMemoryRequirements2 requirements{.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetDeviceImageMemoryRequirements(context_->device(), &query, &requirements);
        return requirements.memoryRequirements.size;
    };
    std::uint32_t first = 0;
    VkDeviceSize gpu_bytes = allocation_bytes(first);
    if (gpu_bytes > available) texture_budget_pressure_ = true;
    while (precomputed && gpu_bytes > available && first + 1 < mip_levels)
        gpu_bytes = allocation_bytes(++first);
    if (gpu_bytes > available) {
        error = "Texture '" + cache_key + "' exceeds the remaining GPU texture budget.";
        return std::nullopt;
    }
    std::vector<std::size_t> rebased;
    if (precomputed && first) {
        upload_pixels = upload_pixels.subspan(offsets[first]);
        for (std::size_t i = first; i < offsets.size(); ++i) rebased.push_back(offsets[i] - offsets[first]);
    }
    mip_levels -= first;
    const auto precomputed_mips = precomputed && mip_levels > 1
        ? std::span<const std::size_t>(first ? rebased : offsets) : std::span<const std::size_t>{};
    const auto width = std::max(1U, texture.width >> first);
    const auto height = std::max(1U, texture.height >> first);
    EditorTextureAsset gpu_texture{};
    gpu_texture.relative_path = cache_key;
    gpu_texture.semantic = texture.semantic;
    gpu_texture.average_linear = prepared.average_linear;
    gpu_texture.alpha_distribution = prepared.alpha_distribution;
    gpu_texture.color_space = texture.color_space;
    gpu_texture.gpu_bytes = gpu_bytes;
    const auto address_mode = texture.clamp_to_edge ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE :
                                                      VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (mip_levels == 1) {
        gpu_texture.texture.create_sampled(*context_, width, height, format, VK_FILTER_LINEAR,
                                           address_mode, "Material texture");
    } else if (block_compressed) {
        gpu_texture.texture.create_precomputed_mipmapped(*context_, width, height, mip_levels, format,
                                                        "BC material texture", address_mode);
    } else {
        gpu_texture.texture.create_mipmapped(*context_, width, height, mip_levels, format,
                                             "Material mip chain", address_mode);
    }
    const std::uint32_t upload_element_bytes = block_compressed
        ? texture_block_byte_size(texture.pixel_format)
        : 4U;
    upload_to_device_texture(
        gpu_texture.texture,
        std::as_bytes(upload_pixels),
        upload_element_bytes,
        cache_key,
        precomputed_mips);

    const auto texture_index =
        static_cast<std::uint32_t>(editor_texture_assets_.size());
    editor_texture_assets_.push_back(std::move(gpu_texture));
    editor_texture_asset_lookup_.emplace(
        editor_texture_assets_[texture_index].relative_path, texture_index);
    editor_texture_gpu_bytes_ += gpu_bytes;
    if (first) ++reduced_textures_;
    return texture_index;
}

std::optional<VkDescriptorSet>
VulkanRenderer::create_editor_material_descriptor(
    const GpuTexture& base_color,
    const GpuTexture& normal,
    const GpuTexture& metallic_roughness,
    const GpuTexture& displacement,
    const GpuTexture& emissive,
    const glm::vec4& emissive_factor,
    const GrassWindUniform& grass_wind,
    std::string& error, std::array<glm::vec4, 2> impostor, std::uint8_t layer) {
    if (editor_material_descriptor_pool_ == VK_NULL_HANDLE ||
        editor_material_descriptor_set_layout_ == VK_NULL_HANDLE) {
        error = "Editor material descriptors are not initialized.";
        return std::nullopt;
    }
    if (editor_material_descriptor_count_ >=
        maximum_editor_material_descriptors) {
        error =
            "The editor material descriptor cache reached its bounded "
            "4096-set limit.";
        return std::nullopt;
    }
    const VkDeviceSize factor_offset =
        editor_material_emissive_stride_ * editor_material_descriptor_count_;
    // The new region shares neither a descriptor nor a noncoherent memory atom
    // with an existing GPU reader. No published record is overwritten.
    // BC5 supplies tangent-space XY. Vulkan returns signed samples directly for SNORM.
    float normal_xy_encoding = 0.0F;
    if (normal.format() == VK_FORMAT_BC5_UNORM_BLOCK) normal_xy_encoding = 1.0F;
    if (normal.format() == VK_FORMAT_BC5_SNORM_BLOCK) normal_xy_encoding = -1.0F;
    const glm::vec4 material_factors{glm::vec3(emissive_factor),
        emissive_factor.w > 0.F ? emissive_factor.w : normal_xy_encoding};
    const std::array record{material_factors, grass_wind.wave, grass_wind.response, impostor[0], impostor[1],
                            glm::vec4(emissive_factor.w < 0.F ? 1.F : 0.F, static_cast<float>(layer), 0.F, 0.F)};
    editor_material_emissive_factors_.write(std::as_bytes(std::span{record}), factor_offset);
    const VkDescriptorBufferInfo emission_info{
        .buffer = editor_material_emissive_factors_.handle(),
        .offset = factor_offset,
        .range = sizeof(record),
    };
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    const VkDescriptorSetAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = editor_material_descriptor_pool_,
        .descriptorSetCount = 1U,
        .pSetLayouts = &editor_material_descriptor_set_layout_,
    };
    const VkResult result = vkAllocateDescriptorSets(
        context_->device(), &allocate_info, &descriptor_set);
    if (result != VK_SUCCESS) {
        error =
            "Unable to allocate an editor material descriptor set (VkResult " +
            std::to_string(static_cast<int>(result)) + ").";
        return std::nullopt;
    }

    const std::array image_infos{
        VkDescriptorImageInfo{
            .sampler = base_color.sampler(),
            .imageView = base_color.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
        VkDescriptorImageInfo{
            .sampler = normal.sampler(),
            .imageView = normal.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
        VkDescriptorImageInfo{
            .sampler = metallic_roughness.sampler(),
            .imageView = metallic_roughness.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
        VkDescriptorImageInfo{
            .sampler = displacement.sampler(),
            .imageView = displacement.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
        VkDescriptorImageInfo{
            .sampler = emissive.sampler(),
            .imageView = emissive.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
    };
    const std::array writes{
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptor_set,
            .dstBinding = 0U,
            .descriptorCount = 1U,
            .descriptorType =
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_infos[0U],
        },
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptor_set,
            .dstBinding = 1U,
            .descriptorCount = 1U,
            .descriptorType =
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_infos[1U],
        },
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptor_set,
            .dstBinding = 2U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_infos[2U],
        },
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptor_set,
            .dstBinding = 3U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_infos[3U],
        },
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptor_set,
            .dstBinding = 4U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_infos[4U],
        },
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptor_set,
            .dstBinding = 5U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &emission_info,
        },
    };
    vkUpdateDescriptorSets(
        context_->device(),
        static_cast<std::uint32_t>(writes.size()),
        writes.data(),
        0U,
        nullptr);
    ++editor_material_descriptor_count_;
    return descriptor_set;
}

namespace {

struct SkinPushConstants {
    std::uint32_t vertex_count = 0U;
    std::uint32_t words_per_vertex = 0U;
    std::uint32_t dst_vertex_offset = 0U;
    std::uint32_t bone_offset = 0U;
    std::uint32_t bone_count = 0U;
    std::uint32_t flags = 0U;
    std::uint32_t morph_offset_words = 0U;
    std::uint32_t first_vertex = 0U;
};
static_assert(sizeof(SkinPushConstants) == 32U);

struct TressFxPushConstants {
    std::uint32_t first, stride, history, guides;
    std::uint32_t followers, steps, flags, iterations;
    float damping, stiffness, gravity, wind;
    float phase, clearance, gravity_x, gravity_z;
    std::uint32_t bound_first{}, bound_count{}, driver{}, particles{};
    TransformRows previous_to_current{};
};
static_assert(offsetof(TressFxPushConstants, previous_to_current) == 80U);
static_assert(sizeof(TressFxPushConstants) == 128U);

// Skinning runs in model space. Rebase the last submitted positions into
// this frame before solving, including frames with no 90 Hz simulation tick.
// Subtract the world origins before multiplication to retain map precision.
void tressfx_model_space(TressFxPushConstants& pc,const TransformRows& current,
                         const TransformRows& prior) {
    if (current == TransformRows{} && prior == current) return;
    const auto basis=[](const TransformRows& m) {
        return glm::transpose(glm::mat3(glm::vec3(m.x),glm::vec3(m.y),glm::vec3(m.z)));
    };
    const auto linear=basis(current);
    const auto det=std::abs(glm::determinant(linear));
    if (!(det>1.e-8F && std::isfinite(det))) {
        pc.flags |= 2U;
        return;
    }
    const auto inverse=glm::inverse(linear);
    const auto gravity=inverse*glm::vec3(0,-pc.gravity,0);
    const auto strength=glm::length(gravity);
    if (!std::isfinite(strength) || strength>100.F) {
        pc.flags |= 2U;
        return;
    }
    pc.gravity=-gravity.y;
    pc.gravity_x=gravity.x;
    pc.gravity_z=gravity.z;
    if (current == prior || (pc.flags & 2U)) return;
    const auto translation=inverse*glm::vec3(prior.x.w-current.x.w,prior.y.w-current.y.w,prior.z.w-current.z.w);
    const auto rows=glm::transpose(inverse*basis(prior));
    pc.previous_to_current={glm::vec4(rows[0],translation.x),glm::vec4(rows[1],translation.y),
                            glm::vec4(rows[2],translation.z)};
    pc.flags |= 4U;
}

[[nodiscard]] VkPipelineVertexInputStateCreateInfo build_aa_editor_model_vertex_input(
    const VkPipelineVertexInputStateCreateInfo& base,
    std::array<VkVertexInputBindingDescription, 2U>& bindings,
    std::array<VkVertexInputAttributeDescription, 5U>& attributes) noexcept {
    bindings[0] = base.pVertexBindingDescriptions[0];
    bindings[1] = VkVertexInputBindingDescription{
        .binding = 1U,
        .stride = bindings[0].stride,
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    const std::uint32_t base_count = std::min<std::uint32_t>(
        base.vertexAttributeDescriptionCount, 4U);
    for (std::uint32_t i = 0U; i < base_count; ++i) {
        attributes[i] = base.pVertexAttributeDescriptions[i];
    }
    attributes[base_count] = VkVertexInputAttributeDescription{
        .location = 4U,
        .binding = 1U,
        .format = VK_FORMAT_R32G32B32_SFLOAT,
        .offset = 0U,
    };
    return VkPipelineVertexInputStateCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 2U,
        .pVertexBindingDescriptions = bindings.data(),
        .vertexAttributeDescriptionCount = base_count + 1U,
        .pVertexAttributeDescriptions = attributes.data(),
    };
}

} // namespace

std::optional<std::uint32_t> VulkanRenderer::find_editor_model_asset_index(
    const std::string_view relative_path) const noexcept {
    if (relative_path.empty()) {
        return std::nullopt;
    }
    if (const auto it = editor_model_asset_lookup_.find(relative_path);
        it != editor_model_asset_lookup_.end() &&
        it->second < editor_model_assets_.size()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<std::uint32_t> VulkanRenderer::find_editor_texture_asset_index(
    const std::string_view relative_path) const noexcept {
    if (relative_path.empty()) {
        return std::nullopt;
    }
    if (const auto it = editor_texture_asset_lookup_.find(relative_path);
        it != editor_texture_asset_lookup_.end() &&
        it->second < editor_texture_assets_.size()) {
        return it->second;
    }
    return std::nullopt;
}

const CookedSkeletonAsset* VulkanRenderer::find_model_skeleton(
    const std::string_view relative_path) const noexcept {
    if (const auto index = find_editor_model_asset_index(relative_path);
        index.has_value()) {
        const EditorModelAsset& asset = editor_model_assets_[*index];
        return asset.skeleton.empty() ? nullptr : &asset.skeleton;
    }
    return nullptr;
}

const std::vector<AnimationClip>* VulkanRenderer::find_model_animations(
    const std::string_view relative_path) const noexcept {
    if (const auto index = find_editor_model_asset_index(relative_path);
        index.has_value()) {
        const EditorModelAsset& asset = editor_model_assets_[*index];
        return asset.animations.empty() ? nullptr : &asset.animations;
    }
    return nullptr;
}

void VulkanRenderer::invalidate_skinned_draws() noexcept {
    ++skinned_draw_revision_;
    if (skinned_draw_revision_ == 0U) {
        ++skinned_draw_revision_;
    }
    shadow_dirty_ = true;
    sync_gpu_visibility_skinned_draws();
}

std::vector<Renderer::ModelLodDraw> VulkanRenderer::visible_model_lods(bool skinned_only) const {
    std::vector<Renderer::ModelLodDraw> result;
    if (gpu_visibility_active()) return result;
    for (const auto& draw : visible_model_draws_) {
        if ((skinned_only && !draw.uses_skinned_pool) || !draw.index_count) continue;
        const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        for (auto i = draw.first_instance; i < draw.first_instance + draw.instance_count; ++i) {
            const auto& record = scene_metadata_[lod_visibility_source(visible_indices_[i])];
            result.push_back({record.selection_id(), part.material_relative_path, draw.lod, draw.index_count / 3U});
        }
    }
    return result;
}

VulkanRenderer::RenderedNodeDiagnostics VulkanRenderer::inspect_rendered_node(
    const SceneNodeId id) const noexcept {
    RenderedNodeDiagnostics diag{};
    if (!id) {
        return diag;
    }
    if (runtime_transforms_.contains(id)) {
        diag.in_runtime_transforms = true;
        diag.runtime_current = runtime_transforms_.current(id);
        diag.runtime_previous = runtime_transforms_.previous(id);
    }
    std::uint32_t instance_index = 0U;
    bool found_instance = false;
    for (std::size_t i = 0U; i < scene_metadata_.size(); ++i) {
        if (scene_metadata_[i].id == id) {
            instance_index = static_cast<std::uint32_t>(i);
            found_instance = true;
            if (i < scene_packet_.size()) {
                diag.in_scene_packet = true;
                diag.packet_current = TransformRows{
                    scene_packet_[i].current.model_row_0,
                    scene_packet_[i].current.model_row_1,
                    scene_packet_[i].current.model_row_2,
                };
                diag.packet_previous = scene_packet_[i].previous;
            }
            break;
        }
    }
    std::size_t draw_index = 0U;
    for (std::size_t d = 0U; d < editor_model_draws_.size(); ++d) {
        const EditorModelDraw& draw = editor_model_draws_[d];
        const bool match_node = draw.node_id == id;
        const bool match_instance =
            found_instance &&
            instance_index >= draw.first_instance &&
            instance_index < draw.first_instance + draw.instance_count;
        if (match_node || match_instance) {
            diag.has_model_draw = true;
            diag.uses_skinned_pool = draw.uses_skinned_pool;
            diag.draw_vertex_offset = draw.vertex_offset;
            draw_index = d;
            break;
        }
    }
    if (diag.has_model_draw) {
        const std::size_t group_idx = 2U + draw_index;
        if (group_idx < visibility_groups_.size() &&
            (group_idx + 1U) * model_lod_count <= visibility_commands_.size()) {
            const VisibilityGroup& grp = visibility_groups_[group_idx];
            diag.has_visibility_group = true;
            diag.group_vertex_offset = static_cast<std::int32_t>(grp.range.z);
            diag.group_force_lod0 = grp.range.w;
            diag.group_lod_counts = grp.counts;
            for (std::size_t lod = 0U; lod < model_lod_count; ++lod) {
                const VkDrawIndexedIndirectCommand& cmd =
                    visibility_commands_[group_idx * model_lod_count + lod];
                diag.indirect_vertex_offsets[lod] = cmd.vertexOffset;
                diag.indirect_index_counts[lod] = cmd.indexCount;
            }
        }
    }
    return diag;
}

std::optional<std::size_t> VulkanRenderer::find_skinned_slot_index(
    const SceneNodeId node_id) const noexcept {
    if (!node_id) {
        return std::nullopt;
    }
    if (node_id.index < skinned_slot_by_node_index_.size()) {
        const std::uint32_t encoded = skinned_slot_by_node_index_[node_id.index];
        if (encoded > 0U) {
            const std::size_t idx = static_cast<std::size_t>(encoded - 1U);
            if (idx < skinned_node_slots_.size() &&
                skinned_node_slots_[idx].node_id == node_id) {
                return idx;
            }
        }
    }
    for (std::size_t i = 0U; i < skinned_node_slots_.size(); ++i) {
        if (skinned_node_slots_[i].node_id == node_id) {
            return i;
        }
    }
    return std::nullopt;
}

void VulkanRenderer::assign_skinned_slot_index(
    const SceneNodeId node_id,
    const std::size_t slot_index) {
    if (!node_id || node_id.index >= 1'048'576U) {
        return;
    }
    if (node_id.index >= skinned_slot_by_node_index_.size()) {
        skinned_slot_by_node_index_.resize(
            static_cast<std::size_t>(node_id.index) + 1U, 0U);
    }
    skinned_slot_by_node_index_[node_id.index] =
        static_cast<std::uint32_t>(slot_index + 1U);
}

void VulkanRenderer::rebuild_skinned_slot_lookup() noexcept {
    std::fill(skinned_slot_by_node_index_.begin(), skinned_slot_by_node_index_.end(), 0U);
    for (std::size_t i = 0U; i < skinned_node_slots_.size(); ++i) {
        const SceneNodeId id = skinned_node_slots_[i].node_id;
        if (id && id.index < skinned_slot_by_node_index_.size()) {
            skinned_slot_by_node_index_[id.index] = static_cast<std::uint32_t>(i + 1U);
        }
    }
}

void VulkanRenderer::compact_skinned_node_slots() noexcept {
    std::uint32_t vertex_cursor = 0U;
    std::uint32_t bone_cursor = 0U;
    for (SkinnedNodeSlot& slot : skinned_node_slots_) {
        if (slot.vertex_offset != vertex_cursor) {
            slot.vertex_offset = vertex_cursor;
            slot.initialized_prev_pool = false;
            slot.dirty_pools_remaining = 2U;
        }
        const std::uint32_t old_bone_offset = slot.bone_offset;
        slot.bone_offset = bone_cursor;
        if (slot.bone_count > 0U &&
            old_bone_offset != bone_cursor &&
            static_cast<std::size_t>(old_bone_offset) + slot.bone_count <=
                skinned_bone_matrices_.size()) {
            std::copy_n(
                skinned_bone_matrices_.data() + old_bone_offset,
                slot.bone_count,
                skinned_bone_matrices_.data() + bone_cursor);
        }
        vertex_cursor += slot.vertex_count + slot.hair_history_vertices;
        bone_cursor += slot.bone_count;
    }
    skinned_pool_vertex_cursor_ = vertex_cursor;
    skinned_bone_matrices_.resize(bone_cursor);
    rebuild_skinned_slot_lookup();
    ++skin_palette_revision_;
    for (SkinnedNodeSlot& slot : skinned_node_slots_) {
        if (!slot.initialized_prev_pool) {
            slot.pose_revision = skin_palette_revision_;
            slot.bounds_pose_revision = 0U;
        }
    }
    bool draws_changed = false;
    for (EditorModelDraw& draw : editor_model_draws_) {
        if (!draw.node_id) {
            continue;
        }
        bool matched = false;
        if (const auto slot_idx = find_skinned_slot_index(draw.node_id); slot_idx.has_value()) {
            const SkinnedNodeSlot& slot = skinned_node_slots_[*slot_idx];
            if (slot.asset_index == draw.asset_index) {
                const std::int32_t new_offset = static_cast<std::int32_t>(slot.vertex_offset);
                if (!draw.uses_skinned_pool || draw.vertex_offset != new_offset) {
                    draw.uses_skinned_pool = true;
                    draw.vertex_offset = new_offset;
                    draws_changed = true;
                }
                matched = true;
            }
        }
        if (!matched && (draw.uses_skinned_pool || draw.vertex_offset != 0)) {
            draw.uses_skinned_pool = false;
            draw.vertex_offset = 0;
            draws_changed = true;
        }
    }
    if (draws_changed) {
        invalidate_skinned_draws();
    }
}

void VulkanRenderer::set_skinned_model_pose(
    const SceneNodeId node_id,
    const std::string_view asset_relative_path,
    const std::span<const glm::mat4> skin_matrices) {
    if (!node_id || skin_matrices.empty()) {
        remove_skinned_model_pose(node_id);
        return;
    }
    std::optional<std::uint32_t> found_asset_index{};
    if (const auto index = find_editor_model_asset_index(asset_relative_path);
        index.has_value() && editor_model_assets_[*index].is_skinned()) {
        found_asset_index = index;
    }
    if (!found_asset_index.has_value()) {
        remove_skinned_model_pose(node_id);
        return;
    }
    const EditorModelAsset& asset = editor_model_assets_[*found_asset_index];
    const std::uint32_t bone_count = static_cast<std::uint32_t>(
        std::min<std::size_t>(skin_matrices.size(), asset.skeleton.bones.size()));
    if (bone_count == 0U || asset.vertex_count == 0U) {
        remove_skinned_model_pose(node_id);
        return;
    }

    if (const auto existing_idx = find_skinned_slot_index(node_id); existing_idx.has_value()) {
        SkinnedNodeSlot& slot = skinned_node_slots_[*existing_idx];
        if (slot.asset_index == *found_asset_index &&
            slot.vertex_count == asset.vertex_count &&
            slot.bone_count == bone_count &&
            static_cast<std::size_t>(slot.bone_offset) + bone_count <=
                skinned_bone_matrices_.size()) {
            const std::size_t copy_bytes =
                static_cast<std::size_t>(bone_count) * sizeof(glm::mat4);
            glm::mat4* const dst = skinned_bone_matrices_.data() + slot.bone_offset;
            if (std::memcmp(dst, skin_matrices.data(), copy_bytes) != 0) {
                std::copy_n(skin_matrices.data(), bone_count, dst);
                slot.dirty_pools_remaining = 2U;
                ++skin_palette_revision_;
                slot.pose_revision = skin_palette_revision_;
                shadow_dirty_ = true;
            }
            return;
        }
        const std::uint32_t remaining_vertices =
            skinned_pool_vertex_cursor_ >= slot.vertex_count + slot.hair_history_vertices
                ? skinned_pool_vertex_cursor_ - slot.vertex_count - slot.hair_history_vertices
                : 0U;
        const std::size_t remaining_bones =
            skinned_bone_matrices_.size() >= slot.bone_count
                ? skinned_bone_matrices_.size() - slot.bone_count
                : 0U;
        if (remaining_vertices > max_skinned_pool_vertices_ ||
            asset.vertex_count > max_skinned_pool_vertices_ - remaining_vertices ||
            remaining_bones > max_skinned_total_bones ||
            bone_count > max_skinned_total_bones - remaining_bones) {
            return;
        }
        skinned_node_slots_.erase(
            skinned_node_slots_.begin() + static_cast<std::ptrdiff_t>(*existing_idx));
        compact_skinned_node_slots();
    }

    if (skinned_pool_vertex_cursor_ > max_skinned_pool_vertices_ ||
        asset.vertex_count > max_skinned_pool_vertices_ - skinned_pool_vertex_cursor_ ||
        skinned_bone_matrices_.size() > max_skinned_total_bones ||
        bone_count > max_skinned_total_bones - skinned_bone_matrices_.size()) {
        return;
    }

    SkinnedNodeSlot new_slot{};
    new_slot.node_id = node_id;
    new_slot.asset_index = *found_asset_index;
    new_slot.vertex_offset = skinned_pool_vertex_cursor_;
    new_slot.vertex_count = asset.vertex_count;
    new_slot.bone_offset = static_cast<std::uint32_t>(skinned_bone_matrices_.size());
    new_slot.bone_count = bone_count;
    new_slot.initialized_prev_pool = false;
    new_slot.dirty_pools_remaining = 2U;
    // Keep the rest mesh drawable if the pool has no room for extra state.
    // Two vertex strides hold nine history words even in the packed format.
    const auto history = asset.tressfx.history_vertices();
    if (enable_tressfx_ && history <= max_skinned_pool_vertices_ - skinned_pool_vertex_cursor_ - asset.vertex_count)
        new_slot.hair_history_vertices = history;
    skinned_pool_vertex_cursor_ += new_slot.vertex_count + new_slot.hair_history_vertices;
    ++skin_palette_revision_;
    new_slot.pose_revision = skin_palette_revision_;
    new_slot.bounds_pose_revision = 0U;
    skinned_node_slots_.push_back(new_slot);
    assign_skinned_slot_index(node_id, skinned_node_slots_.size() - 1U);
    skinned_bone_matrices_.insert(
        skinned_bone_matrices_.end(),
        skin_matrices.begin(),
        skin_matrices.begin() + bone_count);
    bool draws_changed = false;
    const std::int32_t new_offset = static_cast<std::int32_t>(new_slot.vertex_offset);
    for (EditorModelDraw& draw : editor_model_draws_) {
        if (draw.node_id == node_id && draw.asset_index == *found_asset_index) {
            if (!draw.uses_skinned_pool || draw.vertex_offset != new_offset) {
                draw.uses_skinned_pool = true;
                draw.vertex_offset = new_offset;
                draws_changed = true;
            }
        }
    }
    shadow_dirty_ = true;
    if (draws_changed) {
        invalidate_skinned_draws();
    }
}

void VulkanRenderer::remove_skinned_model_pose(const SceneNodeId node_id) noexcept {
    if (!node_id || skinned_node_slots_.empty()) {
        return;
    }
    if (const auto idx = find_skinned_slot_index(node_id); idx.has_value()) {
        skinned_node_slots_.erase(
            skinned_node_slots_.begin() + static_cast<std::ptrdiff_t>(*idx));
        compact_skinned_node_slots();
    }
}

void VulkanRenderer::clear_skinned_model_poses() noexcept {
    skinned_node_slots_.clear();
    std::fill(skinned_slot_by_node_index_.begin(), skinned_slot_by_node_index_.end(), 0U);
    skinned_bone_matrices_.clear();
    skinned_pool_vertex_cursor_ = 0U;
    ++skin_palette_revision_;
    bool draws_changed = false;
    for (EditorModelDraw& draw : editor_model_draws_) {
        if (draw.uses_skinned_pool || draw.vertex_offset != 0) {
            draw.uses_skinned_pool = false;
            draw.vertex_offset = 0;
            draws_changed = true;
        }
    }
    if (draws_changed) {
        invalidate_skinned_draws();
    }
}

bool VulkanRenderer::update_skinning_asset_descriptor(EditorModelAsset& asset) noexcept {
    if (!asset.is_skinned()) {
        return true;
    }
    if (asset.skin_asset_set != VK_NULL_HANDLE) {
        return true;
    }
    if (!skinning_resources_ready_ || context_ == nullptr ||
        skin_descriptor_pool_.get() == VK_NULL_HANDLE ||
        skin_asset_set_layout_.get() == VK_NULL_HANDLE) {
        return false;
    }
    const VkDescriptorSetLayout layout = skin_asset_set_layout_.get();
    const VkDescriptorSetAllocateInfo alloc_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = skin_descriptor_pool_.get(),
        .descriptorSetCount = 1U,
        .pSetLayouts = &layout,
    };
    VkDescriptorSet allocated = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(context_->device(), &alloc_info, &allocated) != VK_SUCCESS) {
        return false;
    }
    const std::array buffer_infos{
        VkDescriptorBufferInfo{
            .buffer = asset.vertex_buffer.handle(),
            .offset = 0U,
            .range = VK_WHOLE_SIZE,
        },
        VkDescriptorBufferInfo{
            .buffer = asset.skin_vertex_buffer.handle(),
            .offset = 0U,
            .range = VK_WHOLE_SIZE,
        },
    };
    const std::array writes{
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = allocated,
            .dstBinding = 0U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffer_infos[0],
        },
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = allocated,
            .dstBinding = 1U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffer_infos[1],
        },
    };
    vkUpdateDescriptorSets(
        context_->device(),
        static_cast<std::uint32_t>(writes.size()),
        writes.data(),
        0U,
        nullptr);
    asset.skin_asset_set = allocated;
    return true;
}

void VulkanRenderer::create_skinning_resources() {
    if (!authored_scene_enabled_ || context_ == nullptr ||
        context_->device() == VK_NULL_HANDLE || skinning_resources_ready_) {
        return;
    }
    const std::array asset_bindings{
        VkDescriptorSetLayoutBinding{
            .binding = 0U,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1U,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
        VkDescriptorSetLayoutBinding{
            .binding = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1U,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
    };
    const VkDescriptorSetLayoutCreateInfo asset_layout_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<std::uint32_t>(asset_bindings.size()),
        .pBindings = asset_bindings.data(),
    };
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(),
        &asset_layout_info,
        nullptr,
        skin_asset_set_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    context_->set_debug_name(
        VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
        handle_value(skin_asset_set_layout_.get()),
        "skinning asset set layout");

    const auto& limits = context_->properties().limits;
    const bool ranges = enable_skin_ranges_ && limits.maxPerStageDescriptorStorageBuffers >= 9U &&
        limits.maxDescriptorSetStorageBuffers >= 9U && limits.maxPerStageResources >= 9U;
    const std::uint32_t binding_count = ranges ? 7U : 3U;
    std::array<VkDescriptorSetLayoutBinding, 7> frame_bindings{};
    for (std::uint32_t i = 0; i < binding_count; ++i)
        frame_bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo frame_layout_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = binding_count,
        .pBindings = frame_bindings.data(),
    };
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(),
        &frame_layout_info,
        nullptr,
        skin_frame_set_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    context_->set_debug_name(
        VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
        handle_value(skin_frame_set_layout_.get()),
        "skinning frame set layout");

    constexpr std::uint32_t total_sets =
        maximum_editor_model_assets + static_cast<std::uint32_t>(max_frames_in_flight);
    const VkDescriptorPoolSize pool_size{
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount =
            maximum_editor_model_assets * 2U +
            static_cast<std::uint32_t>(max_frames_in_flight) * binding_count,
    };
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = total_sets,
        .poolSizeCount = 1U,
        .pPoolSizes = &pool_size,
    };
    VK_CHECK(vkCreateDescriptorPool(
        context_->device(),
        &pool_info,
        nullptr,
        skin_descriptor_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    context_->set_debug_name(
        VK_OBJECT_TYPE_DESCRIPTOR_POOL,
        handle_value(skin_descriptor_pool_.get()),
        "skinning descriptor pool");

    const std::array set_layouts{
        skin_asset_set_layout_.get(),
        skin_frame_set_layout_.get(),
    };
    const VkPushConstantRange push_range{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0U,
        .size = sizeof(TressFxPushConstants),
    };
    const VkPipelineLayoutCreateInfo pipeline_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = static_cast<std::uint32_t>(set_layouts.size()),
        .pSetLayouts = set_layouts.data(),
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &push_range,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(),
        &pipeline_layout_info,
        nullptr,
        skin_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    context_->set_debug_name(
        VK_OBJECT_TYPE_PIPELINE_LAYOUT,
        handle_value(skin_pipeline_layout_.get()),
        "skinning pipeline layout");

    const ShaderModule compute_module = load_shader("model_skinning.comp.spv");
    const VkComputePipelineCreateInfo compute_info{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = compute_module.get(),
            .pName = "main",
        },
        .layout = skin_pipeline_layout_.get(),
    };
    VK_CHECK(vkCreateComputePipelines(
        context_->device(),
        pipeline_cache_,
        1U,
        &compute_info,
        nullptr,
        skin_compute_pipeline_.put(context_->device(), vkDestroyPipeline)));
    context_->set_debug_name(
        VK_OBJECT_TYPE_PIPELINE,
        handle_value(skin_compute_pipeline_.get()),
        "model skinning compute pipeline");
    if (enable_tressfx_) {
        const ShaderModule shader = load_shader("tressfx.comp.spv");
        auto info = compute_info;
        info.stage.module = shader.get();
        VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1U, &info, nullptr,
            tressfx_pipeline_.put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(tressfx_pipeline_.get()),
            "AMD TressFX guide integration and following strips");
    }
    if (ranges) {
        skin_ranges_.reserve(max_shadow_draw_groups);
        const ShaderModule shader = load_shader("skin_dispatch.comp.spv");
        auto info = compute_info;
        info.stage.module = shader.get();
        VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &info, nullptr,
            skin_range_pipeline_.put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(skin_range_pipeline_.get()),
                                 "LOD skin dispatch planner");
    }
    skinning_resources_ready_ = true;
}

void VulkanRenderer::prepare_skinning_resources_for_frame(FrameContext& frame) {
    if (!skinning_resources_ready_ ||
        context_ == nullptr ||
        context_->device() == VK_NULL_HANDLE ||
        skinned_node_slots_.empty() ||
        skinned_pool_vertex_cursor_ == 0U ||
        skinned_bone_matrices_.empty()) {
        return;
    }

    const std::uint32_t target_vertices = std::min<std::uint32_t>(
        std::max<std::uint32_t>(skinned_pool_vertex_cursor_, 262'144U),
        max_skinned_pool_vertices_);
    if (skinned_vertex_pool_[0].handle() == VK_NULL_HANDLE ||
        skinned_pool_vertex_capacity_ < target_vertices) {
        const std::uint32_t next_capacity = std::min<std::uint32_t>(
            skinned_pool_vertex_capacity_ == 0U
                ? target_vertices
                : std::max(target_vertices, skinned_pool_vertex_capacity_ * 2U),
            max_skinned_pool_vertices_);
        if (skinned_vertex_pool_[0].handle() != VK_NULL_HANDLE) {
            std::array<VkFence, max_frames_in_flight> in_flight_fences{};
            std::uint32_t fence_count = 0U;
            for (const FrameContext& f : frames_) {
                if (f.fence != VK_NULL_HANDLE) {
                    in_flight_fences[fence_count++] = f.fence;
                }
            }
            if (fence_count > 0U) {
                VK_CHECK(vkWaitForFences(
                    context_->device(),
                    fence_count,
                    in_flight_fences.data(),
                    VK_TRUE,
                    UINT64_MAX));
            }
        }
        const VkDeviceSize pool_bytes =
            static_cast<VkDeviceSize>(next_capacity) * model_vertex_stride_;
        for (std::size_t i = 0U; i < skinned_vertex_pool_.size(); ++i) {
            skinned_vertex_pool_[i].create(
                *context_,
                pool_bytes,
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                0,
                i == 0U ? "editor skinned vertex pool 0" : "editor skinned vertex pool 1");
        }
        skinned_pool_vertex_capacity_ = next_capacity;
        for (SkinnedNodeSlot& slot : skinned_node_slots_) {
            slot.initialized_prev_pool = false;
            slot.dirty_pools_remaining = 2U;
        }
        for (FrameContext& f : frames_) {
            f.skin_bound_curr_pool = VK_NULL_HANDLE;
            f.skin_bound_prev_pool = VK_NULL_HANDLE;
        }
    }

    const VkDeviceSize required_palette_bytes = std::max<VkDeviceSize>(
        static_cast<VkDeviceSize>(skinned_bone_matrices_.size()) * sizeof(glm::mat4),
        256U * sizeof(glm::mat4));
    if (frame.skin_palette_buffer.handle() == VK_NULL_HANDLE ||
        frame.skin_palette_capacity_bytes < required_palette_bytes) {
        const VkDeviceSize alloc_bytes = frame.skin_palette_capacity_bytes == 0U
            ? required_palette_bytes
            : std::max(required_palette_bytes, frame.skin_palette_capacity_bytes * 2U);
        frame.skin_palette_buffer.create(
            *context_,
            alloc_bytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_MAPPED_BIT |
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
            "editor skin bone palette");
        frame.skin_palette_capacity_bytes = alloc_bytes;
        frame.skin_bound_palette = VK_NULL_HANDLE;
        frame.skin_uploaded_palette_revision = 0U;
    }
    if (frame.skin_uploaded_palette_revision != skin_palette_revision_) {
        frame.skin_palette_buffer.write(
            std::as_bytes(std::span<const glm::mat4>{skinned_bone_matrices_}));
        frame.skin_uploaded_palette_revision = skin_palette_revision_;
    }

    if (frame.skin_frame_set == VK_NULL_HANDLE) {
        const VkDescriptorSetLayout layout = skin_frame_set_layout_.get();
        const VkDescriptorSetAllocateInfo alloc_info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = skin_descriptor_pool_.get(),
            .descriptorSetCount = 1U,
            .pSetLayouts = &layout,
        };
        VK_CHECK(vkAllocateDescriptorSets(
            context_->device(),
            &alloc_info,
            &frame.skin_frame_set));
    }

    if (skin_range_pipeline_.get() && frame.visibility.indirect && frame.visibility.shadow_indirect &&
        (!frame.skin_ranges || frame.skin_ranges.size() < visibility_groups_.size() * sizeof(SkinRange)) &&
        visibility_groups_.size() <= scene_draw_capacity_ + 1ULL) {
        const auto capacity = std::max<std::size_t>(max_shadow_draw_groups, std::bit_ceil(visibility_groups_.size()));
        skin_ranges_.reserve(capacity);
        frame.skin_ranges.create(*context_, sizeof(SkinRange) * capacity,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
            "Skin LOD draw ranges");
        if (!frame.skin_dispatches) {
            frame.skin_dispatches.create(*context_, sizeof(VkDispatchIndirectCommand) * max_skinned_total_bones,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "Skin LOD dispatch arguments");
        }
        frame.skin_range_revision = 0;
        frame.skin_bound_palette = VK_NULL_HANDLE;
    }
    if (frame.skin_ranges && frame.skin_range_revision != gpu_scene_revision_) {
        skin_ranges_.clear();
        if (visibility_groups_.size() == editor_model_draws_.size() + 2 &&
            visibility_groups_.size() <= frame.skin_ranges.size() / sizeof(SkinRange)) {
            for (std::uint32_t i = 0; i < editor_model_draws_.size(); ++i) {
                const auto& draw = editor_model_draws_[i];
                const auto& asset = editor_model_assets_[draw.asset_index];
                // A guide may be hidden by the index LOD while its follower
                // is visible. TressFX needs the complete strip rest pose.
                if (!draw.uses_skinned_pool || !asset.skinned_lods || asset.tressfx.present()) continue;
                const auto slot = find_skinned_slot_index(draw.node_id);
                if (!slot || draw.instance_count != 1 || draw.vertex_offset < 0 ||
                    skinned_node_slots_[*slot].vertex_offset != static_cast<std::uint32_t>(draw.vertex_offset)) {
                    skin_ranges_.clear();
                    break;
                }
                skin_ranges_.push_back({i + 2U, static_cast<std::uint32_t>(*slot),
                                        asset.submeshes[draw.submesh_index].lod_vertex_end});
            }
        }
        frame.skin_range_count = static_cast<std::uint32_t>(skin_ranges_.size());
        if (frame.skin_range_count)
            frame.skin_ranges.write(std::as_bytes(std::span{skin_ranges_}));
        frame.skin_range_revision = gpu_scene_revision_;
    }
    const VkBuffer palette_handle = frame.skin_palette_buffer.handle();
    const VkBuffer pool0_handle = skinned_vertex_pool_[0].handle();
    const VkBuffer pool1_handle = skinned_vertex_pool_[1].handle();
    if (frame.skin_bound_palette != palette_handle ||
        frame.skin_bound_curr_pool != pool0_handle ||
        frame.skin_bound_prev_pool != pool1_handle) {
        const std::array handles{palette_handle, pool0_handle, pool1_handle, frame.visibility.indirect.handle(),
            frame.visibility.shadow_indirect.handle(), frame.skin_ranges.handle(), frame.skin_dispatches.handle()};
        std::array<VkDescriptorBufferInfo, 7> infos{};
        std::array<VkWriteDescriptorSet, 7> writes{};
        const auto count = frame.skin_ranges ? 7U : 3U;
        for (std::uint32_t i = 0; i < count; ++i) {
            infos[i] = {handles[i], 0, VK_WHOLE_SIZE};
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = frame.skin_frame_set, .dstBinding = i, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]};
        }
        vkUpdateDescriptorSets(context_->device(), count, writes.data(), 0, nullptr);
        frame.skin_bound_palette = palette_handle;
        frame.skin_bound_curr_pool = pool0_handle;
        frame.skin_bound_prev_pool = pool1_handle;
    }

    for (const SkinnedNodeSlot& slot : skinned_node_slots_) {
        if (slot.asset_index < editor_model_assets_.size() &&
            slot.vertex_count > 0U &&
            slot.bone_count > 0U) {
            EditorModelAsset& asset = editor_model_assets_[slot.asset_index];
            if (asset.is_skinned() && asset.ready) {
                (void)update_skinning_asset_descriptor(asset);
            }
        }
    }
}

void VulkanRenderer::destroy_skinning_resources() noexcept {
    tressfx_pipeline_.reset();
    skin_range_pipeline_.reset();
    skin_compute_pipeline_.reset();
    skin_pipeline_layout_.reset();
    skin_descriptor_pool_.reset();
    skin_asset_set_layout_.reset();
    skin_frame_set_layout_.reset();
    skinned_vertex_pool_[0].destroy();
    skinned_vertex_pool_[1].destroy();
    skinned_pool_vertex_capacity_ = 0U;
    skinning_resources_ready_ = false;
    for (EditorModelAsset& asset : editor_model_assets_) {
        asset.skin_asset_set = VK_NULL_HANDLE;
    }
    for (FrameContext& frame : frames_) {
        frame.skin_ranges.destroy();
        frame.skin_dispatches.destroy();
        frame.skin_range_revision = 0;
        frame.skin_range_count = 0;
        frame.skin_palette_buffer.destroy();
        frame.skin_palette_capacity_bytes = 0U;
        frame.skin_uploaded_palette_revision = 0U;
        frame.skin_frame_set = VK_NULL_HANDLE;
        frame.skin_bound_palette = VK_NULL_HANDLE;
        frame.skin_bound_curr_pool = VK_NULL_HANDLE;
        frame.skin_bound_prev_pool = VK_NULL_HANDLE;
    }
}

void VulkanRenderer::record_model_skinning(
    const VkCommandBuffer command_buffer,
    FrameContext& frame) {
    if (!skinning_resources_ready_ ||
        skin_compute_pipeline_.get() == VK_NULL_HANDLE ||
        frame.skin_frame_set == VK_NULL_HANDLE ||
        skinned_vertex_pool_[0].handle() == VK_NULL_HANDLE ||
        skinned_node_slots_.empty() ||
        skinned_pool_vertex_cursor_ == 0U ||
        skinned_bone_matrices_.empty()) {
        return;
    }

    const bool frustum_culling_enabled = visibility_settings_.frustum;
    std::optional<ViewFrustum> camera_frustum{};
    std::array<std::optional<ViewFrustum>, 4U> shadow_frustums{};
    std::uint32_t shadow_frustum_count = 0U;
    if (frustum_culling_enabled) {
        camera_frustum.emplace(frame.rendered_view_projection);
        const bool sun_shadows_inactive =
            (lighting_settings_.dynamic &&
             (lighting_uniforms_.sun_direction_intensity.w <= 0.0F || directional_shadows_occluded_by_clouds_));
        const bool directional_shadows_updated =
            !sun_shadows_inactive &&
            authored_scene_enabled_ &&
            visibility_settings_.dynamic_shadows &&
            mode_ != RunMode::instancing &&
            (shadow_dirty_ || shadow_matrix_dirty_mask_ != 0U);
        if (directional_shadows_updated) {
            const std::uint32_t cascades = lighting_settings_.dynamic ? 4U : 1U;
            const auto update_mask = shadow_update_mask();
            for (std::uint32_t cascade = 0U; cascade < cascades; ++cascade) {
                if ((update_mask & (1U << cascade)) == 0U) {
                    continue;
                }
                const glm::mat4& shadow_matrix = cascades == 4U
                    ? lighting_uniforms_.shadow_matrices[cascade]
                    : light_view_projection_;
                shadow_frustums[shadow_frustum_count++].emplace(shadow_matrix);
            }
        }
    }

    const auto slot_transform = [&](const SkinnedNodeSlot& target_slot, TransformRows& transform) noexcept {
        if (runtime_transforms_.contains(target_slot.node_id)) {
            transform = runtime_transforms_.current(target_slot.node_id);
            return true;
        } else if (target_slot.node_id &&
                   target_slot.node_id.index < node_record_heads_.size()) {
            const std::uint32_t record =
                node_record_heads_[target_slot.node_id.index];
            if (record < editor_scene_instances_.size()) {
                const SceneGpuInstance& instance =
                    editor_scene_instances_[record];
                transform = {
                    instance.model_row_0,
                    instance.model_row_1,
                    instance.model_row_2};
                return true;
            }
        }
        return false;
    };
    const auto spot_caster = [&](const SkinnedNodeSlot& slot) {
        if (!frame.spot_shadow || !frame.spot_shadow->spots.count || slot.asset_index >= editor_model_assets_.size()) return false;
        TransformRows rows{};
        if (!slot_transform(slot,rows)) return false;
        return frame.spot_shadow->overlaps(transform_bounds(slot.posed_bounds.value_or(
            editor_model_assets_[slot.asset_index].bounds),rows.x,rows.y,rows.z));
    };
    const auto slot_intersects_active_frustum =
        [&](const SkinnedNodeSlot& target_slot, const EditorModelAsset& target_asset,
            bool& simulate_hair) noexcept -> bool {
        if (!frustum_culling_enabled && !simulate_hair) return true;
        TransformRows transform{};
        if (!slot_transform(target_slot,transform)) {
            return true;
        }
        Bounds slot_bounds = transform_bounds(
            target_slot.posed_bounds.value_or(target_asset.bounds), transform.x, transform.y, transform.z);
        if (simulate_hair) {
            const auto distance = glm::distance(frame.rendered_camera_position, slot_bounds.center);
            const auto threshold = target_asset.tressfx.distance * (target_slot.hair_active ? 1.1F : 1.F);
            simulate_hair = distance < threshold;
        }
        if (!frustum_culling_enabled) return true;
        if (!target_slot.posed_bounds) slot_bounds.extent += glm::vec3(1.5F);
        if (camera_frustum->intersects(slot_bounds)) {
            return true;
        }
        for (std::uint32_t i = 0U; i < shadow_frustum_count; ++i) {
            if (shadow_frustums[i]->intersects(slot_bounds)) {
                return true;
            }
        }
        return false;
    };

    const std::uint32_t words_per_vertex =
        static_cast<std::uint32_t>(model_vertex_stride_ / sizeof(std::uint32_t));
    // CPU visibility knows every index range used by color, depth and direct
    // shadows. Include both sides of a dither transition. GPU indirect draws
    // select their own ranges, so keep the full dispatch on that backend.
    const bool cpu_lods = !gpu_visibility_active_ && !frame.shadow_gpu_visibility &&
                          instance_lods_.size() == scene_metadata_.size();
    if (cpu_lods) {
        for (auto& slot : skinned_node_slots_) slot.required_vertices = 0U;
        for (const auto& draw : editor_model_draws_) {
            if (!draw.uses_skinned_pool) continue;
            const auto slot = find_skinned_slot_index(draw.node_id);
            if (!slot) continue;
            auto& required = skinned_node_slots_[*slot].required_vertices;
            const auto& asset = editor_model_assets_[draw.asset_index];
            if (!asset.skinned_lods || asset.tressfx.present() || draw.instance_count != 1U ||
                draw.first_instance >= instance_lods_.size()) {
                required = asset.vertex_count;
                continue;
            }
            const auto i = draw.first_instance;
            const auto& ends = asset.submeshes[draw.submesh_index].lod_vertex_end;
            required = std::max(required, ends[instance_lods_[i]]);
            if (lod_fades_active_) {
                const auto& fade = instance_lod_fades_[i];
                if (fade.progress < 1.F) required = std::max({required, ends[fade.current], ends[fade.previous]});
            }
        }
    }
    // Temporal reprojection needs both fully initialized vertex histories.
    // Only reduce dispatches on paths that consume the current position alone.
    const bool plan = frame.skin_range_count && frame.skin_range_revision == gpu_scene_revision_ &&
        frame.shadow_gpu_visibility && gpu_visibility_active_ && !gpu_visibility_bypassed_ &&
        mode_ != RunMode::instancing && !cluster_stride_words_ && !wireframe_ &&
        anti_aliasing_.method != AntiAliasingMethod::fsr3 &&
        !is_temporal_smaa(anti_aliasing_) &&
        motion_blur_mode_actual() == MotionBlurMode::off &&
        skinned_node_slots_.size() <= max_skinned_total_bones;
    if (plan) {
        const auto shadow_mask = lighting_settings_.dynamic &&
            (lighting_uniforms_.sun_direction_intensity.w <= 0.F || directional_shadows_occluded_by_clouds_)
            ? 0U : shadow_update_mask();
        const std::array args{frame.skin_range_count, static_cast<std::uint32_t>(visibility_groups_.size()), shadow_mask};
        vkCmdFillBuffer(command_buffer, frame.skin_dispatches.handle(), 0,
                        skinned_node_slots_.size() * sizeof(VkDispatchIndirectCommand), 0);
        VkMemoryBarrier2 sync{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        const VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &sync};
        vkCmdPipelineBarrier2(command_buffer, &dep);
        vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, skin_range_pipeline_.get());
        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, skin_pipeline_layout_.get(),
                                1, 1, &frame.skin_frame_set, 0, nullptr);
        vkCmdPushConstants(command_buffer, skin_pipeline_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(args), args.data());
        vkCmdDispatch(command_buffer, (frame.skin_range_count + 63U) / 64U, 1, 1);
        sync.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        sync.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        vkCmdPipelineBarrier2(command_buffer, &dep);
    }
    bool dispatched_any = false;
    bool dispatch_hair = false;
    VkDescriptorSet bound_asset_set = VK_NULL_HANDLE;
    for (SkinnedNodeSlot& slot : skinned_node_slots_) {
        slot.hair_dispatch = false;
        bool simulate_hair = slot.hair_history_vertices != 0U;
        const bool needs_spot = spot_caster(slot);
        const auto vertices = cpu_lods && !needs_spot && slot.required_vertices ? slot.required_vertices : slot.vertex_count;
        const bool expanded = vertices > slot.last_skinned_vertices;
        if ((!simulate_hair && !expanded && slot.initialized_prev_pool && slot.dirty_pools_remaining == 0U) ||
            slot.asset_index >= editor_model_assets_.size() ||
            slot.vertex_count == 0U ||
            slot.bone_count == 0U) {
            continue;
        }
        const EditorModelAsset& asset = editor_model_assets_[slot.asset_index];
        if (!asset.is_skinned() || !asset.ready ||
            asset.skin_asset_set == VK_NULL_HANDLE) {
            continue;
        }
        const bool reduced = plan && !needs_spot && asset.skinned_lods && !asset.tressfx.present();
        simulate_hair = simulate_hair && hair_render_settings_.mode != HairMode::mesh &&
            !reduced && tressfx_pipeline_.get() != VK_NULL_HANDLE &&
            slot.hair_history_vertices == asset.tressfx.history_vertices() &&
            vertices >= asset.tressfx.first_vertex + slot.hair_history_vertices * (asset.tressfx.followers + 1U);
        if (!reduced && !slot_intersects_active_frustum(slot, asset, simulate_hair) && !needs_spot) {
            slot.initialized_prev_pool = false;
            continue;
        }
        if (slot.hair_active != simulate_hair) {
            slot.initialized_prev_pool = false;
            slot.dirty_pools_remaining = 2U;
            slot.hair_remainder = 0.F;
            slot.hair_active = simulate_hair;
        }
        const bool frozen = !expanded && slot.initialized_prev_pool && slot.dirty_pools_remaining == 0U;
        if (!simulate_hair && frozen) continue;
        if (!dispatched_any) {
            dispatched_any = true;
            skinning_pool_parity_ = 1U - skinning_pool_parity_;

            const VkMemoryBarrier2 pre_skin_barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                                 VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                 VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            };
            const VkDependencyInfo pre_dep{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .memoryBarrierCount = 1U,
                .pMemoryBarriers = &pre_skin_barrier,
            };
            vkCmdPipelineBarrier2(command_buffer, &pre_dep);

            vkCmdBindPipeline(
                command_buffer,
                VK_PIPELINE_BIND_POINT_COMPUTE,
                skin_compute_pipeline_.get());
            vkCmdBindDescriptorSets(
                command_buffer,
                VK_PIPELINE_BIND_POINT_COMPUTE,
                skin_pipeline_layout_.get(),
                1U,
                1U,
                &frame.skin_frame_set,
                0U,
                nullptr);
        }
        if (asset.skin_asset_set != bound_asset_set) {
            vkCmdBindDescriptorSets(
                command_buffer,
                VK_PIPELINE_BIND_POINT_COMPUTE,
                skin_pipeline_layout_.get(),
                0U,
                1U,
                &asset.skin_asset_set,
                0U,
                nullptr);
            bound_asset_set = asset.skin_asset_set;
        }
        // Newly exposed vertices need both temporal buffers before the first draw.
        const bool write_both = !reduced && (expanded || !slot.initialized_prev_pool);
        slot.last_skinned_vertices = vertices;
        slot.hair_reset = write_both;
        slot.hair_dispatch = simulate_hair;
        dispatch_hair |= simulate_hair;
        const auto first = frozen ? asset.tressfx.rest_begin() : 0U;
        const auto count = frozen ? (asset.tressfx.first_vertex - first) +
            slot.hair_history_vertices * (asset.tressfx.followers + 1U) : vertices;
        const auto morph_offset=VkDeviceSize(asset.vertex_count)*sizeof(CookedSkinVertex)+asset.tressfx.contact_bytes();
        const SkinPushConstants pc{
            .vertex_count = first + count,
            .words_per_vertex = words_per_vertex,
            .dst_vertex_offset = slot.vertex_offset,
            .bone_offset = slot.bone_offset,
            .bone_count = slot.bone_count,
            .flags = skinning_pool_parity_ | (write_both ? 2U : 0U) | (reduced ? 4U : 0U),
            .morph_offset_words = asset.skin_vertex_buffer.size()>morph_offset ?
                static_cast<std::uint32_t>(morph_offset/sizeof(std::uint32_t)):0U,
            .first_vertex = first,
        };
        vkCmdPushConstants(
            command_buffer,
            skin_pipeline_layout_.get(),
            VK_SHADER_STAGE_COMPUTE_BIT,
            0U,
            sizeof(pc),
            &pc);
        if (reduced) {
            const auto index = static_cast<std::size_t>(&slot - skinned_node_slots_.data());
            vkCmdDispatchIndirect(command_buffer, frame.skin_dispatches.handle(), index * sizeof(VkDispatchIndirectCommand));
            // The prefix can expand on the next frame even for a frozen pose.
            // A switch back to temporal rendering must seed both pools anew.
            slot.initialized_prev_pool = false;
            continue;
        }
        vkCmdDispatch(command_buffer, (count + 63U) / 64U, 1U, 1U);
        if (write_both) {
            slot.initialized_prev_pool = true;
            slot.dirty_pools_remaining = 0U;
        } else if (slot.dirty_pools_remaining) {
            --slot.dirty_pools_remaining;
        }
    }
    if (!dispatched_any) {
        return;
    }

    if (dispatch_hair) {
        // Skin writes the rest pose and the first-frame velocity buffer.
        // Complete those stores before the guide pass reads and edits strips.
        const VkMemoryBarrier2 ready{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        const VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &ready};
        vkCmdPipelineBarrier2(command_buffer, &dep);
        frame.tressfx_queries_recorded = profile_hair_ && frame.timestamp_queries != VK_NULL_HANDLE;
        if (frame.tressfx_queries_recorded)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                frame.timestamp_queries, timestamp_tressfx_begin);
        vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, tressfx_pipeline_.get());
        const auto dt = fixed_tressfx_step_ ? 1.F / 60.F :
            (std::isfinite(fsr_frame_time_ms_) ? std::max(fsr_frame_time_ms_*.001F, 0.F) : 0.F);
        bool bindings=false;
        for (auto& slot : skinned_node_slots_) {
            if (!slot.hair_dispatch) continue;
            const auto& asset=editor_model_assets_[slot.asset_index];
            const auto& t=asset.tressfx;
            ++hair_draw_stats_.simulated_nodes;
            hair_draw_stats_.guides += t.guides;
            const bool reset = slot.hair_reset || dt > .15F;
            const float ticks = std::min(4.F, (reset ? 0.F : slot.hair_remainder) + dt*90.F);
            const auto steps = static_cast<std::uint32_t>(ticks);
            slot.hair_remainder = ticks - float(steps);
            // Advance on solved ticks, including in Studio scenes without
            // vegetation. Keep phase bounded over long preview sessions.
            slot.hair_phase += static_cast<float>(steps) * (2.5F / 90.F);
            if (slot.hair_phase >= 6.283185307F) slot.hair_phase -= 6.283185307F;
            TressFxPushConstants pc{
                slot.vertex_offset + t.first_vertex, words_per_vertex, slot.vertex_offset + slot.vertex_count, t.guides,
                t.followers, steps, skinning_pool_parity_ | (reset ? 2U : 0U), 4U,
                t.damping, t.stiffness, t.gravity, t.wind,
                slot.hair_phase, t.clearance, 0.F, 0.F, 0U, 0U, 0U, t.particles};
            if (!t.bindings.empty()) pc.flags|=8U;
            if (!t.contacts.empty()) {
                if (asset.skin_asset_set!=bound_asset_set) {
                    vkCmdBindDescriptorSets(command_buffer,VK_PIPELINE_BIND_POINT_COMPUTE,
                        skin_pipeline_layout_.get(),0U,1U,&asset.skin_asset_set,0U,nullptr);
                    bound_asset_set=asset.skin_asset_set;
                }
                // The binding pass uses these words for the plait span.
                // During solving they locate skin vertices and the collider
                // table between skin weights and optional morphs.
                pc.bound_first=slot.vertex_offset;
                pc.driver=asset.vertex_count*(sizeof(CookedSkinVertex)/sizeof(std::uint32_t));
                pc.flags|=static_cast<std::uint32_t>(t.contacts.size())<<8U;
            }
            TransformRows current{};
            if (slot_transform(slot,current))
                tressfx_model_space(pc,current,runtime_transforms_.contains(slot.node_id)
                    ? runtime_transforms_.previous(slot.node_id) : current);
            vkCmdPushConstants(command_buffer, skin_pipeline_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT,
                0, sizeof(pc), &pc);
            const auto width = 64U/t.particles;
            vkCmdDispatch(command_buffer, (t.guides+width-1U)/width, 1U, 1U);
            bindings|=!t.bindings.empty();
        }
        if (bindings) {
            // Read only the solved core guides. Destination spans are
            // disjoint from all guide histories and from each other.
            vkCmdPipelineBarrier2(command_buffer, &dep);
            for (const auto& slot:skinned_node_slots_) {
                if (!slot.hair_dispatch) continue;
                const auto& t=editor_model_assets_[slot.asset_index].tressfx;
                for (const auto& b:t.bindings) {
                    TressFxPushConstants pc{};
                    pc.first=slot.vertex_offset+t.first_vertex;
                    pc.stride=words_per_vertex;
                    pc.history=slot.vertex_offset+slot.vertex_count;
                    pc.followers=t.followers;
                    pc.flags=skinning_pool_parity_ | (t.contacts.empty()?0U:8U);
                    pc.bound_first=slot.vertex_offset+b.first_vertex;
                    pc.bound_count=b.vertex_count;
                    pc.driver=b.guide;
                    pc.particles=t.particles;
                    vkCmdPushConstants(command_buffer,skin_pipeline_layout_.get(),VK_SHADER_STAGE_COMPUTE_BIT,
                        0,sizeof(pc),&pc);
                    vkCmdDispatch(command_buffer,(pc.bound_count+63U)/64U,1U,1U);
                }
            }
        }
        if (frame.tressfx_queries_recorded)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                frame.timestamp_queries, timestamp_tressfx_end);
    }
    const VkMemoryBarrier2 post_skin_barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
    };
    const VkDependencyInfo post_dep{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1U,
        .pMemoryBarriers = &post_skin_barrier,
    };
    vkCmdPipelineBarrier2(command_buffer, &post_dep);
}

std::optional<std::uint32_t> VulkanRenderer::publish_editor_model(const PreparedModel &prepared,
                                                            std::string &error) {
    const auto &relative_path = prepared.path;
    if (const auto existing = find_editor_model_asset_index(relative_path);
        existing.has_value()) {
        return existing;
    }
    if (editor_model_assets_.size() >=
        maximum_editor_model_assets) {
        error =
            "The editor model cache reached its bounded 1024-asset limit.";
        return std::nullopt;
    }

    if (!prepared.model) {
        error = "Unable to load model '" + std::string(relative_path) + "': " + prepared.error;
        return std::nullopt;
    }
    const CookedModelAsset &model = *prepared.model;
    if (model.vertices.empty() ||
        model.indices.empty() ||
        model.submeshes.empty()) {
        error =
            "Model '" + std::string(relative_path) +
            "' contains no renderable geometry.";
        return std::nullopt;
    }

    for (const CookedModelSubmesh &source : model.submeshes) {
        if (source.first_index > std::numeric_limits<std::uint32_t>::max() ||
            source.index_count > std::numeric_limits<std::uint32_t>::max()) {
            error = "Model '" + std::string(relative_path) +
                    "' has a draw range outside Vulkan's 32-bit limits.";
            return std::nullopt;
        }
    }
    const std::uint64_t vertex_bytes =
        static_cast<std::uint64_t>(model.vertices.size()) *
        model_vertex_stride_;
    const std::uint64_t index_bytes =
        static_cast<std::uint64_t>(model.indices.size()) *
        sizeof(std::uint32_t);
    if (vertex_bytes >
            std::numeric_limits<VkDeviceSize>::max() - index_bytes) {
        error =
            "Model '" + std::string(relative_path) +
            "' exceeds the GPU buffer size range.";
        return std::nullopt;
    }
    const VkDeviceSize skin_base_bytes = model.is_skinned()
        ? static_cast<VkDeviceSize>(model.skin_vertices.size()) * sizeof(CookedSkinVertex) : 0;
    const VkDeviceSize storage_limit = context_->properties().limits.maxStorageBufferRange;
    const auto contact_bytes=model.tressfx.contact_bytes();
    if (skin_base_bytes>storage_limit || contact_bytes>storage_limit-skin_base_bytes ||
        prepared.morphs.size()>storage_limit-skin_base_bytes-contact_bytes) {
        error = "Skin, hair contacts and morph data exceed maxStorageBufferRange.";
        return std::nullopt;
    }
    const VkDeviceSize skin_bytes = skin_base_bytes + contact_bytes + prepared.morphs.size();
    if (vertex_bytes + index_bytes > std::numeric_limits<VkDeviceSize>::max() - skin_bytes) {
        error = "Combined model buffer size overflow.";
        return std::nullopt;
    }
    const auto fiber_indices=enable_tressfx_detail_?std::span<const std::uint32_t>(prepared.fiber_indices):
        std::span<const std::uint32_t>{};
    const VkDeviceSize fiber_bytes = fiber_indices.size()*sizeof(std::uint32_t);
    if (vertex_bytes+index_bytes+skin_bytes>std::numeric_limits<VkDeviceSize>::max()-fiber_bytes) {
        error = "Combined strand buffer size overflow.";
        return std::nullopt;
    }
    const VkDeviceSize gpu_bytes = vertex_bytes + index_bytes + skin_bytes + fiber_bytes;
    if (gpu_bytes > maximum_single_editor_model_gpu_bytes ||
        editor_model_gpu_bytes_ >
            maximum_editor_model_gpu_bytes - gpu_bytes) {
        error =
            "Model '" + std::string(relative_path) +
            "' exceeds the bounded editor GPU mesh cache.";
        return std::nullopt;
    }

    glm::vec3 minimum(
        std::numeric_limits<float>::max());
    glm::vec3 maximum(
        std::numeric_limits<float>::lowest());
    // The enclosing shell is a rasterization surface, not part of model/physics bounds.
    auto original_vertices = model.vertices.size() - (model.spherical_impostor ? spherical_impostor_vertex_count : 0U);
    for (const auto& card : model.impostors)
        original_vertices -= card.geometry == ImpostorGeometry::horizontal_strips
            ? card.points.size()/4*6 : (card.points.size()-2)*3;
    for (const CookedModelVertex& source : std::span(model.vertices).first(original_vertices)) {
        const glm::vec3 position{
            source.position[0U],
            source.position[1U],
            source.position[2U],
        };
        minimum = glm::min(minimum, position);
        maximum = glm::max(maximum, position);
    }

    EditorModelAsset gpu_asset{};
    gpu_asset.bounds = Bounds{(minimum + maximum) * 0.5F, (maximum - minimum) * 0.5F};
    // The cooked vegetation tag covers trunks as well as cutouts. Keep one
    // profile across material seams and leave authored blade waves in charge.
    const bool canopy = vegetation_ && vegetation_->phase && model.vegetation && !model.is_skinned() &&
        std::ranges::none_of(model.materials, [](const auto& m) {
            return m.grass_wind.enabled || m.factors.model == MaterialModel::gpu_grass ||
                   m.factors.model == MaterialModel::strand_hair || m.tessellation.enabled();
        });
    const auto profile = canopy ? canopy_profile(minimum.y, maximum.y) : glm::vec4(0.F);
    gpu_asset.wind.canopy = profile.z;
    gpu_asset.collision = std::move(model.collision);
    if (!model.is_skinned() && !model.vegetation)
        gpu_asset.occlusion_boxes = std::move(model.occlusion_boxes);
    gpu_asset.relative_path = relative_path;
    gpu_asset.detail_aa = model.detail_aa;
    // If unspecified, prefer the most suitable available bake for upright scenery.
    gpu_asset.preferred_impostor = model.preferred_impostor.value_or(
        !model.impostors.empty() ? model.impostors.back().type :
        model.spherical_impostor ? ImpostorType::spherical : ImpostorType::off);
    gpu_asset.skinned_lods = model.skinned_lods && model.lods.empty();
    gpu_asset.tressfx = model.tressfx;
    gpu_asset.fiber_first_index = prepared.fiber_first_index;
    const glm::vec3 dimensions = maximum - minimum;
    const float largest_dimension = std::max(
        dimensions.x, std::max(dimensions.y, dimensions.z));
    constexpr float target_largest_dimension = 3.0F;
    const float scale =
        largest_dimension > std::numeric_limits<float>::epsilon()
        ? std::clamp(
              target_largest_dimension / largest_dimension,
              0.0001F,
              1000.0F)
        : 1.0F;
    gpu_asset.recommended_transform.scale = glm::vec3(scale);
    gpu_asset.recommended_transform.translation = glm::vec3{
        -(minimum.x + maximum.x) * 0.5F * scale,
        -minimum.y * scale,
        -5.0F - (minimum.z + maximum.z) * 0.5F * scale,
    };
    const VkDeviceSize meshlet_bytes = prepared.meshlets.words.size() * sizeof(std::uint32_t);
    const bool use_meshlets = mesh_shader_mode_ != MeshShaderMode::off && meshlet_bytes &&
        meshlet_bytes <= maximum_single_editor_model_gpu_bytes - gpu_bytes &&
        meshlet_bytes <= maximum_meshlet_gpu_bytes - meshlet_gpu_bytes_;
    gpu_asset.gpu_bytes = gpu_bytes + (use_meshlets ? meshlet_bytes : 0U);

    gpu_asset.submeshes.reserve(model.submeshes.size());

    const std::size_t descriptor_count =
        std::max<std::size_t>(model.materials.size(), 1U);
    if (descriptor_count >
        maximum_editor_material_descriptors -
            editor_material_descriptor_count_) {
        error =
            "Model '" + std::string(relative_path) +
            "' exceeds the bounded editor material descriptor cache.";
        return std::nullopt;
    }
    const auto variants = model.impostors.size() + unsigned(model.spherical_impostor.has_value());
    const auto first_proxy_material = model.materials.size()-variants;
    const auto first_proxy_part = model.submeshes.size()-variants;
    std::array<glm::vec4,3> proxy_spheres{};
    std::vector<std::uint8_t> default_bindings(descriptor_count);
    std::vector<std::array<unsigned,4>> sampled_maps(descriptor_count);
    std::vector<unsigned> material_records(descriptor_count);
    std::vector<VkDescriptorSet> material_descriptors(
        descriptor_count, VK_NULL_HANDLE);
    for (std::size_t material_index = 0U;
         material_index < descriptor_count;
         ++material_index) {
        const CookedModelMaterial* material =
            material_index < model.materials.size()
            ? &model.materials[material_index]
            : nullptr;
        std::optional<std::uint32_t> base_color_index;
        std::optional<std::uint32_t> normal_index;
        std::optional<std::uint32_t> metallic_roughness_index;
        std::optional<std::uint32_t> displacement_index;
        std::optional<std::uint32_t> emissive_index;
        std::optional<std::uint32_t> landscape_detail_index;
        const auto load_slot =
            [this, &prepared, &relative_path](const std::optional<std::filesystem::path> &reference,
                                              const CookedTextureSemantic expected_semantic,
                                              const CookedTextureColorSpace expected_color_space,
                                              std::optional<std::uint32_t> &destination) {
                if (!reference) {
                    return;
                }
                std::string texture_error;
                const auto key = reference->lexically_normal().generic_string();
                if (const auto resident_index = find_editor_texture_asset_index(key);
                    resident_index.has_value()) {
                    const EditorTextureAsset& resident = editor_texture_assets_[*resident_index];
                    if (resident.semantic == expected_semantic &&
                        resident.color_space == expected_color_space) {
                        destination = *resident_index;
                    } else {
                        std::cerr << "warning: model '" << relative_path
                                  << "' has a texture semantic/color-space mismatch in '"
                                  << reference->generic_string() << "'; using the safe fallback\n";
                    }
                    return;
                }
                const auto source = std::ranges::find_if(
                    prepared.textures, [&](const auto &texture) { return texture.path == key; });
                if (source == prepared.textures.end()) {
                    return;
                }
                const auto index = find_or_load_editor_texture(*source, texture_error);
                if (!index) {
                    std::cerr
                        << "warning: model '" << relative_path
                        << "' uses the fallback texture because "
                        << texture_error << '\n';
                    return;
                }
                const EditorTextureAsset& texture =
                    editor_texture_assets_[*index];
                if (texture.semantic != expected_semantic ||
                    texture.color_space != expected_color_space) {
                    std::cerr
                        << "warning: model '" << relative_path
                        << "' has a texture semantic/color-space mismatch "
                           "in '"
                        << reference->generic_string()
                        << "'; using the safe fallback\n";
                    return;
                }
                destination = index;
            };
        if (material != nullptr) {
            load_slot(
                material->base_color_texture,
                CookedTextureSemantic::base_color,
                CookedTextureColorSpace::srgb,
                base_color_index);
            load_slot(
                material->normal_texture,
                CookedTextureSemantic::normal,
                CookedTextureColorSpace::linear,
                normal_index);
            load_slot(
                material->metallic_roughness_texture,
                CookedTextureSemantic::metallic_roughness,
                CookedTextureColorSpace::linear,
                metallic_roughness_index);
            load_slot(
                material->displacement_texture,
                CookedTextureSemantic::displacement,
                CookedTextureColorSpace::linear,
                displacement_index);
            load_slot(
                material->emissive_texture,
                CookedTextureSemantic::emissive,
                CookedTextureColorSpace::srgb,
                emissive_index);
            load_slot(material->landscape_detail_texture, CookedTextureSemantic::base_color,
                      CookedTextureColorSpace::srgb, landscape_detail_index);
        }
        const GpuTexture& base_color =
            base_color_index
            ? editor_texture_assets_[*base_color_index].texture
            : editor_default_base_color_texture_;
        const GpuTexture& normal =
            normal_index
            ? editor_texture_assets_[*normal_index].texture
            : editor_default_normal_texture_;
        const GpuTexture& metallic_roughness =
            metallic_roughness_index
            ? editor_texture_assets_[*metallic_roughness_index].texture
            : editor_default_metallic_roughness_texture_;
        const GpuTexture& displacement =
            displacement_index
            ? editor_texture_assets_[*displacement_index].texture
            : editor_default_displacement_texture_;
        const auto auxiliary_texture = landscape_detail_index ? landscape_detail_index : emissive_index;
        glm::vec4 auxiliary_factors(0.0F);
        if (material && material->landscape_detail_texture) {
            // A zero fade end disables the detail sample when texture residency falls back.
            if (landscape_detail_index) auxiliary_factors = material->landscape_parameters;
        } else if (material && (!material->emissive_texture || emissive_index)) {
            auxiliary_factors = material->emissive_factor;
        }
        std::array<glm::vec4, 2> impostor_uniform{};
        if (material_index >= first_proxy_material && material_index-first_proxy_material < model.impostors.size()) {
            const auto index = material_index-first_proxy_material;
            const auto& card = model.impostors[index];
            // Streaming may drop top mips. All three channels still need matching
            // square tiles and at least one independent BC block per view.
            const auto width = base_color.width();
            const auto tile = width / card.grid;
            if (base_color_index && normal_index && metallic_roughness_index &&
                tile >= 4U && tile <= impostor_tile && (tile & (tile - 1U)) == 0U &&
                width == tile * card.grid && base_color.height() == width &&
                normal.width() == width && normal.height() == width &&
                metallic_roughness.width() == width && metallic_roughness.height() == width) {
                const float grid = static_cast<float>(card.grid);
                impostor_uniform = {glm::vec4(card.center,card.type==ImpostorType::hemi_octahedral ? grid : -grid),
                                    glm::vec4(card.radii,1)};
                proxy_spheres[index] = glm::vec4(card.center,std::max({card.radii.x,card.radii.y,card.radii.z}));
            }
        } else if (model.spherical_impostor && material_index + 1 == model.materials.size() && base_color_index) {
            const auto& proxy = *model.spherical_impostor;
            const bool has_lighting = normal_index && metallic_roughness_index;
            if (!proxy.normal_depth || has_lighting) {
                impostor_uniform = {glm::vec4(proxy.center, 1), glm::vec4(proxy.radii, has_lighting ? 1.F : 0.F)};
                proxy_spheres[variants-1] = glm::vec4(proxy.center, std::max({proxy.radii.x, proxy.radii.y, proxy.radii.z}));
            }
        }
        if (material_index >= first_proxy_material) {
            for (const auto slot : {base_color_index,normal_index,metallic_roughness_index})
                if (slot) editor_texture_assets_[*slot].impostor = true;
        }
        auto wind = material ? project_wind(vegetation_, material->grass_wind) : GrassWindUniform{};
        if (profile.w != 0.F) {
            wind.wave = profile;
        } else if (wind.wave.w != 0.F) {
            // Tagged scene vegetation follows the same heading as the clouds.
            // Preserve the authored wavelength, frequency and bend. Standalone
            // material previews and projects without Weather keep their vector.
            if (model.vegetation && weather_.available()) {
                wind.wave.x = glm::length(glm::vec2(wind.wave));
                wind.wave.w = 3.F;
            }
            const float h = material && material->factors.model == MaterialModel::gpu_grass
                ? gpu_grass_max_blade_height : 1.F;
            const float reach = h * h * std::max(wind.response.x, 0.04F * wind.response.y);
            gpu_asset.wind.grass = std::max(gpu_asset.wind.grass, reach);
            gpu_asset.wind.grass_velocity = std::max(gpu_asset.wind.grass_velocity, reach * std::abs(wind.wave.z));
        } else if (material && material->factors.model == MaterialModel::gpu_grass) {
            gpu_asset.wind.grass = std::max(gpu_asset.wind.grass, gpu_grass_max_wind_displacement);
            gpu_asset.wind.grass_velocity = std::max(gpu_asset.wind.grass_velocity, 0.65F);
        }
        const auto descriptor =
            create_editor_material_descriptor(
                base_color, normal, metallic_roughness, displacement,
                auxiliary_texture ? editor_texture_assets_[*auxiliary_texture].texture
                    : editor_default_base_color_texture_,
                auxiliary_factors, wind, error, impostor_uniform, material ? material->surface_layer : 0);
        if (!descriptor) {
            if (material_index > 0U) {
                const std::uint32_t allocated_count =
                    static_cast<std::uint32_t>(material_index);
                const VkResult free_result = vkFreeDescriptorSets(
                    context_->device(),
                    editor_material_descriptor_pool_,
                    allocated_count,
                    material_descriptors.data());
                if (free_result == VK_SUCCESS) {
                    editor_material_descriptor_count_ -=
                        allocated_count;
                } else {
                    std::cerr
                        << "warning: unable to roll back partial editor "
                           "material descriptors (VkResult "
                        << static_cast<int>(free_result) << ")\n";
                }
            }
            return std::nullopt;
        }
        material_descriptors[material_index] = *descriptor;
        sampled_maps[material_index] = {base_color_index.value_or(UINT32_MAX), normal_index.value_or(UINT32_MAX),
            metallic_roughness_index.value_or(UINT32_MAX), auxiliary_texture.value_or(UINT32_MAX)};
        // Creation advances the immutable arena by one record. The static
        // pipeline reads that same record as vec4s via a single storage buffer.
        material_records[material_index] = static_cast<unsigned>(
            (editor_material_descriptor_count_ - 1U) * editor_material_emissive_stride_ / sizeof(glm::vec4));
        // Different scalar PBR factors live in the instance stream. If every
        // sampler and descriptor constant is shared, one ordinary set covers
        // even a multi-material draw without divergent descriptor indexing.
        default_bindings[material_index] = !base_color_index && !normal_index &&
            !metallic_roughness_index && !displacement_index && !auxiliary_texture &&
            auxiliary_factors == glm::vec4(0.F) && wind.wave == glm::vec4(0.F) &&
            wind.response == glm::vec4(0.F) && (!material || material->surface_layer == 0) &&
            impostor_uniform == std::array<glm::vec4, 2>{};
    }


    for (std::size_t submesh_index = 0; submesh_index < model.submeshes.size(); ++submesh_index) {
        const CookedModelSubmesh& source = model.submeshes[submesh_index];
        const bool shell = submesh_index >= first_proxy_part;
        const auto index_in_proxies = shell ? submesh_index-first_proxy_part : 0;
        const auto impostor_sphere = shell ? proxy_spheres[index_in_proxies] : glm::vec4(0);
        const auto proxy_type = !shell ? ImpostorType::off : index_in_proxies < model.impostors.size()
            ? model.impostors[index_in_proxies].type : ImpostorType::spherical;
        if (shell && impostor_sphere.w == 0.F) continue; // Missing atlas: keep drawing the source model.
        PbrMaterial material{};
        std::string material_relative_path;
        VkDescriptorSet material_descriptor =
            material_descriptors.front();
        MaterialTessellation tessellation{};
        std::uint32_t coverage = 0U;
        if (source.material_index < model.materials.size()) {
            material =
                model.materials[source.material_index].factors;
            material_relative_path =
                model.materials[source.material_index]
                    .relative_path.generic_string();
            material_descriptor =
                material_descriptors[source.material_index];
            tessellation =
                model.materials[source.material_index].tessellation;
            coverage = model.materials[source.material_index].coverage;
        }
        glm::vec3 gi_albedo(1);
        TextureAlphaDistribution gi_alpha{};
        if (source.material_index < model.materials.size()) {
            const auto &texture = model.materials[source.material_index].base_color_texture;
            if (texture) {
                const auto key = texture->lexically_normal().generic_string();
                const auto found = std::ranges::find_if(
                    prepared.textures, [&](const auto &t) { return t.path == key; });
                if (found != prepared.textures.end() && found->texture) {
                    gi_albedo = found->average_linear;
                    gi_alpha = found->alpha_distribution;
                } else if (const auto resident_index = find_editor_texture_asset_index(key); resident_index.has_value()) {
                    gi_albedo = editor_texture_assets_[*resident_index].average_linear;
                    gi_alpha = editor_texture_assets_[*resident_index].alpha_distribution;
                }
            }
        }
        std::uint32_t gi_first = 0, gi_count = 0, gi_coarse_count = 0;
        // Moving blades receive indirect light, but cannot be static voxel occluders.
        if (!shell && gi_provisioned_ && (source.material_index >= model.materials.size() ||
            !model.materials[source.material_index].grass_wind.deforms_geometry())) {
            std::vector<GiTriangle> triangles;
            const auto coarse_indices = gi_coarse_indices(model, source);
            gi_count = static_cast<std::uint32_t>(source.index_count / 3);
            gi_coarse_count = coarse_indices / 3;
            triangles.reserve(static_cast<std::size_t>(gi_count) + gi_coarse_count);
            const auto append = [&](std::uint64_t first, std::uint64_t count) {
                const auto position = [&](std::uint64_t index) {
                    const auto &p = model.vertices[model.indices[static_cast<std::size_t>(index)]].position;
                    return glm::vec4(p[0], p[1], p[2], 1);
                };
                for (auto i = first; i < first + count; i += 3)
                    triangles.push_back({position(i), position(i + 1), position(i + 2)});
            };
            append(source.first_index, source.index_count);
            append(source.lod_first.back(), coarse_indices);
            gi_first = append_gi_triangles(triangles);
        }
        // Compute once during upload, in the same V-flipped coordinates as the
        // vertex shader. Use LOD0 bounds for every LOD so fading stays stationary.
        glm::vec2 minimum_uv(std::numeric_limits<float>::max());
        glm::vec2 maximum_uv(std::numeric_limits<float>::lowest());
        const bool skinned_lods = model.skinned_lods && model.is_skinned();
        glm::vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
        for (std::uint64_t i = source.first_index;
             i < source.first_index + source.index_count; ++i) {
            const auto& vertex = model.vertices[model.indices[static_cast<std::size_t>(i)]];
            if (skinned_lods) {
                const glm::vec3 p(vertex.position[0], vertex.position[1], vertex.position[2]);
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
            const auto& uv = vertex.texcoord;
            const glm::vec2 coordinate(uv[0], 1.0F - uv[1]);
            minimum_uv = glm::min(minimum_uv, coordinate);
            maximum_uv = glm::max(maximum_uv, coordinate);
        }
        glm::vec4 lod_sphere{};
        std::array<std::uint32_t, model_lod_count> vertex_end{};
        auto lod_errors = source.lod_error;
        if (skinned_lods && source.index_count) {
            // Full body, face and wardrobe on portrait shots. Hair uses its
            // finer, independent transition distances.
            if (material.model != MaterialModel::strand_hair) {
                const auto extent = gpu_asset.bounds.extent;
                const float portrait_error = .0019F * std::max({extent.x, extent.y, extent.z});
                for (std::size_t lod = 1; lod < model_lod_count; ++lod)
                    lod_errors[lod] = std::max(lod_errors[lod], portrait_error);
            }
            lod_sphere = glm::vec4((lo + hi) * .5F, std::max(glm::length(hi - lo) * .5F, 1.e-5F));
            for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
                const auto indices = std::span{model.indices}.subspan(source.lod_first[lod], source.lod_count[lod]);
                if (!indices.empty()) vertex_end[lod] = 1U + *std::ranges::max_element(indices);
            }
        }
        std::optional<Bounds> geometry_bounds;
        std::uint64_t weather_cells = ~std::uint64_t{};
        std::vector<JointBounds> joint_bounds;
        if (!model.vegetation && material.model != MaterialModel::gpu_grass && !tessellation.enabled() &&
            !(coverage & material_grass_wind_bit)) {
            struct Range {
                glm::vec3 lo{std::numeric_limits<float>::max()}, hi{std::numeric_limits<float>::lowest()};
                void add(glm::vec3 p) { lo = glm::min(lo, p); hi = glm::max(hi, p); }
                Bounds bounds() const { return {(lo + hi) * .5F, (hi - lo) * .5F + glm::vec3(.0001F)}; }
            };
            Range part;
            std::vector<Range> influences(model.skeleton.bones.size());
            for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
                if (lod && source.lod_first[lod] == source.lod_first[lod - 1] &&
                    source.lod_count[lod] == source.lod_count[lod - 1]) continue;
                for (const auto index : std::span{model.indices}.subspan(source.lod_first[lod], source.lod_count[lod])) {
                    const auto& pos = model.vertices[index].position;
                    const glm::vec3 p(pos[0], pos[1], pos[2]);
                    part.add(p);
                    if (!model.is_skinned()) continue;
                    const auto& skin = model.skin_vertices[index];
                    for (std::size_t k = 0; k < skin.weights.size(); ++k) {
                        if (skin.weights[k] > 0.F || k == 0U)
                            influences[std::min<std::size_t>(skin.joints[k], influences.size() - 1U)].add(p);
                    }
                }
            }
            if (part.lo.x <= part.hi.x) geometry_bounds = part.bounds();
            // A mountain range can surround an empty valley. Build a sparse
            // footprint once, without splitting the mesh or adding draws.
            if (geometry_bounds && !model.is_skinned() && !shell &&
                std::max(geometry_bounds->extent.x, geometry_bounds->extent.z) > 64.F) {
                const auto& b = *geometry_bounds;
                const glm::vec2 origin{b.center.x, b.center.z};
                const glm::vec2 scale = 4.F / glm::vec2(b.extent.x, b.extent.z);
                const auto cell = [&](std::uint32_t index) {
                    const auto& p = model.vertices[index].position;
                    return (glm::vec2(p[0], p[2]) - origin) * scale + 4.F;
                };
                std::uint64_t occupied = 0;
                for (std::size_t lod = 0; lod < model_lod_count && occupied != ~std::uint64_t{}; ++lod) {
                    if (lod && source.lod_first[lod] == source.lod_first[lod - 1] &&
                        source.lod_count[lod] == source.lod_count[lod - 1]) continue;
                    const auto indices = std::span{model.indices}.subspan(source.lod_first[lod], source.lod_count[lod]);
                    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
                        const auto a = cell(indices[i]), v = cell(indices[i + 1]), c = cell(indices[i + 2]);
                        const auto lower = glm::min(a, glm::min(v, c));
                        const auto upper = glm::max(a, glm::max(v, c));
                        occupied |= weather_triangle_cells(lower.x, lower.y, upper.x, upper.y);
                        if (occupied == ~std::uint64_t{}) break;
                    }
                }
                if (occupied) weather_cells = occupied;
            }
            for (std::size_t j = 0; j < influences.size(); ++j)
                if (influences[j].lo.x <= influences[j].hi.x)
                    joint_bounds.push_back({static_cast<std::uint32_t>(j), influences[j].bounds()});
        }
        if (is_card(proxy_type)) {
            const auto& card = model.impostors[index_in_proxies];
            geometry_bounds = Bounds{card.center,card.radii*1.6F};
        }
        const auto material_slot = source.material_index < descriptor_count ? source.material_index : 0U;
        gpu_asset.submeshes.push_back(EditorModelSubmesh{
            .coverage = coverage,
            .emissive = source.material_index < model.materials.size() &&
                (model.materials[source.material_index].emissive_texture.has_value() ||
                 glm::vec3(model.materials[source.material_index].emissive_factor) != glm::vec3(0)),
            .weather_cells = weather_cells,
            .material_relative_path = std::move(material_relative_path),
            .material = sanitize_pbr_material(material),
            .material_descriptor_set = material_descriptor,
            .tessellation = tessellation,
            .spom_uv_bounds = glm::vec4(minimum_uv, maximum_uv),
            .first_index = static_cast<std::uint32_t>(source.first_index),
            .index_count = static_cast<std::uint32_t>(source.index_count),
            .default_bindings = default_bindings[material_slot] != 0,
            .sampled_maps = sampled_maps[material_slot],
            .material_record = material_records[material_slot],
            .lod_sphere = lod_sphere,
            .impostor_sphere = glm::vec4(glm::vec3(impostor_sphere), shell ? -impostor_sphere.w : impostor_sphere.w),
            .impostor_type = proxy_type,
            .impostor_diameter_scale = is_card(proxy_type) ? model.impostors[index_in_proxies].diameter_scale : 1.F,
            .geometry_bounds = geometry_bounds,
            .joint_bounds = std::move(joint_bounds),
            .lod_vertex_end = vertex_end,
            .gi_first = gi_first,
            .gi_count = gi_count,
            .gi_coarse_count = gi_coarse_count,
            .gi_albedo = gi_albedo,
            .gi_alpha = gi_alpha,
            .lod_first = source.lod_first,
            .lod_count = source.lod_count,
            .lod_error = lod_errors,
            .meshlet_lods = use_meshlets ? prepared.meshlets.submeshes[submesh_index] : MeshletLods{},
            .clusters = prepared.clusters.empty() ? std::vector<ClusterLodNode>{} : prepared.clusters[submesh_index],
        });
        const bool legacy_blades = material.model == MaterialModel::gpu_grass &&
                                   !(coverage & material_grass_wind_bit);
        // Authored grass clusters already carry their bend in build_cluster_lod.
        const float pad = legacy_blades ? gpu_grass_max_wind_displacement : profile.z;
        if (pad > 0.F) for (auto& cluster : gpu_asset.submeshes.back().clusters) {
            cluster.extent.x += pad;
            cluster.extent.z += pad;
            if (legacy_blades) cluster.extent.y += gpu_grass_vertical_bounds_margin;
        }
    }

    float maximum_displacement = 0.0F;
    std::uint32_t spom_submeshes = 0U;
    for (const EditorModelSubmesh& submesh : gpu_asset.submeshes) {
        if (!submesh.tessellation.enabled()) {
            continue;
        }
        maximum_displacement = std::max(
            maximum_displacement,
            submesh.tessellation.displacement_scale *
                std::max(
                    submesh.tessellation.displacement_center,
                    1.0F - submesh.tessellation.displacement_center));
        ++spom_submeshes;
    }
    gpu_asset.bounds.extent += glm::vec3(maximum_displacement);
    float wind_pad = profile.z;
    for (const auto& mat : model.materials)
        if (mat.grass_wind.enabled) wind_pad = std::max(wind_pad, mat.grass_wind.bend);
    gpu_asset.bounds.extent += glm::vec3(wind_pad, 0.F, wind_pad);
    if (wind_pad > 0.F) gpu_asset.occlusion_boxes.clear();
    if (model.is_skinned()) {
        const float max_extent = std::max({
            gpu_asset.bounds.extent.x,
            gpu_asset.bounds.extent.y,
            gpu_asset.bounds.extent.z,
            0.5F,
        });
        gpu_asset.bounds.extent += glm::vec3(0.35F * max_extent);
    }
    if (std::ranges::any_of(gpu_asset.submeshes, [](const auto& mesh) {
            return mesh.material.model == MaterialModel::gpu_grass;
        })) {
        gpu_asset.bounds = enlarge_gpu_grass_local_bounds(gpu_asset.bounds);
    }

    const VkBufferUsageFlags skin_source_usage = model.is_skinned()
        ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
        : 0U;
    gpu_asset.vertex_buffer.create(
        *context_,
        static_cast<VkDeviceSize>(vertex_bytes),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
            skin_source_usage | (use_meshlets ? VkBufferUsageFlags{VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT} : 0U),
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "editor imported model vertex buffer");
    // Build a small, position-only index LOD for the light, never replacing
    // camera indices or skin weights. At street scale one texel covers several
    // centimetres. Keep the original geometry for large architectural shells.
    // A one-sided material can still be a sheet. Only cull on an oriented
    // closed shell. Bound the temporary edge list and leave seams, skin,
    // open or non-manifold parts on the two-sided path.
    if (!model.is_skinned()) {
        std::vector<std::uint64_t> edges;
        for (auto& part : gpu_asset.submeshes) {
            if (part.index_count < 12 || part.index_count > 262144 || part.index_count % 3 ||
                part.coverage & (material_coverage_two_sided_bit | material_coverage_alpha_mask_bit |
                                 material_coverage_transparent_mask)) continue;
            const auto ids = std::span(model.indices).subspan(part.first_index, part.index_count);
            edges.clear();
            edges.reserve(ids.size());
            double volume = 0;
            const auto position = [&](unsigned index) {
                const auto& xyz = model.vertices[index].position;
                return glm::dvec3{xyz[0],xyz[1],xyz[2]};
            };
            for (std::size_t i = 0; i < ids.size(); i += 3) {
                const auto a = position(ids[i]), b = position(ids[i+1]), c = position(ids[i+2]);
                volume += glm::dot(a, glm::cross(b,c));
                for (unsigned k=0;k<3;++k) {
                    const auto x = ids[i+k], y = ids[i+(k+1)%3];
                    // Cooked geometry is bounded well below 2^31 vertices.
                    edges.push_back((std::uint64_t(std::min(x,y)) << 32) |
                        (std::uint64_t(std::max(x,y)) << 1) | (x < y));
                }
            }
            if (!(volume > 1e-10) || edges.size()%2) continue;
            std::ranges::sort(edges);
            part.closed_shadow_shell = true;
            for (std::size_t i = 0; i < edges.size(); i+=2) {
                if ((edges[i]&1U) || edges[i]+1 != edges[i+1] || (i && edges[i-2]==edges[i])) {
                    part.closed_shadow_shell = false;
                    break;
                }
            }
        }
    }
    std::vector<std::uint32_t> spot_indices;
    if (has_shadow_spots_ && (model.is_skinned() || largest_dimension <= 9.F)) {
        const auto budget = std::min<VkDeviceSize>({spot_index_budget(model),
            (maximum_single_editor_model_gpu_bytes - gpu_asset.gpu_bytes) / 4,
            (maximum_editor_model_gpu_bytes - editor_model_gpu_bytes_ - gpu_bytes) / 4});
        std::vector<std::uint32_t> scratch;
        for (auto& part : gpu_asset.submeshes) {
            if (part.index_count < 2400 || part.index_count > 3000000 || part.impostor_sphere.w < 0 ||
                part.coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask) ||
                part.material.model == MaterialModel::strand_hair || part.material.model == MaterialModel::gpu_grass)
                continue;
            scratch.resize(part.index_count);
            const auto count = meshopt_simplifySloppy(scratch.data(),model.indices.data()+part.first_index,
                part.index_count,model.vertices.front().position.data(),model.vertices.size(),sizeof(CookedModelVertex),
                nullptr,std::clamp(part.index_count/16U,300U,4800U),.018F,nullptr);
            if (count < 12 || count >= part.index_count || count > budget - spot_indices.size()) continue;
            part.spot_first = static_cast<unsigned>(model.indices.size()+spot_indices.size());
            part.spot_count = static_cast<unsigned>(count);
            spot_indices.insert(spot_indices.end(),scratch.begin(),scratch.begin()+count);
        }
    }
    const VkDeviceSize spot_bytes = spot_indices.size()*sizeof(std::uint32_t);
    gpu_asset.gpu_bytes += spot_bytes;
    gpu_asset.index_buffer.create(
        *context_,
        static_cast<VkDeviceSize>(index_bytes) + spot_bytes,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "editor imported model index buffer");
    if (model_vertex_format_actual_ == ModelVertexFormat::packed) {
        std::vector<PackedModelVertex> packed;
        packed.reserve(model.vertices.size());
        for (const auto &vertex : model.vertices) packed.push_back(pack_model_vertex(vertex));
        upload_to_device_buffer(gpu_asset.vertex_buffer, std::as_bytes(std::span{packed}));
    } else {
        upload_to_device_buffer(gpu_asset.vertex_buffer, std::as_bytes(std::span{model.vertices}));
    }
    if (use_meshlets) {
        gpu_asset.meshlet_buffer.create(*context_, meshlet_bytes,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "model meshlet topology");
        upload_to_device_buffer(gpu_asset.meshlet_buffer, std::as_bytes(std::span(prepared.meshlets.words)));
        const auto address = [&](const GpuBuffer& buffer) {
            const VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buffer.handle()};
            return vkGetBufferDeviceAddress(context_->device(), &info);
        };
        gpu_asset.vertex_address = address(gpu_asset.vertex_buffer);
        gpu_asset.meshlet_address = address(gpu_asset.meshlet_buffer);
        gpu_asset.meshlet_terrain = prepared.meshlets.terrain;
    }
    gpu_asset.vertex_count = static_cast<std::uint32_t>(model.vertices.size());
    if (model.is_skinned()) {
        gpu_asset.bounds.extent = glm::max(
            gpu_asset.bounds.extent * 1.5F,
            gpu_asset.bounds.extent + glm::vec3(0.65F));
        gpu_asset.skin_vertex_buffer.create(
            *context_,
            skin_bytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            0,
            "editor imported model skin vertex buffer");
        const auto base = std::as_bytes(std::span{model.skin_vertices});
        if (prepared.morphs.empty() && !contact_bytes) {
            upload_to_device_buffer(gpu_asset.skin_vertex_buffer, base);
        } else {
            std::vector<std::byte> combined(static_cast<std::size_t>(skin_bytes));
            std::memcpy(combined.data(), base.data(), base.size());
            if (contact_bytes)
                std::memcpy(combined.data()+base.size(),model.tressfx.contacts.data(),contact_bytes);
            if (!prepared.morphs.empty())
                std::memcpy(combined.data()+base.size()+contact_bytes,prepared.morphs.data(),prepared.morphs.size());
            upload_to_device_buffer(gpu_asset.skin_vertex_buffer, combined);
        }
        gpu_asset.skeleton = model.skeleton;
        gpu_asset.animation_refs = model.animation_refs;
        gpu_asset.animations = model.animations;
    }
    if (spot_indices.empty()) upload_to_device_buffer(gpu_asset.index_buffer,std::as_bytes(std::span{model.indices}));
    else {
        std::vector<std::uint32_t> combined(model.indices.begin(),model.indices.end());
        combined.insert(combined.end(),spot_indices.begin(),spot_indices.end());
        upload_to_device_buffer(gpu_asset.index_buffer,std::as_bytes(std::span{combined}));
    }
    if (fiber_bytes) {
        gpu_asset.fiber_index_buffer.create(*context_,fiber_bytes,
            VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,0,"TressFX guide strip indices");
        upload_to_device_buffer(gpu_asset.fiber_index_buffer,std::as_bytes(std::span(fiber_indices)));
    }

    const auto asset_index =
        static_cast<std::uint32_t>(editor_model_assets_.size());
    editor_model_assets_.push_back(std::move(gpu_asset));
    editor_model_asset_lookup_.emplace(
        editor_model_assets_[asset_index].relative_path, asset_index);
    editor_model_gpu_bytes_ += gpu_bytes + spot_bytes;
    if (use_meshlets) meshlet_gpu_bytes_ += meshlet_bytes;
    spom_material_count_ += spom_submeshes;
    return asset_index;
}

bool VulkanRenderer::prepare_editor_model(
    const std::filesystem::path& asset_root,
    const std::string_view relative_path,
    SceneTransform& recommended_transform,
    std::string& error) {
    error.clear();
    if (!authored_scene_enabled_ || context_ == nullptr) {
        error = "The authored-scene renderer is not initialized.";
        return false;
    }
    const auto index = find_or_load_editor_model(
        asset_root, relative_path, error);
    if (!index) {
        return false;
    }
    recommended_transform =
        editor_model_assets_[*index].recommended_transform;
    return true;
}

std::optional<SceneNodeId> VulkanRenderer::pick_editor_scene(
    const glm::vec3 ray_origin,
    const glm::vec3 ray_direction) const noexcept {
    const auto pick = pick_editor_instance(ray_origin, ray_direction);
    return pick.node ? std::optional{pick.node} : std::nullopt;
}

void VulkanRenderer::set_editor_selection(
    const SceneDocument& scene, const ScenePick active, const std::span<const SceneNodeId> others) {
    if (!editor_output_enabled_ || !authored_scene_enabled_) return;
    auto& selection = selection_;
    if (!selection.dirty && active.node == selection.active.node && active.placement == selection.active.placement &&
        std::ranges::equal(others, selection.others)) return;
    selection.dirty = false;
    selection.active = active;
    selection.others.assign(others.begin(), others.end());
    selection.visible = false;
    if (!scene.valid(active.node)) return;

    // Preorder propagates a folder or prefab selection even through collapsed rows.
    // Children selected separately keep their own outline and active status.
    auto& nodes = selection.node_tags;
    std::ranges::fill(nodes, 0U);
    for (const auto id : others)
        if (scene.valid(id)) nodes[id.index] = id.index + 1U;
    nodes[active.node.index] = (active.node.index + 1U) | 0x80000000U;
    scene.build_hierarchy_rows(selection.hierarchy, {}, SceneHierarchyScope::all);
    auto& tags = selection.instance_tags;
    tags.assign(scene_metadata_.size() + 1U, 0U);
    for (const auto& row : selection.hierarchy) {
        auto& tag = nodes[row.id.index];
        if (!tag && row.depth) {
            const auto parent = scene.parent(row.id);
            assert(parent && parent.index < nodes.size());
            tag = nodes[parent.index];
        }
        if (row.id == terrain_id_) tags[0] = tag;
    }
    // Entry zero belongs to the built-in heightfield. All other entries use
    // source indices, independent of camera culling, sorting and LOD fades.
    for (std::size_t i = 0; i < scene_metadata_.size(); ++i) {
        const auto& record = scene_metadata_[i];
        const auto id = record.selection_id();
        if (!scene.valid(id) || (id == active.node && active.placement && record.placement != active.placement))
            continue;
        tags[i + 1U] = nodes[id.index];
    }
    selection.visible = std::ranges::any_of(tags, [](auto tag) { return tag != 0U; });
    selection.batches_dirty = true;
    ++selection.revision;
}

bool VulkanRenderer::request_viewport_pick(const ViewportPick& pick) noexcept {
    if (pending_pick_ || !(editor_output_enabled_ || overlay_picking) || !authored_scene_enabled_ || !editor_scene_visible_ ||
        mode_ != RunMode::scene || !(pick.uv.x >= 0 && pick.uv.x <= 1 && pick.uv.y >= 0 && pick.uv.y <= 1))
        return false;
    pending_pick_ = pick;
    pending_pick_->result.reset();
    return true;
}

std::optional<ViewportPick> VulkanRenderer::take_viewport_pick() noexcept {
    return std::exchange(completed_pick_, std::nullopt);
}

ScenePick VulkanRenderer::pick_editor_instance(
    glm::vec3 ray_origin, glm::vec3 ray_direction, SceneNodeId restrict_to) const noexcept {
    const float length_squared = glm::dot(ray_direction, ray_direction);
    if (!std::isfinite(length_squared) || length_squared <= 0.0F ||
        scene_metadata_.size() != world_bounds_.size()) {
        return {};
    }
    const glm::vec3 direction = ray_direction / std::sqrt(length_squared);
    float nearest = std::numeric_limits<float>::infinity();
    ScenePick selected{};
    for (std::size_t index = 0U;
         index < scene_metadata_.size();
         ++index) {
        const auto& meta = scene_metadata_[index];
        if (!meta.selection_id() || (restrict_to && meta.selection_id() != restrict_to)) {
            continue;
        }
        const auto distance = ray_bounds_intersection(
            ray_origin, direction, world_bounds_[index]);
        if (distance && *distance < nearest) {
            nearest = *distance;
            selected = {meta.selection_id(), meta.placement};
        }
    }
    return selected;
}

std::optional<Bounds> VulkanRenderer::editor_node_bounds(
    const SceneNodeId id, PlacementId placement) const noexcept {
    if (!id || scene_metadata_.size() != world_bounds_.size()) {
        return std::nullopt;
    }
    glm::vec3 minimum(std::numeric_limits<float>::infinity());
    glm::vec3 maximum(-std::numeric_limits<float>::infinity());
    bool found = false;
    for (std::size_t index = 0U;
         index < scene_metadata_.size();
         ++index) {
        if (scene_metadata_[index].selection_id() != id ||
            (placement && scene_metadata_[index].placement != placement)) {
            continue;
        }
        minimum = glm::min(
            minimum,
            world_bounds_[index].center - world_bounds_[index].extent);
        maximum = glm::max(
            maximum,
            world_bounds_[index].center + world_bounds_[index].extent);
        found = true;
    }
    if (!found) {
        return std::nullopt;
    }
    return Bounds{
        .center = (minimum + maximum) * 0.5F,
        .extent = (maximum - minimum) * 0.5F,
    };
}

const CookedModelCollision* VulkanRenderer::editor_model_collision(
    const std::string_view relative_path) const noexcept {
    if (const auto index = find_editor_model_asset_index(relative_path);
        index.has_value()) {
        const EditorModelAsset& asset = editor_model_assets_[*index];
        return asset.ready ? &asset.collision : nullptr;
    }
    return nullptr;
}

bool VulkanRenderer::update_editor_scene(
    const SceneRenderView& view,
    const std::filesystem::path& asset_root,
    std::string& error) {
    return build_editor_scene(view, asset_root, error, true);
}

bool VulkanRenderer::build_editor_scene(const SceneRenderView& view, const std::filesystem::path& asset_root,
                                      std::string& error, bool include_impostors) {
    error.clear();
    if (!authored_scene_enabled_ ||
        (view.revision != 0U && view.revision == editor_scene_revision_)) {
        return true;
    }
    const auto active_skin = [](const PbrMaterial& material) {
        return material.model == MaterialModel::subsurface &&
            material.subsurface_profile == SubsurfaceProfile::skin && material.subsurface_strength > 0.0F;
    };
    if (view.inland_waters.size() > max_inland_waters) {
        error = "Scene exceeds the 64 visible local water bodies.";
        return false;
    }
    if (view.vegetation_overflow) {
        error = "Vegetation exceeds the scene budget of 1,000,000 visible candidates or 100,000 model instances.";
        return false;
    }
    if (view.local_lights_overflow ||
        view.local_lights.size() > maximum_local_lights) {
        error = "Scene exceeds the bounded 4096 local-light capacity.";
        return false;
    }
    if (view.effects.size() > max_scene_effects || (!view.effects.empty() && !fog_supported_)) {
        error = "VFX requires sampled scene depth and at most 256 visible emitters and projectors.";
        return false;
    }
    unsigned cpu_count = 0;
    for (const auto& effect : view.effects) {
        if (effect.kind != SceneNodeKind::particle_emitter) continue;
        if (!valid_particle_emitter(effect.settings)) {
            error = "Invalid particle emitter settings.";
            return false;
        }
        if (effect.settings.cpu_simulation) {
            const auto count = static_cast<unsigned>(effect.settings.particles);
            if (count > max_cpu_particles - cpu_count) {
                error = "CPU particle capacity exceeded.";
                return false;
            }
            cpu_count += count;
        }
    }
    const std::size_t ground_count =
        view.has_ground ? 1U : 0U;
    if (view.cubes.size() >
        scene_draw_capacity_ - ground_count) {
        error =
            "Editor scene exceeds the bounded GPU instance capacity.";
        return false;
    }
    editor_scene_instances_.clear();
    model_occluders_.clear();
    clear_sky_occluders();
    skinned_bounds_draws_.clear();
    skinned_source_ranges_.clear();
    editor_model_draws_.clear();
    has_local_aa_draws_ = false;
    foliage_card_instances_ = 0;
    transparent_model_draw_indices_.clear();
    point_partition_valid_ = false;
    shadow_model_draw_order_.clear();
    opaque_model_draw_order_.clear();
    spom_opaque_model_draw_order_.clear();
    masked_model_draw_order_.clear();
    gpu_grass_instances_ = 0;
    total_model_instances_ = 0U;
    has_grass_waves_ = false;
    scene_wind_ = {};
    alpha_masked_model_instances_ = 0U;
    selection_.dirty = true;
    selection_.visible = false;
    ++pick_generation_;
    scene_metadata_.clear();
    local_lights_.clear();
    gi_local_dirty_ = true;
    runtime_light_count_ = 0;
    runtime_shadow_count_ = 0;
    runtime_emission_ = 0.F;
    (void)set_surface_data({});
    point_shadow_valid_.fill(false);
    local_light_bindings_.clear();
    has_shadow_spots_ = false;
    for (const ScenePunctualLight& light : view.local_lights) {
        has_shadow_spots_ |= light.gpu.direction_type.w > .5F;
        if (light.id) local_light_bindings_.push_back({light.id, local_lights_.size()});
        local_lights_.push_back(light.gpu);
    }
    std::ranges::sort(local_light_bindings_, {}, [](const LocalLightBinding& b) { return b.id.index; });
    ++local_light_revision_;
    if (local_light_revision_ == 0U) {
        ++local_light_revision_;
    }
    if (view.has_ground) {
        editor_scene_instances_.push_back(view.ground);
        scene_metadata_.push_back({view.ground_id, Bounds{{0, 0, 0}, {1, 0, 1}}, false});
    }
    editor_scene_instances_.insert(
        editor_scene_instances_.end(),
        view.cubes.begin(),
        view.cubes.end());
    for (std::size_t i = 0; i < view.cubes.size(); ++i) {
        scene_metadata_.push_back({i < view.cube_ids.size() ? view.cube_ids[i] : SceneNodeId{},
                                   Bounds{{0, 0, 0}, {1, 1, 1}}, true});
    }

    bool complete = true;
    const bool project_surface = !surface_shader_directory_.empty();
    editor_model_sort_scratch_.clear();
    editor_model_sort_scratch_.reserve(view.models.size());
    for (std::uint32_t index = 0U;
         index < view.models.size();
         ++index) {
        editor_model_sort_scratch_.push_back(index);
    }
    std::sort(
        editor_model_sort_scratch_.begin(),
        editor_model_sort_scratch_.end(),
        [&view](
            const std::uint32_t lhs,
            const std::uint32_t rhs) {
            const auto& a = view.models[lhs];
            const auto& b = view.models[rhs];
            return a.asset_path == b.asset_path ? a.detail_aa < b.detail_aa : a.asset_path < b.asset_path;
        });

    // Material descriptors and textures form one residency group.
    // Rebuild that group only at a scene boundary when previous assets can be reclaimed.
    if ((texture_budget_pressure_ || editor_texture_gpu_bytes_ >= texture_budget_ - texture_budget_ / 4) &&
        std::ranges::any_of(editor_model_assets_, [&](const auto& asset) {
            return !std::ranges::binary_search(editor_model_sort_scratch_, std::string_view(asset.relative_path), {},
                [&](std::uint32_t index) { return view.models[index].asset_path; });
        })) {
        texture_evictions_ += editor_texture_assets_.size();
        reset_editor_asset_cache();
        return build_editor_scene(view, asset_root, error, include_impostors);
    }
    std::unordered_map<std::string, std::string> batch_load_errors;
    if (!async_assets_ && !editor_model_sort_scratch_.empty()) {
        std::vector<std::string> missing_paths;
        std::string_view prev_path;
        for (const std::uint32_t model_idx : editor_model_sort_scratch_) {
            const std::string_view path = view.models[model_idx].asset_path;
            if (path.empty() || path == prev_path) {
                continue;
            }
            prev_path = path;
            if (!find_editor_model_asset_index(path).has_value()) {
                missing_paths.emplace_back(path);
            }
        }
        if (missing_paths.size() >= 2U) {
            preload_editor_models_batch(asset_root, missing_paths, batch_load_errors);
        }
    }

    std::size_t group_begin = 0U;
    while (group_begin < editor_model_sort_scratch_.size()) {
        std::size_t group_end = group_begin + 1U;
        const std::string_view asset_path =
            view.models[
                editor_model_sort_scratch_[group_begin]].asset_path;
        const auto detail_aa = view.models[editor_model_sort_scratch_[group_begin]].detail_aa;
        while (group_end < editor_model_sort_scratch_.size() &&
               view.models[editor_model_sort_scratch_[group_end]].detail_aa == detail_aa &&
               view.models[
                   editor_model_sort_scratch_[group_end]].asset_path ==
                       asset_path) {
            ++group_end;
        }

        std::string load_error;
        std::optional<std::uint32_t> asset_index;
        bool batch_failed = false;
        if (!batch_load_errors.empty()) {
            if (const auto err_it = batch_load_errors.find(std::string(asset_path));
                err_it != batch_load_errors.end()) {
                load_error = err_it->second;
                batch_failed = true;
            }
        }
        if (!batch_failed) {
            asset_index = find_or_load_editor_model(
                asset_root, asset_path, load_error);
        }
        if (!asset_index) {
            if (error.empty()) {
                error = std::move(load_error);
            }
            complete = false;
            group_begin = group_end;
            continue;
        }
        auto& asset = editor_model_assets_[*asset_index];
        const std::size_t instance_count =
            group_end - group_begin;
        // All variants share one optional visibility record per instance. Missing variants
        // leave the source anchor zero, so neither CPU nor GPU can suppress the real mesh.
        auto requested = include_impostors ? visibility_settings_.impostor_type : ImpostorType::off;
        if (requested == ImpostorType::per_model) {
            requested = model_impostor(view.model_impostors, asset_path).value_or(asset.preferred_impostor);
        }
        asset.active_card = is_card(requested);
        glm::vec4 anchor{};
        float diameter_scale = 1.F;
        std::size_t parts = 0;
        for (const auto& part : asset.submeshes) {
            if (part.impostor_type == ImpostorType::off) ++parts;
            else if (part.impostor_type == requested) {
                anchor = glm::vec4(glm::vec3(part.impostor_sphere),-part.impostor_sphere.w);
                diameter_scale = part.impostor_diameter_scale;
                ++parts;
            }
        }
        if (parts && instance_count > (scene_draw_capacity_ - editor_scene_instances_.size()) / parts) {
            // Rebuild without optional shell records before dropping any authored model.
            if (include_impostors) return build_editor_scene(view, asset_root, error, false);
            if (error.empty()) {
                error =
                    "Imported model submeshes exceed the bounded "
                    "editor draw-instance capacity.";
            }
            complete = false;
            group_begin = group_end;
            continue;
        }

        if (!asset.occlusion_boxes.empty() && !asset.submeshes.empty()) {
            for (std::uint32_t i = 0; i < instance_count; ++i)
                model_occluders_.push_back({*asset_index, static_cast<std::uint32_t>(editor_scene_instances_.size()) + i});
        }
        if (asset.wind.canopy > 0.F || asset.wind.grass > 0.F) {
            float scale = 0.F;
            for (auto i = group_begin; i < group_end; ++i) {
                const auto& model = view.models[editor_model_sort_scratch_[i]];
                scale = std::max(scale, lod_transform_scale(model.model_row_0, model.model_row_1, model.model_row_2));
            }
            scene_wind_.canopy = std::max(scene_wind_.canopy, scale * asset.wind.canopy);
            scene_wind_.grass = std::max(scene_wind_.grass, scale * asset.wind.grass);
            scene_wind_.grass_velocity = std::max(scene_wind_.grass_velocity, scale * asset.wind.grass_velocity);
        }
        for (auto& submesh : asset.submeshes) {
            if (submesh.impostor_type == ImpostorType::off) {
                submesh.impostor_sphere = anchor;
                submesh.impostor_diameter_scale = diameter_scale;
            } else if (submesh.impostor_type != requested) continue;
            const bool local_aa = detail_aa == ObjectAntiAliasing::coverage ||
                (detail_aa == ObjectAntiAliasing::asset &&
                 (asset.detail_aa || (submesh.coverage & material_coverage_detail_aa_bit) != 0U));
            auto draw_coverage = local_aa ? submesh.coverage | material_coverage_detail_aa_bit
                                                : submesh.coverage & ~material_coverage_detail_aa_bit;
            if (submesh.impostor_sphere.w >= 0.F && submesh.material.subsurface_profile == SubsurfaceProfile::foliage &&
                submesh.material.model != MaterialModel::gpu_grass && submesh.material.model != MaterialModel::strand_hair &&
                (draw_coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask)) == material_coverage_alpha_mask_bit) {
                draw_coverage |= foliage_card_bit;
                foliage_card_instances_ += static_cast<std::uint32_t>(instance_count);
            }
            // Every instance in this draw receives this same material snapshot below.
            constexpr std::uint32_t generic_surface_bits =
                material_landscape_detail_bit | material_tidal_sand_bit | material_impostor_lighting_bit;
            auto opaque_surface = OpaqueSurface::generic;
            if ((draw_coverage & generic_surface_bits) == 0U) {
                if (submesh.material.model == MaterialModel::standard) {
                    opaque_surface = OpaqueSurface::standard;
                } else if (submesh.material.model == MaterialModel::subsurface &&
                           submesh.material.subsurface_profile == SubsurfaceProfile::foliage) {
                    opaque_surface = OpaqueSurface::foliage;
                } else if (active_skin(submesh.material)) {
                    opaque_surface = OpaqueSurface::skin;
                }
            }
            has_local_aa_draws_ |= local_aa;
            has_grass_waves_ |= (draw_coverage & material_grass_wind_bit) != 0;
            if (submesh.material.model == MaterialModel::gpu_grass)
                gpu_grass_instances_ += static_cast<std::uint32_t>(instance_count);
            const std::uint32_t first_instance =
                static_cast<std::uint32_t>(
                    editor_scene_instances_.size());
            for (std::size_t model_index = group_begin;
                 model_index < group_end;
                ++model_index) {
                const SceneModelInstance& model =
                    view.models[
                        editor_model_sort_scratch_[model_index]];
                editor_scene_instances_.push_back(SceneGpuInstance{
                    .model_row_0 = model.model_row_0,
                    .model_row_1 = model.model_row_1,
                    .model_row_2 = model.model_row_2,
                    .material = submesh.material,
                });
                const auto bounds = !asset.is_skinned() && submesh.geometry_bounds
                    ? *submesh.geometry_bounds : asset.bounds;
                scene_metadata_.push_back({model.id, bounds, false, model.layer_id, model.placement,
                    model.lod.valid() ? model.lod : ObjectLod{}});
            }
            const bool is_transparent_or_hair =
                (submesh.coverage & material_coverage_transparent_mask) != 0U ||
                submesh.material.model == MaterialModel::strand_hair;
            const bool per_instance_transparent =
                (submesh.coverage & material_coverage_transparent_mask) != 0U &&
                editor_model_draws_.size() + instance_count + 2U <= max_shadow_draw_groups;
            if (asset.is_skinned() || per_instance_transparent) {
                for (std::size_t local_idx = 0U; local_idx < instance_count; ++local_idx) {
                    const SceneModelInstance& model =
                        view.models[editor_model_sort_scratch_[group_begin + local_idx]];
                    std::int32_t slot_vertex_offset = 0;
                    bool uses_skinned = false;
                    if (asset.is_skinned()) {
                        for (const SkinnedNodeSlot& slot : skinned_node_slots_) {
                            if (slot.node_id == model.id && slot.asset_index == *asset_index) {
                                slot_vertex_offset = static_cast<std::int32_t>(slot.vertex_offset);
                                uses_skinned = true;
                                break;
                            }
                        }
                    }
                    if (is_transparent_or_hair) {
                        transparent_model_draw_indices_.push_back(
                            static_cast<std::uint32_t>(editor_model_draws_.size()));
                    }
                    editor_model_draws_.push_back(EditorModelDraw{
                        .coverage = draw_coverage,
                        .material_descriptor_set = submesh.material_descriptor_set,
                        .tessellation = submesh.tessellation,
                        .spom_uv_bounds = submesh.spom_uv_bounds,
                        .asset_index = *asset_index,
                        .first_index = submesh.first_index,
                        .index_count = submesh.index_count,
                        .first_instance = first_instance + static_cast<std::uint32_t>(local_idx),
                        .instance_count = 1U,
                        .submesh_index =
                            static_cast<std::uint32_t>(&submesh - asset.submeshes.data()),
                        .node_id = model.id,
                        .vertex_offset = slot_vertex_offset,
                        .uses_skinned_pool = uses_skinned,
                        .opaque_surface = opaque_surface,
                    });
                }
            } else {
                if (is_transparent_or_hair) {
                    transparent_model_draw_indices_.push_back(
                        static_cast<std::uint32_t>(editor_model_draws_.size()));
                }
                editor_model_draws_.push_back(EditorModelDraw{
                    .coverage = draw_coverage,
                    .material_descriptor_set = submesh.material_descriptor_set,
                    .tessellation = submesh.tessellation,
                    .spom_uv_bounds = submesh.spom_uv_bounds,
                    .asset_index = *asset_index,
                    .first_index = submesh.first_index,
                    .index_count = submesh.index_count,
                    .first_instance = first_instance,
                    .instance_count = static_cast<std::uint32_t>(instance_count),
                    .submesh_index = static_cast<std::uint32_t>(&submesh - asset.submeshes.data()),
                    .opaque_surface = opaque_surface,
                });
            }
        }
        group_begin = group_end;
    }
    editor_model_sort_scratch_.clear();

    editor_ground_count_ =
        static_cast<std::uint32_t>(ground_count);
    editor_cube_count_ =
        static_cast<std::uint32_t>(view.cubes.size());
    if (project_surface && !snow_mesher_.pipeline.get()) {
        const auto shader=load_shader("snow_grid.comp.spv");
        if(std::filesystem::is_regular_file(surface_shader_directory_/snow_work_shader)) {
            const auto work=load_shader(snow_work_shader);
            snow_mesher_.init(*context_,pipeline_cache_,shader.get(),work.get());
        } else snow_mesher_.init(*context_,pipeline_cache_,shader.get());
    }
    snow_surface_.configure(view.snow_surface,project_surface,snow_mesher_.program.get()!=VK_NULL_HANDLE);
    if (snow_surface_.enabled() || project_surface) {
        if (!snow_indices_) {
            auto indices = heightfield_strip_indices<SnowSurface::columns, SnowSurface::rows>();
            const auto tile = heightfield_strip_indices<SnowTile::width, SnowTile::width>();
            indices.insert(indices.end(),tile.begin(),tile.end());
            const auto wide = heightfield_strip_indices<WideSnowGrid::width, WideSnowGrid::width>();
            indices.insert(indices.end(),wide.begin(),wide.end());
            const auto patch = heightfield_strip_indices<SnowPatch::side, SnowPatch::side>();
            indices.reserve(indices.size()+std::size_t{SnowSurface::patch_stride}*SnowPatch::fixed_limit);
            for (unsigned i=0; i<SnowPatch::fixed_limit; ++i) {
                for (auto ix : patch) indices.push_back(ix==UINT32_MAX ? ix : ix+i*SnowPatch::count);
                indices.push_back(UINT32_MAX);
            }
            GpuBuffer buffer;
            buffer.create(*context_, indices.size()*sizeof(std::uint32_t),
                VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "Snow surface strips");
            upload_to_device_buffer(buffer, std::as_bytes(std::span{indices}));
            snow_indices_ = std::move(buffer);
        }
        for (auto& frame : frames_) {
            if (project_surface && !frame.snow_order) frame.snow_order.create(*context_,
                std::size_t{SnowTopology::index_limit} * sizeof(std::uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_HOST, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                VMA_ALLOCATION_CREATE_MAPPED_BIT, "Project snow strips");
            if (!frame.snow_vertices) frame.snow_vertices.create(*context_, SnowSurface::vertex_capacity * sizeof(TerrainVertex),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, "Deformed snow surface");
        }
    }
    editor_terrain_visible_ = view.terrain_visible;
    terrain_id_ = view.terrain_id;
    editor_sky_visible_ = view.sky_visible;
    editor_sun_visible_ = view.sun_visible;
    if (cpu_count) {
        for (auto& buffer : cpu_particle_buffers_) {
            if (!buffer) buffer.create(*context_, max_cpu_particles * sizeof(glm::vec4), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_HOST, VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                VMA_ALLOCATION_CREATE_MAPPED_BIT, "CPU particle instances");
        }
    }
    cpu_particles_.resize(cpu_count);
    particle_seeds_.clear();
    particle_seeds_.reserve(cpu_count);
    scene_effects_.clear();
    for (const auto& effect : view.effects) {
        if (effect.kind == SceneNodeKind::projected_decal && std::abs(glm::determinant(effect.transform)) < 1e-9F) continue;
        if (effect.kind == SceneNodeKind::particle_emitter && effect.settings.cpu_simulation) {
            for (int i = 0; i < effect.settings.particles; ++i)
                particle_seeds_.push_back(particle_seed(static_cast<unsigned>(i), effect.settings));
        }
        scene_effects_.push_back({effect, effect.kind == SceneNodeKind::projected_decal
            ? glm::inverse(effect.transform) : glm::mat4(1.0F)});
    }
    scene_diagnostic_hud_ = view.diagnostic_hud;
    editor_ocean_visible_ = view.ocean_visible;
    if (ocean_bathymetry_ != view.ocean_bathymetry) {
        ocean_bathymetry_ = view.ocean_bathymetry;
        for (auto& frame : frames_) frame.ocean_bathymetry_dirty = true;
    }
    editor_ocean_height_ = view.ocean_height;
    editor_ocean_ = view.ocean;
    inland_water_count_ = static_cast<std::uint32_t>(view.inland_waters.size());
    std::ranges::copy(view.inland_waters, inland_waters_.begin());
    if (!context_->independent_blend_enabled())
        for (auto& b : std::span{inland_waters_}.first(inland_water_count_)) b.optics.x = 0;

    authored_scene_object_count_ =
        static_cast<std::uint32_t>(
            ground_count + view.cubes.size() + view.models.size()) +
        static_cast<std::uint32_t>(view.terrain_visible) + static_cast<std::uint32_t>(snow_surface_.drawable()) +
        static_cast<std::uint32_t>(view.ocean_visible) + inland_water_count_;
    authored_scene_triangle_count_ =
        static_cast<std::uint64_t>(ground_count) *
            plane_triangle_count +
        static_cast<std::uint64_t>(view.cubes.size()) *
            cube_triangle_count +
        (view.terrain_visible ? terrain_triangle_count : 0U) + (snow_surface_.drawable() ? snow_surface_.triangle_count() : 0U) +
        (view.sky_visible ? sky_triangle_count : 0U) +
        (view.ocean_visible ? 1U : 0U) + inland_water_count_ * (inland_grid_vertices / 3);
    for (const EditorModelDraw& draw : editor_model_draws_) {
        authored_scene_triangle_count_ +=
            static_cast<std::uint64_t>(draw.index_count / 3U) *
            draw.instance_count;
        total_model_instances_ += draw.instance_count;
        if ((draw.coverage & material_coverage_alpha_mask_bit) != 0U) {
            alpha_masked_model_instances_ += draw.instance_count;
        }
    }
    impostor_atlas_bytes_ = 0;
    for (const auto& texture : editor_texture_assets_)
        if (texture.impostor) impostor_atlas_bytes_ += texture.gpu_bytes;
    scene_impostors_fit_ = include_impostors;
    editor_scene_revision_ = view.revision;
    prev_committed_runtime_revision_ = 0U;
    runtime_transforms_.begin_snapshot();
    bool has_skin_receiver = false;
    for (std::size_t i = 0; i < scene_metadata_.size(); ++i) {
        const auto &instance = editor_scene_instances_[i];
        has_skin_receiver = has_skin_receiver || active_skin(instance.material);
        static_cast<void>(runtime_transforms_.set(
            scene_metadata_[i].id,
            {instance.model_row_0, instance.model_row_1, instance.model_row_2}));
    }
    instance_lods_.assign(scene_metadata_.size(), 0);
    if (has_skin_receiver && !model_occluders_.empty()) build_sky_occluders();
    instance_lod_fades_.assign(scene_metadata_.size(), {});
    reset_lod_fades_ = true;
    instance_visibility_.resize(scene_metadata_.size());
    world_bounds_.resize(scene_metadata_.size());
    hierarchy_rebuild_required_ = true;
    for (std::size_t index = 0U;
         index < scene_metadata_.size();
         ++index) {
        const SceneGpuInstance& instance = editor_scene_instances_[index];
        world_bounds_[index] = transform_bounds(
            scene_metadata_[index].local_bounds,
            instance.model_row_0,
            instance.model_row_1,
            instance.model_row_2);
    }
    packet_document_revision_ = 0;
    shadow_dirty_ = true;
    static_shadow_valid_ = static_shadow_seen_ = static_shadow_clean_live_mask_ = 0;
    moving_shadow_casters_ = false;
    // Authored snapshots may add/remove geometry or change materials. Only
    // the runtime transform API can preserve temporal history across updates.
    invalidate_temporal_history();
    exposure_reset_pending_ = true;
    for (std::uint32_t i = 0; i < editor_model_draws_.size(); ++i) {
        auto& draw = editor_model_draws_[i];
        const auto& asset = editor_model_assets_[draw.asset_index];
        const auto& mesh = asset.submeshes[draw.submesh_index];
        // Tree trunks and cutouts share a canopy profile, independent of the
        // grass material flag. Their shadow vertices follow the wind as well.
        draw.static_caster = !asset.is_skinned() && asset.wind.canopy == 0.F &&
            !(draw.coverage & (material_coverage_transparent_mask | material_grass_wind_bit)) &&
            mesh.material.model != MaterialModel::gpu_grass && mesh.material.model != MaterialModel::strand_hair;
        if (!asset.is_skinned()) continue;
        skinned_bounds_draws_.push_back(i);
        if (!skinned_source_ranges_.empty() &&
            skinned_source_ranges_.back().first + skinned_source_ranges_.back().second == draw.first_instance) {
            skinned_source_ranges_.back().second += draw.instance_count;
        } else {
            skinned_source_ranges_.emplace_back(draw.first_instance, draw.instance_count);
        }
    }
    rebuild_editor_model_draw_orders();
    build_gpu_visibility_scene(plane_index_count, plane_first_index, plane_vertex_offset,
                               cube_index_count);
    return complete;
}

void VulkanRenderer::rebuild_editor_model_draw_orders() {
    point_partition_valid_ = false;
    ++caster_revision_;
    moving_point_draws_.reserve(editor_model_draws_.size());
    point_casters_.reserve(editor_scene_instances_.size());
    point_candidates_.reserve(editor_scene_instances_.size());
    point_shadow_valid_.fill(false);
    point_partition_valid_ = false;
    shadow_model_draw_order_.clear();
    opaque_model_draw_order_.clear();
    spom_opaque_model_draw_order_.clear();
    masked_model_draw_order_.clear();
    for (std::uint32_t i = 0U; i < editor_model_draws_.size(); ++i) {
        const auto& draw = editor_model_draws_[i];
        if ((draw.coverage & material_coverage_transparent_mask) != 0U) {
            continue;
        }
        const auto& mesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        if (mesh.impostor_sphere.w >= 0.F || is_card(mesh.impostor_type)) {
            shadow_model_draw_order_.push_back(i);
        }
        const bool is_strand_hair = mesh.material.model == MaterialModel::strand_hair;
        const bool is_masked = (draw.coverage & material_coverage_alpha_mask_bit) != 0U || is_strand_hair;
        if (is_masked) {
            masked_model_draw_order_.push_back(i);
        } else if (draw.tessellation.enabled()) {
            spom_opaque_model_draw_order_.push_back(i);
        } else {
            opaque_model_draw_order_.push_back(i);
        }
    }
    const auto sort_key_order = [this](const std::uint32_t left_index,
                                       const std::uint32_t right_index) noexcept {
        const EditorModelDraw& left = editor_model_draws_[left_index];
        const EditorModelDraw& right = editor_model_draws_[right_index];
        if (left.uses_skinned_pool != right.uses_skinned_pool) return !left.uses_skinned_pool;
        const bool left_two_sided = (left.coverage & material_coverage_two_sided_bit) != 0U;
        const bool right_two_sided = (right.coverage & material_coverage_two_sided_bit) != 0U;
        if (left_two_sided != right_two_sided) return !left_two_sided;
        if (left.opaque_surface != right.opaque_surface) {
            return static_cast<std::uint8_t>(left.opaque_surface) <
                   static_cast<std::uint8_t>(right.opaque_surface);
        }
        if (left.asset_index != right.asset_index) return left.asset_index < right.asset_index;
        if (left.material_descriptor_set != right.material_descriptor_set) {
            return left.material_descriptor_set < right.material_descriptor_set;
        }
        if (left.submesh_index != right.submesh_index) return left.submesh_index < right.submesh_index;
        return left_index < right_index;
    };
    // Even a rigid batch can be promoted on its first runtime transform.
    for (auto& draws : dynamic_shadow_cascade_draws_) draws.reserve(shadow_model_draw_order_.size());
    std::sort(shadow_model_draw_order_.begin(), shadow_model_draw_order_.end(),
        [this](const std::uint32_t left_index, const std::uint32_t right_index) noexcept {
            const EditorModelDraw& left = editor_model_draws_[left_index];
            const EditorModelDraw& right = editor_model_draws_[right_index];
            const bool left_masked = (left.coverage & material_coverage_alpha_mask_bit) != 0U;
            const bool right_masked = (right.coverage & material_coverage_alpha_mask_bit) != 0U;
            if (left_masked != right_masked) return !left_masked;
            const bool left_spom = left.tessellation.enabled();
            const bool right_spom = right.tessellation.enabled();
            if (left_spom != right_spom) return !left_spom;
            const bool left_two_sided = (left.coverage & material_coverage_two_sided_bit) != 0U;
            const bool right_two_sided = (right.coverage & material_coverage_two_sided_bit) != 0U;
            if (left_two_sided != right_two_sided) return !left_two_sided;
            if (left.uses_skinned_pool != right.uses_skinned_pool) return !left.uses_skinned_pool;
            if (left.asset_index != right.asset_index) return left.asset_index < right.asset_index;
            if (left.material_descriptor_set != right.material_descriptor_set) {
                return left.material_descriptor_set < right.material_descriptor_set;
            }
            return left_index < right_index;
        });
    std::sort(opaque_model_draw_order_.begin(), opaque_model_draw_order_.end(), sort_key_order);
    std::sort(spom_opaque_model_draw_order_.begin(), spom_opaque_model_draw_order_.end(), sort_key_order);
    std::sort(masked_model_draw_order_.begin(), masked_model_draw_order_.end(), sort_key_order);
}

bool VulkanRenderer::apply_editor_material(
    const std::string_view material_relative_path,
    PbrMaterial material,
    const MaterialTessellation tessellation,
    const std::optional<std::uint32_t> coverage) noexcept {
    if (!authored_scene_enabled_ ||
        material_relative_path.empty()) {
        return false;
    }
    material = sanitize_pbr_material(material);
    // Changing geometry families requires revalidating/reloading the cooked mesh.
    // Reject before editing anything, including assets sharing this material.
    for (const auto& asset : editor_model_assets_) {
        for (const auto& submesh : asset.submeshes) {
            if (submesh.material_relative_path == material_relative_path &&
                (submesh.coverage & (material_tidal_sand_bit | material_tidal_swash_bit | material_stream_water_bit))) {
                const auto mode = coverage.value_or(submesh.coverage) &
                    (material_coverage_transparent_mask | material_coverage_alpha_mask_bit);
                const auto expected = (submesh.coverage & (material_tidal_swash_bit | material_stream_water_bit)) ? material_coverage_alpha_blend_bit : 0U;
                if (material.model != MaterialModel::standard || tessellation.enabled() || mode != expected) return false;
            }
            if (submesh.material_relative_path == material_relative_path &&
                (submesh.coverage & material_landscape_detail_bit) &&
                (material.model != MaterialModel::standard || tessellation.enabled() ||
                 (coverage.value_or(0U) & (material_coverage_transparent_mask | material_coverage_alpha_mask_bit))))
                return false;
            if (submesh.material_relative_path == material_relative_path &&
                ((submesh.material.model == MaterialModel::gpu_grass) !=
                     (material.model == MaterialModel::gpu_grass) ||
                 (material.model == MaterialModel::gpu_grass &&
                  (tessellation.enabled_flag != 0U ||
                   (coverage.has_value() &&
                    (*coverage & (material_coverage_alpha_mask_bit |
                                  material_coverage_transparent_mask)) != 0U)))))
                return false;
        }
    }
    bool updated = false;
    for (EditorModelAsset& asset : editor_model_assets_) {
        float maximum_growth = 0.0F;
        for (EditorModelSubmesh& submesh : asset.submeshes) {
            if (submesh.material_relative_path ==
                material_relative_path) {
                const auto displacement_bound = [](const MaterialTessellation& value) {
                    return value.enabled()
                        ? value.displacement_scale *
                            std::max(
                                value.displacement_center,
                                1.0F - value.displacement_center)
                        : 0.0F;
                };
                const bool was_active =
                    submesh.tessellation.enabled();
                const bool is_active = tessellation.enabled();
                if (was_active != is_active) {
                    if (is_active) {
                        ++spom_material_count_;
                    } else if (spom_material_count_ > 0U) {
                        --spom_material_count_;
                    }
                }
                maximum_growth = std::max(
                    maximum_growth,
                    displacement_bound(tessellation) -
                        displacement_bound(submesh.tessellation));
                if (tessellation.enabled()) {
                    submesh.geometry_bounds.reset();
                    submesh.weather_cells = ~std::uint64_t{};
                    submesh.joint_bounds.clear();
                }
                if (!asset.occlusion_boxes.empty() && (tessellation.enabled() ||
                    (coverage.value_or(submesh.coverage) & (material_coverage_transparent_mask | material_coverage_alpha_mask_bit)))) {
                    asset.occlusion_boxes.clear();
                    sky_occluders_dirty_ = true;
                }
                if (gi_provisioned_ && (submesh.material.base_color != material.base_color ||
                                        submesh.material.metallic != material.metallic)) gi_scene_revision_ = 0U;
                submesh.material = material;
                submesh.tessellation = tessellation;
                point_shadow_valid_.fill(false);
                static_shadow_valid_ = static_shadow_clean_live_mask_ = 0;
                shadow_dirty_ = true;
                const auto updated_coverage = coverage.value_or(submesh.coverage) |
                    (submesh.coverage & (material_landscape_detail_bit | material_tidal_sand_bit | material_tidal_swash_bit |
                                         material_stream_water_bit | material_stream_bank_probes_bit | material_grass_wind_bit));
                if (submesh.coverage != updated_coverage) {
                    const std::uint32_t diff = submesh.coverage ^ updated_coverage;
                    const bool gi_coverage_changed = (diff & (material_coverage_transparent_mask |
                        material_coverage_alpha_mask_bit | 0xffff0000U)) != 0U;
                    submesh.coverage = updated_coverage;
                    shadow_dirty_ = true;
                    if (gi_coverage_changed) {
                        gi_scene_revision_ = 0U;
                    }
                }
                updated = true;
            }
        }
        if (maximum_growth > 0.0F) {
            asset.bounds.extent += glm::vec3(maximum_growth);
        }
    }
    return updated;
}

void VulkanRenderer::invalidate_editor_scene() noexcept {
    editor_scene_revision_ = 0U;
    total_model_instances_ = 0U;
    alpha_masked_model_instances_ = 0U;
    runtime_transforms_.reset();
    prev_committed_runtime_revision_ = 0U;
    invalidate_temporal_history();
    exposure_reset_pending_ = true;
    shadow_dirty_ = true;
    for (FrameContext& frame : frames_) {
        frame.scene_revision = 0U;
        frame.scene_ground_count = 0U;
        frame.scene_cube_count = 0U;
    }
}

bool VulkanRenderer::cluster_lod_supported() const noexcept {
#if NANE_EDITOR_ENABLED
    if (!authored_scene_enabled_ || !gpu_visibility_available() || !context_->indirect_count() ||
        visibility_settings_.backend == VisibilitySettings::Backend::cpu) return false;
    const auto& limits = context_->properties().limits;
    return limits.maxPerStageDescriptorStorageBuffers >= 9 && limits.maxDescriptorSetStorageBuffers >= 9 &&
           limits.maxComputeWorkGroupCount[0] >= (scene_draw_capacity_ + 63U) / 64U;
#else
    return false;
#endif
}

bool VulkanRenderer::set_cluster_lod(bool enabled) {
    if (enabled == cluster_lod_enabled_) return true;
    if (enabled && !cluster_lod_supported()) return false;
    cluster_lod_enabled_ = enabled;
    // The two modes use different index ranges. Retire all in-flight draws and
    // pending geometry uploads before repopulating the current scene from its assets.
    reset_editor_asset_cache(true);
    return true;
}

void VulkanRenderer::reset_editor_asset_cache([[maybe_unused]] bool keep_textures) {
#if NANE_EDITOR_ENABLED
    if (!authored_scene_enabled_ || context_ == nullptr ||
        context_->device() == VK_NULL_HANDLE) {
        return;
    }
    const VkResult idle = vkDeviceWaitIdle(context_->device());
    if (idle != VK_SUCCESS) {
        fatal(
            "Renderer failed while waiting to reset the editor asset cache: " +
            std::to_string(static_cast<int>(idle)));
    }
    if (async_assets_) {
        asset_preparation_.stop();
        asset_upload_.stop();
    }
    asset_requests_.clear();
    asset_requests_pending_ = 0U;
    uploading_model_.reset();
    uploading_request_.reset();
    clear_skinned_model_poses();
    destroy_skinning_resources();
    skinned_pool_vertex_cursor_ = 0U;
    skinning_pool_parity_ = 0U;
    model_occluders_.clear();
    clear_sky_occluders();
    skinned_bounds_draws_.clear();
    skinned_source_ranges_.clear();
    editor_model_draws_.clear();
    has_local_aa_draws_ = false;
    foliage_card_instances_ = 0;
    transparent_model_draw_indices_.clear();
    point_partition_valid_ = false;
    shadow_model_draw_order_.clear();
    opaque_model_draw_order_.clear();
    spom_opaque_model_draw_order_.clear();
    masked_model_draw_order_.clear();
    for (auto& cascade_draws : dynamic_shadow_cascade_draws_) {
        cascade_draws.clear();
    }
    visible_model_draws_.clear();
    editor_scene_instances_.clear();
    selection_.dirty = true;
    selection_.visible = false;
    ++pick_generation_;
    editor_model_assets_.clear();
    editor_model_asset_lookup_.clear();
    prev_committed_runtime_revision_ = 0U;
    editor_model_gpu_bytes_ = meshlet_gpu_bytes_ = 0U;
    if (!keep_textures) {
        editor_texture_assets_.clear();
        editor_texture_asset_lookup_.clear();
        editor_texture_gpu_bytes_ = 0U;
        texture_budget_pressure_ = false;
    }
    editor_material_descriptor_count_ = 0U;
    spom_material_count_ = 0U;
    if (editor_material_descriptor_pool_ != VK_NULL_HANDLE) {
        VK_CHECK(vkResetDescriptorPool(
            context_->device(),
            editor_material_descriptor_pool_,
            0U));
    }
    destroy_gpu_visibility();
    visibility_sources_.clear();
    visibility_groups_.clear();
    visibility_commands_.clear();
    record_copies_.clear();
    node_record_next_.clear();
    std::fill(node_record_heads_.begin(), node_record_heads_.end(), UINT32_MAX);
    for (FrameContext& frame : frames_) {
        frame.visibility.dirty_records.clear();
        std::fill(
            frame.visibility.dirty_flags.begin(),
            frame.visibility.dirty_flags.end(),
            std::uint8_t{0});
        frame.visibility.view_revision = 0U;
        frame.visibility.scene_revision = 0U;
    }
    gpu_packet_revision_ = 0U;
    reset_lod_history_ = true;
    create_gpu_visibility();
    for (const FrameContext& frame : frames_) {
        const auto& visible = frame.visibility.visible ? frame.visibility.visible
                                                       : frame.workload_buffer;
        if (!visible) {
            continue;
        }
        const VkDescriptorBufferInfo visibility_info{visible.handle(), 0, visible.size()};
        for (const VkDescriptorSet set : {frame.descriptor_set, frame.scene_descriptor_set}) {
            if (set == VK_NULL_HANDLE) {
                continue;
            }
            const VkWriteDescriptorSet write{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set,
                .dstBinding = 5U,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &visibility_info,
            };
            vkUpdateDescriptorSets(context_->device(), 1U, &write, 0U, nullptr);
        }
    }
    if (gi_provisioned_) {
        voxel_triangle_count_ = gi_terrain_first_ + gi_terrain_count_;
        voxel_job_active_ = false;
        voxel_job_start_ = false;
        voxel_job_finishes_ = false;
        voxel_cascades_ = {};
        voxel_job_since_ = {};
        voxel_scene_.clear();
        gi_scene_revision_ = 0U;
        lighting_statistics_.mesh_bytes = sizeof(GiTriangle) * voxel_triangle_count_;
    }
    create_skinning_resources();
    // A studio can draw between dropping its assets and submitting the next
    // preview. Publish an empty snapshot through the normal CPU/GPU scene path.
    std::string scene_error;
    if (!update_editor_scene(SceneRenderView{}, {}, scene_error)) {
        fatal("Failed to clear the editor scene after asset cache reset: " + scene_error);
    }
    invalidate_editor_scene();
    if (async_assets_) {
        asset_preparation_.start();
    }
#endif
}

void VulkanRenderer::record_editor_scene_upload(
    const VkCommandBuffer command_buffer,
    FrameContext& frame) {
    // Instancing has separate storage and must not overwrite cached GPU
    // visibility indices needed when returning to the authored scene.
    if (mode_ == RunMode::instancing) return;
    if (gpu_visibility_active_) {
        upload_gpu_scene_records(command_buffer, frame);
        return;
    }
    if (!authored_scene_enabled_ ||
        (frame.scene_revision == packet_revision_ &&
         frame.scene_source_revision == source_packet_revision_)) {
        return;
    }
    const VkDeviceSize byte_count =
        static_cast<VkDeviceSize>(scene_packet_.size()) * sizeof(RuntimeGpuInstance);
    const auto indices = std::as_bytes(std::span{visible_indices_});
    constexpr VkDeviceSize index_offset = visibility_header_bytes;
    if (byte_count > frame.scene_instance_buffer.size() ||
        byte_count > frame.scene_upload_buffer.size() ||
        indices.size() > frame.scene_upload_buffer.size() - byte_count ||
        !frame.visibility.visible || frame.visibility.visible.size() < index_offset ||
        indices.size() > frame.visibility.visible.size() - index_offset) {
        fatal("Editor scene upload exceeds its bounded frame buffer.");
    }
    if (byte_count > 0U && (frame.scene_revision == 0 ||
                           frame.scene_source_revision != source_packet_revision_)) {
        frame.scene_upload_buffer.write(
            std::as_bytes(std::span{scene_packet_.data(), scene_packet_.size()}));
        const VkBufferCopy copy{
            .srcOffset = 0U,
            .dstOffset = 0U,
            .size = byte_count,
        };
        vkCmdCopyBuffer(
            command_buffer,
            frame.scene_upload_buffer.handle(),
            frame.scene_instance_buffer.handle(),
            1U,
            &copy);
        const VkBufferMemoryBarrier2 barrier{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = instance_shader_stages() | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = frame.scene_instance_buffer.handle(),
            .offset = 0U,
            .size = byte_count,
        };
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1U,
            .pBufferMemoryBarriers = &barrier,
        };
        vkCmdPipelineBarrier2(command_buffer, &dependency);
    }
    if (!indices.empty() && frame.scene_revision != packet_revision_) {
        // The acquired frame fence owns both buffers. Index staging follows
        // the source range, so its mapped writes cannot clobber a source copy.
        frame.scene_upload_buffer.write(indices, byte_count);
        const VkBufferCopy copy{byte_count, index_offset, indices.size()};
        vkCmdCopyBuffer(command_buffer, frame.scene_upload_buffer.handle(),
                        frame.visibility.visible.handle(), 1, &copy);
        const VkBufferMemoryBarrier2 barrier{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = model_shader_stages(),
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = frame.visibility.visible.handle(),
            .offset = index_offset,
            .size = indices.size(),
        };
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1,
            .pBufferMemoryBarriers = &barrier,
        };
        vkCmdPipelineBarrier2(command_buffer, &dependency);
        frame.visibility.view_revision = 0;
    }
    frame.scene_revision = packet_revision_;
    frame.scene_source_revision = source_packet_revision_;
    frame.scene_ground_count = visible_ground_count_;
    frame.scene_cube_count = visible_cube_count_;
    frame.scene_color_first_instance = 0;
}
#endif

VkExtent2D VulkanRenderer::scene_output_extent() const noexcept {
#if NANE_EDITOR_ENABLED
    if (editor_output_enabled_ && editor_viewport_.color) {
        return VkExtent2D{
            editor_viewport_.color.width(),
            editor_viewport_.color.height(),
        };
    }
#endif
    return swapchain_.extent();
}

void VulkanRenderer::prepare_instance_buffer(const std::uint32_t count) {
    assert(count > 0 && count <= max_instance_capacity_ && !asset_upload_.recording());
    std::vector<InstanceData> instances(count);
    instances[0] = InstanceData{
        .translation = glm::vec4(0.0F, 0.0F, 0.0F, 0.0F),
        .rotation = glm::vec4(0.0F, 0.0F, 0.0F, 1.0F),
        .scale = glm::vec4(1.0F, 1.0F, 1.0F, 0.0F),
        .color = glm::vec4(0.18F, 0.68F, 1.0F, 1.0F),
    };
    constexpr std::uint32_t chunk_size = 16'384;
    parallel_for_jobs((count - 1U + chunk_size - 1U) / chunk_size, [&](const std::size_t chunk) {
        const auto begin = 1U + static_cast<std::uint32_t>(chunk) * chunk_size;
        for (auto index = begin; index < std::min(count, begin + chunk_size); ++index) {
            const float x = (hash_unit(index * 3U + 0U) * 2.0F - 1.0F) * 22.0F;
            const float y = (hash_unit(index * 3U + 1U) * 2.0F - 1.0F) * 12.0F;
            const float z = (hash_unit(index * 3U + 2U) * 2.0F - 1.0F) * 18.0F;
            const glm::quat rotation = glm::quat(glm::vec3(
                hash_unit(index ^ 0x137U) * 6.2831853F,
                hash_unit(index ^ 0x591U) * 6.2831853F,
                hash_unit(index ^ 0xa51U) * 6.2831853F));
            const float scale = 0.11F + 0.11F * hash_unit(index ^ 0xc31U);
            instances[index] = InstanceData{
                .translation = glm::vec4(x, y, z, 0.0F),
                .rotation =
                    glm::vec4(rotation.x, rotation.y, rotation.z, rotation.w),
                .scale = glm::vec4(scale, scale, scale, 0.0F),
                .color = glm::vec4(
                    0.2F + 0.8F * hash_unit(index ^ 0x17U),
                    0.2F + 0.8F * hash_unit(index ^ 0x83U),
                    0.2F + 0.8F * hash_unit(index ^ 0xd5U),
                    1.0F),
            };
        }
    }, 8U);
    GpuBuffer replacement;
    replacement.create(
        *context_,
        static_cast<VkDeviceSize>(instances.size()) * sizeof(InstanceData),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "benchmark instance buffer");
    // The immediate upload fence also retires all earlier reads on the graphics
    // queue. Only the benchmark sets reference this buffer; scene sets use their own.
    upload_to_device_buffer(replacement, std::as_bytes(std::span{instances}));
    const VkDescriptorBufferInfo info{replacement.handle(), 0, replacement.size()};
    for (auto& frame : frames_) {
        if (!frame.descriptor_set) continue; // Initial descriptors are created later.
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frame.descriptor_set,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &info,
        };
        vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
    }
    instance_buffer_ = std::move(replacement);
}

void VulkanRenderer::create_scene_resources() {
    if (terrain_vertex_count - 1U >
        context_->properties().limits.maxDrawIndexedIndexValue) {
        fatal("Terrain vertex count exceeds maxDrawIndexedIndexValue.");
    }
    vertex_buffer_.create(
        *context_,
        sizeof(kGeometryVertices),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "scene vertex buffer");
    index_buffer_.create(
        *context_,
        sizeof(kGeometryIndices),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "scene index buffer");
    prepare_instance_buffer(mode_ == RunMode::instancing ? instancing_count_ : 1U);
    std::array<PbrInstanceData, demo_instance_count> demo_instances{};
    demo_instances[demo_ground_instance] = PbrInstanceData{
        .translation =
            glm::vec4(0.0F, landscape_base_height, -7.0F, 0.0F),
        .rotation = glm::vec4(0.0F, 0.0F, 0.0F, 1.0F),
        .scale = glm::vec4(31.0F, 1.0F, 27.0F, 0.0F),
        .material = PbrMaterial{
            .base_color =
                glm::vec4(0.11F, 0.14F, 0.07F, 1.0F),
            .metallic = 0.0F,
            .roughness = 0.94F,
            .ambient_occlusion = 1.0F,
        },
    };
    constexpr std::array<float, 5> sample_roughness{
        0.08F,
        0.28F,
        0.50F,
        0.72F,
        0.94F,
    };
    constexpr std::array<float, 5> sample_x{
        -8.0F,
        -4.0F,
        0.0F,
        4.0F,
        8.0F,
    };
    constexpr std::array<float, 2> sample_z{1.0F, -5.0F};
    constexpr std::array<glm::vec4, 2> sample_colors{
        glm::vec4(1.0F, 0.71F, 0.29F, 1.0F),
        glm::vec4(0.08F, 0.32F, 0.80F, 1.0F),
    };
    constexpr float sample_radius = 0.9F;
    for (std::uint32_t row = 0U; row < 2U; ++row) {
        for (std::uint32_t column = 0U; column < 5U; ++column) {
            const float x = sample_x[column];
            const float z = sample_z[row];
            const std::uint32_t instance =
                demo_sample_first_instance + row * 5U + column;
            demo_instances[instance] = PbrInstanceData{
                .translation = glm::vec4(
                    x,
                    landscape_height(x, z) + sample_radius,
                    z,
                    0.0F),
                .rotation =
                    glm::vec4(0.0F, 0.0F, 0.0F, 1.0F),
                .scale = glm::vec4(
                    sample_radius,
                    sample_radius,
                    sample_radius,
                    0.0F),
                .material = PbrMaterial{
                    .base_color = sample_colors[row],
                    .metallic = row == 0U ? 1.0F : 0.0F,
                    .roughness = sample_roughness[column],
                    .ambient_occlusion = 1.0F,
                },
            };
        }
    }
    if (fixture_ == RenderFixture::material_spheres) {
        constexpr std::array iors{1.0F, 1.33F, 1.5F, 2.0F};
        constexpr std::array roughness{0.05F, 0.25F, 0.7F};
        constexpr float pitch = 0.20943951024F;
        const glm::vec3 forward{0, -std::sin(pitch), -std::cos(pitch)};
        const glm::vec3 up{0, std::cos(pitch), -std::sin(pitch)};
        for (unsigned row = 0; row < 7; ++row) {
            for (unsigned column = 0; column < 4; ++column) {
                auto &sample = demo_instances[demo_sample_first_instance + row * 4 + column];
                sample.translation = glm::vec4(glm::vec3(0, 4, 12) + forward * 14.0F +
                    up * ((3.0F - static_cast<float>(row)) * 1.6F) +
                    glm::vec3((static_cast<float>(column) - 1.5F) * 2.0F, 0, 0), 0);
                sample.rotation = {0, 0, 0, 1};
                sample.scale = {.65F, .65F, .65F, 0};
                sample.material = PbrMaterial{
                    .base_color = row < 3 ? glm::vec4(.45F, .45F, .45F, 1) :
                        (row < 6 ? glm::vec4(.8F, .45F, .2F, 1) : glm::vec4(.25F, .5F, .75F, 1)),
                    .metallic = row >= 3 && row < 6 ? 1.0F : 0.0F,
                    .roughness = roughness[row % 3],
                    .ior = iors[column],
                    .model = row == 6 ? MaterialModel::unlit : MaterialModel::standard,
                };
            }
        }
    }
    if (fixture_ == RenderFixture::subsurface_profiles) {
        constexpr std::array row_profiles{
            SubsurfaceProfile::none,
            SubsurfaceProfile::narrow,
            SubsurfaceProfile::medium,
            SubsurfaceProfile::wide,
            SubsurfaceProfile::medium,
            SubsurfaceProfile::wide,
            SubsurfaceProfile::none,
        };
        constexpr std::array row_strengths{0.0F, 1.0F, 1.0F, 1.0F, 0.5F, 0.5F, 0.0F};
        constexpr float pitch = 0.20943951024F;
        const glm::vec3 forward{0, -std::sin(pitch), -std::cos(pitch)};
        const glm::vec3 up{0, std::cos(pitch), -std::sin(pitch)};
        for (unsigned row = 0; row < 7; ++row) {
            for (unsigned column = 0; column < 4; ++column) {
                auto& sample = demo_instances[demo_sample_first_instance + row * 4 + column];
                sample.translation = glm::vec4(
                    glm::vec3(0, 4, 12) + forward * (11.0F + 2.0F * column) +
                        up * ((3.0F - static_cast<float>(row)) * 1.7F) +
                        glm::vec3((static_cast<float>(column) - 1.5F) * 1.8F, 0, 0),
                    0);
                sample.rotation = {0, 0, 0, 1};
                sample.scale = {.72F, .72F, .72F, 0};
                sample.material = PbrMaterial{
                    .base_color = row == 5
                        ? glm::vec4(.80F, .22F, .10F, 1)
                        : glm::vec4(.76F, .38F, .24F, 1),
                    .metallic = 0.0F,
                    .roughness = row == 5 ? 0.08F : 0.62F,
                    .ambient_occlusion = 1.0F,
                    .ior = 1.5F,
                    .model = row == 6 ? MaterialModel::unlit
                                      : (row == 0 ? MaterialModel::standard
                                                  : MaterialModel::subsurface),
                    .subsurface_profile = row_profiles[row],
                    .subsurface_strength = row_strengths[row],
                };
            }
        }
    }
    const PbrSampleMesh sample_mesh = create_pbr_sample_mesh();

    std::vector<float> terrain_heights(terrain_vertex_count);
    constexpr float terrain_min_x = -terrain_extent_x * 0.5F;
    for (std::uint32_t row = 0; row < terrain_vertex_count_z; ++row) {
        const float z =
            landscape_near_edge_z -
            static_cast<float>(row) * terrain_spacing_z;
        for (std::uint32_t column = 0;
             column < terrain_vertex_count_x;
             ++column) {
            const float x =
                terrain_min_x +
                static_cast<float>(column) * terrain_spacing_x;
            const std::size_t vertex_index =
                static_cast<std::size_t>(row) * terrain_vertex_count_x +
                column;
            terrain_heights[vertex_index] = landscape_height(x, z);
        }
    }

    const auto terrain_height_at =
        [&terrain_heights](
            const std::uint32_t row,
            const std::uint32_t column) noexcept {
            return terrain_heights[
                static_cast<std::size_t>(row) * terrain_vertex_count_x +
                column];
        };
    std::vector<TerrainVertex> terrain_vertices(terrain_vertex_count);
    for (std::uint32_t row = 0; row < terrain_vertex_count_z; ++row) {
        const std::uint32_t previous_row = row == 0U ? row : row - 1U;
        const std::uint32_t next_row =
            std::min(row + 1U, terrain_vertex_count_z - 1U);
        const float z =
            landscape_near_edge_z -
            static_cast<float>(row) * terrain_spacing_z;
        for (std::uint32_t column = 0;
             column < terrain_vertex_count_x;
             ++column) {
            const std::uint32_t previous_column =
                column == 0U ? column : column - 1U;
            const std::uint32_t next_column =
                std::min(column + 1U, terrain_vertex_count_x - 1U);
            const float derivative_x =
                (terrain_height_at(row, next_column) -
                 terrain_height_at(row, previous_column)) /
                (static_cast<float>(next_column - previous_column) *
                 terrain_spacing_x);
            const float derivative_z =
                (terrain_height_at(previous_row, column) -
                 terrain_height_at(next_row, column)) /
                (static_cast<float>(next_row - previous_row) *
                 terrain_spacing_z);
            const glm::vec3 normal = glm::normalize(
                glm::vec3(-derivative_x, 1.0F, -derivative_z));
            const float x =
                terrain_min_x +
                static_cast<float>(column) * terrain_spacing_x;
            const std::size_t vertex_index =
                static_cast<std::size_t>(row) * terrain_vertex_count_x +
                column;
            terrain_vertices[vertex_index] = TerrainVertex{
                .position = {
                    x,
                    terrain_height_at(row, column),
                    z,
                },
                .normal_x = pack_snorm16(normal.x),
                .normal_z = pack_snorm16(normal.z),
            };
        }
    }
    if (gi_provisioned_) {
        std::vector<GiTriangle> triangles;
        const auto add_mesh = [&](const auto &vertices, const auto &indices) {
            triangles.clear();
            triangles.reserve(indices.size() / 3);
            for (std::size_t i = 0; i < indices.size(); i += 3) {
                const auto point = [&](std::size_t j) {
                    const auto &p = vertices[indices[j]].position;
                    return glm::vec4(p[0], p[1], p[2], 1);
                };
                triangles.push_back({point(i), point(i + 1), point(i + 2)});
            }
            return append_gi_triangles(triangles);
        };
        gi_cube_first_ = add_mesh(kCubeVertices, kCubeIndices);
        gi_plane_first_ = add_mesh(kPlaneVertices, kPlaneIndices);
        triangles.clear();
        triangles.reserve(terrain_triangle_count);
        const auto point = [&](unsigned row, unsigned column) {
            const auto &p = terrain_vertices[row * terrain_vertex_count_x + column].position;
            return glm::vec4(p[0], p[1], p[2], 1);
        };
        for (unsigned row = 0; row < terrain_cell_count_z; ++row)
            for (unsigned col = 0; col < terrain_cell_count_x; ++col) {
                const auto a = point(row, col), b = point(row, col + 1), c = point(row + 1, col),
                           d = point(row + 1, col + 1);
                triangles.push_back({c, a, d});
                triangles.push_back({d, a, b});
            }
        gi_terrain_first_ = append_gi_triangles(triangles);
        gi_terrain_count_ = static_cast<std::uint32_t>(triangles.size());
    }
    auto terrain_indices = heightfield_strip_indices<terrain_vertex_count_x, terrain_vertex_count_z>();
    constexpr auto primitive_restart = UINT32_MAX;
    terrain_lod_count_[0] = terrain_index_count;
    const auto heights = std::minmax_element(terrain_heights.begin(), terrain_heights.end());
    terrain_bounds_ = {{0, (*heights.first + *heights.second) * 0.5F,
                        landscape_near_edge_z - terrain_extent_z * 0.5F},
                       {terrain_extent_x * 0.5F, (*heights.second - *heights.first) * 0.5F,
                        terrain_extent_z * 0.5F}};
    for (unsigned level = 1; level < 3; ++level) {
        const unsigned step = 1U << level;
        terrain_lod_first_[level] = static_cast<std::uint32_t>(terrain_indices.size());
        for (unsigned row = 0; row < terrain_cell_count_z; row += step) {
            for (unsigned col = 0; col < terrain_vertex_count_x; col += step) {
                terrain_indices.push_back((row + step) * terrain_vertex_count_x + col);
                terrain_indices.push_back(row * terrain_vertex_count_x + col);
            }
            if (row + step < terrain_cell_count_z) {
                terrain_indices.push_back(primitive_restart);
            }
        }
        terrain_lod_count_[level] =
            static_cast<std::uint32_t>(terrain_indices.size()) - terrain_lod_first_[level];
        float maximum_error = 0;
        for (unsigned row = 0; row < terrain_vertex_count_z; ++row) {
            for (unsigned col = 0; col < terrain_vertex_count_x; ++col) {
                const auto x = std::min(col / step * step, terrain_cell_count_x - step);
                const auto z = std::min(row / step * step, terrain_cell_count_z - step);
                const float u = float(col - x) / float(step), v = float(row - z) / float(step);
                const float a = terrain_height_at(z, x), b = terrain_height_at(z, x + step);
                const float c = terrain_height_at(z + step, x),
                            d = terrain_height_at(z + step, x + step);
                const float approximation =
                    u >= v ? a + (b - a) * u + (d - b) * v : a + (d - c) * u + (c - a) * v;
                maximum_error =
                    std::max(maximum_error, std::abs(terrain_height_at(row, col) - approximation));
            }
        }
        terrain_lod_error_[level] = maximum_error;
    }
    std::vector<float>{}.swap(terrain_heights);
    demo_instance_buffer_.create(
        *context_,
        sizeof(demo_instances),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "PBR demo instance buffer");
    pbr_sample_vertex_buffer_.create(
        *context_,
        static_cast<VkDeviceSize>(sample_mesh.vertices.size()) *
            sizeof(Vertex),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "PBR sample sphere vertex buffer");
    pbr_sample_index_buffer_.create(
        *context_,
        static_cast<VkDeviceSize>(sample_mesh.indices.size()) *
            sizeof(std::uint16_t),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "PBR sample sphere index buffer");
    terrain_vertex_buffer_.create(
        *context_,
        static_cast<VkDeviceSize>(terrain_vertices.size()) *
            sizeof(TerrainVertex),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "simplified heightfield vertex buffer");
    terrain_index_buffer_.create(
        *context_,
        static_cast<VkDeviceSize>(terrain_indices.size()) *
            sizeof(std::uint32_t),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        0,
        "simplified heightfield strip buffer");

    upload_to_device_buffer(vertex_buffer_, as_bytes(kGeometryVertices));
    upload_to_device_buffer(index_buffer_, as_bytes(kGeometryIndices));
    upload_to_device_buffer(
        demo_instance_buffer_,
        std::as_bytes(std::span{demo_instances}));
    upload_to_device_buffer(
        pbr_sample_vertex_buffer_,
        std::as_bytes(std::span{sample_mesh.vertices}));
    upload_to_device_buffer(
        pbr_sample_index_buffer_,
        std::as_bytes(std::span{sample_mesh.indices}));
    upload_to_device_buffer(
        terrain_vertex_buffer_,
        std::as_bytes(std::span{terrain_vertices}));
    upload_to_device_buffer(
        terrain_index_buffer_,
        std::as_bytes(std::span{terrain_indices}));
    create_sky_texture();
    create_shadow_map();
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_ &&
        editor_material_descriptor_pool_ == VK_NULL_HANDLE) {
        create_editor_material_resources();
    }
#endif
}

void VulkanRenderer::create_sky_texture() {
    constexpr VkFormat sky_format = VK_FORMAT_R8G8B8A8_SRGB;
    VkFormatProperties format_properties{};
    vkGetPhysicalDeviceFormatProperties(
        context_->physical_device(), sky_format, &format_properties);
    constexpr VkFormatFeatureFlags required_features =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((format_properties.optimalTilingFeatures & required_features) !=
        required_features) {
        fatal(
            "The selected GPU cannot sample the required sRGB sky texture "
            "with linear filtering.");
    }

    const std::filesystem::path texture_path = sky_panorama_.image.empty()
        ? resolve_engine_core_asset_path(sdl_base_directory(), "sky_clouds.png") : sky_panorama_.image;
    const auto texture_u8 = texture_path.u8string();
    const std::string texture_path_utf8(
        reinterpret_cast<const char*>(texture_u8.data()), texture_u8.size());
    SdlSurface source(SDL_LoadPNG(texture_path_utf8.c_str()));
    if (!source) {
        std::cerr << "Unable to load sky texture: " << texture_path << '\n';
        fatal(SDL_GetError());
    }
    SdlSurface rgba(
        SDL_ConvertSurface(source.get(), SDL_PIXELFORMAT_RGBA32));
    if (!rgba) {
        fatal(SDL_GetError());
    }
    source.reset();

    if (rgba->w <= 0 || rgba->h <= 0 || rgba->pixels == nullptr) {
        fatal("Sky texture has invalid dimensions or pixel data.");
    }
    const auto width = static_cast<std::uint32_t>(rgba->w);
    const auto height = static_cast<std::uint32_t>(rgba->h);
    if (width > context_->properties().limits.maxImageDimension2D ||
        height > context_->properties().limits.maxImageDimension2D) {
        fatal("Sky texture dimensions exceed the selected GPU limit.");
    }

    constexpr std::size_t channels = 4U;
    if (static_cast<std::uint64_t>(width) >
        std::numeric_limits<std::size_t>::max() / channels) {
        fatal("Sky texture row size overflow.");
    }
    const std::size_t row_bytes =
        static_cast<std::size_t>(width) * channels;
    if (static_cast<std::uint64_t>(height) >
        std::numeric_limits<std::size_t>::max() / row_bytes) {
        fatal("Sky texture byte size overflow.");
    }
    if (row_bytes > static_cast<std::size_t>(
            std::numeric_limits<int>::max()) ||
        rgba->pitch < static_cast<int>(row_bytes)) {
        fatal("Sky texture has an invalid row pitch.");
    }

    std::vector<std::byte> pixels(
        row_bytes * static_cast<std::size_t>(height));
    if (!SDL_LockSurface(rgba.get())) {
        fatal(SDL_GetError());
    }
    const auto* const source_pixels =
        static_cast<const std::byte*>(rgba->pixels);
    for (std::uint32_t row = 0; row < height; ++row) {
        std::memcpy(
            pixels.data() + static_cast<std::size_t>(row) * row_bytes,
            source_pixels +
                static_cast<std::size_t>(row) *
                    static_cast<std::size_t>(rgba->pitch),
            row_bytes);
    }
    SDL_UnlockSurface(rgba.get());

    constexpr VkFormatFeatureFlags mipmap_features =
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const bool mipmaps_supported =
        (format_properties.optimalTilingFeatures & mipmap_features) ==
        mipmap_features;
    std::uint32_t mip_levels = 1U;
    if (mipmaps_supported) {
        for (std::uint32_t extent = std::max(width, height);
             extent > 1U;
             extent >>= 1U) {
            ++mip_levels;
        }
        sky_texture_.create_mipmapped(
            *context_,
            width,
            height,
            mip_levels,
            sky_format,
            "mipmapped sky panorama");
    } else {
        std::cerr
            << "warning: linear panorama blits are unavailable; "
               "PBR environment reflections will use mip 0\n";
        sky_texture_.create(
            *context_, width, height, sky_format, "sky panorama");
    }
    upload_to_device_texture(sky_texture_, pixels, 4U, "sky texture");
}

void VulkanRenderer::allocate_static_shadows(const std::uint32_t resolution) {
    static_shadow_valid_ = static_shadow_seen_ = static_shadow_clean_live_mask_ = 0;
    static_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    static_shadow_map_.destroy();
#if NANE_EDITOR_ENABLED
    if (!enable_static_shadows_ || !authored_scene_enabled_ || !lighting_settings_.dynamic ||
        resolution > 4096 || !static_shadow_copy_ || !gpu_visibility_active() || cluster_stride_words_ ||
        (skinned_node_slots_.empty() && !moving_shadow_casters_)) return;
    static_shadow_map_.create_render_target(*context_, resolution, resolution, shadow_map_format_,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT, VK_FILTER_NEAREST, "Rigid shadow depth cache");
#else
    static_cast<void>(resolution);
#endif
}

void VulkanRenderer::create_shadow_map() {
    shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    static_shadow_clean_live_mask_ = 0;
    shadow_dirty_ = true;
    constexpr std::array candidates{
        VK_FORMAT_D32_SFLOAT,
        VK_FORMAT_D16_UNORM,
    };
    constexpr VkFormatFeatureFlags2 required_features =
        VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT;

    for (const VkFormat candidate : candidates) {
        if ((lighting_settings_.shadow_depth == ShadowDepthFormat::d16 && candidate != VK_FORMAT_D16_UNORM) ||
            (lighting_settings_.shadow_depth == ShadowDepthFormat::d32 && candidate != VK_FORMAT_D32_SFLOAT))
            continue;
        VkFormatProperties3 properties3{
            .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3,
        };
        VkFormatProperties2 properties2{
            .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
            .pNext = &properties3,
        };
        vkGetPhysicalDeviceFormatProperties2(
            context_->physical_device(), candidate, &properties2);
        VkImageFormatProperties image_properties{};
        const auto support = vkGetPhysicalDeviceImageFormatProperties(
            context_->physical_device(), candidate, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            0, &image_properties);
        if (support != VK_SUCCESS && support != VK_ERROR_FORMAT_NOT_SUPPORTED)
            VK_CHECK(support);
        const auto &limits = context_->properties().limits;
        const auto maximum = std::min({image_properties.maxExtent.width,
                                       image_properties.maxExtent.height,
                                       limits.maxImageDimension2D, limits.maxFramebufferWidth,
                                       limits.maxFramebufferHeight, limits.maxViewportDimensions[0],
                                       limits.maxViewportDimensions[1], shadow_resolutions.back()});
        if (support == VK_SUCCESS &&
            (image_properties.sampleCounts & VK_SAMPLE_COUNT_1_BIT) != 0 &&
            (properties3.optimalTilingFeatures & required_features) == required_features &&
            maximum >= lighting_settings_.shadow_resolution) {
            shadow_map_format_ = candidate;
            shadow_map_linear_ =
                (properties3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
            max_shadow_resolution_ = maximum;
            break;
        }
    }
    if (shadow_map_format_ == VK_FORMAT_UNDEFINED) {
        fatal(
            "Requested shadow depth format/resolution is unsupported by this GPU; "
            "try --shadow-depth auto --shadow-resolution 1024.");
    }

    const std::uint32_t resolution = lighting_settings_.shadow_resolution;
    VkImageFormatProperties copy_support{};
    const auto support = vkGetPhysicalDeviceImageFormatProperties(context_->physical_device(),
        shadow_map_format_, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &copy_support);
    if (support != VK_SUCCESS && support != VK_ERROR_FORMAT_NOT_SUPPORTED) VK_CHECK(support);
    static_shadow_copy_ = support == VK_SUCCESS && copy_support.maxExtent.width >= max_shadow_resolution_ &&
                          copy_support.maxExtent.height >= max_shadow_resolution_;
    shadow_map_.create_shadow_map(*context_, resolution, resolution, shadow_map_format_,
                                  "sun shadow map", static_shadow_copy_);
    // A fixed sun has a single read-only atlas. Dynamic shadows are retired
    // by their owning frame fence, including cached subsets of four tiles.
    static_assert(max_frames_in_flight == 2);
#if NANE_EDITOR_ENABLED
    if (lighting_settings_.dynamic && mode_ != RunMode::instancing)
        shadow_peer_.create_shadow_map(*context_, resolution, resolution, shadow_map_format_,
                                      "sun shadow map slot 1", static_shadow_copy_);
#endif
    peer_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    pending_cascades_.fill(shadow_peer_ ? 15U : 0U);
    peer_clean_mask_ = 0;
    const auto face = authored_scene_enabled_ ? 96U : 1U;
    point_shadow_map_.create_shadow_map(*context_, face * point_shadow_grid, face * point_shadow_grid,
        shadow_map_format_, "Point shadow atlas", false);
    point_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    point_shadow_valid_.fill(false);
    point_shadow_dynamic_.fill(0);
    allocate_static_shadows(resolution);
}

void VulkanRenderer::apply_shadow_resolution() {
    // The atlas and binding 4 in both scene/instancing sets are shared by all
    // frame submissions. Retire those users before replacing any descriptor.
    // Called only at a frame boundary when the requested size actually changes.
    std::array<VkFence, max_frames_in_flight> fences{};
    std::transform(frames_.begin(), frames_.end(), fences.begin(),
                   [](const FrameContext &frame) noexcept { return frame.fence; });
    VK_CHECK(vkWaitForFences(context_->device(), static_cast<std::uint32_t>(fences.size()),
                            fences.data(), VK_TRUE, UINT64_MAX));
    GpuTexture replacement;
    replacement.create_shadow_map(*context_, lighting_settings_.shadow_resolution,
                                  lighting_settings_.shadow_resolution, shadow_map_format_,
                                  "sun shadow map", static_shadow_copy_);
    allocate_static_shadows(lighting_settings_.shadow_resolution);
    GpuTexture peer;
    if (shadow_peer_)
        peer.create_shadow_map(*context_, lighting_settings_.shadow_resolution,
            lighting_settings_.shadow_resolution, shadow_map_format_, "sun shadow map slot 1", static_shadow_copy_);
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        const auto& atlas = i && peer ? peer : replacement;
        const VkDescriptorImageInfo image_info{atlas.sampler(), atlas.view(), VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL};
        for (const auto set : {frames_[i].descriptor_set, frames_[i].scene_descriptor_set,
                               anti_aliasing_frames_[i].fog_set}) {
            if (set == VK_NULL_HANDLE) continue;
            const VkWriteDescriptorSet write{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set,
                .dstBinding = 4,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &image_info,
            };
            vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
        }
    }
    shadow_map_ = std::move(replacement);
    shadow_peer_ = std::move(peer);
    peer_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    peer_clean_mask_ = 0;
    pending_cascades_.fill(shadow_peer_ ? 15U : 0U);
    shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    static_shadow_clean_live_mask_ = 0;
    shadow_dirty_ = true;
    lighting_shadow_initialized_ = false;
    invalidate_temporal_history();
}

void VulkanRenderer::create_anti_aliasing_resources() {
    const auto require_format = [this](
                                    const VkFormat format,
                                    const VkFormatFeatureFlags features,
                                    const std::string_view purpose) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(
            context_->physical_device(), format, &properties);
        if ((properties.optimalTilingFeatures & features) != features) {
            std::cerr
                << "Required anti-aliasing format is unsupported for "
                << purpose << ": " << static_cast<int>(format) << '\n';
            fatal("GPU does not support the anti-aliasing render targets.");
        }
    };
    require_format(
        aa_color_format,
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
        "HDR scene color");
    require_format(
        aa_color_format,
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
        "FSR 3 output");
    require_format(
        aa_motion_format,
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
        "FSR 3 motion vectors");
    require_format(
        swapchain_.depth_format(),
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
        "FSR 3 depth");
    require_format(
        motion_tile_format,
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
        "motion-blur TileMax and NeighborMax");
    require_format(
        smaa_edges_format,
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
        "SMAA edges");
    require_format(
        smaa_weights_format,
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
        "SMAA blend weights");

    if (!smaa_area_texture_ || !smaa_search_texture_) {
        require_format(
            VK_FORMAT_R8G8_UNORM,
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
            "SMAA area lookup");
        require_format(
            VK_FORMAT_R8_UNORM,
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
            "SMAA search lookup");

        const std::filesystem::path smaa_asset_path =
            resolve_engine_core_asset_path(
                sdl_base_directory(), "smaa");
        constexpr std::uint32_t area_width = 160U;
        constexpr std::uint32_t area_height = 560U;
        constexpr std::uint32_t search_width = 66U;
        constexpr std::uint32_t search_height = 33U;
        auto area_pixels = load_dds_payload(
            smaa_asset_path / "AreaTexRG8.dds",
            static_cast<std::size_t>(area_width) * area_height * 2U);
        auto search_pixels = load_dds_payload(
            smaa_asset_path / "SearchTexR8.dds",
            static_cast<std::size_t>(search_width) * search_height);

        smaa_area_texture_.create_sampled(
            *context_,
            area_width,
            area_height,
            VK_FORMAT_R8G8_UNORM,
            VK_FILTER_LINEAR,
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            "SMAA area lookup texture");
        smaa_search_texture_.create_sampled(
            *context_,
            search_width,
            search_height,
            VK_FORMAT_R8_UNORM,
            VK_FILTER_NEAREST,
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            "SMAA search lookup texture");
        upload_to_device_texture(
            smaa_area_texture_,
            area_pixels,
            2U,
            "SMAA area lookup");
        upload_to_device_texture(
            smaa_search_texture_,
            search_pixels,
            1U,
            "SMAA search lookup");
    }

    detect_msaa_support();
    if (is_msaa(anti_aliasing_.method) &&
        !supports_msaa(anti_aliasing_.method)) {
        const AntiAliasingMethod fallback =
            anti_aliasing_.method == AntiAliasingMethod::msaa4x &&
                    supports_msaa(AntiAliasingMethod::msaa2x)
                ? AntiAliasingMethod::msaa2x
                : AntiAliasingMethod::off;
        std::cerr << "warning: requested " << to_token(anti_aliasing_.method)
                  << " is unsupported for the selected HDR/depth formats; falling back to "
                  << to_token(fallback) << '\n';
        anti_aliasing_.method = fallback;
    }
    create_anti_aliasing_targets();
    if (subsurface_provision_pending_) provision_subsurface_resources();
    fsr3_upscaler_.initialize(*context_, scene_output_extent());
    if (anti_aliasing_.method == AntiAliasingMethod::fsr3 &&
        !fsr3_upscaler_.activate()) {
        std::cerr
            << "warning: FSR 3 is unavailable ("
            << fsr3_upscaler_.unavailable_reason()
            << "); falling back to SMAA\n";
        anti_aliasing_.method = AntiAliasingMethod::smaa;
    }
    invalidate_temporal_history();
}

void VulkanRenderer::detect_msaa_support() {
    const auto exact_format_samples = [this](
                                          const VkFormat format,
                                          const VkImageUsageFlags usage) {
        VkImageFormatProperties properties{};
        const VkResult result = vkGetPhysicalDeviceImageFormatProperties(
            context_->physical_device(), format, VK_IMAGE_TYPE_2D,
            VK_IMAGE_TILING_OPTIMAL, usage, 0U, &properties);
        if (result == VK_SUCCESS) return properties.sampleCounts;
        if (result == VK_ERROR_FORMAT_NOT_SUPPORTED) {
            return VkSampleCountFlags{0U};
        }
        check_vk(
            result, "vkGetPhysicalDeviceImageFormatProperties",
            __FILE__, __LINE__);
        return VkSampleCountFlags{0U};
    };
    const auto& limits = context_->properties().limits;
    post_stencil_supported_ = (exact_format_samples(VK_FORMAT_S8_UINT,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) & VK_SAMPLE_COUNT_1_BIT) != 0;
    const VkSampleCountFlags color = exact_format_samples(
        aa_color_format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    const VkSampleCountFlags depth = exact_format_samples(
        swapchain_.depth_format(), VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    msaa_supported_sample_counts_ =
        limits.framebufferColorSampleCounts &
        limits.framebufferDepthSampleCounts & color & depth;
#if NANE_EDITOR_ENABLED
    if (editor_output_enabled_)
        msaa_supported_sample_counts_ &= exact_format_samples(VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
#endif
    msaa_supported_sample_counts_ |= VK_SAMPLE_COUNT_1_BIT;

    const auto sampled_depth = exact_format_samples(
        swapchain_.depth_format(),
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    VkFormatProperties hdr_properties{};
    vkGetPhysicalDeviceFormatProperties(
        context_->physical_device(), aa_color_format, &hdr_properties);
    VkPhysicalDeviceDepthStencilResolveProperties resolve_properties{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES,
    };
    VkPhysicalDeviceProperties2 properties{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &resolve_properties,
    };
    vkGetPhysicalDeviceProperties2(context_->physical_device(), &properties);
    fog_supported_ = (sampled_depth & VK_SAMPLE_COUNT_1_BIT) != 0U &&
        (hdr_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0U &&
        (resolve_properties.supportedDepthResolveModes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT) != 0U;
    lens_supported_ = fog_supported_;
    VkFormatProperties r32_properties{};
    vkGetPhysicalDeviceFormatProperties(
        context_->physical_device(), VK_FORMAT_R32_SFLOAT, &r32_properties);
    constexpr VkFormatFeatureFlags hiz_features =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    hiz_supported_ = (sampled_depth & VK_SAMPLE_COUNT_1_BIT) != 0U &&
        (r32_properties.optimalTilingFeatures & hiz_features) == hiz_features &&
        limits.maxComputeWorkGroupInvocations >= 64U &&
        limits.maxComputeWorkGroupSize[0] >= 8U &&
        limits.maxComputeWorkGroupSize[1] >= 8U;
    hiz_msaa_min_resolve_ =
        (resolve_properties.supportedDepthResolveModes & VK_RESOLVE_MODE_MIN_BIT) != 0U;
}

void VulkanRenderer::prepare_msaa_targets_for_frame(const std::size_t frame_index) {
    if (frame_index >= anti_aliasing_frames_.size()) {
        fatal("Invalid frame slot for MSAA resources.");
    }
    auto& targets = anti_aliasing_frames_[frame_index].msaa;
    const VkSampleCountFlagBits samples = is_msaa(anti_aliasing_.method)
        ? vk_msaa_samples(anti_aliasing_.method) : VK_SAMPLE_COUNT_1_BIT;
    if (targets.color && targets.color.samples() == samples) return;
    targets.selection_mask.destroy();
    targets.depth.destroy();
    targets.color.destroy();
    targets.depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    targets.color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (samples == VK_SAMPLE_COUNT_1_BIT) return;
    if ((msaa_supported_sample_counts_ & samples) == 0U) {
        fatal("Active MSAA mode is unsupported by its render targets.");
    }
    const VkExtent2D extent = scene_output_extent();
    if (extent.width == 0U || extent.height == 0U) {
        fatal("Cannot create MSAA targets for an empty extent.");
    }
    const bool four_samples = samples == VK_SAMPLE_COUNT_4_BIT;
#if NANE_EDITOR_ENABLED
    if (editor_output_enabled_) {
        targets.selection_mask.create_multisampled_render_target(*context_, extent.width, extent.height,
            VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, samples,
            "MSAA editor selection mask");
    }
#endif
    targets.color.create_multisampled_render_target(
        *context_, extent.width, extent.height, aa_color_format,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
        samples, four_samples ? "MSAA 4x HDR color" : "MSAA 2x HDR color");
    targets.depth.create_multisampled_render_target(
        *context_, extent.width, extent.height, swapchain_.depth_format(),
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT, samples,
        four_samples ? "MSAA 4x depth" : "MSAA 2x depth");
}

void VulkanRenderer::create_anti_aliasing_targets() {
    const VkExtent2D extent = scene_output_extent();
    if (extent.width == 0U || extent.height == 0U) {
        fatal("Cannot create anti-aliasing targets for an empty extent.");
    }
    const std::uint32_t motion_tiles_x =
        (extent.width + motion_tile_size - 1U) / motion_tile_size;
    const std::uint32_t motion_tiles_y =
        (extent.height + motion_tile_size - 1U) / motion_tile_size;
    for (auto& resources : anti_aliasing_frames_) {
        resources.color.create_render_target(
            *context_,
            extent.width,
            extent.height,
            aa_color_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_FILTER_LINEAR,
            "AA scene color");
        resources.motion_vectors.create_render_target(
            *context_,
            extent.width,
            extent.height,
            aa_motion_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_FILTER_NEAREST,
            "FSR 3 motion vectors");
        resources.depth_attachment.create_render_target(
            *context_,
            extent.width,
            extent.height,
            swapchain_.depth_format(),
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_FILTER_NEAREST,
            "AA depth attachment");
        if (post_stencil_supported_)
            resources.post_stencil.create_render_target(*context_, extent.width, extent.height, VK_FORMAT_S8_UINT,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_STENCIL_BIT, VK_FILTER_NEAREST,
                "SSS and SMAA stencil");
        resources.smaa_edges.create_render_target(
            *context_,
            extent.width,
            extent.height,
            smaa_edges_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_FILTER_LINEAR,
            "SMAA edges");
        resources.smaa_weights.create_render_target(
            *context_,
            extent.width,
            extent.height,
            smaa_weights_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_FILTER_LINEAR,
            "SMAA blend weights");
        resources.fsr_output.create_render_target(
            *context_,
            extent.width,
            extent.height,
            aa_color_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_FILTER_LINEAR,
            "FSR 3 upscaled output");
        resources.motion_tile_max.create_render_target(
            *context_, motion_tiles_x, motion_tiles_y, motion_tile_format,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST,
            "motion-blur TileMax");
        resources.motion_neighbor_max.create_render_target(
            *context_, motion_tiles_x, motion_tiles_y, motion_tile_format,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST,
            "motion-blur NeighborMax");
    }
#if NANE_EDITOR_ENABLED
    create_hiz_targets();
#endif
}

void VulkanRenderer::create_subsurface_targets() {
    const VkExtent2D extent = scene_output_extent();
    if (extent.width == 0U || extent.height == 0U) {
        fatal("Cannot create subsurface targets for an empty extent.");
    }
    for (auto& resources : anti_aliasing_frames_) {
        resources.subsurface_base.create_render_target(
            *context_, extent.width, extent.height, aa_color_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST,
            "SSS unscattered HDR base");
        resources.subsurface_ping.create_render_target(
            *context_, extent.width, extent.height, aa_color_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST,
            "SSS horizontal diffusion");
        resources.subsurface_base_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.subsurface_ping_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
}

void VulkanRenderer::destroy_subsurface_targets() noexcept {
    for (auto& resources : anti_aliasing_frames_) {
        resources.subsurface_ping.destroy();
        resources.subsurface_base.destroy();
        resources.subsurface_horizontal_set = VK_NULL_HANDLE;
        resources.subsurface_vertical_set = VK_NULL_HANDLE;
        resources.subsurface_base_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.subsurface_ping_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    subsurface_resources_provisioned_ = false;
    subsurface_provision_pending_ =
        subsurface_mode_ == SubsurfaceMode::full_resolution;
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::prepare_spom_visibility(FrameContext& frame) {
    if (!spom_visibility_depth_ || !spom_material_count_ || frame.spom_visibility_bound ||
        is_msaa(anti_aliasing_.method) || depth_prepass_actual() != DepthPrepass::full) return;
    if (!frame.spom_visibility) {
        const auto extent = scene_output_extent();
        constexpr auto usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageFormatProperties limits{};
        const auto supported = vkGetPhysicalDeviceImageFormatProperties(context_->physical_device(),
            spom_visibility_format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &limits);
        if (supported == VK_ERROR_FORMAT_NOT_SUPPORTED) return;
        VK_CHECK(supported);
        if (limits.maxExtent.width < extent.width || limits.maxExtent.height < extent.height ||
            !(limits.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) return;
        frame.spom_visibility.create_render_target(*context_, extent.width, extent.height,
            spom_visibility_format, usage, VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST,
            "SPOM visible instance, primitive, ray and device depth");
    }
    // The frame fence has retired this descriptor set. Update the other
    // frame lazily when it becomes available, including after a resize.
    const VkDescriptorImageInfo image{frame.spom_visibility.sampler(), frame.spom_visibility.view(),
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = frame.scene_descriptor_set, .dstBinding = 6, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image};
    vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
    frame.spom_visibility_bound = true;
}
#endif

void VulkanRenderer::destroy_anti_aliasing_targets() noexcept {
    for (auto& frame : frames_) {
        frame.spom_visibility.destroy();
        frame.spom_visibility_bound = false;
    }
#if NANE_EDITOR_ENABLED
    destroy_hiz_targets();
#endif
    destroy_subsurface_targets();
    for (auto& resources : anti_aliasing_frames_) {
        resources.precipitation.destroy();
        resources.msaa.selection_mask.destroy();
        resources.msaa.depth.destroy();
        resources.msaa.color.destroy();
        resources.msaa.depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.msaa.color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.motion_neighbor_max.destroy();
        resources.motion_tile_max.destroy();
        resources.fsr_output.destroy();
        resources.lens_target.destroy();
        resources.lens_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.smaa_weights.destroy();
        resources.post_stencil.destroy();
        resources.smaa_edges.destroy();
        resources.depth_attachment.destroy();
        resources.motion_vectors.destroy();
        resources.color.destroy();
        resources.descriptor_set = VK_NULL_HANDLE;
        resources.color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.motion_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.depth_attachment_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.edges_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.weights_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.fsr_output_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.motion_tile_max_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        resources.motion_neighbor_max_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
}

void VulkanRenderer::destroy_anti_aliasing_resources() noexcept {
    destroy_subsurface_descriptors();
    destroy_anti_aliasing_descriptors();
    fsr3_upscaler_.shutdown();
    destroy_anti_aliasing_targets();
    smaa_search_texture_.destroy();
    smaa_area_texture_.destroy();
    subsurface_resources_provisioned_ = false;
    subsurface_provision_pending_ = false;
}

void VulkanRenderer::create_display_mapping_resources() {
    const auto require_format = [this](
                                    const VkFormat format,
                                    const VkFormatFeatureFlags features,
                                    const std::string_view purpose) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(context_->physical_device(), format, &properties);
        if ((properties.optimalTilingFeatures & features) != features) {
            std::cerr << "Required display-mapping format is unsupported for "
                      << purpose << ": " << static_cast<int>(format) << '\n';
            fatal("GPU does not support exposure/color-grading resources.");
        }
    };
    require_format(
        VK_FORMAT_R32_SFLOAT,
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
        "application exposure");
    require_format(
        VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
        "3D grading LUT");
    VkImageFormatProperties lut_properties{};
    const VkResult lut_support = vkGetPhysicalDeviceImageFormatProperties(
        context_->physical_device(), VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        0U, &lut_properties);
    if (lut_support == VK_ERROR_FORMAT_NOT_SUPPORTED ||
        lut_properties.maxExtent.width < 64U ||
        lut_properties.maxExtent.height < 64U ||
        lut_properties.maxExtent.depth < 64U) {
        fatal("GPU does not support a 64^3 RGBA16F grading LUT.");
    }
    VK_CHECK(lut_support);
    if (context_->properties().limits.maxImageDimension3D < 64U ||
        context_->properties().limits.maxStorageBufferRange < exposure_state_bytes) {
        fatal("GPU limits are too small for exposure/color grading.");
    }

    last_exposure_frame_ = max_frames_in_flight;
    for (auto& frame : frames_) {
        frame.exposure_state.create(
            *context_, exposure_state_bytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0U, "exposure histogram and state");
        frame.exposure_value.create_render_target(
            *context_, 1U, 1U, VK_FORMAT_R32_SFLOAT,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_NEAREST, "application exposure value");
        frame.exposure_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        frame.exposure_readback.create(
            *context_, sizeof(ExposureGpuReadback), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                VMA_ALLOCATION_CREATE_MAPPED_BIT,
            "exposure diagnostics readback");
        frame.exposure_was_updated = false;
    }

    const auto create_identity = [this](
                                     GpuTexture& texture,
                                     const std::uint32_t size,
                                     const std::string_view name) {
        const std::uint64_t texel_count = static_cast<std::uint64_t>(size) * size * size;
        if (texel_count > std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t)) {
            fatal("Identity grading LUT size overflow.");
        }
        std::vector<std::uint64_t> texels(static_cast<std::size_t>(texel_count));
        std::size_t destination = 0U;
        const float denominator = static_cast<float>(size - 1U);
        for (std::uint32_t blue = 0U; blue < size; ++blue) {
            for (std::uint32_t green = 0U; green < size; ++green) {
                for (std::uint32_t red = 0U; red < size; ++red) {
                    texels[destination++] = glm::packHalf4x16(glm::vec4{
                        static_cast<float>(red) / denominator,
                        static_cast<float>(green) / denominator,
                        static_cast<float>(blue) / denominator,
                        1.0F});
                }
            }
        }
        texture.create_sampled_volume(
            *context_, size, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FILTER_LINEAR, name);
        upload_to_device_texture(
            texture, std::as_bytes(std::span{texels}), sizeof(std::uint64_t), name);
    };
    create_identity(grading_lut_32_, 32U, "identity grading LUT 32");
    create_identity(grading_lut_64_, 64U, "identity grading LUT 64");
    exposure_readback_ = {};
    exposure_reset_pending_ = true;
}

void VulkanRenderer::destroy_display_mapping_resources() noexcept {
    grading_lut_64_.destroy();
    grading_lut_32_.destroy();
    for (auto& frame : frames_) {
        frame.exposure_value.destroy();
        frame.exposure_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        frame.exposure_state.destroy();
    }
    last_exposure_frame_ = max_frames_in_flight;
    for (auto& frame : frames_) {
        frame.exposure_readback.destroy();
        frame.exposure_was_updated = false;
    }
    exposure_readback_ = {};
    exposure_reset_pending_ = true;
}

void VulkanRenderer::destroy_scene_resources() noexcept {
#if NANE_EDITOR_ENABLED
    if (editor_material_descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(
            context_->device(),
            editor_material_descriptor_pool_,
            nullptr);
        editor_material_descriptor_pool_ = VK_NULL_HANDLE;
    }
    editor_material_descriptor_count_ = 0U;
    editor_material_emissive_factors_.destroy();
    editor_material_emissive_stride_ = 0U;
    spom_material_count_ = 0U;
    editor_model_assets_.clear();
    editor_model_asset_lookup_.clear();
    editor_texture_assets_.clear();
    editor_texture_asset_lookup_.clear();
    editor_default_displacement_texture_.destroy();
    editor_default_metallic_roughness_texture_.destroy();
    editor_default_normal_texture_.destroy();
    editor_default_base_color_texture_.destroy();
    editor_model_gpu_bytes_ = meshlet_gpu_bytes_ = 0U;
    editor_texture_gpu_bytes_ = 0U;
#endif
    if (descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(context_->device(), descriptor_pool_, nullptr);
        descriptor_pool_ = VK_NULL_HANDLE;
    }
    static_shadow_map_.destroy();
    shadow_peer_.destroy();
    shadow_map_.destroy();
    point_shadow_map_.destroy();
    point_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    shadow_map_format_ = VK_FORMAT_UNDEFINED;
    shadow_map_linear_ = false;
    max_shadow_resolution_ = 0;
    sky_texture_.destroy();
    snow_indices_.destroy();
    snow_mesher_.wait_idle();
    snow_mesher_={};
    terrain_index_buffer_.destroy();
    terrain_vertex_buffer_.destroy();
    pbr_sample_index_buffer_.destroy();
    pbr_sample_vertex_buffer_.destroy();
    demo_instance_buffer_.destroy();
    instance_buffer_.destroy();
    index_buffer_.destroy();
    vertex_buffer_.destroy();
}

void VulkanRenderer::destroy_anti_aliasing_descriptors() noexcept {
    if (anti_aliasing_descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(
            context_->device(),
            anti_aliasing_descriptor_pool_,
            nullptr);
        anti_aliasing_descriptor_pool_ = VK_NULL_HANDLE;
    }
    for (auto& resources : anti_aliasing_frames_) {
        resources.descriptor_set = VK_NULL_HANDLE;
        resources.fog_set = VK_NULL_HANDLE;
    }
}

void VulkanRenderer::destroy_subsurface_descriptors() noexcept {
    if (subsurface_descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(
            context_->device(), subsurface_descriptor_pool_, nullptr);
        subsurface_descriptor_pool_ = VK_NULL_HANDLE;
    }
    for (auto& resources : anti_aliasing_frames_) {
        resources.subsurface_horizontal_set = VK_NULL_HANDLE;
        resources.subsurface_vertical_set = VK_NULL_HANDLE;
    }
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::bind_selection_resources() noexcept {
    // Only during initial setup or after all uses of the old viewport have retired.
    if (!(editor_output_enabled_ || overlay_picking) || !authored_scene_enabled_) return;
    const auto& mask = editor_viewport_.selection_mask;
    const VkDescriptorImageInfo image{mask.sampler(), mask.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    for (auto& frame : frames_) {
        const VkDescriptorBufferInfo buffer{frame.selection_tags.handle(), 0, frame.selection_tags.size()};
        const std::array writes{
            VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = frame.scene_descriptor_set, .dstBinding = 7, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer},
            VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = frame.scene_descriptor_set, .dstBinding = 8, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image}};
        vkUpdateDescriptorSets(context_->device(), editor_output_enabled_ ? 2U : 1U, writes.data(), 0, nullptr);
    }
}
#endif

void VulkanRenderer::create_descriptors() {
    constexpr std::uint32_t descriptor_set_count =
        max_frames_in_flight * 2U;
    const std::array pool_sizes{
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = descriptor_set_count,
        },
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = descriptor_set_count * 4U,
        },
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = descriptor_set_count * 5U,
        },
    };
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = descriptor_set_count,
        .poolSizeCount = static_cast<std::uint32_t>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    };
    VK_CHECK(vkCreateDescriptorPool(
        context_->device(), &pool_info, nullptr, &descriptor_pool_));
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_ &&
        editor_material_descriptor_pool_ == VK_NULL_HANDLE) {
        const std::array material_pool_sizes{
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                maximum_editor_material_descriptors * 5U},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                maximum_editor_material_descriptors},
        };
        const VkDescriptorPoolCreateInfo material_pool_info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags =
                VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
            .maxSets = maximum_editor_material_descriptors,
            .poolSizeCount = static_cast<std::uint32_t>(material_pool_sizes.size()),
            .pPoolSizes = material_pool_sizes.data(),
        };
        VK_CHECK(vkCreateDescriptorPool(
            context_->device(),
            &material_pool_info,
            nullptr,
            &editor_material_descriptor_pool_));
    }
#endif

    std::array<
        VkDescriptorSetLayout,
        max_frames_in_flight * 2U> layouts{};
    layouts.fill(descriptor_set_layout_);
    std::array<VkDescriptorSet, max_frames_in_flight * 2U> sets{};
    const VkDescriptorSetAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool_,
        .descriptorSetCount = descriptor_set_count,
        .pSetLayouts = layouts.data(),
    };
    VK_CHECK(vkAllocateDescriptorSets(
        context_->device(), &allocate_info, sets.data()));

    for (std::uint32_t index = 0; index < max_frames_in_flight; ++index) {
        frames_[index].descriptor_set = sets[index];
        const std::array buffer_infos{
            VkDescriptorBufferInfo{
                .buffer = frames_[index].uniform_buffer.handle(),
                .offset = 0,
                .range = frame_uniform_bytes,
            },
            VkDescriptorBufferInfo{
                .buffer = instance_buffer_.handle(),
                .offset = 0,
                .range = instance_buffer_.size(),
            },
            VkDescriptorBufferInfo{
                .buffer = frames_[index].workload_buffer.handle(),
                .offset = 0,
                .range = frames_[index].workload_buffer.size(),
            },
        };
        const VkDescriptorImageInfo sky_info{
            .sampler = sky_texture_.sampler(),
            .imageView = sky_texture_.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        const VkDescriptorImageInfo shadow_info{
            .sampler = shadow_for(index).sampler(),
            .imageView = shadow_for(index).view(),
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
        };
        const std::array writes{
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = sets[index],
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .pBufferInfo = &buffer_infos[0],
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = sets[index],
                .dstBinding = 1,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &buffer_infos[1],
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = sets[index],
                .dstBinding = 2,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &buffer_infos[2],
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = sets[index],
                .dstBinding = 3,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &sky_info,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = sets[index],
                .dstBinding = 4,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &shadow_info,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            },
        };
        vkUpdateDescriptorSets(
            context_->device(),
            static_cast<std::uint32_t>(writes.size()),
            writes.data(),
            0,
            nullptr);
        VkBuffer scene_instance_buffer =
            demo_instance_buffer_.handle();
        VkDeviceSize scene_instance_range =
            demo_instance_buffer_.size();
#if NANE_EDITOR_ENABLED
        if (authored_scene_enabled_) {
            scene_instance_buffer =
                frames_[index].scene_instance_buffer.handle();
            scene_instance_range =
                frames_[index].scene_instance_buffer.size();
        }
#endif
        frames_[index].scene_descriptor_set =
            sets[max_frames_in_flight + index];
        const std::array scene_buffer_infos{
            buffer_infos[0],
            VkDescriptorBufferInfo{
                .buffer = scene_instance_buffer,
                .offset = 0,
                .range = scene_instance_range,
            },
            buffer_infos[2],
        };
        const VkDescriptorSet scene_set =
            frames_[index].scene_descriptor_set;
        const std::array scene_writes{
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = scene_set,
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .pBufferInfo = &scene_buffer_infos[0],
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = scene_set,
                .dstBinding = 1,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &scene_buffer_infos[1],
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = scene_set,
                .dstBinding = 2,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &scene_buffer_infos[2],
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = scene_set,
                .dstBinding = 3,
                .descriptorCount = 1,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &sky_info,
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = scene_set,
                .dstBinding = 4,
                .descriptorCount = 1,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &shadow_info,
            },
        };
        vkUpdateDescriptorSets(
            context_->device(),
            static_cast<std::uint32_t>(scene_writes.size()),
            scene_writes.data(),
            0,
            nullptr);
        const auto &visible = frames_[index].visibility.visible ? frames_[index].visibility.visible
                                                                : frames_[index].workload_buffer;
        const VkDescriptorBufferInfo visibility_info{visible.handle(), 0, visible.size()};
        for (auto set : {sets[index], scene_set}) {
            const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = set,
                                             .dstBinding = 5,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                             .pBufferInfo = &visibility_info};
            vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
        }
    }
#if NANE_EDITOR_ENABLED
    bind_selection_resources();
#endif
}

// This is the existing direct path's maximum candidate count. Keep the
// dispatch, allocation and direct fallback on exactly the same budget.
static constexpr std::uint32_t snow_candidate_capacity = 52'000;
static constexpr VkDeviceSize precipitation_bytes =
    sizeof(VkDrawIndirectCommand) + VkDeviceSize{64} * snow_candidate_capacity;

void VulkanRenderer::create_anti_aliasing_descriptors() {
    destroy_anti_aliasing_descriptors();
    const std::uint32_t set_count = max_frames_in_flight * (fog_supported_ ? 3U : 1U);
    const std::array pool_sizes{
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = set_count * 17U,
        },
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = set_count * 3U,
        },
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = set_count * 4U,
        },
        VkDescriptorPoolSize{
            .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = set_count * 3U,
        },
    };
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = set_count,
        .poolSizeCount = static_cast<std::uint32_t>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    };
    VK_CHECK(vkCreateDescriptorPool(
        context_->device(),
        &pool_info,
        nullptr,
        &anti_aliasing_descriptor_pool_));

    std::array<VkDescriptorSetLayout, max_frames_in_flight * 3U> layouts{};
    layouts.fill(anti_aliasing_descriptor_set_layout_);
    std::array<VkDescriptorSet, max_frames_in_flight * 3U> sets{};
    const VkDescriptorSetAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = anti_aliasing_descriptor_pool_,
        .descriptorSetCount = set_count,
        .pSetLayouts = layouts.data(),
    };
    VK_CHECK(vkAllocateDescriptorSets(
        context_->device(),
        &allocate_info,
        sets.data()));

    for (std::uint32_t index = 0;
         index < max_frames_in_flight;
         ++index) {
        auto& resources = anti_aliasing_frames_[index];
        resources.descriptor_set = sets[index];
        const std::array image_infos{
            VkDescriptorImageInfo{
                .sampler = resources.color.sampler(),
                .imageView = resources.color.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = resources.smaa_edges.sampler(),
                .imageView = resources.smaa_edges.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = resources.smaa_weights.sampler(),
                .imageView = resources.smaa_weights.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = smaa_area_texture_.sampler(),
                .imageView = smaa_area_texture_.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = smaa_search_texture_.sampler(),
                .imageView = smaa_search_texture_.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = resources.fsr_output.sampler(),
                .imageView = resources.fsr_output.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = grading_lut_32_.sampler(),
                .imageView = grading_lut_32_.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = grading_lut_64_.sampler(),
                .imageView = grading_lut_64_.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
        };
        std::array<VkWriteDescriptorSet, 24> writes{};
        const VkDescriptorImageInfo bloom_input{resources.fsr_output.sampler(), resources.fsr_output.view(), VK_IMAGE_LAYOUT_GENERAL};
        writes[23] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set, .dstBinding = 24, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &bloom_input};
        const VkDescriptorImageInfo pyramid{VK_NULL_HANDLE, resources.fsr_output.view(), VK_IMAGE_LAYOUT_GENERAL};
        writes[22] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set, .dstBinding = 23, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &pyramid};
        for (std::size_t source = 0; source < image_infos.size(); ++source) {
            const std::uint32_t binding = source < 6U
                ? static_cast<std::uint32_t>(source)
                : static_cast<std::uint32_t>(source + 1U);
            writes[source] = VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = resources.descriptor_set,
                .dstBinding = binding,
                .descriptorCount = 1,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &image_infos[source],
            };
        }
        const VkDescriptorBufferInfo exposure_buffer_info{
            .buffer = frames_[index].exposure_state.handle(),
            .offset = 0U,
            .range = frames_[index].exposure_state.size(),
        };
        writes[8] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set,
            .dstBinding = 6U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &exposure_buffer_info,
        };
        const VkDescriptorImageInfo exposure_image_info{
            .sampler = VK_NULL_HANDLE,
            .imageView = frames_[index].exposure_value.view(),
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        writes[9] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set,
            .dstBinding = 9U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &exposure_image_info,
        };
        const auto& previous = anti_aliasing_frames_[
            (index + max_frames_in_flight - 1U) % max_frames_in_flight];
        const std::array temporal_image_infos{
            VkDescriptorImageInfo{
                .sampler = previous.fsr_output.sampler(),
                .imageView = previous.fsr_output.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = resources.motion_vectors.sampler(),
                .imageView = resources.motion_vectors.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
        };
        for (std::uint32_t temporal = 0U;
             temporal < temporal_image_infos.size(); ++temporal) {
            writes[10U + temporal] = VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = resources.descriptor_set,
                .dstBinding = 10U + temporal,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &temporal_image_infos[temporal],
            };
        }
        const VkDescriptorImageInfo depth_info{
            .sampler = resources.depth_attachment.sampler(),
            .imageView = resources.depth_attachment.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        writes[12] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set,
            .dstBinding = 12U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &depth_info,
        };
        const VkDescriptorBufferInfo frame_uniform_info{
            .buffer = frames_[index].uniform_buffer.handle(),
            .offset = 0U,
            .range = frame_uniform_bytes,
        };
        writes[13] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set,
            .dstBinding = 13U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &frame_uniform_info,
        };
        const std::array motion_tile_sampled_infos{
            VkDescriptorImageInfo{
                .sampler = resources.motion_tile_max.sampler(),
                .imageView = resources.motion_tile_max.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
            VkDescriptorImageInfo{
                .sampler = resources.motion_neighbor_max.sampler(),
                .imageView = resources.motion_neighbor_max.view(),
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            },
        };
        const std::array motion_tile_storage_infos{
            VkDescriptorImageInfo{
                .sampler = VK_NULL_HANDLE,
                .imageView = resources.motion_tile_max.view(),
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            },
            VkDescriptorImageInfo{
                .sampler = VK_NULL_HANDLE,
                .imageView = resources.motion_neighbor_max.view(),
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            },
        };
        for (std::uint32_t tile = 0U; tile < 2U; ++tile) {
            writes[14U + tile] = VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = resources.descriptor_set,
                .dstBinding = 14U + tile,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &motion_tile_sampled_infos[tile],
            };
            writes[16U + tile] = VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = resources.descriptor_set,
                .dstBinding = 16U + tile,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &motion_tile_storage_infos[tile],
            };
        }
        // Unsupported devices retain a valid, unused sampled-image descriptor.
        const auto& fog_depth = resources.depth_attachment;
        const VkDescriptorImageInfo fog_depth_info{
            .sampler = fog_depth.sampler(),
            .imageView = fog_depth.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        writes[18] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set,
            .dstBinding = 18U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &fog_depth_info,
        };
        const VkDescriptorBufferInfo cloud_uniforms{frames_[index].lighting_uniform_buffer.handle(), 0, sizeof(LightingUniforms)};
        const VkDescriptorImageInfo noise{cloud_noise_.sampler(), cloud_noise_.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[19] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set, .dstBinding = 19U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &cloud_uniforms};
        writes[20] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set, .dstBinding = 20U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &noise};
        const auto& cloud_density = cloud_density_caches_[bg_cloud_.published_density_slot];
        const VkDescriptorImageInfo density{cloud_density.sampler(), cloud_density.view(),
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        resources.bound_cloud_density_slot = bg_cloud_.published_density_slot;
        writes[21] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = resources.descriptor_set, .dstBinding = 21U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &density};
        vkUpdateDescriptorSets(
            context_->device(),
            static_cast<std::uint32_t>(writes.size()),
            writes.data(),
            0,
            nullptr);
        if (fog_supported_) {
            resources.lens_set = sets[2 * max_frames_in_flight + index];
            auto alternate = writes;
            for (auto& binding : alternate) binding.dstSet = resources.lens_set;
            const VkDescriptorImageInfo lens_info{resources.color.sampler(), resources.lens_target.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            if (resources.lens_target) alternate[0].pImageInfo = &lens_info;
            vkUpdateDescriptorSets(context_->device(), static_cast<unsigned>(alternate.size()), alternate.data(), 0, nullptr);
            // Fog uses a separate set so the post layout stays within its sampler budget.
            resources.fog_set = sets[max_frames_in_flight + index];
            if (snow_cull_.get()) {
                auto& output = resources.precipitation;
                if (!output) output.create(*context_, precipitation_bytes,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                    "Visible precipitation and indirect command");
                const VkDescriptorBufferInfo info{output.handle(), 0, output.size()};
                const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = resources.fog_set, .dstBinding = 25, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info};
                vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
            }
            const VkDescriptorImageInfo atlas{shadow_for(index).sampler(), shadow_for(index).view(),
                VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL};
            // The medium pass samples projected cloud transmission instead of the density volume.
            const auto& cloud_shadow = cloud_shadow_caches_[bg_cloud_.published_shadow_slot];
            const VkDescriptorImageInfo cloud_visibility{cloud_shadow.sampler(), cloud_shadow.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            resources.bound_cloud_shadow_slot = bg_cloud_.published_shadow_slot;
            auto cloud_write = writes[21];
            cloud_write.pImageInfo = &cloud_visibility;
            const auto& locals = frames_[index].local_light_buffer;
            const VkDescriptorBufferInfo lights{locals.handle(), 0, locals.size()};
            auto lights_write = writes[8];
            lights_write.pBufferInfo = &lights;
            const VkDescriptorImageInfo points{point_shadow_map_.sampler(), point_shadow_map_.view(),
                VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL};
            auto point_write = writes[6];
            point_write.pImageInfo = &points;
            const auto& clusters = frames_[index].local_light_cluster_buffer;
            const VkDescriptorBufferInfo cluster_info{clusters.handle(), 0, clusters.size()};
            auto cluster_write = lights_write;
            cluster_write.dstBinding = 22;
            cluster_write.pBufferInfo = &cluster_info;
            std::array fog_writes{cluster_write, writes[5], writes[13], writes[18], writes[19], writes[20], cloud_write,
                                  lights_write, point_write, writes[18]};
            fog_writes.back().dstBinding = 4;
            fog_writes.back().pImageInfo = &atlas;
            for (auto& write : fog_writes) write.dstSet = resources.fog_set;
            vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(fog_writes.size()),
                fog_writes.data(), 0, nullptr);
        }
    }
}

void VulkanRenderer::create_subsurface_descriptors() {
    destroy_subsurface_descriptors();
    if (!subsurface_resources_provisioned_) return;
    const VkDescriptorPoolSize pool_size{
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = max_frames_in_flight * 2U * 3U,
    };
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = max_frames_in_flight * 2U,
        .poolSizeCount = 1U,
        .pPoolSizes = &pool_size,
    };
    VK_CHECK(vkCreateDescriptorPool(
        context_->device(), &pool_info, nullptr,
        &subsurface_descriptor_pool_));

    std::array<VkDescriptorSetLayout, max_frames_in_flight * 2U> layouts{};
    layouts.fill(subsurface_descriptor_set_layout_);
    std::array<VkDescriptorSet, max_frames_in_flight * 2U> sets{};
    const VkDescriptorSetAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = subsurface_descriptor_pool_,
        .descriptorSetCount = static_cast<std::uint32_t>(sets.size()),
        .pSetLayouts = layouts.data(),
    };
    VK_CHECK(vkAllocateDescriptorSets(
        context_->device(), &allocate_info, sets.data()));

    for (std::uint32_t index = 0U; index < max_frames_in_flight; ++index) {
        auto& resources = anti_aliasing_frames_[index];
        resources.subsurface_horizontal_set = sets[index * 2U];
        resources.subsurface_vertical_set = sets[index * 2U + 1U];
        const std::array horizontal_infos{
            VkDescriptorImageInfo{
                resources.subsurface_base.sampler(), resources.subsurface_base.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{
                resources.subsurface_base.sampler(), resources.subsurface_base.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{
                resources.depth_attachment.sampler(), resources.depth_attachment.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        };
        const std::array vertical_infos{
            VkDescriptorImageInfo{
                resources.subsurface_ping.sampler(), resources.subsurface_ping.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            horizontal_infos[1],
            horizontal_infos[2],
        };
        const auto update_set = [this](
                                    const VkDescriptorSet set,
                                    const std::array<VkDescriptorImageInfo, 3>& infos) {
            std::array<VkWriteDescriptorSet, 3> writes{};
            for (std::uint32_t binding = 0U;
                 binding < static_cast<std::uint32_t>(writes.size()); ++binding) {
                writes[binding] = VkWriteDescriptorSet{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = set,
                    .dstBinding = binding,
                    .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &infos[binding],
                };
            }
            vkUpdateDescriptorSets(
                context_->device(), static_cast<std::uint32_t>(writes.size()),
                writes.data(), 0U, nullptr);
        };
        update_set(resources.subsurface_horizontal_set, horizontal_infos);
        update_set(resources.subsurface_vertical_set, vertical_infos);
    }
}

void VulkanRenderer::provision_subsurface_resources() {
    if (subsurface_resources_provisioned_) {
        subsurface_provision_pending_ = false;
        return;
    }
    create_subsurface_targets();
    subsurface_resources_provisioned_ = true;
    create_subsurface_descriptors();
    subsurface_provision_pending_ = false;
}

void VulkanRenderer::render_static_shadow_map() {
    if (lighting_settings_.dynamic)
        return; // Cascades need the first real camera frame.
    FrameUniforms uniforms{};
    uniforms.light_view_projection = light_view_projection_;
    frames_[0].uniform_buffer.write(std::as_bytes(std::span{&uniforms, std::size_t{1}}));
    frames_[0].shadow_gpu_visibility = false;

    ImmediateSubmission submission(*context_);
    record_shadow_map(submission.command_buffer(), frames_[0]);
    submission.submit_and_wait();
}

std::uint32_t VulkanRenderer::shadow_update_mask() const noexcept {
    if (!shadow_dirty_ && !shadow_matrix_dirty_mask_) return 0U;
    const auto all = lighting_settings_.dynamic ? 15U : 1U;
    return shadow_dirty_ || !lighting_settings_.cascade_cache || (frame_index_ && shadow_peer_ ? peer_shadow_layout_ : shadow_layout_) == VK_IMAGE_LAYOUT_UNDEFINED
        ? all : shadow_matrix_dirty_mask_ & all;
}

void VulkanRenderer::record_point_shadows(VkCommandBuffer command, FrameContext& frame) {
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto read = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
    constexpr auto write = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    constexpr auto sample = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const bool first = point_shadow_layout_ == VK_IMAGE_LAYOUT_UNDEFINED;
    const VkExtent2D size{point_shadow_map_.width(), point_shadow_map_.height()};
    const auto begin = [&] {
        transition_image(command, point_shadow_map_.image(), VK_IMAGE_ASPECT_DEPTH_BIT, point_shadow_layout_, write,
            first ? VK_PIPELINE_STAGE_2_NONE : sample, first ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        point_shadow_layout_ = write;
        const VkRenderingAttachmentInfo depth{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = point_shadow_map_.view(), .imageLayout = write,
            .loadOp = first ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.depthStencil = {1.F, 0}}};
        const VkRenderingInfo info{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, size}, .layerCount = 1, .pDepthAttachment = &depth};
        vkCmdBeginRendering(command, &info);
    };
    if (first) begin();
#if NANE_EDITOR_ENABLED
    const auto count = lighting_uniforms_.local_light_counts.z ? runtime_shadow_count_ : 0U;
    const auto first_point = local_lights_.size() - runtime_light_count_;
    if (count && point_shadow_pipeline_ && editor_scene_instances_.size() == scene_metadata_.size()) {
        const ViewFrustum camera(frame.rendered_view_projection);
        // A skinned model in the editor can be in bind pose for thousands of
        // frames. Cube depths depend on actual transforms and poses, not the
        // camera or emission scale. Check for newly visible lights first.
        const std::array<std::uint64_t, 3> revisions{
            runtime_transforms_.revision(), skin_palette_revision_, skinned_draw_revision_};
        const bool casters_changed = revisions != point_shadow_revisions_;
        if (!first && !casters_changed) {
            bool complete = true;
            for (std::uint32_t i = 0; i < count; ++i) {
                if (point_shadow_valid_[i]) continue;
                const auto& sphere = local_lights_[first_point + i].position_range;
                if (camera.intersects(Bounds{glm::vec3(sphere), glm::vec3(sphere.w)})) {
                    complete = false;
                    break;
                }
            }
            if (complete) return;
        }
        point_shadow_revisions_ = revisions;
        const auto tile = size.width / point_shadow_grid;
        const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
            mesh_stages();
        const auto append_draw = [&](std::uint32_t index) {
            const auto& draw = editor_model_draws_[index];
            const auto& mesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
            if (mesh.material.model == MaterialModel::gpu_grass ||
                (mesh.material.model == MaterialModel::strand_hair &&
                 !(draw.tessellation.enabled() && (draw.coverage & material_coverage_alpha_mask_bit))))
                return;
            for (auto src = draw.first_instance; src < draw.first_instance + draw.instance_count; ++src) {
                const auto& instance = editor_scene_instances_[src];
                const auto id = scene_metadata_[src].id;
                const bool transformed = id && runtime_transforms_.contains(id);
                const auto rows = transformed ? runtime_transforms_.current(id)
                    : TransformRows{instance.model_row_0, instance.model_row_1, instance.model_row_2};
                const auto local = src < visibility_sources_.size()
                    ? Bounds{glm::vec3(visibility_sources_[src].center), glm::vec3(visibility_sources_[src].extent)}
                    : scene_metadata_[src].local_bounds;
                const auto world = transform_bounds(local, rows.x, rows.y, rows.z);
                const auto model = glm::transpose(glm::mat4(rows.x, rows.y, rows.z, glm::vec4(0, 0, 0, 1)));
                // Every authored node has a transform slot. A rigid draw is
                // promoted by set_runtime_transform only on actual motion.
                point_casters_.push_back({model, world, index, src, !draw.static_caster, scene_metadata_[src].lod.impostor_scale});
            }
        };
        if (!point_partition_valid_) {
            point_casters_.clear();
            moving_point_draws_.clear();
            for (const auto index : shadow_model_draw_order_) {
                if (editor_model_draws_[index].static_caster) append_draw(index);
                else moving_point_draws_.push_back(index);
            }
            rigid_point_count_ = point_casters_.size();
            point_partition_valid_ = true;
        }
        point_casters_.resize(rigid_point_count_);
        for (const auto index : moving_point_draws_) append_draw(index);
        const auto movers = std::span(point_casters_).subspan(rigid_point_count_);
        VkBuffer last_vertex{}, last_index{};
        VkDescriptorSet last_material{};
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto& light = local_lights_[first_point + i];
            const glm::vec3 eye(light.position_range);
            const float radius = light.position_range.w;
            const auto in_range = [&](const auto& caster) {
                const auto delta = glm::max(glm::abs(caster.bounds.center - eye) - caster.bounds.extent, glm::vec3(0));
                return glm::dot(delta, delta) <= radius * radius;
            };
            if (!camera.intersects(Bounds{eye, glm::vec3(radius)})) {
                // Keep a static cube across camera turns. Invalidate both a
                // vacated footprint and a caster entering while off screen.
                if (point_shadow_valid_[i] && casters_changed &&
                    (point_shadow_dynamic_[i] || std::ranges::any_of(movers,
                        [&](const auto& caster) { return caster.moving && in_range(caster); })))
                    point_shadow_valid_[i] = false;
                continue;
            }
            if (point_shadow_valid_[i] && !point_shadow_dynamic_[i] &&
                std::ranges::none_of(movers, in_range)) continue;
            point_candidates_.clear();
            bool moving = false;
            for (std::uint32_t c = 0; c < point_casters_.size(); ++c) {
                const auto& caster = point_casters_[c];
                if (!in_range(caster)) continue;
                const auto& draw = editor_model_draws_[caster.draw];
                const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
                if (editor_model_assets_[draw.asset_index].active_card && part.impostor_sphere.w != 0.F) {
                    const auto& m = caster.model;
                    const auto center = glm::vec3(m*glm::vec4(glm::vec3(part.impostor_sphere),1));
                    const auto scale = lod_transform_scale(glm::row(m,0),glm::row(m,1),glm::row(m,2));
                    const auto r = std::abs(part.impostor_sphere.w)*scale;
                    const auto d = glm::abs(eye-center);
                    const float depth = std::max({d.x,d.y,d.z})-r;
                    const bool card = visibility_settings_.lod && depth>0.F && r*tile <=
                        depth*visibility_settings_.impostor_diameter_pixels*part.impostor_diameter_scale*caster.impostor_scale;
                    if (card != is_card(part.impostor_type)) continue;
                }
                point_candidates_.push_back(c);
                moving |= caster.moving;
            }
            // Refresh once more when the last moving object leaves this volume.
            if (point_shadow_valid_[i] && !moving && !point_shadow_dynamic_[i]) continue;
            std::uint8_t moving_faces = 0;
            const int x = static_cast<int>((i * 6U % point_shadow_grid) * tile);
            const int y = static_cast<int>((i * 6U / point_shadow_grid) * tile);
            const float near_z = light.spot_scale_offset.x;
            const float q = radius / (radius - near_z);
            for (int face = 0; face < 6; ++face) {
                const int axis = face / 2, u = (axis + 1) % 3, v = (axis + 2) % 3;
                const float sign = (face & 1) ? -1.F : 1.F;
                // Same axis order and two percent guard band as point_visibility.glsl.
                glm::mat4 p(0.F);
                p[u][0] = .96F;
                p[v][1] = .96F;
                p[axis][2] = sign * q;
                p[axis][3] = sign;
                p[3] = glm::vec4(-.96F * eye[u], -.96F * eye[v], (-sign * eye[axis] - near_z) * q,
                                 -sign * eye[axis]);
                const ViewFrustum frustum(p);
                const auto bit = static_cast<std::uint8_t>(1U << face);
                if (moving && std::ranges::any_of(point_candidates_, [&](std::uint32_t index) {
                    const auto& caster = point_casters_[index];
                    return caster.moving && frustum.intersects(caster.bounds);
                })) moving_faces |= bit;
                if (point_shadow_valid_[i] && ((moving_faces | point_shadow_dynamic_[i]) & bit) == 0)
                    continue;
                if (point_shadow_layout_ != write) begin();
                GraphicsPipeline* bound_point = nullptr;
                VkCullModeFlags last_cull = ~0U;
                const VkRect2D scissor{{x + face * static_cast<int>(tile), y}, {tile, tile}};
                if (!first) {
                    const VkClearAttachment clear{.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                        .clearValue = {.depthStencil = {1.F, 0}}};
                    const VkClearRect rect{scissor, 0, 1};
                    vkCmdClearAttachments(command, 1, &clear, 1, &rect);
                }
                const VkViewport viewport{static_cast<float>(scissor.offset.x), static_cast<float>(y),
                    static_cast<float>(tile), static_cast<float>(tile), 0.F, 1.F};
                vkCmdSetViewport(command, 0, 1, &viewport);
                vkCmdSetScissor(command, 0, 1, &scissor);
                vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                                        0, 1, &frame.scene_descriptor_set, 0, nullptr);
                unsigned run_draw = 0, run_source = 0, run_count = 0, run_first = 0, run_instances = 0;
                const auto flush = [&] {
                    if (run_instances) vkCmdDrawIndexed(command, run_count, run_instances, run_first,
                                                       editor_model_draws_[run_draw].vertex_offset, run_source);
                    run_instances = 0;
                };
                for (const auto c : point_candidates_) {
                    const auto& caster = point_casters_[c];
                    if (!frustum.intersects(caster.bounds)) continue;
                    const auto& draw = editor_model_draws_[caster.draw];
                    const auto& asset = editor_model_assets_[draw.asset_index];
                    const auto& part = asset.submeshes[draw.submesh_index];
                    const bool card = is_card(part.impostor_type);
                    const bool relief = !card && draw.tessellation.enabled() &&
                        (draw.coverage & material_coverage_alpha_mask_bit);
                    const bool opaque = !card && !(draw.coverage & material_coverage_alpha_mask_bit);
                    auto* desired = card ? point_shadow_pipeline_->card :
                        relief ? point_cutout_spom_pipeline_ :
                        opaque ? point_shadow_pipeline_->opaque : point_shadow_pipeline_;
                    auto first_index = draw.first_index;
                    auto index_count = draw.index_count;
                    const auto distance = glm::abs(eye-caster.bounds.center) - caster.bounds.extent;
                    const float nearest = std::max({distance.x, distance.y, distance.z});
                    if (opaque && !caster.moving && visibility_settings_.lod && nearest > near_z) {
                        const auto& m = caster.model;
                        const float pixels = .48F * tile * lod_transform_scale(glm::row(m,0),glm::row(m,1),glm::row(m,2));
                        for (unsigned lod=1; lod<model_lod_count; ++lod) {
                            if (part.lod_count[lod] && part.lod_count[lod] < index_count &&
                                part.lod_error[lod]*pixels <= .25F*nearest) {
                                first_index = part.lod_first[lod];
                                index_count = part.lod_count[lod];
                            }
                        }
                    }
                    const bool cull_shell = opaque && part.closed_shadow_shell && !caster.moving &&
                        !(draw.coverage & material_coverage_two_sided_bit) && first_index == part.first_index &&
                        index_count == part.index_count && nearest > near_z && glm::determinant(glm::mat3(caster.model)) > 0.F;
                    const VkCullModeFlags cull = !cull_shell ? VK_CULL_MODE_NONE :
                        (face & 1) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
                    if (run_instances && caster.draw == run_draw && caster.source == run_source + run_instances &&
                        first_index == run_first && index_count == run_count && last_cull == cull) {
                        ++run_instances;
                        continue;
                    }
                    flush();
                    if (last_cull != cull) { vkCmdSetCullMode(command, cull); last_cull = cull; }
                    if (desired != bound_point) { desired->bind(command); bound_point = desired; }
                    if (card) {
                        const auto& m = caster.model;
                        const auto center = glm::vec3(m*glm::vec4(glm::vec3(part.impostor_sphere),1));
                        const glm::vec3 a(m[0]), b(m[1]), d(m[2]);
                        const auto delta = (eye-center)*(glm::dot(a,glm::cross(b,d))<0.F ? -1.F : 1.F);
                        const float r = -part.impostor_sphere.w *
                            lod_transform_scale(glm::row(m,0),glm::row(m,1),glm::row(m,2));
                        const auto distance = glm::abs(delta);
                        const float near_depth = std::max({distance.x,distance.y,distance.z}) - r;
                        const glm::vec4 local{glm::dot(delta, glm::cross(b, d)), glm::dot(delta, glm::cross(d, a)),
                                              glm::dot(delta, glm::cross(a, b)), r*tile/std::max(near_depth, 1.e-6F)};
                        vkCmdPushConstants(command,pipeline_layout_,stages,80,sizeof(local),&local);
                    }
                    if (relief) push_spom(command, draw);
                    const auto mvp = card ? p * caster.model : p;
                    vkCmdPushConstants(command, pipeline_layout_, stages, 16, sizeof(mvp), &mvp);
                    const auto coverage = card ? draw.coverage |
                        (static_cast<unsigned>(visibility_settings_.impostor_quality) << 19U) : draw.coverage;
                    if (!opaque) {
                        vkCmdPushConstants(command, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                                           12, sizeof(coverage), &coverage);
                        if (last_material != draw.material_descriptor_set) {
                            last_material = draw.material_descriptor_set;
                            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                                1, 1, &last_material, 0, nullptr);
                        }
                    }
                    const VkBuffer vertices = draw.uses_skinned_pool && skinned_vertex_pool_[0].handle() != VK_NULL_HANDLE
                        ? skinned_vertex_pool_[skinning_pool_parity_].handle() : asset.vertex_buffer.handle();
                    constexpr VkDeviceSize offset = 0;
                    if (vertices != last_vertex) {
                        last_vertex = vertices;
                        vkCmdBindVertexBuffers(command, 0, 1, &vertices, &offset);
                    }
                    if (asset.index_buffer.handle() != last_index) {
                        last_index = asset.index_buffer.handle();
                        vkCmdBindIndexBuffer(command, last_index, 0, VK_INDEX_TYPE_UINT32);
                    }
                    if (card || relief) {
                        vkCmdDrawIndexed(command, index_count, 1, first_index, draw.vertex_offset,
                                         relief ? caster.source : 0U);
                    } else {
                        run_draw = caster.draw;
                        run_source = caster.source;
                        run_count = index_count;
                        run_first = first_index;
                        run_instances = 1;
                    }
                }
                flush();
            }
            point_shadow_dynamic_[i] = moving_faces;
            point_shadow_valid_[i] = true;
        }
    }
#else
    (void)frame;
#endif
    if (point_shadow_layout_ != write) return;
    vkCmdEndRendering(command);
    transition_image(command, point_shadow_map_.image(), VK_IMAGE_ASPECT_DEPTH_BIT, write, read, tests,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, sample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    point_shadow_layout_ = read;
}

void VulkanRenderer::record_shadow_map(VkCommandBuffer command_buffer, FrameContext &frame) {
    const unsigned cascades = lighting_settings_.dynamic ? 4U : 1U;
    const std::uint32_t all_cascades = (1U << cascades) - 1U;
    const auto& atlas = shadow_for(frame_index_);
    auto& atlas_layout = live_shadow_layout();
    const std::uint32_t update_mask = shadow_update_mask();
    if (update_mask == 0) return;
    const VkExtent2D extent{atlas.width(), atlas.height()};
    std::uint32_t reuse_mask = 0U;
#if NANE_EDITOR_ENABLED
    // The CPU fallback can pick camera-dependent LODs. Cache only the path
    // with independent light-space visibility and per-cascade LOD selection.
    if (static_shadow_map_ && cascades == 4 && frame.shadow_gpu_visibility &&
        !cluster_stride_words_ && (!skinned_node_slots_.empty() || moving_shadow_casters_)) {
        const glm::vec3 sun(lighting_uniforms_.sun_direction_intensity);
        const bool foliage_distance_active =
            foliage_card_instances_ != 0U &&
            visibility_settings_.foliage_alpha.mode == FoliageAlphaMode::distance;
        const bool foliage_changed =
            foliage_card_instances_ != 0U &&
            (visibility_settings_.foliage_alpha.mode != static_shadow_foliage_mode_ ||
             (foliage_distance_active &&
              (visibility_settings_.foliage_alpha.distance_m != static_shadow_foliage_distance_ ||
               frame.rendered_camera_position != static_shadow_foliage_camera_)));
        if (sun != static_shadow_sun_ || foliage_changed) {
            static_shadow_valid_ = static_shadow_seen_ = static_shadow_clean_live_mask_ = 0;
        }
        static_shadow_sun_ = sun;
        static_shadow_foliage_mode_ = visibility_settings_.foliage_alpha.mode;
        static_shadow_foliage_distance_ = visibility_settings_.foliage_alpha.distance_m;
        static_shadow_foliage_camera_ = frame.rendered_camera_position;
        for (unsigned c = 0; c < cascades; ++c) {
            const auto bit = 1U << c;
            const auto& matrix = lighting_uniforms_.shadow_matrices[c];
            if (!(update_mask & bit)) continue;
            // A moving camera may replace every tile on every frame. Wait for
            // a second identical projection before paying for the static pass.
            if ((static_shadow_seen_ & bit) && matrix == static_shadow_matrices_[c])
                reuse_mask |= bit;
            else {
                static_shadow_valid_ &= ~bit;
                static_shadow_clean_live_mask_ &= ~bit;
            }
            static_shadow_matrices_[c] = matrix;
            static_shadow_seen_ |= bit;
        }
    } else {
        static_shadow_valid_ = static_shadow_seen_ = static_shadow_clean_live_mask_ = 0;
    }
#endif
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto writes = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    constexpr auto reads = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    const auto render_tiles = [&](bool rigid_only, std::uint32_t mask, bool load) {
        const auto& target = rigid_only ? static_shadow_map_ : atlas;
        const bool partial = load;
        const VkRenderingAttachmentInfo depth_attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = target.view(),
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = partial ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = VkClearValue{.depthStencil = {1.0F, 0}},
        };
        const VkRenderingInfo rendering_info{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, extent},
            .layerCount = 1,
            .pDepthAttachment = &depth_attachment,
        };
        vkCmdBeginRendering(command_buffer, &rendering_info);
        for (unsigned cascade = 0; cascade < cascades; ++cascade) {
            if ((mask & (1U << cascade)) == 0) continue;
            const bool restored = !rigid_only && (reuse_mask & (1U << cascade));
            const unsigned tile = cascades == 4 ? extent.width / 2 : extent.width;
            const unsigned x = cascades == 4 ? (cascade % 2) * tile : 0,
                           y = cascades == 4 ? (cascade / 2) * tile : 0;
            if (partial && !restored) {
                const VkClearAttachment clear{
                    .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                    .clearValue = VkClearValue{.depthStencil = {1.0F, 0}}};
                const VkClearRect rectangle{
                    .rect = {{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y)}, {tile, tile}},
                    .baseArrayLayer = 0, .layerCount = 1};
                vkCmdClearAttachments(command_buffer, 1, &clear, 1, &rectangle);
            }
            if (!rigid_only) ++lighting_statistics_.shadow_tiles;
            const auto &matrix =
                cascades == 4 ? lighting_uniforms_.shadow_matrices[cascade] : light_view_projection_;
            shadow_wind_clock_.at(cascade) = gpu_grass_elapsed_seconds_;
            const VkShaderStageFlags shadow_push_stages =
                mesh_stages() |
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
            vkCmdPushConstants(command_buffer, pipeline_layout_, shadow_push_stages, 16, 64,
                               &matrix);
            const VkViewport viewport{
                .x = static_cast<float>(x),
                .y = static_cast<float>(y),
                .width = static_cast<float>(tile),
                .height = static_cast<float>(tile),
                .minDepth = 0.0F,
                .maxDepth = 1.0F,
            };
            const VkRect2D scissor{{static_cast<int>(x), static_cast<int>(y)}, {tile, tile}};
            vkCmdSetViewport(command_buffer, 0, 1, &viewport);
            vkCmdSetScissor(command_buffer, 0, 1, &scissor);
            vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                                    0, 1, &frame.scene_descriptor_set, 0, nullptr);
            const VkDeviceSize vertex_offset = 0;
            const bool render_shadow_terrain =
                fixture_ != RenderFixture::material_spheres &&
                fixture_ != RenderFixture::subsurface_profiles &&
                (!authored_scene_enabled_ || editor_terrain_visible_);
            if (!rigid_only && snow_surface_.drawable()) {
                terrain_shadow_pipeline_->bind(command_buffer);
                draw_snow(command_buffer,snow_surface_,snow_indices_.handle(),frame,snow_mesher_,frame_index_,bg_snow_enabled());
            }
            if ((rigid_only || !restored) && render_shadow_terrain) {
                terrain_shadow_pipeline_->bind(command_buffer);
                const VkBuffer vertex_buffer = terrain_vertex_buffer_.handle();
                vkCmdBindVertexBuffers(command_buffer, 0, 1, &vertex_buffer, &vertex_offset);
                vkCmdBindIndexBuffer(command_buffer, terrain_index_buffer_.handle(), 0,
                                     VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(command_buffer, terrain_index_count, 1, 0, 0, 0);
            }
#if NANE_EDITOR_ENABLED
            if (authored_scene_enabled_ && visibility_settings_.dynamic_shadows) {
                const bool has_builtin_casters = editor_ground_count_ != 0U || editor_cube_count_ != 0U;
                std::optional<ViewFrustum> caster_frustum;
                if (!gpu_visibility_active_ && visibility_settings_.frustum &&
                    packet_document_revision_ == editor_scene_revision_ && world_bounds_.size() == scene_metadata_.size()) {
                    auto padded_light = matrix;
                    const float guard = 4.F / static_cast<float>(std::max(tile, 16U));
                    for (int c = 0; c < 4; ++c) {
                        auto& column = padded_light[c];
                        column.x *= 1.F - guard;
                        column.y *= 1.F - guard;
                    }
                    caster_frustum.emplace(padded_light);
                }
                if (!rigid_only && has_builtin_casters) {
                    authored_shadow_pipeline_->bind(command_buffer);
                    const VkBuffer cubes = vertex_buffer_.handle();
                    vkCmdBindVertexBuffers(command_buffer, 0, 1, &cubes, &vertex_offset);
                    vkCmdBindIndexBuffer(command_buffer, index_buffer_.handle(), 0, VK_INDEX_TYPE_UINT16);
                    const VkDeviceSize cascade_indirect_base =
                        VkDeviceSize{cascade} * visibility_groups_.size() * model_lod_count *
                        sizeof(VkDrawIndexedIndirectCommand);
                    // Builtins and deforming terrain are always drawn over the cache.
                    if (frame.shadow_gpu_visibility) {
                        if (context_->multi_draw_indirect()) {
                            vkCmdDrawIndexedIndirect(
                                command_buffer, frame.visibility.shadow_indirect.handle(),
                                cascade_indirect_base, 2U,
                                static_cast<std::uint32_t>(
                                    model_lod_count * sizeof(VkDrawIndexedIndirectCommand)));
                        } else {
                            vkCmdDrawIndexedIndirect(
                                command_buffer, frame.visibility.shadow_indirect.handle(),
                                cascade_indirect_base, 1U, sizeof(VkDrawIndexedIndirectCommand));
                            vkCmdDrawIndexedIndirect(
                                command_buffer, frame.visibility.shadow_indirect.handle(),
                                cascade_indirect_base +
                                    model_lod_count * sizeof(VkDrawIndexedIndirectCommand),
                                1U, sizeof(VkDrawIndexedIndirectCommand));
                        }
                    } else {
                        if (editor_ground_count_) {
                            vkCmdDrawIndexed(command_buffer, plane_index_count, 1, plane_first_index,
                                             plane_vertex_offset, 0);
                        }
                        if (editor_cube_count_) {
                            vkCmdDrawIndexed(command_buffer, cube_index_count, editor_cube_count_, 0, 0,
                                             editor_ground_count_);
                        }
                    }
                }
                const VkDeviceSize cascade_indirect_base =
                    VkDeviceSize{cascade} * visibility_groups_.size() * model_lod_count *
                    sizeof(VkDrawIndexedIndirectCommand);
                GraphicsPipeline* bound_model_shadow_pipeline = nullptr;
                VkDescriptorSet bound_shadow_material_set = VK_NULL_HANDLE;
                VkCullModeFlags shadow_cull = VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
                std::optional<std::uint32_t> shadow_coverage;
                std::size_t bound_shadow_asset_index = std::numeric_limits<std::size_t>::max();
                const auto& cascade_draw_indices =
                    restored ? dynamic_shadow_cascade_draws_[cascade] : shadow_model_draw_order_;
                for (std::uint32_t coverage_pass = 0U; coverage_pass < 2U; ++coverage_pass) {
                    for (const std::uint32_t draw_index : cascade_draw_indices) {
                        const auto &draw = editor_model_draws_[draw_index];
                        if ((rigid_only && !draw.static_caster) || (restored && draw.static_caster)) continue;
                        if (caster_frustum && draw.instance_count == 1U &&
                            !caster_frustum->intersects(world_bounds_[draw.first_instance])) continue;
                        if ((draw.coverage & material_coverage_transparent_mask) != 0U) continue;
                        const bool alpha_masked_draw =
                            (draw.coverage & material_coverage_alpha_mask_bit) != 0U;
                        if (alpha_masked_draw != (coverage_pass == 1U)) continue;
                        const bool spom_draw =
                            draw.tessellation.enabled();
                        GraphicsPipeline* const desired_pipeline = model_geometry_pipeline(spom_draw
                            ? spom_model_shadow_pipeline_
                            : model_shadow_pipeline_, draw);
                        if (desired_pipeline != bound_model_shadow_pipeline) {
                            desired_pipeline->bind(command_buffer);
                            bound_model_shadow_pipeline = desired_pipeline;
                        }
                        const VkCullModeFlags cull = (draw.coverage & material_coverage_two_sided_bit)
                            ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
                        if (shadow_cull != cull) {
                            vkCmdSetCullMode(command_buffer, cull);
                            shadow_cull = cull;
                        }
                        if (desired_pipeline != model_shadow_pipeline_->opaque) {
                            auto coverage = foliage_draw_coverage(draw.coverage, visibility_settings_.foliage_alpha.mode);
                            if (is_card(editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index].impostor_type))
                                coverage |= static_cast<unsigned>(visibility_settings_.impostor_quality) << 19U;
                            if (shadow_coverage != coverage) {
                                vkCmdPushConstants(command_buffer, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                   12U, sizeof(coverage), &coverage);
                                shadow_coverage = coverage;
                            }
                        }
                        if (draw.material_descriptor_set != bound_shadow_material_set) {
                            vkCmdBindDescriptorSets(
                                command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                pipeline_layout_, 1U, 1U,
                                &draw.material_descriptor_set, 0U, nullptr);
                            bound_shadow_material_set = draw.material_descriptor_set;
                        }
                        if (spom_draw) {
                            push_spom(command_buffer, draw);
                        }
                        const auto &asset = editor_model_assets_[draw.asset_index];
                        const VkBuffer shadow_vb =
                            draw.uses_skinned_pool && skinned_vertex_pool_[0].handle() != VK_NULL_HANDLE
                                ? skinned_vertex_pool_[skinning_pool_parity_].handle()
                                : asset.vertex_buffer.handle();
                        const std::uint64_t shadow_bind_key =
                            (static_cast<std::uint64_t>(draw.asset_index) << 1U) |
                            (draw.uses_skinned_pool ? 1ULL : 0ULL);
                        if (shadow_bind_key != bound_shadow_asset_index) {
                            vkCmdBindVertexBuffers(command_buffer, 0, 1, &shadow_vb, &vertex_offset);
                            vkCmdBindIndexBuffer(command_buffer, asset.index_buffer.handle(), 0,
                                                 VK_INDEX_TYPE_UINT32);
                            bound_shadow_asset_index = shadow_bind_key;
                        }
                        if (frame.shadow_gpu_visibility && draw_clusters(command_buffer, frame.visibility, draw_index, cascade + 1U)) {
                            continue;
                        }
                        if (frame.shadow_gpu_visibility) {
                            const VkDeviceSize group_base =
                                cascade_indirect_base +
                                (draw_index + 2U) * model_lod_count *
                                    sizeof(VkDrawIndexedIndirectCommand);
                            if (spom_draw || (draw.uses_skinned_pool && !asset.skinned_lods)) {
                                vkCmdDrawIndexedIndirect(
                                    command_buffer, frame.visibility.shadow_indirect.handle(),
                                    group_base, 1U, sizeof(VkDrawIndexedIndirectCommand));
                            } else {
                                const auto &submesh = asset.submeshes[draw.submesh_index];
                                std::uint32_t contiguous_lods = 0U;
                                bool sparse = false;
                                for (std::size_t lod = 0U; lod < model_lod_count; ++lod) {
                                    if (submesh.lod_count[lod] > 0U) {
                                        if (lod == contiguous_lods) {
                                            ++contiguous_lods;
                                        } else {
                                            sparse = true;
                                        }
                                    }
                                }
                                if (context_->multi_draw_indirect() && !sparse &&
                                    contiguous_lods > 0U) {
                                    vkCmdDrawIndexedIndirect(
                                        command_buffer, frame.visibility.shadow_indirect.handle(),
                                        group_base, contiguous_lods,
                                        sizeof(VkDrawIndexedIndirectCommand));
                                } else {
                                    for (std::size_t lod = 0U; lod < model_lod_count; ++lod) {
                                        if (submesh.lod_count[lod] > 0U) {
                                            vkCmdDrawIndexedIndirect(
                                                command_buffer,
                                                frame.visibility.shadow_indirect.handle(),
                                                group_base +
                                                    lod * sizeof(VkDrawIndexedIndirectCommand),
                                                1U, sizeof(VkDrawIndexedIndirectCommand));
                                        }
                                    }
                                }
                            }
                        } else if (asset.active_card &&
                                   asset.submeshes[draw.submesh_index].impostor_sphere.w != 0.F) {
                            // The non-indirect path has no per-cascade compacted indices.
                            // Coalesce adjacent instances selecting the same representation.
                            const auto& part = asset.submeshes[draw.submesh_index];
                            const float pixels = float(tile)*std::max(glm::length(glm::vec3(glm::row(matrix,0))),
                                                                      glm::length(glm::vec3(glm::row(matrix,1))));
                            const auto end = draw.first_instance + draw.instance_count;
                            auto begin = draw.first_instance;
                            for (auto j=begin; j<end; ++j) {
                                const auto& inst = editor_scene_instances_[j];
                                const auto id = scene_metadata_[j].id;
                                const auto rows = id && runtime_transforms_.contains(id) ? runtime_transforms_.current(id)
                                    : TransformRows{inst.model_row_0,inst.model_row_1,inst.model_row_2};
                                const float scale = lod_transform_scale(rows.x,rows.y,rows.z);
                                const bool card = visibility_settings_.lod && std::abs(part.impostor_sphere.w)*scale*pixels <=
                                    visibility_settings_.impostor_diameter_pixels*part.impostor_diameter_scale*scene_metadata_[j].lod.impostor_scale;
                                if (card == is_card(part.impostor_type)) continue;
                                if (begin<j) vkCmdDrawIndexed(command_buffer,draw.index_count,j-begin,draw.first_index,draw.vertex_offset,begin);
                                begin = j+1;
                            }
                            if (begin<end) vkCmdDrawIndexed(command_buffer,draw.index_count,end-begin,draw.first_index,draw.vertex_offset,begin);
                        } else if (draw.uses_skinned_pool && asset.skinned_lods && !gpu_visibility_active_ &&
                                   draw.first_instance < instance_lods_.size()) {
                            const auto& part = asset.submeshes[draw.submesh_index];
                            const auto lod = instance_lods_[draw.first_instance];
                            vkCmdDrawIndexed(command_buffer, part.lod_count[lod], draw.instance_count,
                                             part.lod_first[lod], draw.vertex_offset, draw.first_instance);
                        } else {
                            vkCmdDrawIndexed(command_buffer, draw.index_count, draw.instance_count,
                                             draw.first_index, draw.vertex_offset, draw.first_instance);
                        }
                    }
                }
            }
            if (!authored_scene_enabled_)
#endif
            {
                scene_shadow_pipeline_->bind(command_buffer);
                const VkBuffer sample_vertex_buffer = pbr_sample_vertex_buffer_.handle();
                vkCmdBindVertexBuffers(command_buffer, 0, 1, &sample_vertex_buffer, &vertex_offset);
                vkCmdBindIndexBuffer(command_buffer, pbr_sample_index_buffer_.handle(), 0,
                                     VK_INDEX_TYPE_UINT16);
                vkCmdDrawIndexed(command_buffer, pbr_sample_index_count, pbr_sample_instance_count_, 0, 0,
                                 demo_sample_first_instance);
            }
        }
        vkCmdEndRendering(command_buffer);
    };

    const auto populate = reuse_mask & ~static_shadow_valid_;
    if (populate) {
        const bool load = static_shadow_layout_ != VK_IMAGE_LAYOUT_UNDEFINED && populate != all_cascades;
        transition_image(command_buffer, static_shadow_map_.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
            static_shadow_layout_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, tests, reads | writes);
        render_tiles(true, populate, load);
        transition_image(command_buffer, static_shadow_map_.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            tests, writes, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        static_shadow_layout_ = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        static_shadow_valid_ |= populate;
        static_shadow_clean_live_mask_ &= ~populate;
        peer_clean_mask_ &= ~populate;
    }

    std::uint32_t cascade_has_dynamic = 0U;
    std::uint32_t copy_mask = 0U;
    std::uint32_t live_render_mask = update_mask;
#if NANE_EDITOR_ENABLED
    if (reuse_mask) {
        for (auto& cascade_draws : dynamic_shadow_cascade_draws_) {
            cascade_draws.clear();
        }
        std::array<std::optional<ViewFrustum>, 4U> reuse_frustums{};
        const auto tile = std::max(extent.width / 2U, 16U);
        const float guard = 4.F / static_cast<float>(tile);
        for (unsigned c = 0; c < 4U; ++c) {
            if ((reuse_mask & (1U << c)) == 0U) continue;
            auto padded_light = lighting_uniforms_.shadow_matrices[c];
            for (int col = 0; col < 4; ++col) {
                auto& column = padded_light[col];
                column.x *= 1.F - guard;
                column.y *= 1.F - guard;
            }
            reuse_frustums[c].emplace(padded_light);
        }
        const bool can_cull_dynamic =
            editor_scene_instances_.size() == scene_metadata_.size() &&
            !editor_scene_instances_.empty();
        if (authored_scene_enabled_ && visibility_settings_.dynamic_shadows) {
            for (const std::uint32_t draw_index : shadow_model_draw_order_) {
                const auto& draw = editor_model_draws_[draw_index];
                if (draw.static_caster || (draw.coverage & material_coverage_transparent_mask) != 0U) {
                    continue;
                }
                std::uint32_t hits = reuse_mask;
                if (can_cull_dynamic && draw.instance_count > 0U && draw.instance_count <= 64U) {
                    hits = 0U;
                    const std::size_t end_instance = std::min(
                        std::size_t{draw.first_instance} + draw.instance_count, editor_scene_instances_.size());
                    // Transform once per instance. The first hit in a cascade
                    // admits the whole batch, so only test remaining frustums.
                    for (std::size_t src = draw.first_instance; src < end_instance && hits != reuse_mask; ++src) {
                        const Bounds local = src < visibility_sources_.size()
                            ? Bounds{glm::vec3(visibility_sources_[src].center),
                                     glm::vec3(visibility_sources_[src].extent)}
                            : scene_metadata_[src].local_bounds;
                        const auto& instance = editor_scene_instances_[src];
                        const auto id = scene_metadata_[src].id;
                        const auto rows = id && runtime_transforms_.contains(id)
                            ? runtime_transforms_.current(id)
                            : TransformRows{instance.model_row_0, instance.model_row_1, instance.model_row_2};
                        const auto world = transform_bounds(local, rows.x, rows.y, rows.z);
                        for (auto mask = reuse_mask & ~hits; mask; mask &= mask - 1U) {
                            const auto c = std::countr_zero(mask);
                            if (reuse_frustums[c]->intersects(world)) hits |= 1U << c;
                        }
                    }
                }
                for (auto mask = hits; mask; mask &= mask - 1U)
                    dynamic_shadow_cascade_draws_[std::countr_zero(mask)].push_back(draw_index);
            }
        }
        const bool has_dynamic_non_models =
            (snow_surface_.drawable()) ||
            (authored_scene_enabled_ && visibility_settings_.dynamic_shadows &&
             (editor_ground_count_ != 0U || editor_cube_count_ != 0U)) ||
            !authored_scene_enabled_;
        for (unsigned c = 0; c < 4U; ++c) {
            const auto bit = 1U << c;
            if ((reuse_mask & bit) && (has_dynamic_non_models || !dynamic_shadow_cascade_draws_[c].empty())) {
                cascade_has_dynamic |= bit;
            }
        }
        const std::uint32_t non_reused_mask = update_mask & ~reuse_mask;
        live_render_mask = non_reused_mask | cascade_has_dynamic;
        copy_mask = reuse_mask & (cascade_has_dynamic | populate | ~static_shadow_clean_live_mask_);
        static_shadow_clean_live_mask_ &= ~(non_reused_mask | cascade_has_dynamic | populate);
        static_shadow_clean_live_mask_ |= (copy_mask & ~cascade_has_dynamic);
    } else {
        static_shadow_clean_live_mask_ &= ~update_mask;
    }
#endif

    // The live atlas receives the exact rigid depths before moving casters use
    // ordinary LESS tests. A single queue orders both atlases across frames.
    const bool initialized = atlas_layout != VK_IMAGE_LAYOUT_UNDEFINED;
    if (copy_mask == 0U && live_render_mask == 0U && initialized) {
#if NANE_EDITOR_ENABLED
        foliage_shadow_camera_ = frame.rendered_camera_position;
#endif
        shadow_dirty_ = false;
        shadow_matrix_dirty_mask_ = 0;
        return;
    }
    const VkImageLayout initial_dst_layout =
        copy_mask != 0U ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                        : (live_render_mask != 0U ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL
                                                  : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
    constexpr auto shadow_sample_stages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    transition_image(command_buffer, atlas.image(), VK_IMAGE_ASPECT_DEPTH_BIT, atlas_layout,
        initial_dst_layout,
        initialized && !shadow_peer_ ? shadow_sample_stages : VK_PIPELINE_STAGE_2_NONE,
        initialized && !shadow_peer_ ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_NONE,
        copy_mask != 0U ? VK_PIPELINE_STAGE_2_COPY_BIT
                        : (live_render_mask != 0U ? tests : shadow_sample_stages),
        copy_mask != 0U ? VK_ACCESS_2_TRANSFER_WRITE_BIT
                        : (live_render_mask != 0U ? (reads | writes) : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
    if (copy_mask != 0U) {
        std::array<VkImageCopy, 4> regions{};
        std::uint32_t count = 0;
        const auto tile = extent.width / 2U;
        for (unsigned c = 0; c < 4; ++c) {
            if (!(copy_mask & (1U << c))) continue;
            const VkOffset3D offset{static_cast<int>((c % 2U) * tile), static_cast<int>((c / 2U) * tile), 0};
            constexpr VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            regions[count++] = {layer, offset, layer, offset, {tile, tile, 1}};
        }
        vkCmdCopyImage(command_buffer, static_shadow_map_.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       atlas.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions.data());
        transition_image(command_buffer, atlas.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            live_render_mask != 0U ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL
                                   : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            live_render_mask != 0U ? tests : shadow_sample_stages,
            live_render_mask != 0U ? (reads | writes) : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    if (live_render_mask != 0U) {
        render_tiles(false, live_render_mask, (reuse_mask & live_render_mask) != 0U || live_render_mask != all_cascades);
        transition_image(
            command_buffer, atlas.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, shadow_sample_stages,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    atlas_layout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
#if NANE_EDITOR_ENABLED
    foliage_shadow_camera_ = frame.rendered_camera_position;
#endif
    shadow_dirty_ = false;
    shadow_matrix_dirty_mask_ = 0;
    ++lighting_statistics_.shadow_passes;
    lighting_statistics_.last_shadow_mask = update_mask;
}

void VulkanRenderer::upload_to_device_buffer(GpuBuffer &destination,
                                       const std::span<const std::byte> bytes,
                                       const VkDeviceSize destination_offset) {
    if (destination_offset > destination.size() ||
        bytes.size_bytes() > destination.size() - destination_offset)
        fatal("Buffer upload exceeds destination range");
    GpuBuffer staging;
    std::optional<ImmediateSubmission> submission;
    VkDeviceSize source_offset = 0;
    VkBuffer source = asset_upload_.buffer();
    VkCommandBuffer command_buffer = asset_upload_.command_buffer();
    if (asset_upload_.recording()) {
        source_offset = asset_upload_.stage(bytes);
    } else {
        staging.create(*context_, static_cast<VkDeviceSize>(bytes.size_bytes()),
                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                           VMA_ALLOCATION_CREATE_MAPPED_BIT,
                       "staging buffer");
        staging.write(bytes);
        submission.emplace(*context_);
        source = staging.handle();
        command_buffer = submission->command_buffer();
    }
    const VkBufferCopy copy{
        .srcOffset = source_offset,
        .dstOffset = destination_offset,
        .size = static_cast<VkDeviceSize>(bytes.size_bytes()),
    };
    vkCmdCopyBuffer(command_buffer, source, destination.handle(), 1, &copy);
    const VkBufferMemoryBarrier2 ready_for_device_reads{
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
                        model_shader_stages() | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                         VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = destination.handle(),
        .offset = destination_offset,
        .size = copy.size,
    };
    const VkDependencyInfo dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1U,
        .pBufferMemoryBarriers = &ready_for_device_reads,
    };
    vkCmdPipelineBarrier2(command_buffer, &dependency);
    if (submission) {
        submission->submit_and_wait();
    }
}

void VulkanRenderer::upload_to_device_texture(
    GpuTexture& destination,
    const std::span<const std::byte> pixels,
    const std::uint32_t bytes_per_pixel,
    const std::string_view debug_name,
    const std::span<const std::size_t> precomputed_mip_offsets) {
    if (bytes_per_pixel == 0U) {
        fatal("Texture upload bytes-per-pixel must be non-zero.");
    }
    const bool block_compressed = destination.format() >= VK_FORMAT_BC1_RGB_UNORM_BLOCK &&
        destination.format() <= VK_FORMAT_BC7_SRGB_BLOCK;
    const auto compute_level_bytes = [&](const std::uint32_t lw, const std::uint32_t lh) -> std::uint64_t {
        if (block_compressed) {
            return ((static_cast<std::uint64_t>(lw) + 3ULL) / 4ULL) *
                ((static_cast<std::uint64_t>(lh) + 3ULL) / 4ULL) *
                bytes_per_pixel;
        }
        return static_cast<std::uint64_t>(lw) *
            static_cast<std::uint64_t>(lh) *
            bytes_per_pixel;
    };
    const bool has_precomputed_mips =
        !precomputed_mip_offsets.empty() &&
        precomputed_mip_offsets.size() == destination.mip_levels() &&
        destination.mip_levels() > 1U &&
        destination.depth() == 1U;
    if (block_compressed && destination.mip_levels() > 1U && !has_precomputed_mips) {
        fatal("Block-compressed mipmapped textures require precomputed mip levels.");
    }
    std::uint64_t expected_bytes = block_compressed
        ? compute_level_bytes(destination.width(), destination.height())
        : static_cast<std::uint64_t>(destination.width()) *
            static_cast<std::uint64_t>(destination.height()) *
            static_cast<std::uint64_t>(destination.depth()) *
            bytes_per_pixel;
    if (has_precomputed_mips) {
        expected_bytes = 0ULL;
        std::uint32_t lw = destination.width();
        std::uint32_t lh = destination.height();
        for (std::uint32_t level = 0U; level < destination.mip_levels(); ++level) {
            const std::uint64_t level_bytes = compute_level_bytes(lw, lh);
            if (precomputed_mip_offsets[level] > pixels.size_bytes() ||
                level_bytes > pixels.size_bytes() - precomputed_mip_offsets[level]) {
                fatal("Precomputed mipmap offset exceeds uploaded pixel buffer.");
            }
            expected_bytes += level_bytes;
            lw = std::max(lw / 2U, 1U);
            lh = std::max(lh / 2U, 1U);
        }
    }
    if (expected_bytes != pixels.size_bytes() ||
        expected_bytes > std::numeric_limits<VkDeviceSize>::max()) {
        std::cerr << "Texture upload mismatch for " << debug_name << '\n';
        fatal("Texture upload byte count mismatch.");
    }

    GpuBuffer staging;
    std::optional<ImmediateSubmission> submission;
    VkDeviceSize source_offset = 0;
    VkBuffer source = asset_upload_.buffer();
    VkCommandBuffer command_buffer = asset_upload_.command_buffer();
    if (asset_upload_.recording()) {
        source_offset = asset_upload_.stage(pixels);
    } else {
        staging.create(*context_, static_cast<VkDeviceSize>(expected_bytes),
                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO,
                       VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                           VMA_ALLOCATION_CREATE_MAPPED_BIT,
                       "texture staging buffer");
        staging.write(pixels);
        submission.emplace(*context_);
        source = staging.handle();
        command_buffer = submission->command_buffer();
    }
    transition_image(
        command_buffer,
        destination.image(),
        VK_IMAGE_ASPECT_COLOR_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_2_NONE,
        VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT,
        0U,
        destination.mip_levels());
    if (has_precomputed_mips) {
        std::vector<VkBufferImageCopy> copy_regions;
        copy_regions.reserve(destination.mip_levels());
        std::uint32_t lw = destination.width();
        std::uint32_t lh = destination.height();
        for (std::uint32_t level = 0U; level < destination.mip_levels(); ++level) {
            copy_regions.push_back(VkBufferImageCopy{
                .bufferOffset = source_offset +
                    static_cast<VkDeviceSize>(precomputed_mip_offsets[level]),
                .bufferRowLength = 0U,
                .bufferImageHeight = 0U,
                .imageSubresource =
                    VkImageSubresourceLayers{
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .mipLevel = level,
                        .baseArrayLayer = 0U,
                        .layerCount = 1U,
                    },
                .imageOffset = VkOffset3D{0, 0, 0},
                .imageExtent = VkExtent3D{lw, lh, 1U},
            });
            lw = std::max(lw / 2U, 1U);
            lh = std::max(lh / 2U, 1U);
        }
        vkCmdCopyBufferToImage(
            command_buffer,
            source,
            destination.image(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            static_cast<std::uint32_t>(copy_regions.size()),
            copy_regions.data());
        transition_image(
            command_buffer,
            destination.image(),
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            0U,
            destination.mip_levels());
    } else {
    const VkBufferImageCopy copy_region{
        .bufferOffset = source_offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            VkImageSubresourceLayers{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = VkOffset3D{0, 0, 0},
        .imageExtent =
            VkExtent3D{
                destination.width(),
                destination.height(),
                destination.depth(),
            },
    };
    vkCmdCopyBufferToImage(command_buffer, source, destination.image(),
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);
    if (destination.depth() > 1U && destination.mip_levels() > 1U) {
        fatal("Mipmapped 3D texture upload is not implemented.");
    }
    std::uint32_t mip_width = destination.width();
    std::uint32_t mip_height = destination.height();
    for (std::uint32_t level = 1U;
         level < destination.mip_levels();
         ++level) {
        const std::uint32_t source_level = level - 1U;
        transition_image(
            command_buffer,
            destination.image(),
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT,
            source_level,
            1U);
        const std::uint32_t next_width =
            std::max(mip_width / 2U, 1U);
        const std::uint32_t next_height =
            std::max(mip_height / 2U, 1U);
        const VkImageBlit2 region{
            .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
            .pNext = nullptr,
            .srcSubresource = VkImageSubresourceLayers{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = source_level,
                .baseArrayLayer = 0U,
                .layerCount = 1U,
            },
            .srcOffsets = {
                VkOffset3D{0, 0, 0},
                VkOffset3D{
                    static_cast<std::int32_t>(mip_width),
                    static_cast<std::int32_t>(mip_height),
                    1},
            },
            .dstSubresource = VkImageSubresourceLayers{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = level,
                .baseArrayLayer = 0U,
                .layerCount = 1U,
            },
            .dstOffsets = {
                VkOffset3D{0, 0, 0},
                VkOffset3D{
                    static_cast<std::int32_t>(next_width),
                    static_cast<std::int32_t>(next_height),
                    1},
            },
        };
        const VkBlitImageInfo2 blit_info{
            .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
            .pNext = nullptr,
            .srcImage = destination.image(),
            .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .dstImage = destination.image(),
            .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .regionCount = 1U,
            .pRegions = &region,
            .filter = VK_FILTER_LINEAR,
        };
        vkCmdBlitImage2(command_buffer, &blit_info);
        transition_image(
            command_buffer,
            destination.image(),
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            source_level,
            1U);
        mip_width = next_width;
        mip_height = next_height;
    }
    const std::uint32_t final_level =
        destination.mip_levels() - 1U;
    transition_image(
        command_buffer,
        destination.image(),
        VK_IMAGE_ASPECT_COLOR_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
        final_level,
        1U);
    }
    if (submission) {
        submission->submit_and_wait();
    }
}

namespace {
// The frame owns this mask. Mark surviving fragments in the first pass,
// then reject inactive pixels before the expensive second shader starts.
VkRenderingAttachmentInfo post_mask(VkCommandBuffer command, const GpuTexture& mask, bool write, bool reused) {
    if (!mask) return {};
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto attachment = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    transition_image(command, mask.image(), VK_IMAGE_ASPECT_STENCIL_BIT,
        write ? VK_IMAGE_LAYOUT_UNDEFINED : attachment, attachment,
        !write || reused ? tests : VK_PIPELINE_STAGE_2_NONE,
        !write || reused ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_2_NONE, tests,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    return {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = mask.view(), .imageLayout = attachment,
        .loadOp = write ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = write ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .clearValue = {.depthStencil = {0.F, 0}}};
}
}

void VulkanRenderer::record_subsurface(
    const VkCommandBuffer command_buffer,
    FrameContext& frame,
    AntiAliasingFrameResources& resources,
    const VkExtent2D extent,
    const bool keep_color_attachment) {
    frame.subsurface_was_enabled =
        subsurface_mode_actual() == SubsurfaceMode::full_resolution;
    if (!frame.subsurface_was_enabled) return;
    if (extent.width == 0U || extent.height == 0U ||
        resources.subsurface_horizontal_set == VK_NULL_HANDLE ||
        resources.subsurface_vertical_set == VK_NULL_HANDLE) {
        fatal("SSS resources are incomplete for the current frame.");
    }
    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            frame.timestamp_queries, timestamp_subsurface_begin);
    }

    constexpr VkPipelineStageFlags2 sampled_stages =
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    transition_tracked_image(
        command_buffer, resources.subsurface_base,
        resources.subsurface_base_layout,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_tracked_image(
        command_buffer, resources.subsurface_ping,
        resources.subsurface_ping_layout,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    const SubsurfacePushConstants push{
        .depth_parameters = glm::vec4(
            camera_near,
            camera_far,
            0.5F * static_cast<float>(extent.height) /
                std::tan(glm::radians(vertical_fov_degrees_) * 0.5F),
            0.35F),
        .render_extent = glm::uvec2(extent.width, extent.height),
    };
    const VkViewport viewport{
        .x = 0.0F,
        .y = 0.0F,
        .width = static_cast<float>(extent.width),
        .height = static_cast<float>(extent.height),
        .minDepth = 0.0F,
        .maxDepth = 1.0F,
    };
    const VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(command_buffer, 0U, 1U, &viewport);
    vkCmdSetScissor(command_buffer, 0U, 1U, &scissor);
    const auto draw_pass = [this, command_buffer, &push](
                               GraphicsPipeline* pipeline,
                               const VkDescriptorSet descriptor_set) {
        pipeline->bind(command_buffer);
        vkCmdBindDescriptorSets(
            command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
            subsurface_pipeline_layout_, 0U, 1U, &descriptor_set, 0U, nullptr);
        vkCmdPushConstants(
            command_buffer, subsurface_pipeline_layout_,
            VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(push), &push);
        vkCmdDraw(command_buffer, 3U, 1U, 0U, 0U);
    };
    const auto horizontal_mask = post_mask(command_buffer, resources.post_stencil, true, false);
    const VkRenderingAttachmentInfo horizontal_attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = resources.subsurface_ping.view(),
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingInfo horizontal_info{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = VkRect2D{{0, 0}, extent},
        .layerCount = 1U,
        .colorAttachmentCount = 1U,
        .pColorAttachments = &horizontal_attachment,
        .pStencilAttachment = post_stencil_supported_ ? &horizontal_mask : nullptr,
    };
    vkCmdBeginRendering(command_buffer, &horizontal_info);
    draw_pass(
        subsurface_horizontal_pipeline_,
        resources.subsurface_horizontal_set);
    vkCmdEndRendering(command_buffer);

    transition_tracked_image(
        command_buffer, resources.subsurface_ping,
        resources.subsurface_ping_layout,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_tracked_image(
        command_buffer, resources.color, resources.color_layout,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    const auto vertical_mask = post_mask(command_buffer, resources.post_stencil, false, false);
    const VkRenderingAttachmentInfo vertical_attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = resources.color.view(),
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingInfo vertical_info{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = VkRect2D{{0, 0}, extent},
        .layerCount = 1U,
        .colorAttachmentCount = 1U,
        .pColorAttachments = &vertical_attachment,
        .pStencilAttachment = post_stencil_supported_ ? &vertical_mask : nullptr,
    };
    vkCmdBeginRendering(command_buffer, &vertical_info);
    draw_pass(
        subsurface_vertical_pipeline_,
        resources.subsurface_vertical_set);
    vkCmdEndRendering(command_buffer);
    if (!keep_color_attachment) {
        transition_tracked_image(
            command_buffer, resources.color, resources.color_layout,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            sampled_stages,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            frame.timestamp_queries, timestamp_subsurface_end);
    }
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::draw_scene_effects(VkCommandBuffer command, VkDescriptorSet descriptors, VkExtent2D extent) {
    struct Push {
        glm::mat4 transform;
        glm::vec4 color, parameters, viewport;
    };
    static_assert(sizeof(Push) == 112);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, effect_layout_.get(), 0, 1, &descriptors, 0, nullptr);
    const glm::vec2 size{extent.width, extent.height};
    // Decals use the first 112 bytes of the shared pipeline layout.
    decal_pipeline_->bind(command);
    for (const auto& entry : scene_effects_) {
        const auto& fx = entry.effect;
        if (fx.kind != SceneNodeKind::projected_decal) continue;
        const Push push{entry.projector_from_world, fx.color,
            {0, 0, 0, static_cast<float>(fx.settings.pattern)}, {1.F / size.x, 1.F / size.y, 0, 0}};
        const auto clip = frames_[frame_index_].rendered_view_projection * fx.transform;
        glm::vec2 lo{1}, hi{-1};
        for (unsigned i = 0; i < 8; ++i) {
            const auto p = clip * glm::vec4((i & 1) ? 0.5F : -0.5F, (i & 2) ? 0.5F : -0.5F,
                (i & 4) ? 0.5F : -0.5F, 1);
            if (p.w <= 0.001F) { lo = {-1,-1}; hi = {1,1}; break; }
            lo = glm::min(lo, glm::vec2(p) / p.w);
            hi = glm::max(hi, glm::vec2(p) / p.w);
        }
        // One-pixel guard includes jittered raster coverage at the box edges.
        const glm::ivec2 first = glm::clamp(glm::floor((lo * 0.5F + 0.5F) * size) - 1.F, glm::vec2(0), size);
        const glm::ivec2 end = glm::clamp(glm::ceil((hi * 0.5F + 0.5F) * size) + 1.F, glm::vec2(0), size);
        if (end.x <= first.x || end.y <= first.y) continue;
        const VkRect2D scissor = {{first.x, first.y}, {static_cast<unsigned>(end.x-first.x), static_cast<unsigned>(end.y-first.y)}};
        vkCmdSetScissor(command, 0, 1, &scissor);
        vkCmdPushConstants(command, effect_layout_.get(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, sizeof(push), &push);
        vkCmdDraw(command, 3, 1, 0, 0);
    }
    const VkRect2D full_scissor{{0, 0}, extent};
    vkCmdSetScissor(command, 0, 1, &full_scissor);
    unsigned cpu_first = 0;
    const float focal = 1.F / std::tan(glm::radians(vertical_fov_degrees_) * 0.5F);
    const auto draw_particles = [&](const VfxSettings& s, const glm::mat4& transform, glm::vec4 color,
                                    double elapsed, bool burst) {
        const bool ribbon = s.shape == ParticleShape::ribbon;
        const float time = static_cast<float>(burst ? elapsed : std::fmod(elapsed, s.lifetime));
        unsigned seed = static_cast<unsigned>(s.seed);
        unsigned count = static_cast<unsigned>(s.particles);
        if (ribbon) {
            const auto cycle = std::floor(elapsed / s.lifetime);
            seed = (seed + static_cast<unsigned>(std::fmod(cycle, 65536.0))) & 65535U;
            count *= 1U + static_cast<unsigned>(s.branches);
        }
        const bool pollen = s.shape == ParticleShape::pollen;
        const bool powder = s.shape == ParticleShape::powder;
        const auto sprite_shape = pollen || powder ? ParticleShape::soft : s.shape;
        const auto flags = (seed << 4U) | (burst ? 8U : 0U) | (s.additive ? 4U : 0U) | static_cast<unsigned>(sprite_shape);
        const auto rows = glm::transpose(transform);
        const ParticlePush push{rows[0], rows[1], rows[2], {focal * size.y / size.x, focal, s.source_radius, powder?2.F:pollen?1.F:0.F},
            glm::vec4(glm::vec3(color) * s.brightness, color.a), s.end_tint,
            {s.lifetime, ribbon ? s.beam_length : s.speed, s.radius, time},
            {s.spread, s.turbulence, ribbon ? static_cast<float>(s.particles) : s.end_size, static_cast<float>(flags)}};
        vkCmdPushConstants(command, effect_layout_.get(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, sizeof(push), &push);
        if (s.cpu_simulation) {
            assert(cpu_first + count <= cpu_particles_.size());
            for (unsigned i = cpu_first; i < cpu_first + count; ++i) {
                const auto velocity = particle_seeds_[i];
                const float phase = glm::fract(time / s.lifetime + velocity.w);
                const float travel = phase * s.lifetime * s.speed;
                const float source = s.source_radius * (s.shape == ParticleShape::flame ? 1.F - phase : 1.F);
                const float spread = source + travel * s.spread;
                glm::vec3 position{velocity.x * spread, velocity.y * travel, velocity.z * spread};
                if (s.turbulence > 0) {
                    const float turn = 6.283185F * (velocity.w + phase);
                    position.x += std::sin(turn) * (phase * s.turbulence);
                    position.z += std::cos(turn) * (phase * s.turbulence);
                }
                cpu_particles_[i] = glm::vec4(position, phase);
            }
            auto& buffer = cpu_particle_buffers_[frame_index_];
            const VkDeviceSize offset = VkDeviceSize(cpu_first) * sizeof(glm::vec4);
            buffer.write(std::as_bytes(std::span(cpu_particles_).subspan(cpu_first, count)), offset);
            const VkBuffer handle = buffer.handle();
            vkCmdBindVertexBuffers(command, 0, 1, &handle, &offset);
            cpu_first += count;
        }
        (s.cpu_simulation ? cpu_particle_pipeline_ : particle_pipeline_)->bind(command);
        vkCmdDraw(command, 6, count, 0, 0);
    };
    for (const auto& entry : scene_effects_) {
        const auto& fx = entry.effect;
        if (fx.kind == SceneNodeKind::particle_emitter)
            draw_particles(fx.settings, fx.transform, fx.color, particle_time_seconds_, false);
    }
    for (const auto& burst : particle_bursts_.active())
        draw_particles(burst.layer.settings, burst.transform, burst.layer.color, burst.age, true);
}
#endif

#if NANE_EDITOR_ENABLED
void VulkanRenderer::begin_wboit(VkCommandBuffer command, VkExtent2D extent) {
    auto& aa = anti_aliasing_frames_[frame_index_];
    const auto target = [&](GpuTexture& texture, VkImageLayout& layout, float clear) {
        transition_tracked_image(command, texture, layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        return VkRenderingAttachmentInfo{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = texture.view(),
            .imageLayout = layout, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = {.color = {{clear, clear, clear, clear}}}};
    };
    const std::array attachments{target(aa.fsr_output, aa.fsr_output_layout, 0), target(aa.smaa_weights, aa.weights_layout, 1)};
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    transition_tracked_image(command, aa.depth_attachment, aa.depth_attachment_layout, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, tests,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    const VkRenderingAttachmentInfo depth{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = aa.depth_attachment.view(), .imageLayout = aa.depth_attachment_layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0,0}, extent},
        .layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = attachments.data(), .pDepthAttachment = &depth};
    vkCmdBeginRendering(command, &rendering);
}
#endif

void VulkanRenderer::record_bloom_upsample(VkCommandBuffer command, VkExtent2D extent) {
    // The left side of the HDR scratch holds the four original lobes. Store
    // the upsampled chain alongside, so no dispatch samples its own writes.
    if (extent.width < 2 || extent.height < 2) return;
    constexpr std::array weights{0.56F, 0.25F, 0.13F, 0.06F};
    std::array<glm::ivec2, 4> sizes{};
    int height = 0;
    int top = -1;
    for (int level = 0; level < 4; ++level) {
        const int step = 4 << level;
        sizes[level] = (glm::ivec2(extent.width, extent.height) + (step - 1)) / step;
        if (height + sizes[level].y > static_cast<int>(extent.height)) break;
        height += sizes[level].y;
        top = level;
    }
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, bloom_upsample_pipeline_);
    float weight = weights[top];
    height -= sizes[top].y;
    for (int i = top - 1; i >= 0; --i) {
        height -= sizes[i].y;
        const VkMemoryBarrier2 ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &ready};
        vkCmdPipelineBarrier2(command, &dependency);
        const float sum = weight + weights[i];
        struct Pass {
            glm::ivec2 size;
            int row, output_x;
            glm::ivec2 coarse_size;
            float coarse_weight, fine_weight;
            int source_x;
        };
        static_assert(offsetof(Pass, source_x) == 32);
        const Pass push{sizes[i], height, sizes[0].x, sizes[i+1], weight/sum, weights[i]/sum,
                        i+1 == top ? 0 : sizes[0].x};
        vkCmdPushConstants(command, post_process_pipeline_layout_,
            VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(command, (sizes[i].x + 7) / 8, (sizes[i].y + 7) / 8, 1);
        weight = sum;
    }
}

void VulkanRenderer::record_snow_cull(VkCommandBuffer command, const AntiAliasingFrameResources& resources,
                                      std::uint32_t candidates) const {
    const auto buffer = resources.precipitation.handle();
    const auto publish = [&](VkPipelineStageFlags2 src, VkAccessFlags2 from,
                             VkPipelineStageFlags2 dst, VkAccessFlags2 to, VkDeviceSize size) {
        const VkBufferMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = src, .srcAccessMask = from, .dstStageMask = dst, .dstAccessMask = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = buffer, .offset = 0, .size = size};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier};
        vkCmdPipelineBarrier2(command, &dependency);
    };
    // Frame fences own reuse. Only reset the header, never read the count back.
    constexpr VkDrawIndirectCommand empty{3, 0, 0, 0};
    // vkCmdUpdateBuffer executes at CLEAR, not COPY, in synchronization2.
    vkCmdUpdateBuffer(command, buffer, 0, sizeof(empty), &empty);
    constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr auto write = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    publish(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, compute,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | write, sizeof(empty));
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, snow_cull_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, post_process_pipeline_layout_,
                            0, 1, &resources.fog_set, 0, nullptr);
    vkCmdPushConstants(command, post_process_pipeline_layout_,
        VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(candidates), &candidates);
    vkCmdDispatch(command, (candidates + 63U) / 64U, 1, 1);
    publish(compute | VK_PIPELINE_STAGE_2_CLEAR_BIT, write | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_WHOLE_SIZE);
}

void VulkanRenderer::record_depth_effect(
    const VkCommandBuffer command_buffer,
    AntiAliasingFrameResources& resources,
    const VkExtent2D extent, GraphicsPipeline* pipeline,
    const std::span<const std::byte> constants, const bool sample_color,
    const std::uint32_t vertices, const std::uint32_t instances,
    const bool keep_color_attachment, const std::uint32_t first_instance) {
    constexpr auto sampled_stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const bool trace = pipeline && (pipeline == cloud_trace_pipeline_ || pipeline == fog_trace_pipeline_);
    const bool append = resources.effects_open && !trace && !sample_color;
    if (resources.effects_open && !append) {
        vkCmdEndRendering(command_buffer);
        resources.effects_open = false;
    }
    const auto input_set = resources.descriptor_set;
    if (sample_color) {
        if (resources.color_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            transition_tracked_image(command_buffer, resources.color, resources.color_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, sampled_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        // The reflection variant shares the lens shader interface even
        // before the first focus pass populates this frame's tile bounds.
        if (resources.motion_tile_max_layout == VK_IMAGE_LAYOUT_UNDEFINED)
            transition_tracked_image(command_buffer, resources.motion_tile_max, resources.motion_tile_max_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        resources.swap_lens();
    }
    // Fixed-function depth resolve uses COLOR_ATTACHMENT_OUTPUT/COLOR_WRITE,
    // whereas single-sample depth writes use EARLY/LATE_FRAGMENT_TESTS.
    // https://docs.vulkan.org/spec/latest/chapters/renderpass.html#renderpass-resolve-operations
    if (resources.depth_attachment_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        transition_tracked_image(
            command_buffer, resources.depth_attachment, resources.depth_attachment_layout,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    // This frame's reconstruction target is scratch until the later AA pass.
    auto& target = trace ? resources.fsr_output : resources.color;
    auto& layout = trace ? resources.fsr_output_layout : resources.color_layout;
    if (!append) {
        if (!trace && layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            transition_tracked_image(
                command_buffer, target, layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        } else {
            transition_tracked_image(
                command_buffer, target, layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                    (trace ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT : 0U),
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        const VkRenderingAttachmentInfo attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = target.view(),
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = (sample_color || trace) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        };
        const VkOffset2D origin{pipeline && pipeline == fog_trace_pipeline_
            ? static_cast<int>(target.width() - extent.width) : 0, 0};
        const VkRenderingInfo rendering{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = VkRect2D{origin, extent},
            .layerCount = 1U,
            .colorAttachmentCount = 1U,
            .pColorAttachments = &attachment,
        };
        const VkViewport viewport{static_cast<float>(origin.x), 0.0F,
            static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0F, 1.0F};
        const VkRect2D scissor{origin, extent};
        vkCmdBeginRendering(command_buffer, &rendering);
        vkCmdSetViewport(command_buffer, 0U, 1U, &viewport);
        vkCmdSetScissor(command_buffer, 0U, 1U, &scissor);
    }
#if NANE_EDITOR_ENABLED
    if (pipeline == VK_NULL_HANDLE) {
        // The medium set binds the depth-comparison sun atlas at 4 and scene depth at 18.
        // Binding 4 in the general post-process set is the SMAA search lookup.
        draw_scene_effects(command_buffer, resources.fog_set, extent);
    } else
#endif
    {
        pipeline->bind(command_buffer);
        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
            post_process_pipeline_layout_, 0U, 1U,
            (pipeline == snow_pipeline_ || pipeline == indirect_snow_pipeline_ || pipeline == point_volume_pipeline_ || pipeline == fog_pipeline_ || pipeline == fog_trace_pipeline_ || pipeline == fog_resolve_pipeline_)
                ? &resources.fog_set : &input_set, 0U, nullptr);
        if (!constants.empty()) vkCmdPushConstants(command_buffer, post_process_pipeline_layout_,
            VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0U, static_cast<std::uint32_t>(constants.size()), constants.data());
        if (pipeline == indirect_snow_pipeline_)
            vkCmdDrawIndirect(command_buffer, resources.precipitation.handle(), 0, 1, sizeof(VkDrawIndirectCommand));
        else
            vkCmdDraw(command_buffer, vertices, instances, 0U, first_instance);
    }
    resources.effects_open = !trace && keep_color_attachment;
    if (!resources.effects_open) vkCmdEndRendering(command_buffer);
    if (trace || !keep_color_attachment) {
        transition_tracked_image(
            command_buffer, target, layout,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
}

void VulkanRenderer::record_auto_exposure(
    const VkCommandBuffer command_buffer,
    FrameContext& frame,
    const VkExtent2D source_extent,
    const VkDescriptorSet descriptor_set) {
    const bool automatic = exposure_mode_actual() == ExposureMode::automatic;
    const bool fsr_needs_exposure =
        anti_aliasing_.method == AntiAliasingMethod::fsr3 &&
        fsr3_upscaler_.available();
    frame.exposure_was_updated = automatic || fsr_needs_exposure;
    if (!frame.exposure_was_updated) return;
    if (source_extent.width == 0U || source_extent.height == 0U) {
        fatal("Cannot meter an empty HDR scene extent.");
    }

    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            frame.timestamp_queries, timestamp_exposure_begin);
    }

    constexpr std::uint64_t maximum_weighted_samples = 1'000'000'000ULL;
    std::uint32_t sample_stride = 1U;
    while (((static_cast<std::uint64_t>(source_extent.width) + sample_stride - 1U) /
                sample_stride) *
               ((static_cast<std::uint64_t>(source_extent.height) + sample_stride - 1U) /
                sample_stride) *
               4ULL > maximum_weighted_samples) {
        ++sample_stride;
    }
    const std::uint32_t sample_width = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(source_extent.width) + sample_stride - 1U) /
        sample_stride);
    const std::uint32_t sample_height = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(source_extent.height) + sample_stride - 1U) /
        sample_stride);

    // The previous frame publishes its adaptation state to TRANSFER_READ
    // along with the readback. Only that small tail crosses frame slots.
    // A later submission can still be reading our old tail when this slot
    // returns, even after its own fence has completed.
    constexpr auto tail = exposure_histogram_bytes + sizeof(std::uint32_t);
    const bool carry = !exposure_reset_pending_ && last_exposure_frame_ < max_frames_in_flight;
    if (last_exposure_frame_ != frame_index_) {
        const VkMemoryBarrier2 reuse{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_NONE,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_NONE};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &reuse};
        vkCmdPipelineBarrier2(command_buffer, &dependency);
    }
    if (carry && last_exposure_frame_ != frame_index_) {
        const VkBufferCopy history{tail, tail, exposure_state_bytes - tail};
        vkCmdCopyBuffer(command_buffer, frames_[last_exposure_frame_].exposure_state.handle(),
                        frame.exposure_state.handle(), 1, &history);
    }
    vkCmdFillBuffer(command_buffer, frame.exposure_state.handle(), 0U,
                    carry ? tail : exposure_state_bytes, 0U);
    last_exposure_frame_ = frame_index_;
    const VkBufferMemoryBarrier2 histogram_clear{
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = frame.exposure_state.handle(),
        .offset = 0U,
        .size = frame.exposure_state.size(),
    };
    const VkDependencyInfo histogram_dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1U,
        .pBufferMemoryBarriers = &histogram_clear,
    };
    vkCmdPipelineBarrier2(command_buffer, &histogram_dependency);

    transition_tracked_image(
        command_buffer, frame.exposure_value, frame.exposure_layout, VK_IMAGE_LAYOUT_GENERAL,
        VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    const float raw_delta_seconds = std::isfinite(fsr_frame_time_ms_)
        ? std::max(0.0F, fsr_frame_time_ms_ * 0.001F) : 0.0F;
    const ExposurePushConstants push{
        .inverse_resolution = {
            1.0F / static_cast<float>(source_extent.width),
            1.0F / static_cast<float>(source_extent.height)},
        .exposure_mode = static_cast<std::uint32_t>(
            automatic ? ExposureMode::automatic : ExposureMode::fixed),
        .sample_stride = sample_stride,
        .source_width = source_extent.width,
        .source_height = source_extent.height,
        .metering = static_cast<std::uint32_t>(exposure_settings_.metering),
        .reset = exposure_reset_pending_ || raw_delta_seconds > 0.25F ? 1U : 0U,
        .delta_seconds = std::min(raw_delta_seconds, 0.25F),
        .compensation_ev = std::clamp(
            exposure_settings_.compensation_ev + camera_exposure_offset_ev_,
            -24.0F,
            24.0F),
        .minimum_ev = exposure_settings_.minimum_ev,
        .maximum_ev = exposure_settings_.maximum_ev,
        .low_percentile = exposure_settings_.low_percentile,
        .high_percentile = exposure_settings_.high_percentile,
        .brighten_seconds = exposure_settings_.brighten_seconds,
        .darken_seconds = exposure_settings_.darken_seconds,
    };
    vkCmdBindDescriptorSets(
        command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
        exposure_pipeline_layout_, 0U, 1U, &descriptor_set, 0U, nullptr);
    vkCmdPushConstants(
        command_buffer, exposure_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
        0U, sizeof(push), &push);
    if (automatic) {
        vkCmdBindPipeline(
            command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
            exposure_histogram_pipeline_.get());
        vkCmdDispatch(
            command_buffer, (sample_width + 15U) / 16U,
            (sample_height + 7U) / 8U, 1U);
        const VkMemoryBarrier2 histogram_ready{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        };
        const VkDependencyInfo ready_dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1U,
            .pMemoryBarriers = &histogram_ready,
        };
        vkCmdPipelineBarrier2(command_buffer, &ready_dependency);
    }
    vkCmdBindPipeline(
        command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
        exposure_adapt_pipeline_.get());
    vkCmdDispatch(command_buffer, 1U, 1U, 1U);

    const VkBufferMemoryBarrier2 state_ready{
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
            VK_ACCESS_2_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = frame.exposure_state.handle(),
        .offset = exposure_histogram_bytes,
        .size = sizeof(ExposureGpuReadback),
    };
    const VkDependencyInfo state_dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1U,
        .pBufferMemoryBarriers = &state_ready,
    };
    vkCmdPipelineBarrier2(command_buffer, &state_dependency);
    transition_tracked_image(
        command_buffer, frame.exposure_value, frame.exposure_layout,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            frame.timestamp_queries, timestamp_exposure_end);
    }
    const VkBufferCopy readback_copy{
        .srcOffset = exposure_histogram_bytes,
        .dstOffset = 0U,
        .size = sizeof(ExposureGpuReadback),
    };
    vkCmdCopyBuffer(
        command_buffer, frame.exposure_state.handle(),
        frame.exposure_readback.handle(), 1U, &readback_copy);
    exposure_reset_pending_ = false;
}

void VulkanRenderer::read_exposure_state(FrameContext& frame) {
    if (!frame.exposure_was_updated) return;
    frame.exposure_readback.invalidate(0U, sizeof(ExposureGpuReadback));
    std::memcpy(
        &exposure_readback_, frame.exposure_readback.mapped_data(),
        sizeof(ExposureGpuReadback));
}

void VulkanRenderer::update_frame_uniform(
    FrameContext& frame,
    const glm::mat4& view_matrix, SpotShadowSelector spot_selector) {
    const VkExtent2D display_extent = scene_output_extent();
    current_render_extent_ = display_extent;
    current_jitter_ = {};
    if (anti_aliasing_.method == AntiAliasingMethod::fsr3 &&
        fsr3_upscaler_.available()) {
        current_render_extent_ = fsr3_upscaler_.render_extent(
            anti_aliasing_.fsr3_quality,
            display_extent);
        current_jitter_ = fsr3_upscaler_.jitter(
            frame_serial_,
            current_render_extent_.width,
            display_extent.width);
    } else if (is_temporal_smaa(anti_aliasing_)) {
        current_jitter_ = (smaa_t2x_phase_ & 1U) == 0U
            ? TemporalOffset{0.25F, -0.25F}
            : TemporalOffset{-0.25F, 0.25F};
    }
    const auto extent = current_render_extent_;
    const float aspect =
        static_cast<float>(extent.width) / static_cast<float>(extent.height);
    glm::mat4 unjittered_projection =
        camera_projection(aspect, camera_near, camera_far, vertical_fov_degrees_);
    unjittered_projection[1][1] *= -1.0F;
    const glm::mat4 unjittered_view_projection =
        unjittered_projection * view_matrix;
    // Visibility and the depth effects must see exactly the same weather tick.
    const double previous_water_time = weather_.water_clock();
    if (!lighting_paused_) {
        const double dt = std::max(0.0, static_cast<double>(fsr_frame_time_ms_) * 0.001);
        if (lighting_settings_.dynamic && lighting_settings_.cycle)
            lighting_settings_.hour = weather_.advance_hour(lighting_settings_.hour, dt, lighting_settings_.day_seconds);
        weather_.advance(dt);
    }
    displayed_weather_.advance(fog_settings_, weather_.snowfall(), weather_.snow().blizzard,
                               fsr_frame_time_ms_ * .001F);
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_ && mode_ != RunMode::instancing) {
        const auto rotation = glm::transpose(glm::mat3(view_matrix));
        prepare_scene_packet(unjittered_view_projection, -(rotation * glm::vec3(view_matrix[3])),
                             extent);
    }
#endif
    const bool voxel_gi = lighting_settings_.dynamic && gi_provisioned_ && lighting_settings_.voxel_gi;
    const bool grass_frozen = !authored_scene_enabled_ || mode_ == RunMode::instancing ||
        (scene_wind_.canopy == 0.F && !has_grass_waves_ && (gpu_grass_instances_ == 0 || voxel_gi));
    // A negative clock keeps legacy voxelized blades in their reference pose.
    // Authored waves use the absolute clock in raster, shadow and temporal passes.
    const float sample = !grass_frozen && vegetation_ && vegetation_->phase
        ? vegetation_->phase(gpu_grass_elapsed_seconds_, false) : 0.F;
    const float phase = std::isfinite(sample) && sample >= 0.F ? sample : 0.F;
    const float wind = voxel_gi ? -phase : phase;
    const bool phase_changed = wind != gpu_grass_wind_seconds_;
    if ((wind == 0.0F) != (gpu_grass_wind_seconds_ == 0.0F) ||
        (wind < 0.F) != (gpu_grass_wind_seconds_ < 0.F)) {
        shadow_dirty_ = true;
        invalidate_temporal_history();
    }
    gpu_grass_wind_seconds_ = wind;
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_ && !sky_occluder_tree_.empty()) {
        const auto eye = -(glm::transpose(glm::mat3(view_matrix)) * glm::vec3(view_matrix[3]));
        update_sky_occluders(eye);
    }
#endif
    prepare_lighting(frame, view_matrix, extent, spot_selector);
    SpotVisibility visibility{};
    const auto counts = lighting_uniforms_.local_light_counts;
    if (spot_selector.visibility && counts.x > counts.z && fog_supported_ && mode_ == RunMode::scene) {
        spot_selector.visibility(spot_selector.instance, spot_selector.preview,
            std::span(local_lights_).first(counts.x - counts.z), visibility);
        const auto valid = [](float x) { return std::isfinite(x) && x >= 0.F; };
        if (!valid(visibility.detail_m) || !valid(visibility.cone_m) ||
            !valid(visibility.halo_m) || !valid(visibility.halo_gain)) visibility = {};
    }
    spot_impostors_active_ = (visibility.cone_m > 0.F || (visibility.halo_m > 0.F && visibility.halo_gain > 0.F)) &&
        std::any_of(visibility.mask.begin(), visibility.mask.end(), [](auto word) { return word != 0; });
    frame.uniform_buffer.write(std::as_bytes(std::span{&visibility, 1}), spot_visibility_offset);
    const glm::vec4 material_scale{
        static_cast<float>(extent.width) / static_cast<float>(display_extent.width),
        static_cast<float>(extent.height) / static_cast<float>(display_extent.height), 0.F, 0.F};
    frame.uniform_buffer.write(std::as_bytes(std::span{&material_scale, 1}), material_scale_offset);
    const auto& clouds = weather_.clouds();
    const float heading = glm::radians(weather_.available() ? clouds.wind_direction : 33.6900675F);
    const float force = wind_force(weather_.available() ? clouds.wind_speed : 16.F);
    const float clip_texel = (lighting_settings_.dynamic ? 4.F : 2.F) /
        static_cast<float>(std::max(shadow_map_.width(), 1U));
    const glm::vec4 forcing(std::cos(heading), std::sin(heading), force, clip_texel);
    const auto pixel_plane = wind_pixel_plane(
        unjittered_view_projection, unjittered_projection[1][1], static_cast<float>(extent.height));
    const WindFrame wind_frame{
        forcing, temporal_history_valid_ ? previous_wind_forcing_ : forcing,
        pixel_plane, temporal_history_valid_ ? previous_wind_pixel_plane_ : pixel_plane};
    if (!grass_frozen && phase > 0.F) {
        // Camera, light and scene changes already dirty their own tiles. Only
        // add the tiles where motion since the last real render is resolvable.
        if (forcing != previous_wind_forcing_ ||
            (phase_changed && (phase < 0.5F || !lighting_settings_.cascade_cache))) {
            shadow_dirty_ = true;
        } else if (phase_changed && !shadow_dirty_) {
            const auto& matrices = lighting_uniforms_.shadow_matrices;
            for (unsigned i = 0; i < (lighting_settings_.dynamic ? matrices.size() : 1U); ++i) {
                const auto& matrix = lighting_settings_.dynamic ? matrices.at(i) : light_view_projection_;
                const auto age = gpu_grass_elapsed_seconds_ - shadow_wind_clock_.at(i);
                if (scene_wind_.shadow_due(force, wind_shadow_texel(matrix, clip_texel), age))
                    shadow_matrix_dirty_mask_ |= 1U << i;
            }
        }
    }
    previous_wind_forcing_ = forcing;
    previous_wind_pixel_plane_ = pixel_plane;
    glm::mat4 projection = unjittered_projection;
    if ((anti_aliasing_.method == AntiAliasingMethod::fsr3 &&
         fsr3_upscaler_.available()) ||
        is_temporal_smaa(anti_aliasing_)) {
        const auto projection_jitter = vulkan_projection_jitter(
            current_jitter_, extent.width, extent.height);
        projection[2][0] += projection_jitter.x;
        projection[2][1] += projection_jitter.y;
    }
    const glm::mat4 view_projection = projection * view_matrix;
    FrameUniforms uniforms{};
    uniforms.view_projection = view_projection;
    if (lighting_settings_.dynamic) {
        uniforms.sun_direction_intensity = lighting_uniforms_.sun_direction_intensity;
        uniforms.sun_color_sky_yaw = lighting_uniforms_.sun_color;
        const auto& zenith = lighting_uniforms_.sky_zenith;
        uniforms.sky_ambient = glm::vec4(glm::vec3(zenith) * (0.4F * zenith.w), 1);
    } else if (sky_panorama_.studio_lighting) {
        // The panorama stores linear radiance divided by 16 before sRGB encoding.
        // This keeps the panel reflections bright while metering diffuse fill independently.
        constexpr float panorama_gain = 16.0F;
        uniforms.sky_ambient = glm::vec4(glm::vec3(0.29F, 0.30F, 0.33F) / panorama_gain, panorama_gain);
        uniforms.sun_color_sky_yaw.w = 0.0F;
    }
    // Authored vertex shaders interpret X as the visibility-indirection flag.
    // Legacy instancing retains the identity quaternion.
    uniforms.global_rotation.x =
        (authored_scene_enabled_ && mode_ != RunMode::instancing &&
         (!gpu_visibility_active_ || !gpu_visibility_bypassed_))
            ? 1.0F
            : 0.0F;
    frame.shadow_gpu_visibility = false;
#if NANE_EDITOR_ENABLED
    frame.shadow_gpu_visibility = shadow_gpu_visibility_active();
#endif
    uniforms.global_rotation.y = frame.shadow_gpu_visibility ? 1.0F : 0.0F;
    if (authored_scene_enabled_ && mode_ != RunMode::instancing) {
        uniforms.global_rotation.z = gpu_grass_wind_seconds_;
        uniforms.global_rotation.w = temporal_history_valid_
            ? previous_gpu_grass_wind_seconds_ : gpu_grass_wind_seconds_;
    }
    frame.rendered_view_projection = view_projection;
    uniforms.unjittered_view_projection =
        unjittered_view_projection;
    uniforms.previous_unjittered_view_projection =
        temporal_history_valid_
            ? previous_unjittered_view_projection_
            : unjittered_view_projection;
    uniforms.light_view_projection = light_view_projection_;
    uniforms.shadow_map_parameters = glm::vec4(
        1.0F / static_cast<float>(shadow_map_.width()),
        1.0F / static_cast<float>(shadow_map_.height()),
        0.0015F,
        0.00035F);
    if (mode_ != RunMode::instancing) {
        const glm::mat3 inverse_view_rotation =
            glm::transpose(glm::mat3(view_matrix));
        const glm::vec3 camera_position =
            -(inverse_view_rotation * glm::vec3(view_matrix[3]));
        uniforms.inverse_view_projection = glm::inverse(view_projection);
        frame.rendered_camera_position = camera_position;
#if NANE_EDITOR_ENABLED
        if (foliage_card_instances_ != 0 && visibility_settings_.foliage_alpha.mode == FoliageAlphaMode::distance &&
            camera_position != foliage_shadow_camera_) shadow_dirty_ = true;
#endif
        uniforms.camera_position =
            glm::vec4(camera_position, static_cast<float>(extent.height));
    }
#if NANE_EDITOR_ENABLED
    if (!lighting_settings_.dynamic && authored_scene_enabled_ && !editor_sun_visible_) {
        uniforms.sun_direction_intensity.w = 0.0F;
    }
    uniforms.surface_seconds = static_cast<float>(surface_time_seconds_);
    const auto sea = ocean_at_sea_state(editor_ocean_, weather_.sea_state());
    const double wave_dt = (weather_.water_clock() - previous_water_time) * sea.wave_speed;
    const double period_scale = std::sqrt(static_cast<double>(sea.wave_length) / 18.0);
    // Integrate angular frequency through a sea-state transition. Multiplying
    // the new frequency by the entire session time would make old seas race.
    const float previous_phase = static_cast<float>(ocean_phase_seconds_ * period_scale);
    const float previous_bend = static_cast<float>(ocean_time_seconds_);
    ocean_time_seconds_ += wave_dt;
    ocean_phase_seconds_ += wave_dt / period_scale;
    uniforms.ocean_phase = {static_cast<float>(ocean_phase_seconds_ * period_scale), previous_phase, previous_bend};
    uniforms.foliage_alpha_distance_squared = visibility_settings_.foliage_alpha.distance_m * visibility_settings_.foliage_alpha.distance_m;
    if (authored_scene_enabled_ && editor_ocean_visible_ && mode_ != RunMode::instancing) {
        ocean_spectra_[1] = ocean_spectra_[0];
        ocean_spectra_[0] = make_ocean_spectrum(sea, ocean_time_seconds_, ocean_phase_seconds_);
        ocean_spectra_[0].groups.w = ocean_bathymetry_ ? 1.F : 0.F;
        if (frame.ocean_bathymetry_dirty && ocean_bathymetry_) {
            frame.uniform_buffer.write(std::as_bytes(std::span{ocean_bathymetry_.get(), 1}), ocean_bathymetry_offset);
            frame.ocean_bathymetry_dirty = false;
        }
        if (ocean_spectra_[1].bend.w == 0 || !temporal_history_valid_) ocean_spectra_[1] = ocean_spectra_[0];
        frame.uniform_buffer.write(std::as_bytes(std::span{ocean_spectra_}), ocean_spectrum_offset);
    }
    uniforms.ocean_foam = sea.foam;
    uniforms.water_seconds = static_cast<float>(weather_.water_clock());
    uniforms.previous_water_seconds = static_cast<float>(previous_water_time);
    uniforms.ocean_parameters = glm::vec4(
        editor_ocean_height_, static_cast<float>(ocean_time_seconds_),
        sea.wave_height, sea.wave_length / 18.0F);
    uniforms.ocean_color_depth = glm::vec4(
        editor_ocean_.color[0], editor_ocean_.color[1], editor_ocean_.color[2], editor_ocean_.depth);
    const float ocean_angle = glm::radians(editor_ocean_.wave_direction_degrees - 20.0F);
    uniforms.ocean_direction_transparency = glm::vec4(
        std::cos(ocean_angle), std::sin(ocean_angle),
        context_->independent_blend_enabled() ? editor_ocean_.transparency : 0.0F, editor_ocean_.shore_reflections);
#endif
    frame.uniform_buffer.write(
        std::as_bytes(std::span{&uniforms, std::size_t{1}}));
    frame.uniform_buffer.write(std::as_bytes(std::span{&wind_frame, 1}), wind_frame_offset);
    if (motion_blur_mode_actual() != MotionBlurMode::off) {
        // Multiply in double precision so large world translations cancel
        // before converting the camera-relative transform to float.
        const CameraReprojection camera{
            glm::mat4(glm::dmat4(uniforms.previous_unjittered_view_projection) *
                      glm::inverse(glm::dmat4(view_projection))),
            {projection[2][0] - unjittered_projection[2][0], projection[2][1] - unjittered_projection[2][1], 0, 0}};
        frame.uniform_buffer.write(std::as_bytes(std::span{&camera, 1}), motion_offset);
    }
#if NANE_EDITOR_ENABLED
    if (inland_water_count_ != 0) {
        const auto bodies = std::span{inland_waters_}.first(inland_water_count_);
        frame.uniform_buffer.write(std::as_bytes(bodies), sizeof(FrameUniforms));
    }
#endif
    previous_unjittered_view_projection_ =
        unjittered_view_projection;
    temporal_history_valid_ = true;
    previous_gpu_grass_wind_seconds_ = gpu_grass_wind_seconds_;
}

ShaderModule VulkanRenderer::load_shader(const std::filesystem::path& path) const {
    const bool project_surface = !surface_shader_directory_.empty() && !path.has_parent_path() &&
        (path==snow_work_shader ||
         (std::ranges::find(precipitation_shader_files, path.string()) != precipitation_shader_files.end() &&
          std::filesystem::is_regular_file(surface_shader_directory_ / path)) ||
         std::ranges::find(surface_shader_files, path.string()) != surface_shader_files.end());
    const auto full_path = project_surface ? surface_shader_directory_ / path :
        path.is_absolute() ? path : resolve_engine_shader_path(sdl_base_directory(), path);
    const bool project_ocean = !ocean_shader_directory_.empty() && path.parent_path() == ocean_shader_directory_;

    std::ifstream input(full_path, std::ios::binary | std::ios::ate);
    if (!input) {
        std::cerr << "Unable to open SPIR-V shader: " << full_path << '\n';
        fatal("Missing shader binary.");
    }
    const auto byte_count = input.tellg();
    if (byte_count <= 0 || (byte_count % 4) != 0 ||
        ((project_surface || project_ocean) && byte_count > 16 * 1024 * 1024)) {
        fatal("Invalid SPIR-V byte count.");
    }
    std::vector<std::uint32_t> words(
        static_cast<std::size_t>(byte_count) / sizeof(std::uint32_t));
    input.seekg(0);
    input.read(
        reinterpret_cast<char*>(words.data()),
        static_cast<std::streamsize>(byte_count));
    if (project_surface && !has_shader_main(words, path.stem().extension() == ".vert", path.stem().extension() == ".comp")) {
        std::cerr << "Invalid project surface shader: " << full_path << '\n';
        fatal("Project surface shader has no matching main entry point.");
    }
    if (project_ocean && !has_fragment_main(words)) {
        std::cerr << "Invalid project ocean shader: " << full_path << '\n';
        fatal("Ocean shader needs a SPIR-V fragment entry point named main.");
    }
    if (!input) {
        fatal("Unable to read SPIR-V shader.");
    }

    const VkShaderModuleCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = words.size() * sizeof(std::uint32_t),
        .pCode = words.data(),
    };
    ShaderModule module;
    VK_CHECK(vkCreateShaderModule(
        context_->device(), &info, nullptr,
        module.put(context_->device(), vkDestroyShaderModule)));
    return module;
}

void VulkanRenderer::create_pipeline() {
    const VkBool32 gi_compiled = gi_provisioned_ ? VK_TRUE : VK_FALSE;
    const VkSpecializationMapEntry gi_entry{0, 0, sizeof(gi_compiled)};
    const VkSpecializationInfo gi_specialization{1, &gi_entry, sizeof(gi_compiled), &gi_compiled};
    const std::array<VkBool32, 2> coverage_constants{gi_compiled, VK_TRUE};
    const std::array<VkSpecializationMapEntry, 2> coverage_entries{gi_entry,
        VkSpecializationMapEntry{8U, sizeof(VkBool32), sizeof(VkBool32)}};
    const VkSpecializationInfo coverage_specialization{
        2U, coverage_entries.data(), sizeof(coverage_constants), coverage_constants.data()};
    VkFormatProperties terrain_normal_format_properties{};
    vkGetPhysicalDeviceFormatProperties(
        context_->physical_device(),
        VK_FORMAT_R16G16_SNORM,
        &terrain_normal_format_properties);
    if ((terrain_normal_format_properties.bufferFeatures &
         VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) == 0U) {
        fatal(
            "The selected GPU cannot use R16G16_SNORM terrain normals "
            "as vertex input.");
    }

    const VkShaderStageFlags mesh_stage = mesh_stages();
    const VkShaderStageFlags model_stages = VK_SHADER_STAGE_VERTEX_BIT | mesh_stage;
    const std::array bindings{
        VkDescriptorSetLayoutBinding{
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = model_stages |
                VK_SHADER_STAGE_FRAGMENT_BIT,
            .pImmutableSamplers = nullptr,
        },
        VkDescriptorSetLayoutBinding{
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = model_stages | VK_SHADER_STAGE_FRAGMENT_BIT,
            .pImmutableSamplers = nullptr,
        },
        VkDescriptorSetLayoutBinding{
            .binding = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
            .pImmutableSamplers = nullptr,
        },
        VkDescriptorSetLayoutBinding{
            .binding = 3,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            .pImmutableSamplers = nullptr,
        },
        VkDescriptorSetLayoutBinding{
            .binding = 4,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            .pImmutableSamplers = nullptr,
        },
        VkDescriptorSetLayoutBinding{.binding = 5,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                     .descriptorCount = 1,
                                     .stageFlags = model_stages},
        VkDescriptorSetLayoutBinding{.binding = 6,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                     .descriptorCount = 1,
                                     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
        VkDescriptorSetLayoutBinding{7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        VkDescriptorSetLayoutBinding{8, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        VkDescriptorSetLayoutBinding{9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_TASK_BIT_EXT, nullptr},
    };
    const VkDescriptorSetLayoutCreateInfo descriptor_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
#if NANE_EDITOR_ENABLED
        .bindingCount = use_tasks_ ? 10U : editor_output_enabled_ ? 9U : (overlay_picking ? 8U : 7U),
#else
        .bindingCount = 7U,
#endif
        .pBindings = bindings.data(),
    };
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(),
        &descriptor_info,
        nullptr,
        &descriptor_set_layout_));
#if NANE_EDITOR_ENABLED
    if (editor_material_descriptor_set_layout_ == VK_NULL_HANDLE) {
        const std::array material_bindings{
            VkDescriptorSetLayoutBinding{
                .binding = 0U,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1U,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pImmutableSamplers = nullptr,
            },
            VkDescriptorSetLayoutBinding{
                .binding = 1U,
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1U,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pImmutableSamplers = nullptr,
            },
            VkDescriptorSetLayoutBinding{
                .binding = 2U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1U,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pImmutableSamplers = nullptr,
            },
            VkDescriptorSetLayoutBinding{
                .binding = 3U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1U,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pImmutableSamplers = nullptr,
            },
            VkDescriptorSetLayoutBinding{
                .binding = 4U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1U,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding{
                .binding = 5U,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = 1U,
                .stageFlags = model_stages | VK_SHADER_STAGE_FRAGMENT_BIT,
            },
        };
        const VkDescriptorSetLayoutCreateInfo material_layout_info{
            .sType =
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<std::uint32_t>(
                material_bindings.size()),
            .pBindings = material_bindings.data(),
        };
        VK_CHECK(vkCreateDescriptorSetLayout(
            context_->device(),
            &material_layout_info,
            nullptr,
            &editor_material_descriptor_set_layout_));
    }
#endif

    const std::array push_constants{
        VkPushConstantRange{VK_SHADER_STAGE_FRAGMENT_BIT, 0U, 128U},
        VkPushConstantRange{model_stages, 16U, 112U},
    };
    std::array<VkDescriptorSetLayout, 4> geometry_set_layouts{
        descriptor_set_layout_, editor_material_descriptor_set_layout_, lighting_layout_.get()};
    std::uint32_t geometry_set_layout_count = 3;
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_ && context_->indexed_materials() && surface_shader_directory_.empty() &&
        mesh_shader_mode_ == MeshShaderMode::off && !cluster_lod_enabled_) {
        const auto mode = SDL_getenv("NANE_STATIC_BATCHES");
        if (!mode || std::string_view(mode) != "0") {
            create_static_batches();
            geometry_set_layouts[geometry_set_layout_count++] = batch_layout_.get();
        }
    }
#endif
    const VkPipelineLayoutCreateInfo layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = geometry_set_layout_count,
        .pSetLayouts = geometry_set_layouts.data(),
        .pushConstantRangeCount = static_cast<std::uint32_t>(push_constants.size()),
        .pPushConstantRanges = push_constants.data(),
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(), &layout_info, nullptr, &pipeline_layout_));

    std::array<VkDescriptorSetLayoutBinding, 26>
        anti_aliasing_bindings{};
    for (std::size_t binding = 0; binding < 6U; ++binding) {
        anti_aliasing_bindings[binding] =
            VkDescriptorSetLayoutBinding{
                .binding = static_cast<std::uint32_t>(binding),
                .descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pImmutableSamplers = nullptr,
            };
    }
    anti_aliasing_bindings[0].stageFlags |= VK_SHADER_STAGE_COMPUTE_BIT;
    anti_aliasing_bindings[6] = VkDescriptorSetLayoutBinding{
        .binding = 6U,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1U,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    anti_aliasing_bindings[6].stageFlags |= VK_SHADER_STAGE_VERTEX_BIT;
    for (std::uint32_t binding = 7U; binding <= 8U; ++binding) {
        anti_aliasing_bindings[binding] = VkDescriptorSetLayoutBinding{
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1U,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        };
    }
    anti_aliasing_bindings[9] = VkDescriptorSetLayoutBinding{
        .binding = 9U,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1U,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    for (std::uint32_t binding = 10U; binding <= 11U; ++binding) {
        anti_aliasing_bindings[binding] = VkDescriptorSetLayoutBinding{
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1U,
            .stageFlags = static_cast<VkShaderStageFlags>(
                binding == 11U
                    ? VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT
                    : VK_SHADER_STAGE_FRAGMENT_BIT),
        };
    }
    anti_aliasing_bindings[12] = VkDescriptorSetLayoutBinding{
        .binding = 12U,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1U,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
    };
    anti_aliasing_bindings[13] = VkDescriptorSetLayoutBinding{
        .binding = 13U,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .descriptorCount = 1U,
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
    };
    for (std::uint32_t binding = 14U; binding <= 15U; ++binding) {
        anti_aliasing_bindings[binding] = VkDescriptorSetLayoutBinding{
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1U,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    for (std::uint32_t binding = 16U; binding <= 17U; ++binding) {
        anti_aliasing_bindings[binding] = VkDescriptorSetLayoutBinding{
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1U,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    anti_aliasing_bindings[18] = VkDescriptorSetLayoutBinding{
        .binding = 18U,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1U,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    anti_aliasing_bindings[19] = {19U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    anti_aliasing_bindings[20] = {20U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    anti_aliasing_bindings[21] = {21U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    // Snow billboards sample the light list and both shadow atlases at the provoking vertex.
    for (unsigned binding : {4U, 7U, 20U}) anti_aliasing_bindings[binding].stageFlags |= VK_SHADER_STAGE_VERTEX_BIT;
    anti_aliasing_bindings[22] = {22U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    anti_aliasing_bindings[24] = {24U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    anti_aliasing_bindings[23] = {23U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (unsigned binding : {4U, 7U, 18U, 19U, 20U, 22U})
        anti_aliasing_bindings[binding].stageFlags |= VK_SHADER_STAGE_COMPUTE_BIT;
    anti_aliasing_bindings[25] = {25U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
        VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo
        anti_aliasing_descriptor_info{
            .sType =
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<std::uint32_t>(
                anti_aliasing_bindings.size()),
            .pBindings = anti_aliasing_bindings.data(),
        };
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(),
        &anti_aliasing_descriptor_info,
        nullptr,
        &anti_aliasing_descriptor_set_layout_));

    const VkPushConstantRange post_process_push_constants{
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0U,
        .size = display_push_constant_bytes,
    };
    const VkPipelineLayoutCreateInfo post_process_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &anti_aliasing_descriptor_set_layout_,
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &post_process_push_constants,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(),
        &post_process_layout_info,
        nullptr,
        &post_process_pipeline_layout_));
#if NANE_EDITOR_ENABLED
    if (fog_supported_) {
        const VkPushConstantRange effect_range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ParticlePush)};
        VkPipelineLayoutCreateInfo effect_info = post_process_layout_info;
        effect_info.pPushConstantRanges = &effect_range;
        VK_CHECK(vkCreatePipelineLayout(context_->device(), &effect_info, nullptr,
            effect_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    }
#endif
    const VkPushConstantRange exposure_push_constants{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0U,
        .size = sizeof(ExposurePushConstants),
    };
    const VkPipelineLayoutCreateInfo exposure_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1U,
        .pSetLayouts = &anti_aliasing_descriptor_set_layout_,
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &exposure_push_constants,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(), &exposure_layout_info, nullptr,
        &exposure_pipeline_layout_));
    std::array<VkDescriptorSetLayoutBinding, 3> subsurface_bindings{};
    for (std::uint32_t binding = 0U; binding < subsurface_bindings.size(); ++binding) {
        subsurface_bindings[binding] = VkDescriptorSetLayoutBinding{
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1U,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        };
    }
    const VkDescriptorSetLayoutCreateInfo subsurface_descriptor_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<std::uint32_t>(subsurface_bindings.size()),
        .pBindings = subsurface_bindings.data(),
    };
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(), &subsurface_descriptor_info, nullptr,
        &subsurface_descriptor_set_layout_));
    const VkPushConstantRange subsurface_push_constants{
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0U,
        .size = sizeof(SubsurfacePushConstants),
    };
    const VkPipelineLayoutCreateInfo subsurface_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1U,
        .pSetLayouts = &subsurface_descriptor_set_layout_,
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &subsurface_push_constants,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(), &subsurface_layout_info, nullptr,
        &subsurface_pipeline_layout_));
    const VkPushConstantRange hud_push_constants{
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0U,
        .size = 16U,
    };
    const VkPipelineLayoutCreateInfo hud_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 0,
        .pSetLayouts = nullptr,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &hud_push_constants,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(),
        &hud_layout_info,
        nullptr,
        &hud_pipeline_layout_));

    auto& shader_cache = pipeline_shaders_;
    shader_cache.reserve(128U);
    const auto cached_shader = [this, &shader_cache](
                                   const std::filesystem::path& path) -> VkShaderModule {
        for (const auto& [cached_path, module] : shader_cache) {
            if (cached_path == path) {
                return module.get();
            }
        }
        shader_cache.emplace_back(path, load_shader(path));
        return shader_cache.back().second.get();
    };

    VkShaderModule edge_fragment = VK_NULL_HANDLE, plain_edges = VK_NULL_HANDLE;
    std::array<VkShaderModule, 2> spom_vertices{};
    std::array<VkShaderModule, 4> builtin_vertices{};
    std::array<VkShaderModule, 2> builtin_edge_vertices{};
    std::array<VkShaderModule, 5> grass_capable_modules{};
    std::array<std::pair<VkShaderModule, VkShaderModule>, 4> equal_fragment_modules{};
    std::array<std::pair<VkShaderModule, VkShaderModule>, 8> opaque_fragment_modules{};
    std::array<VkShaderModule, 2> depth_coverage_modules{};
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        builtin_vertices = {cached_shader("editor_scene.vert.spv"), cached_shader("editor_scene_aa.vert.spv"),
                            cached_shader("terrain.vert.spv"), cached_shader("terrain_aa.vert.spv")};
        if (wireframe_supported()) {
            edge_fragment = cached_shader("triangle_edges.frag.spv");
            plain_edges = cached_shader("triangle_edges_plain.frag.spv");
            builtin_edge_vertices = {cached_shader("triangle_edges.vert.spv"), cached_shader("triangle_edges_terrain.vert.spv")};
            spom_vertices = {cached_shader("spom.vert.spv"), cached_shader("spom_aa.vert.spv")};
        }
        grass_capable_modules = {cached_shader("editor_model.vert.spv"),
            cached_shader("editor_model_aa.vert.spv"),
            cached_shader("editor_model_depth.vert.spv"),
            cached_shader("editor_model_depth_coverage.vert.spv"),
            cached_shader("editor_model_shadow.vert.spv")};
        const VkShaderModule masked_direct =
            cached_shader("editor_model.frag.spv");
        const VkShaderModule masked_aa =
            cached_shader("editor_model_aa.frag.spv");
        const VkShaderModule masked_sss =
            cached_shader("editor_model_sss.frag.spv");
        const VkShaderModule masked_aa_sss =
            cached_shader("editor_model_aa_sss.frag.spv");
        const VkShaderModule equal_direct =
            cached_shader("editor_model_equal.frag.spv");
        const VkShaderModule equal_aa =
            cached_shader("editor_model_aa_equal.frag.spv");
        const VkShaderModule equal_sss =
            cached_shader("editor_model_equal_sss.frag.spv");
        const VkShaderModule equal_aa_sss =
            cached_shader("editor_model_aa_equal_sss.frag.spv");
        const VkShaderModule opaque_direct =
            cached_shader("editor_model_opaque.frag.spv");
        const VkShaderModule opaque_aa =
            cached_shader("editor_model_aa_opaque.frag.spv");
        const VkShaderModule opaque_sss =
            cached_shader("editor_model_opaque_sss.frag.spv");
        const VkShaderModule opaque_aa_sss =
            cached_shader("editor_model_aa_opaque_sss.frag.spv");
        equal_fragment_modules = {{
            {masked_direct, equal_direct},
            {masked_aa, equal_aa},
            {masked_sss, equal_sss},
            {masked_aa_sss, equal_aa_sss},
        }};
        opaque_fragment_modules = {{
            {masked_direct, opaque_direct},
            {masked_aa, opaque_aa},
            {masked_sss, opaque_sss},
            {masked_aa_sss, opaque_aa_sss},
            {equal_direct, opaque_direct},
            {equal_aa, opaque_aa},
            {equal_sss, opaque_sss},
            {equal_aa_sss, opaque_aa_sss},
        }};
        depth_coverage_modules = {
            cached_shader("editor_model_depth.frag.spv"),
            cached_shader("editor_model_depth_temporal.frag.spv"),
        };
    }
#endif
    const auto define_pipeline = [&](const VkGraphicsPipelineCreateInfo& info, std::string_view name) {
        auto& indexed = graphics_pipelines_.emplace_back(*context_, pipeline_cache_, info, name);
#if NANE_EDITOR_ENABLED
        if (batch_layout_.get() && info.stageCount == 2 &&
            (info.pStages[0].module == grass_capable_modules[0] || info.pStages[0].module == grass_capable_modules[1])) {
            const auto fragment = std::ranges::find_if(shader_cache, [&](const auto& entry) {
                return entry.second.get() == info.pStages[1].module;
            });
            if (fragment != shader_cache.end()) {
                const auto path = fragment->first.filename().string();
                if (path.starts_with("editor_model") && !path.contains("depth") &&
                    !path.contains("transparent") && !path.contains("wboit")) {
                    const bool temporal = info.pStages[0].module == grass_capable_modules[1];
                    std::array stages{info.pStages[0], info.pStages[1]};
                    stages[0].module = cached_shader(temporal ? "batch_editor_model_aa.vert.spv" : "batch_editor_model.vert.spv");
                    stages[1].module = cached_shader("batch_" + path);
                    auto batched = info;
                    batched.pStages = stages.data();
                    indexed.batch = &graphics_pipelines_.emplace_back(*context_, pipeline_cache_, batched, std::string(name) + " (static)");
                    stages[1].module = cached_shader("batch_shared_" + path);
                    indexed.batch_shared_maps = &graphics_pipelines_.emplace_back(
                        *context_, pipeline_cache_, batched, std::string(name) + " (shared maps)");
                }
            }
        }
        if (mesh_shader_mode_ != MeshShaderMode::off && info.stageCount == 2 &&
            (info.pStages[0].module == grass_capable_modules[0] || info.pStages[0].module == grass_capable_modules[1])) {
            const bool temporal = info.pStages[0].module == grass_capable_modules[1];
            const auto fragment = std::ranges::find_if(shader_cache, [&](const auto& entry) {
                return entry.second.get() == info.pStages[1].module;
            });
            if (fragment == shader_cache.end()) return &indexed;
            const auto path = fragment->first.filename().string();
            if (!path.starts_with("editor_model") || path.starts_with("editor_model_depth")) return &indexed;
            std::array stages{info.pStages[0], info.pStages[1], info.pStages[0]};
            stages[1].module = cached_shader("mesh_" + path);
            stages[0].stage = VK_SHADER_STAGE_MESH_BIT_EXT;
            stages[0].module = cached_shader(temporal ? "editor_model_aa.mesh.spv" : "editor_model.mesh.spv");
            auto mesh = info;
            if (use_tasks_) {
                stages[0].module = cached_shader(temporal ? "editor_model_aa_task.mesh.spv" : "editor_model_task.mesh.spv");
                stages[2].stage = VK_SHADER_STAGE_TASK_BIT_EXT;
                stages[2].module = cached_shader("editor_model.task.spv");
                stages[2].pSpecializationInfo = nullptr;
                mesh.stageCount = 3;
            }
            mesh.pStages = stages.data();
            mesh.pVertexInputState = nullptr;
            mesh.pInputAssemblyState = nullptr;
            indexed.mesh = &graphics_pipelines_.emplace_back(*context_, pipeline_cache_, mesh, std::string(name) + " (mesh)");
        }
#endif
        return &indexed;
    };
    const auto define_geometry =
        [&](
            const VkGraphicsPipelineCreateInfo& source, std::string_view name) {
            auto* ordinary = define_pipeline(source, name);
#if NANE_EDITOR_ENABLED
            if (source.stageCount == 2 && (source.pStages[0].module == builtin_vertices[2] ||
                                          source.pStages[0].module == builtin_vertices[3])) {
                const auto fragment = std::ranges::find_if(shader_cache, [&](const auto& entry) {
                    return entry.second.get() == source.pStages[1].module;
                });
                if (fragment == shader_cache.end()) fatal("Unregistered terrain fragment shader.");
                const auto snow_fragment = "snow_" + fragment->first.filename().string();
                std::array snow_stages{source.pStages[0], source.pStages[1]};
                snow_stages[0].module = cached_shader(source.pStages[0].module == builtin_vertices[2]
                    ? "snow_terrain.vert.spv" : "snow_terrain_aa.vert.spv");
                snow_stages[1].module = cached_shader(snow_fragment);
                auto snow_info = source;
                snow_info.pStages = snow_stages.data();
                ordinary->snow = define_pipeline(snow_info, "Deformable snow surface");
            }
            if (edge_fragment && source.stageCount >= 2 && source.pColorBlendState &&
                source.pColorBlendState->attachmentCount && source.pDepthStencilState &&
                !source.pColorBlendState->pAttachments[0].blendEnable) {
                const auto vertex = source.pStages[0].module;
                const bool builtin = std::ranges::find(builtin_vertices, vertex) != builtin_vertices.end();
                const bool model = vertex == grass_capable_modules[0] || vertex == grass_capable_modules[1] ||
                    std::ranges::find(spom_vertices, vertex) != spom_vertices.end();
                if (builtin || (model && source.pDepthStencilState->depthWriteEnable &&
                                source.pDepthStencilState->depthCompareOp == VK_COMPARE_OP_GREATER)) {
                    const bool terrain = vertex == builtin_vertices[2] || vertex == builtin_vertices[3];
                    const auto edge_vertex = builtin ? builtin_edge_vertices[terrain ? 1 : 0] : grass_capable_modules[2];
                    define_wireframe_pipeline(source, *ordinary,
                        builtin ? plain_edges : edge_fragment, edge_vertex, model);
                }
            }
            const VkBool32 grass_enabled = VK_TRUE;
            const VkSpecializationMapEntry grass_entry{7U, 0U, sizeof(grass_enabled)};
            const VkSpecializationInfo grass_specialization{1U, &grass_entry, sizeof(grass_enabled), &grass_enabled};
            const auto define_fast_outdoor = [&](const VkGraphicsPipelineCreateInfo& base_info,
                                                   std::string_view label) -> GraphicsPipeline* {
                if (base_info.stageCount == 0U || base_info.stageCount > 4U) return nullptr;
                const auto& frag = base_info.pStages[base_info.stageCount - 1U];
                if (frag.stage != VK_SHADER_STAGE_FRAGMENT_BIT) return nullptr;
                std::array<VkPipelineShaderStageCreateInfo, 4U> fast_stages{};
                std::copy_n(base_info.pStages, base_info.stageCount, fast_stages.begin());
                std::array<VkSpecializationMapEntry, 4U> fast_entries{};
                std::array<std::uint32_t, 4U> fast_values{};
                std::uint32_t entry_count = 0U;
                std::uint32_t data_offset = 0U;
                if (const auto* prev = frag.pSpecializationInfo) {
                    if (prev->mapEntryCount > 3U || prev->dataSize > 3U * sizeof(std::uint32_t)) {
                        fatal("Unsupported fragment specialization constants.");
                    }
                    entry_count = prev->mapEntryCount;
                    std::copy_n(prev->pMapEntries, entry_count, fast_entries.begin());
                    if (prev->dataSize > 0U && prev->pData != nullptr) {
                        std::memcpy(fast_values.data(), prev->pData, prev->dataSize);
                    }
                    data_offset = static_cast<std::uint32_t>(prev->dataSize);
                }
                constexpr std::uint32_t fast_outdoor_lighting_mask = 1U | 64U;
                fast_entries[entry_count] = {10U, data_offset, sizeof(std::uint32_t)};
                fast_values[data_offset / sizeof(std::uint32_t)] = fast_outdoor_lighting_mask;
                const VkSpecializationInfo fast_spec{
                    entry_count + 1U,
                    fast_entries.data(),
                    data_offset + static_cast<std::uint32_t>(sizeof(std::uint32_t)),
                    fast_values.data(),
                };
                fast_stages[base_info.stageCount - 1U].pSpecializationInfo = &fast_spec;
                auto fast_info = base_info;
                fast_info.pStages = fast_stages.data();
                return define_pipeline(fast_info, label);
            };
            const std::span source_stages(source.pStages, source.stageCount);
            const bool covered_model = source_stages.size() == 2 &&
                (source_stages.front().module == grass_capable_modules[0] ||
                 source_stages.front().module == grass_capable_modules[1]) &&
                std::ranges::any_of(opaque_fragment_modules, [&](const auto& pair) {
                    return pair.first && pair.first == source_stages.back().module;
                });
            const bool card_depth = source.stageCount == 2 && source.pStages[0].module == grass_capable_modules[3];
            const bool card_shadow = source.stageCount == 2 && source.pStages[0].module == grass_capable_modules[4];
            if (authored_scene_enabled_ && (covered_model || card_depth || card_shadow)) {
                const bool temporal = source.pStages[0].module == grass_capable_modules[1];
                const bool sss = covered_model && std::ranges::any_of(
                    std::span(opaque_fragment_modules).subspan(2), [&](const auto& pair) {
                        return pair.first == source.pStages[1].module &&
                            (pair.second == opaque_fragment_modules[2].second || pair.second == opaque_fragment_modules[3].second);
                    });
                std::array stages{source.pStages[0],source.pStages[1]};
                stages[0].module = cached_shader(card_shadow ? "octahedral_shadow.vert.spv" :
                    card_depth ? "octahedral_depth.vert.spv" : temporal ? "octahedral_aa.vert.spv" : "octahedral_impostor.vert.spv");
                stages[1].module = cached_shader(!covered_model ? "octahedral_depth.frag.spv" :
                    temporal ? (sss ? "octahedral_aa_sss.frag.spv" : "octahedral_aa.frag.spv") :
                               (sss ? "octahedral_sss.frag.spv" : "octahedral_impostor.frag.spv"));
                // Only the position (barycentrics) and UV are consumed. The temporal
                // path reconstructs the previous position from the previous transform.
                auto input = *source.pVertexInputState;
                std::array<VkVertexInputAttributeDescription,2> attrs{};
                for (const auto& attr : std::span(input.pVertexAttributeDescriptions,input.vertexAttributeDescriptionCount)) {
                    if (attr.location==0 || attr.location==2) attrs[attr.location/2] = attr;
                }
                input.vertexBindingDescriptionCount = 1;
                input.vertexAttributeDescriptionCount = 2;
                input.pVertexAttributeDescriptions = attrs.data();
                auto card = source;
                card.pVertexInputState = &input;
                card.pStages = stages.data();
                ordinary->card = define_pipeline(card,"Octahedral impostor pipeline");
                if (covered_model)
                    ordinary->card->fast_outdoor = define_fast_outdoor(card, "Outdoor octahedral impostors");
            }
            if (!covered_model && source.stageCount > 0 && source.stageCount <= 2 &&
                std::ranges::find(grass_capable_modules, source.pStages[0].module) !=
                    grass_capable_modules.end()) {
                // None of the model vertex stages has another specialization.
                assert(source.pStages[0].pSpecializationInfo == nullptr);
                std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
                std::copy_n(source.pStages, source.stageCount, stages.begin());
                stages[0].pSpecializationInfo = &grass_specialization;
                auto info = source;
                info.pStages = stages.data();
                ordinary->grass = define_pipeline(info, "GPU grass geometry pipeline");
            }
            if (source.stageCount >= 2U && source.stageCount <= 4U) {
                const auto &last_stage = source.pStages[source.stageCount - 1U];
                if (last_stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
                    VkShaderModule replacement_fragment = VK_NULL_HANDLE;
                    bool omit_fragment = false;
                    for (const auto &[masked_mod, opaque_mod] : opaque_fragment_modules) {
                        if (masked_mod != VK_NULL_HANDLE && last_stage.module == masked_mod) {
                            replacement_fragment = opaque_mod;
                            break;
                        }
                    }
                    if (replacement_fragment == VK_NULL_HANDLE &&
                        std::ranges::find(depth_coverage_modules, last_stage.module) !=
                            depth_coverage_modules.end()) {
                        omit_fragment = true;
                    }
                    if (!omit_fragment && replacement_fragment != VK_NULL_HANDLE) {
                        ordinary->fast_outdoor = define_fast_outdoor(source, "Fast outdoor model pipeline");
                    }
                    if (replacement_fragment != VK_NULL_HANDLE || omit_fragment) {
                        std::array<VkPipelineShaderStageCreateInfo, 4> opaque_stages{};
                        std::copy_n(source.pStages, source.stageCount, opaque_stages.begin());
                        auto info = source;
                        VkPipelineMultisampleStateCreateInfo opaque_multisampling{};
                        if (source.pMultisampleState != nullptr) {
                            opaque_multisampling = *source.pMultisampleState;
                            opaque_multisampling.alphaToCoverageEnable = VK_FALSE;
                            info.pMultisampleState = &opaque_multisampling;
                        }
                        // Retain the source fragment's GI (0) and MSAA coverage (8)
                        // values when adding the opaque surface specialization (9).
                        std::array<VkSpecializationMapEntry, 3> entries{};
                        std::array<std::uint32_t, 3> values{};
                        VkSpecializationInfo specialization{};
                        std::uint32_t entry_count = 0U;
                        if (omit_fragment) {
                            info.stageCount = source.stageCount - 1U;
                        } else {
                            if (const auto* previous = last_stage.pSpecializationInfo) {
                                if (previous->mapEntryCount > 2U ||
                                    previous->dataSize > 2U * sizeof(std::uint32_t))
                                    fatal("Unsupported model specialization constants.");
                                entry_count = previous->mapEntryCount;
                                std::copy_n(previous->pMapEntries, entry_count, entries.begin());
                                std::memcpy(values.data(), previous->pData, previous->dataSize);
                            }
                            entries[entry_count] = {
                                9U,
                                static_cast<std::uint32_t>(entry_count * sizeof(std::uint32_t)),
                                sizeof(std::uint32_t)};
                            values[entry_count] = static_cast<std::uint32_t>(OpaqueSurface::generic);
                            specialization = {
                                entry_count + 1U,
                                entries.data(),
                                static_cast<std::uint32_t>((entry_count + 1U) * sizeof(std::uint32_t)),
                                values.data()};
                            auto& fragment = opaque_stages[source.stageCount - 1U];
                            fragment.module = replacement_fragment;
                            fragment.pSpecializationInfo = &specialization;
                        }
                        info.pStages = opaque_stages.data();
                        ordinary->opaque = define_pipeline(info, omit_fragment ? "opaque depth-only model pipeline"
                                                                               : "Early-Z opaque model pipeline");
                        if (!omit_fragment) {
                            ordinary->opaque->fast_outdoor =
                                define_fast_outdoor(info, "Early-Z opaque model pipeline (fast outdoor)");
                            values[entry_count] = static_cast<std::uint32_t>(OpaqueSurface::standard);
                            ordinary->standard = define_pipeline(info, "Early-Z standard PBR pipeline");
                            ordinary->standard->fast_outdoor =
                                define_fast_outdoor(info, "Early-Z standard PBR pipeline (fast outdoor)");
                            values[entry_count] = static_cast<std::uint32_t>(OpaqueSurface::skin);
                            ordinary->skin = define_pipeline(info, "Early-Z opaque skin pipeline");
                            ordinary->skin->fast_outdoor =
                                define_fast_outdoor(info, "Early-Z opaque skin pipeline (fast outdoor)");
                            if (covered_model) {
                                // Restore the coverage shader and multisampling. The fragment
                                // constant only removes unrelated lighting and material models.
                                auto covered = source;
                                covered.pStages = opaque_stages.data();
                                opaque_stages[1].module = last_stage.module;
                                values[entry_count] = static_cast<std::uint32_t>(OpaqueSurface::standard);
                                ordinary->covered_standard = define_pipeline(covered, "Standard PBR with coverage");
                                ordinary->covered_standard->fast_outdoor =
                                    define_fast_outdoor(covered, "Standard PBR with coverage (fast outdoor)");
                                values[entry_count] = static_cast<std::uint32_t>(OpaqueSurface::foliage);
                                ordinary->foliage = define_pipeline(covered, "Foliage with coverage");
                                ordinary->foliage->fast_outdoor =
                                    define_fast_outdoor(covered, "Foliage with coverage (fast outdoor)");
                                opaque_stages[0].pSpecializationInfo = &grass_specialization;
                                ordinary->grass = define_pipeline(covered, "GPU grass with foliage lighting");
                                ordinary->grass->fast_outdoor =
                                    define_fast_outdoor(covered, "GPU grass with foliage lighting (fast outdoor)");
                            }
                        }
                    }
                }
            }
#endif
            return ordinary;
        };

    const VkShaderModule vertex_module =
        cached_shader("cube.vert.spv");
    const VkShaderModule fragment_module =
        cached_shader("cube.frag.spv");
    const std::array stages{
        VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex_module,
            .pName = "main",
        },
        VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment_module,
            .pName = "main",
            .pSpecializationInfo = &gi_specialization,
        },
    };
    const VkVertexInputBindingDescription vertex_binding{
        .binding = 0,
        .stride = sizeof(Vertex),
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    const std::array vertex_attributes{
        VkVertexInputAttributeDescription{
            .location = 0,
            .binding = 0,
            .format = VK_FORMAT_R32G32B32_SFLOAT,
            .offset = offsetof(Vertex, position),
        },
        VkVertexInputAttributeDescription{
            .location = 1,
            .binding = 0,
            .format = VK_FORMAT_R32G32B32_SFLOAT,
            .offset = offsetof(Vertex, normal),
        },
    };
    const VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &vertex_binding,
        .vertexAttributeDescriptionCount =
            static_cast<std::uint32_t>(vertex_attributes.size()),
        .pVertexAttributeDescriptions = vertex_attributes.data(),
    };
#if NANE_EDITOR_ENABLED
    const VkVertexInputBindingDescription editor_model_vertex_binding{
        .binding = 0U,
        .stride = model_vertex_stride_,
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    std::array editor_model_vertex_attributes{
        VkVertexInputAttributeDescription{
            .location = 0U,
            .binding = 0U,
            .format = VK_FORMAT_R32G32B32_SFLOAT,
            .offset = offsetof(CookedModelVertex, position),
        },
        VkVertexInputAttributeDescription{
            .location = 1U,
            .binding = 0U,
            .format = VK_FORMAT_R32G32B32_SFLOAT,
            .offset = offsetof(CookedModelVertex, normal),
        },
        VkVertexInputAttributeDescription{
            .location = 2U,
            .binding = 0U,
            .format = VK_FORMAT_R32G32_SFLOAT,
            .offset = offsetof(CookedModelVertex, texcoord),
        },
        VkVertexInputAttributeDescription{
            .location = 3U,
            .binding = 0U,
            .format = VK_FORMAT_R32G32B32A32_SFLOAT,
            .offset = offsetof(CookedModelVertex, tangent),
        },
    };
    if (model_vertex_format_actual_ == ModelVertexFormat::packed) {
        editor_model_vertex_attributes[1].format = VK_FORMAT_A2B10G10R10_SNORM_PACK32;
        editor_model_vertex_attributes[1].offset = offsetof(PackedModelVertex, normal);
        editor_model_vertex_attributes[2].offset = offsetof(PackedModelVertex, texcoord);
        editor_model_vertex_attributes[3].format = VK_FORMAT_A2B10G10R10_SNORM_PACK32;
        editor_model_vertex_attributes[3].offset = offsetof(PackedModelVertex, tangent);
    }
    const VkPipelineVertexInputStateCreateInfo
        editor_model_vertex_input{
            .sType =
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1U,
            .pVertexBindingDescriptions =
                &editor_model_vertex_binding,
            .vertexAttributeDescriptionCount =
                static_cast<std::uint32_t>(
                    editor_model_vertex_attributes.size()),
            .pVertexAttributeDescriptions =
                editor_model_vertex_attributes.data(),
        };
    const std::array editor_model_depth_vertex_attributes{
        VkVertexInputAttributeDescription{
            .location = 0U,
            .binding = 0U,
            .format = VK_FORMAT_R32G32B32_SFLOAT,
            .offset = offsetof(CookedModelVertex, position),
        },
        VkVertexInputAttributeDescription{
            .location = 2U,
            .binding = 0U,
            .format = VK_FORMAT_R32G32_SFLOAT,
            .offset = model_vertex_format_actual_ == ModelVertexFormat::packed
                ? static_cast<std::uint32_t>(offsetof(PackedModelVertex, texcoord))
                : static_cast<std::uint32_t>(offsetof(CookedModelVertex, texcoord)),
        },
    };
    const VkPipelineVertexInputStateCreateInfo
        editor_model_depth_vertex_input{
            .sType =
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1U,
            .pVertexBindingDescriptions =
                &editor_model_vertex_binding,
            .vertexAttributeDescriptionCount =
                static_cast<std::uint32_t>(
                    editor_model_depth_vertex_attributes.size()),
            .pVertexAttributeDescriptions =
                editor_model_depth_vertex_attributes.data(),
        };
#endif
    const VkPipelineInputAssemblyStateCreateInfo input_assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    const VkVertexInputBindingDescription terrain_vertex_binding{
        .binding = 0,
        .stride = sizeof(TerrainVertex),
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    const std::array terrain_vertex_attributes{
        VkVertexInputAttributeDescription{
            .location = 0,
            .binding = 0,
            .format = VK_FORMAT_R32G32B32_SFLOAT,
            .offset = offsetof(TerrainVertex, position),
        },
        VkVertexInputAttributeDescription{
            .location = 1,
            .binding = 0,
            .format = VK_FORMAT_R16G16_SNORM,
            .offset = offsetof(TerrainVertex, normal_x),
        },
    };
    const VkPipelineVertexInputStateCreateInfo terrain_vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &terrain_vertex_binding,
        .vertexAttributeDescriptionCount =
            static_cast<std::uint32_t>(terrain_vertex_attributes.size()),
        .pVertexAttributeDescriptions = terrain_vertex_attributes.data(),
    };
    const VkPipelineInputAssemblyStateCreateInfo terrain_input_assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        .primitiveRestartEnable = VK_TRUE,
    };
    const VkPipelineViewportStateCreateInfo viewport_state{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    const VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_BACK_BIT,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0F,
    };
    const VkPipelineMultisampleStateCreateInfo multisampling{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    const VkPipelineDepthStencilStateCreateInfo depth_stencil{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = VK_COMPARE_OP_GREATER,
    };
    const VkPipelineColorBlendAttachmentState blend_attachment{
        .colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT |
            VK_COLOR_COMPONENT_G_BIT |
            VK_COLOR_COMPONENT_B_BIT |
            VK_COLOR_COMPONENT_A_BIT,
    };
    const VkPipelineColorBlendStateCreateInfo color_blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend_attachment,
    };
    constexpr std::array dynamic_states{
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
    };
    const VkPipelineDynamicStateCreateInfo dynamic_state{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    // Cull mode is core Vulkan 1.3; opaque geometry retains its static state.
    const std::array model_dynamic_states{
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE};
    const VkPipelineDynamicStateCreateInfo model_dynamic_state{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<std::uint32_t>(model_dynamic_states.size()),
        .pDynamicStates = model_dynamic_states.data(),
    };
    const VkFormat color_format = swapchain_.color_format();
    const VkPipelineRenderingCreateInfo rendering_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
        .depthAttachmentFormat = swapchain_.depth_format(),
    };
    const VkGraphicsPipelineCreateInfo pipeline_info{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering_info,
        .stageCount = static_cast<std::uint32_t>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisampling,
        .pDepthStencilState = &depth_stencil,
        .pColorBlendState = &color_blend,
        .pDynamicState = &dynamic_state,
        .layout = pipeline_layout_,
    };
    const auto create_prepass_variants =
        [this, &depth_stencil, &cached_shader, &define_pipeline, &shader_cache, &model_dynamic_state, &equal_fragment_modules,
         &editor_model_depth_vertex_input, &define_geometry](
            const VkGraphicsPipelineCreateInfo &source,
            GraphicsPipeline*& equal,
            GraphicsPipeline*& depth,
            GraphicsPipeline** fade_depth = nullptr, bool spom = false) {
            VkPipelineDepthStencilStateCreateInfo equal_state = depth_stencil;
            equal_state.depthCompareOp = VK_COMPARE_OP_EQUAL;
            equal_state.depthWriteEnable = VK_FALSE;
            VkGraphicsPipelineCreateInfo info = source;
            info.pDepthStencilState = &equal_state;
            std::array<VkPipelineShaderStageCreateInfo, 4U> equal_stages{};
            if (source.stageCount >= 2U && source.stageCount <= 4U &&
                source.pStages[source.stageCount - 1U].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
                std::copy_n(source.pStages, source.stageCount, equal_stages.begin());
                const VkShaderModule fragment_mod = equal_stages[source.stageCount - 1U].module;
                for (const auto &[masked_mod, equal_mod] : equal_fragment_modules) {
                    if (masked_mod != VK_NULL_HANDLE && fragment_mod == masked_mod) {
                        equal_stages[source.stageCount - 1U].module = equal_mod;
                        info.pStages = equal_stages.data();
                        break;
                    }
                }
            }
            equal = define_geometry(info, "prepassed opaque EQUAL color pipeline");
            if (spom && enable_spom_visibility_ && context_->fragment_primitive_id() &&
                source.pMultisampleState->rasterizationSamples == VK_SAMPLE_COUNT_1_BIT) {
                const auto shader = std::ranges::find_if(shader_cache, [&](const auto& e) {
                    return e.second.get() == source.pStages[1].module;
                });
                if (shader == shader_cache.end()) fatal("Missing SPOM fragment permutation.");
                auto resolved = info;
                std::array stages{source.pStages[0], source.pStages[1]};
                stages[1].module = cached_shader("resolve_" + shader->first.filename().string());
                resolved.pStages = stages.data();
                equal->visibility_resolve = define_pipeline(resolved, "SPOM visible surface shading");
                const auto define_spom_fast_outdoor = [&](const VkGraphicsPipelineCreateInfo& base_info,
                                                            std::string_view label) {
                    constexpr std::uint32_t spom_fast_outdoor_mask = 1U | 64U;
                    std::array<VkPipelineShaderStageCreateInfo, 2> fast_stages{
                        base_info.pStages[0], base_info.pStages[1]};
                    std::array<VkSpecializationMapEntry, 4> fast_entries{};
                    std::array<std::uint32_t, 4> fast_values{};
                    std::uint32_t entry_count = 0U;
                    std::uint32_t data_offset = 0U;
                    if (const auto* prev = fast_stages[1].pSpecializationInfo) {
                        if (prev->mapEntryCount > 3U || prev->dataSize > 3U * sizeof(std::uint32_t)) {
                            fatal("Unsupported SPOM specialization constants.");
                        }
                        entry_count = prev->mapEntryCount;
                        std::copy_n(prev->pMapEntries, entry_count, fast_entries.begin());
                        if (prev->dataSize > 0U && prev->pData != nullptr) {
                            std::memcpy(fast_values.data(), prev->pData, prev->dataSize);
                        }
                        data_offset = static_cast<std::uint32_t>(prev->dataSize);
                    }
                    fast_entries[entry_count] = {10U, data_offset, sizeof(std::uint32_t)};
                    fast_values[data_offset / sizeof(std::uint32_t)] = spom_fast_outdoor_mask;
                    const VkSpecializationInfo fast_spec{
                        entry_count + 1U,
                        fast_entries.data(),
                        data_offset + static_cast<std::uint32_t>(sizeof(std::uint32_t)),
                        fast_values.data(),
                    };
                    fast_stages[1].pSpecializationInfo = &fast_spec;
                    auto fast_info = base_info;
                    fast_info.pStages = fast_stages.data();
                    return define_pipeline(fast_info, label);
                };
                equal->visibility_resolve->fast_outdoor =
                    define_spom_fast_outdoor(resolved, "SPOM visible surface shading (fast outdoor)");
                {
                    std::array<VkPipelineShaderStageCreateInfo, 2> std_stages{stages[0], stages[1]};
                    std::array<VkSpecializationMapEntry, 3> std_entries{};
                    std::array<std::uint32_t, 3> std_values{};
                    std::uint32_t entry_count = 0U;
                    std::uint32_t data_offset = 0U;
                    if (const auto* prev = std_stages[1].pSpecializationInfo) {
                        if (prev->mapEntryCount > 2U || prev->dataSize > 2U * sizeof(std::uint32_t)) {
                            fatal("Unsupported SPOM specialization constants.");
                        }
                        entry_count = prev->mapEntryCount;
                        std::copy_n(prev->pMapEntries, entry_count, std_entries.begin());
                        if (prev->dataSize > 0U && prev->pData != nullptr) {
                            std::memcpy(std_values.data(), prev->pData, prev->dataSize);
                        }
                        data_offset = static_cast<std::uint32_t>(prev->dataSize);
                    }
                    std_entries[entry_count] = {9U, data_offset, sizeof(std::uint32_t)};
                    std_values[data_offset / sizeof(std::uint32_t)] = static_cast<std::uint32_t>(OpaqueSurface::standard);
                    const VkSpecializationInfo std_spec{
                        entry_count + 1U,
                        std_entries.data(),
                        data_offset + static_cast<std::uint32_t>(sizeof(std::uint32_t)),
                        std_values.data(),
                    };
                    std_stages[1].pSpecializationInfo = &std_spec;
                    auto std_info = resolved;
                    std_info.pStages = std_stages.data();
                    equal->visibility_resolve->covered_standard =
                        define_pipeline(std_info, "SPOM visible surface shading (standard)");
                    equal->visibility_resolve->covered_standard->fast_outdoor = define_spom_fast_outdoor(
                        std_info, "SPOM visible surface shading (standard fast outdoor)");
                }
            }
            // Direct and spatial color paths share the same vertex shader.
            if (depth) return;
            VkPipelineMultisampleStateCreateInfo depth_multisampling{};
            if (source.pMultisampleState != nullptr) {
                depth_multisampling = *source.pMultisampleState;
                depth_multisampling.alphaToCoverageEnable = VK_FALSE;
                info.pMultisampleState = &depth_multisampling;
            }
            const VkPipelineRenderingCreateInfo rendering{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                .depthAttachmentFormat = swapchain_.depth_format(),
            };
            const VkPipelineColorBlendStateCreateInfo no_color{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            };
            info.pNext = &rendering;
            info.pStages = source.pStages;
            if (source.pDynamicState == &model_dynamic_state) {
                std::array stages{source.pStages[0], source.pStages[1]};
                stages[0].module = cached_shader(spom ? "spom_depth.vert.spv" : "editor_model_depth_coverage.vert.spv");
                stages[1].module = cached_shader(spom ? "spom_depth.frag.spv" : "editor_model_depth.frag.spv");
                stages[1].pSpecializationInfo = nullptr;
                auto depth_input = spom ? *source.pVertexInputState : editor_model_depth_vertex_input;
                if (spom) {
                    depth_input.vertexBindingDescriptionCount = 1U;
                    depth_input.vertexAttributeDescriptionCount = 3U; // position, normal, UV
                }
                info.pVertexInputState = &depth_input;
                info.pStages = stages.data();
                info.pDepthStencilState = &depth_stencil;
                info.pColorBlendState = &no_color;
                depth = define_geometry(info, "model alpha and LOD depth coverage pipeline");
                if (spom && equal->visibility_resolve && !spom_visibility_depth_) {
                    VkFormatProperties properties{};
                    vkGetPhysicalDeviceFormatProperties(context_->physical_device(), spom_visibility_format, &properties);
                    constexpr auto required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                    if ((properties.optimalTilingFeatures & required) == required) {
                        auto vis = info;
                        auto target = rendering;
                        target.colorAttachmentCount = 1;
                        target.pColorAttachmentFormats = &spom_visibility_format;
                        vis.pNext = &target;
                        const VkPipelineColorBlendAttachmentState out{.colorWriteMask = 0xFU};
                        const VkPipelineColorBlendStateCreateInfo blend{
                            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                            .attachmentCount = 1, .pAttachments = &out};
                        vis.pColorBlendState = &blend;
                        auto hit = stages;
                        hit[1].module = cached_shader("spom_visibility.frag.spv");
                        vis.pStages = hit.data();
                        spom_visibility_depth_ = define_pipeline(vis, "SPOM visible surface prepass");
                    }
                }
                if (fade_depth != nullptr) {
                    *fade_depth = define_geometry(info, "model LOD and alpha depth coverage pipeline");
                }
                return;
            }
            info.stageCount = 1U;
            info.pDepthStencilState = &depth_stencil;
            info.pColorBlendState = &no_color;
            depth = define_geometry(info, "opaque depth-only prepass pipeline");
            if (fade_depth != nullptr) {
                const VkShaderModule coverage = cached_shader("lod_depth.frag.spv");
                std::array coverage_stages{source.pStages[0], source.pStages[1]};
                coverage_stages[0].module = cached_shader("editor_model_depth.vert.spv");
                coverage_stages[1].module = coverage;
                coverage_stages[1].pSpecializationInfo = nullptr;
                info.stageCount = 2U;
                info.pStages = coverage_stages.data();
                *fade_depth = define_geometry(info, "complementary LOD depth coverage pipeline");
            }
        };
    create_prepass_variants(pipeline_info, equal_direct_.cubes, depth_geometry_.cubes);
    pipeline_ = define_geometry(pipeline_info, "instancing graphics pipeline");

    const char* scene_vertex_shader = "scene.vert.spv";
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        scene_vertex_shader = "editor_scene.vert.spv";
    }
#endif
    const char* const scene_frag_spv =
        "scene.frag.spv";
    const char* const scene_aa_frag_spv =
        "scene_aa.frag.spv";
    const char* const scene_sss_frag_spv =
        "scene_sss.frag.spv";
    const char* const scene_aa_sss_frag_spv =
        "scene_aa_sss.frag.spv";
#if NANE_EDITOR_ENABLED
    const char* const editor_model_frag_spv =
        "editor_model.frag.spv";
    const char* const editor_model_aa_frag_spv =
        "editor_model_aa.frag.spv";
    const char* const editor_model_sss_frag_spv =
        "editor_model_sss.frag.spv";
    const char* const editor_model_aa_sss_frag_spv =
        "editor_model_aa_sss.frag.spv";
#endif
    const VkShaderModule scene_vertex_module =
        cached_shader(scene_vertex_shader);
    const VkShaderModule scene_fragment_module =
        cached_shader(scene_frag_spv);
    const std::array scene_stages{
        VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = scene_vertex_module,
            .pName = "main",
        },
        VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = scene_fragment_module,
            .pName = "main",
            .pSpecializationInfo = &gi_specialization,
        },
    };
    VkGraphicsPipelineCreateInfo scene_pipeline_info = pipeline_info;
    scene_pipeline_info.stageCount =
        static_cast<std::uint32_t>(scene_stages.size());
    scene_pipeline_info.pStages = scene_stages.data();
    create_prepass_variants(scene_pipeline_info, equal_direct_.scene, depth_geometry_.scene);
    scene_pipeline_ = define_geometry(scene_pipeline_info, "shadowed scene graphics pipeline");
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        const VkShaderModule editor_model_vertex_module =
            cached_shader("editor_model.vert.spv");
        const VkShaderModule editor_model_fragment_module =
            cached_shader(editor_model_frag_spv);
        const std::array editor_model_stages{
            VkPipelineShaderStageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = editor_model_vertex_module,
                .pName = "main",
            },
            VkPipelineShaderStageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .module = editor_model_fragment_module,
                .pName = "main",
                .pSpecializationInfo = &gi_specialization,
            },
        };
        VkGraphicsPipelineCreateInfo editor_model_pipeline_info =
            pipeline_info;
        editor_model_pipeline_info.stageCount =
            static_cast<std::uint32_t>(editor_model_stages.size());
        editor_model_pipeline_info.pStages =
            editor_model_stages.data();
        editor_model_pipeline_info.pVertexInputState =
            &editor_model_vertex_input;
        editor_model_pipeline_info.pDynamicState = &model_dynamic_state;
        create_prepass_variants(editor_model_pipeline_info, equal_direct_.models,
                                depth_geometry_.models, &lod_depth_model_);
        editor_model_pipeline_ = define_geometry(editor_model_pipeline_info, "textured editor model graphics pipeline");

        auto relief_stages = editor_model_stages;
        relief_stages[0].module = cached_shader("spom.vert.spv");
        relief_stages[1].module = cached_shader("spom_editor_model.frag.spv");
        auto spom_info = editor_model_pipeline_info;
        spom_info.pStages = relief_stages.data();
        create_prepass_variants(
            spom_info, equal_direct_.spom_models,
            depth_geometry_.spom_models,
            &lod_depth_spom_model_, true);
        spom_editor_model_pipeline_ = define_geometry(spom_info, "SPOM editor model graphics pipeline");
    }
#endif
    const VkShaderModule terrain_vertex_module =
        cached_shader("terrain.vert.spv");
    std::array<VkPipelineShaderStageCreateInfo, 2> terrain_stages =
        scene_stages;
    terrain_stages[0].module = terrain_vertex_module;
    VkGraphicsPipelineCreateInfo terrain_pipeline_info = pipeline_info;
    terrain_pipeline_info.stageCount =
        static_cast<std::uint32_t>(terrain_stages.size());
    terrain_pipeline_info.pStages = terrain_stages.data();
    terrain_pipeline_info.pVertexInputState = &terrain_vertex_input;
    terrain_pipeline_info.pInputAssemblyState = &terrain_input_assembly;
    create_prepass_variants(terrain_pipeline_info, equal_direct_.terrain, depth_geometry_.terrain);
    terrain_pipeline_ = define_geometry(terrain_pipeline_info, "indexed heightfield graphics pipeline");

    const std::array aa_color_formats{
        aa_color_format,
        aa_motion_format,
    };
    const std::array aa_blend_attachments{
        blend_attachment,
        blend_attachment,
    };
    const VkPipelineColorBlendStateCreateInfo aa_color_blend{
        .sType =
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = static_cast<std::uint32_t>(
            aa_blend_attachments.size()),
        .pAttachments = aa_blend_attachments.data(),
    };
    const VkPipelineRenderingCreateInfo aa_rendering_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount =
            static_cast<std::uint32_t>(aa_color_formats.size()),
        .pColorAttachmentFormats = aa_color_formats.data(),
        .depthAttachmentFormat = swapchain_.depth_format(),
    };
    VkPipelineRenderingCreateInfo spatial_rendering_info = aa_rendering_info;
    spatial_rendering_info.colorAttachmentCount = 1U;
    const auto model_stages_for = [&](bool spom, bool temporal, const std::filesystem::path& vertex,
                                      const std::string& fragment, const VkSpecializationInfo* specialization) {
        return std::array{
            VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = cached_shader(spom
                    ? std::filesystem::path(temporal ? "spom_aa.vert.spv" : "spom.vert.spv") : vertex), .pName = "main"},
            VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = cached_shader(spom ? "spom_" + fragment : fragment),
                .pName = "main", .pSpecializationInfo = specialization}};
    };
    const auto create_aa_geometry_pipeline =
        [this, &gi_specialization, &coverage_specialization, &pipeline_info, &aa_rendering_info, &aa_color_blend,
         &spatial_rendering_info, &color_blend, &create_prepass_variants,
         &model_stages_for, &model_dynamic_state,
         &define_geometry](
            const std::filesystem::path &vertex_path, const std::filesystem::path &fragment_path,
            const VkPipelineVertexInputStateCreateInfo &vertex_input_state,
            const VkPipelineInputAssemblyStateCreateInfo &input_assembly_state,
            const char *const debug_name, GraphicsPipeline*& equal,
            GraphicsPipeline*& depth, const bool temporal = true,
            const VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
            GraphicsPipeline** const fade_depth = nullptr,
            const bool spom_model = false,
            const bool alpha_to_coverage = false) {
            const auto stages = model_stages_for(
                spom_model, temporal, vertex_path, fragment_path.string(),
                alpha_to_coverage ? &coverage_specialization : &gi_specialization);
            VkGraphicsPipelineCreateInfo info = pipeline_info;
            VkPipelineMultisampleStateCreateInfo sample_state =
                *pipeline_info.pMultisampleState;
            sample_state.rasterizationSamples = samples;
            sample_state.sampleShadingEnable = VK_FALSE;
            sample_state.alphaToCoverageEnable =
                (samples != VK_SAMPLE_COUNT_1_BIT && alpha_to_coverage) ? VK_TRUE : VK_FALSE;
            info.pMultisampleState = &sample_state;
            info.pNext = temporal ? &aa_rendering_info : &spatial_rendering_info;
            info.stageCount = 2U;
            info.pStages = stages.data();
            info.pVertexInputState = &vertex_input_state;
            if (vertex_path.string().starts_with("editor_model"))
                info.pDynamicState = &model_dynamic_state;
            info.pInputAssemblyState = &input_assembly_state;
            info.pColorBlendState = temporal ? &aa_color_blend : &color_blend;
            create_prepass_variants(info, equal, depth, fade_depth, spom_model);
            return define_geometry(info, debug_name);
        };
    aa_pipeline_ = create_aa_geometry_pipeline(
        "cube_aa.vert.spv",
        "cube_aa.frag.spv",
        vertex_input,
        input_assembly,
        "AA instancing graphics pipeline", equal_temporal_.cubes, depth_temporal_geometry_.cubes);
    const char* aa_scene_vertex_shader =
        "scene_aa.vert.spv";
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        aa_scene_vertex_shader =
            "editor_scene_aa.vert.spv";
    }
#endif
    aa_scene_pipeline_ = create_aa_geometry_pipeline(
        aa_scene_vertex_shader,
        scene_aa_frag_spv,
        vertex_input,
        input_assembly,
        "AA shadowed scene graphics pipeline", equal_temporal_.scene, depth_temporal_geometry_.scene);
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        std::array<VkVertexInputBindingDescription, 2U> aa_model_bindings{};
        std::array<VkVertexInputAttributeDescription, 5U> aa_model_attributes{};
        const VkPipelineVertexInputStateCreateInfo aa_editor_model_vertex_input =
            build_aa_editor_model_vertex_input(
                editor_model_vertex_input, aa_model_bindings, aa_model_attributes);
        aa_editor_model_pipeline_ =
            create_aa_geometry_pipeline(
                "editor_model_aa.vert.spv",
                editor_model_aa_frag_spv,
                aa_editor_model_vertex_input,
                input_assembly,
                "AA textured editor model graphics pipeline", equal_temporal_.models,
                depth_temporal_geometry_.models, true, VK_SAMPLE_COUNT_1_BIT,
                &lod_depth_temporal_model_);
        aa_spom_editor_model_pipeline_ =
            create_aa_geometry_pipeline(
                "editor_model_aa.vert.spv",
                editor_model_aa_frag_spv,
                aa_editor_model_vertex_input,
                input_assembly,
                "AA SPOM editor model graphics pipeline",
                equal_temporal_.spom_models,
                depth_temporal_geometry_.spom_models,
                true, VK_SAMPLE_COUNT_1_BIT,
                &lod_depth_temporal_spom_model_, true);
    }
#endif
    aa_terrain_pipeline_ = create_aa_geometry_pipeline(
        "terrain_aa.vert.spv",
        scene_aa_frag_spv,
        terrain_vertex_input,
        terrain_input_assembly,
        "AA indexed heightfield graphics pipeline", equal_temporal_.terrain, depth_temporal_geometry_.terrain);

    smaa_geometry_.cubes = create_aa_geometry_pipeline(
        "cube.vert.spv", "cube.frag.spv", vertex_input, input_assembly,
        "SMAA color-only instancing pipeline", equal_spatial_.cubes, depth_geometry_.cubes, false);
    smaa_geometry_.scene = create_aa_geometry_pipeline(
        scene_vertex_shader, scene_frag_spv, vertex_input, input_assembly,
        "SMAA color-only scene pipeline", equal_spatial_.scene, depth_geometry_.scene, false);
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        smaa_geometry_.models = create_aa_geometry_pipeline(
            "editor_model.vert.spv", editor_model_frag_spv,
            editor_model_vertex_input, input_assembly,
            "SMAA color-only model pipeline", equal_spatial_.models,
            depth_geometry_.models, false);
        smaa_geometry_.spom_models =
            create_aa_geometry_pipeline(
                "editor_model.vert.spv", editor_model_frag_spv,
                editor_model_vertex_input, input_assembly,
                "SMAA color-only SPOM model pipeline",
                equal_spatial_.spom_models,
                depth_geometry_.spom_models, false,
                VK_SAMPLE_COUNT_1_BIT, nullptr, true);
    }
#endif
    smaa_geometry_.terrain = create_aa_geometry_pipeline(
        "terrain.vert.spv", scene_frag_spv,
        terrain_vertex_input, terrain_input_assembly,
        "SMAA color-only terrain pipeline", equal_spatial_.terrain, depth_geometry_.terrain, false);

    constexpr std::array msaa_samples{
        VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_4_BIT};
    for (std::size_t index = 0U; index < msaa_samples.size(); ++index) {
        if ((msaa_supported_sample_counts_ & msaa_samples[index]) == 0U) continue;
        const char* const debug_name = index == 0U
            ? "MSAA 2x geometry pipeline" : "MSAA 4x geometry pipeline";
        msaa_geometry_[index].cubes = create_aa_geometry_pipeline(
            "cube.vert.spv", "cube.frag.spv", vertex_input, input_assembly,
            debug_name, equal_msaa_[index].cubes,
            depth_msaa_geometry_[index].cubes, false, msaa_samples[index]);
        msaa_geometry_[index].scene = create_aa_geometry_pipeline(
            scene_vertex_shader, scene_frag_spv, vertex_input, input_assembly,
            debug_name, equal_msaa_[index].scene,
            depth_msaa_geometry_[index].scene, false, msaa_samples[index]);
#if NANE_EDITOR_ENABLED
        if (authored_scene_enabled_) {
            msaa_geometry_[index].models = create_aa_geometry_pipeline(
                "editor_model.vert.spv", editor_model_frag_spv,
                editor_model_vertex_input, input_assembly, debug_name,
                equal_msaa_[index].models, depth_msaa_geometry_[index].models,
                false, msaa_samples[index], &lod_depth_msaa_model_[index], false, true);
            msaa_geometry_[index].spom_models =
                create_aa_geometry_pipeline(
                    "editor_model.vert.spv", editor_model_frag_spv,
                    editor_model_vertex_input, input_assembly, debug_name,
                    equal_msaa_[index].spom_models,
                    depth_msaa_geometry_[index].spom_models,
                    false, msaa_samples[index],
                    &lod_depth_msaa_spom_model_[index], true, true);
        }
#endif
        msaa_geometry_[index].terrain = create_aa_geometry_pipeline(
            "terrain.vert.spv", scene_frag_spv, terrain_vertex_input,
            terrain_input_assembly, debug_name, equal_msaa_[index].terrain,
            depth_msaa_geometry_[index].terrain, false, msaa_samples[index]);
    }

    const std::array sss_spatial_formats{
        aa_color_format, aa_color_format};
    const std::array sss_temporal_formats{
        aa_color_format, aa_color_format, aa_motion_format};
    const std::array sss_spatial_blend_attachments{
        blend_attachment, blend_attachment};
    const std::array sss_temporal_blend_attachments{
        blend_attachment, blend_attachment, blend_attachment};
    const VkPipelineColorBlendStateCreateInfo sss_spatial_blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = static_cast<std::uint32_t>(sss_spatial_blend_attachments.size()),
        .pAttachments = sss_spatial_blend_attachments.data(),
    };
    const VkPipelineColorBlendStateCreateInfo sss_temporal_blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = static_cast<std::uint32_t>(sss_temporal_blend_attachments.size()),
        .pAttachments = sss_temporal_blend_attachments.data(),
    };
    const VkPipelineRenderingCreateInfo sss_spatial_rendering{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = static_cast<std::uint32_t>(sss_spatial_formats.size()),
        .pColorAttachmentFormats = sss_spatial_formats.data(),
        .depthAttachmentFormat = swapchain_.depth_format(),
    };
    const VkPipelineRenderingCreateInfo sss_temporal_rendering{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = static_cast<std::uint32_t>(sss_temporal_formats.size()),
        .pColorAttachmentFormats = sss_temporal_formats.data(),
        .depthAttachmentFormat = swapchain_.depth_format(),
    };
    const auto create_subsurface_geometry_pipeline =
        [this, &gi_specialization, &pipeline_info, &create_prepass_variants, &define_geometry,
         &sss_spatial_rendering, &sss_temporal_rendering,
         &sss_spatial_blend, &sss_temporal_blend,
         &model_stages_for, &model_dynamic_state](
            const std::filesystem::path& vertex_path,
            const std::filesystem::path& fragment_path,
            const VkPipelineVertexInputStateCreateInfo& vertex_input_state,
            const VkPipelineInputAssemblyStateCreateInfo& input_assembly_state,
            const bool temporal,
            GraphicsPipeline*& equal,
            GraphicsPipeline*& existing_depth,
            const char* debug_name,
            const bool spom_model = false) {
            const auto stages = model_stages_for(
                spom_model, temporal, vertex_path, fragment_path.string(),
                &gi_specialization);
            VkGraphicsPipelineCreateInfo info = pipeline_info;
            info.pNext = temporal
                ? static_cast<const void*>(&sss_temporal_rendering)
                : static_cast<const void*>(&sss_spatial_rendering);
            info.stageCount = 2U;
            info.pStages = stages.data();
            info.pVertexInputState = &vertex_input_state;
            if (vertex_path.string().starts_with("editor_model"))
                info.pDynamicState = &model_dynamic_state;
            info.pInputAssemblyState = &input_assembly_state;
            info.pColorBlendState = temporal ? &sss_temporal_blend : &sss_spatial_blend;
            create_prepass_variants(info, equal, existing_depth, nullptr, spom_model);
            return define_geometry(info, debug_name);
        };
    subsurface_spatial_.cubes = create_subsurface_geometry_pipeline(
        "cube.vert.spv", "cube_sss.frag.spv", vertex_input, input_assembly,
        false, equal_subsurface_spatial_.cubes, depth_geometry_.cubes,
        "SSS spatial instancing pipeline");
    subsurface_spatial_.scene = create_subsurface_geometry_pipeline(
        scene_vertex_shader, scene_sss_frag_spv, vertex_input, input_assembly,
        false, equal_subsurface_spatial_.scene, depth_geometry_.scene,
        "SSS spatial scene pipeline");
    subsurface_spatial_.terrain = create_subsurface_geometry_pipeline(
        "terrain.vert.spv", scene_sss_frag_spv, terrain_vertex_input,
        terrain_input_assembly, false, equal_subsurface_spatial_.terrain,
        depth_geometry_.terrain, "SSS spatial terrain pipeline");
    subsurface_temporal_.cubes = create_subsurface_geometry_pipeline(
        "cube_aa.vert.spv", "cube_aa_sss.frag.spv", vertex_input, input_assembly,
        true, equal_subsurface_temporal_.cubes, depth_temporal_geometry_.cubes,
        "SSS temporal instancing pipeline");
    subsurface_temporal_.scene = create_subsurface_geometry_pipeline(
        aa_scene_vertex_shader, scene_aa_sss_frag_spv, vertex_input,
        input_assembly, true, equal_subsurface_temporal_.scene,
        depth_temporal_geometry_.scene, "SSS temporal scene pipeline");
    subsurface_temporal_.terrain = create_subsurface_geometry_pipeline(
        "terrain_aa.vert.spv", scene_aa_sss_frag_spv, terrain_vertex_input,
        terrain_input_assembly, true, equal_subsurface_temporal_.terrain,
        depth_temporal_geometry_.terrain, "SSS temporal terrain pipeline");
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        subsurface_spatial_.models = create_subsurface_geometry_pipeline(
            "editor_model.vert.spv", editor_model_sss_frag_spv,
            editor_model_vertex_input, input_assembly, false,
            equal_subsurface_spatial_.models, depth_geometry_.models,
            "SSS spatial editor model pipeline");
        std::array<VkVertexInputBindingDescription, 2U> aa_sss_model_bindings{};
        std::array<VkVertexInputAttributeDescription, 5U> aa_sss_model_attributes{};
        const VkPipelineVertexInputStateCreateInfo aa_sss_editor_model_vertex_input =
            build_aa_editor_model_vertex_input(
                editor_model_vertex_input, aa_sss_model_bindings, aa_sss_model_attributes);
        subsurface_temporal_.models = create_subsurface_geometry_pipeline(
            "editor_model_aa.vert.spv", editor_model_aa_sss_frag_spv,
            aa_sss_editor_model_vertex_input, input_assembly, true,
            equal_subsurface_temporal_.models, depth_temporal_geometry_.models,
            "SSS temporal editor model pipeline");
        subsurface_spatial_.spom_models =
            create_subsurface_geometry_pipeline(
                "editor_model.vert.spv", editor_model_sss_frag_spv,
                editor_model_vertex_input, input_assembly, false,
                equal_subsurface_spatial_.spom_models,
                depth_geometry_.spom_models,
                "SSS spatial SPOM editor model pipeline", true);
        subsurface_temporal_.spom_models =
            create_subsurface_geometry_pipeline(
                "editor_model_aa.vert.spv",
                editor_model_aa_sss_frag_spv,
                aa_sss_editor_model_vertex_input, input_assembly, true,
                equal_subsurface_temporal_.spom_models,
                depth_temporal_geometry_.spom_models,
                "SSS temporal SPOM editor model pipeline", true);
    }
#endif

    const VkShaderModule sky_vertex_module = cached_shader("sky.vert.spv");
    const VkShaderModule sky_fragment_module = cached_shader("sky.frag.spv");
    std::array<VkPipelineShaderStageCreateInfo, 2> sky_stages{};
    sky_stages[0].sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    sky_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    sky_stages[0].module = sky_vertex_module;
    sky_stages[0].pName = "main";
    sky_stages[1].sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    sky_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    sky_stages[1].module = sky_fragment_module;
    sky_stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo sky_vertex_input{};
    sky_vertex_input.sType =
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineRasterizationStateCreateInfo sky_rasterization =
        rasterization;
    sky_rasterization.cullMode = VK_CULL_MODE_NONE;
    VkPipelineDepthStencilStateCreateInfo sky_depth_stencil =
        depth_stencil;
    sky_depth_stencil.depthWriteEnable = VK_FALSE;
    sky_depth_stencil.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

    VkGraphicsPipelineCreateInfo sky_pipeline_info = pipeline_info;
    sky_pipeline_info.stageCount =
        static_cast<std::uint32_t>(sky_stages.size());
    sky_pipeline_info.pStages = sky_stages.data();
    sky_pipeline_info.pVertexInputState = &sky_vertex_input;
    sky_pipeline_info.pRasterizationState = &sky_rasterization;
    sky_pipeline_info.pDepthStencilState = &sky_depth_stencil;
    sky_pipeline_ = define_pipeline(sky_pipeline_info, "sky graphics pipeline");

    VkGraphicsPipelineCreateInfo spatial_sky_info = sky_pipeline_info;
    spatial_sky_info.pNext = &spatial_rendering_info;
    smaa_geometry_.sky = define_pipeline(spatial_sky_info, "SMAA color-only sky pipeline");

    for (std::size_t index = 0U; index < msaa_samples.size(); ++index) {
        if ((msaa_supported_sample_counts_ & msaa_samples[index]) == 0U) continue;
        VkPipelineMultisampleStateCreateInfo sample_state = multisampling;
        sample_state.rasterizationSamples = msaa_samples[index];
        sample_state.sampleShadingEnable = VK_FALSE;
        VkGraphicsPipelineCreateInfo msaa_sky_info = spatial_sky_info;
        msaa_sky_info.pMultisampleState = &sample_state;
        msaa_geometry_[index].sky = define_pipeline(msaa_sky_info, index == 0U ? "MSAA 2x sky pipeline" : "MSAA 4x sky pipeline");
    }

    const VkShaderModule aa_sky_fragment_module = cached_shader("sky_aa.frag.spv");
    std::array<VkPipelineShaderStageCreateInfo, 2> aa_sky_stages =
        sky_stages;
    aa_sky_stages[1].module = aa_sky_fragment_module;
    VkGraphicsPipelineCreateInfo aa_sky_pipeline_info =
        sky_pipeline_info;
    aa_sky_pipeline_info.pNext = &aa_rendering_info;
    aa_sky_pipeline_info.pStages = aa_sky_stages.data();
    aa_sky_pipeline_info.pColorBlendState = &aa_color_blend;
    aa_sky_pipeline_ = define_pipeline(aa_sky_pipeline_info, "AA sky graphics pipeline");

    const VkShaderModule sss_sky_fragment_module = cached_shader("sky_sss.frag.spv");
    auto sss_sky_stages = sky_stages;
    sss_sky_stages[1].module = sss_sky_fragment_module;
    VkGraphicsPipelineCreateInfo sss_spatial_sky_info = sky_pipeline_info;
    sss_spatial_sky_info.pNext = &sss_spatial_rendering;
    sss_spatial_sky_info.pStages = sss_sky_stages.data();
    sss_spatial_sky_info.pColorBlendState = &sss_spatial_blend;
    subsurface_spatial_.sky = define_pipeline(sss_spatial_sky_info, "SSS spatial sky pipeline");

    const VkShaderModule sss_temporal_sky_fragment_module = cached_shader("sky_aa_sss.frag.spv");
    auto sss_temporal_sky_stages = sky_stages;
    sss_temporal_sky_stages[1].module = sss_temporal_sky_fragment_module;
    VkGraphicsPipelineCreateInfo sss_temporal_sky_info = sky_pipeline_info;
    sss_temporal_sky_info.pNext = &sss_temporal_rendering;
    sss_temporal_sky_info.pStages = sss_temporal_sky_stages.data();
    sss_temporal_sky_info.pColorBlendState = &sss_temporal_blend;
    subsurface_temporal_.sky = define_pipeline(sss_temporal_sky_info, "SSS temporal sky pipeline");

#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        if (!context_->independent_blend_enabled()) {
            std::cerr << "Ocean transparency unavailable: independentBlend is unsupported; "
                         "using opaque water.\n";
        }
        // Reuse the fullscreen layout and attachment formats, but write the
        // ray/sea intersection depth so land occludes water in every AA path.
        const auto create_ocean = [&](VkGraphicsPipelineCreateInfo info,
                                      const char* shader, const char* name,
                                      const bool subsurface, bool inland) {
            const auto fragment_path = inland ? std::filesystem::path("inland_water" + std::string(shader).substr(5))
                                              : ocean_shader_directory_ / shader;
            const VkShaderModule fragment = cached_shader(fragment_path);
            auto stages = sky_stages;
            if (inland) stages[0].module = cached_shader(std::string_view(shader).starts_with("ocean_aa")
                ? "inland_water_aa.vert.spv" : "inland_water.vert.spv");
            stages[1].module = fragment;
            auto depth = sky_depth_stencil;
            depth.depthWriteEnable = VK_TRUE;
            auto blend = *info.pColorBlendState;
            std::array<VkPipelineColorBlendAttachmentState, 4> attachments{};
            assert(blend.attachmentCount <= attachments.size());
            std::copy_n(blend.pAttachments, blend.attachmentCount, attachments.begin());
            if (context_->independent_blend_enabled()) {
                // Blend radiance only; motion vectors and depth describe the surface.
                for (std::size_t index = 0; index < (subsurface ? 2U : 1U); ++index) {
                    auto& attachment = attachments[index];
                    attachment.blendEnable = VK_TRUE;
                    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    attachment.colorBlendOp = VK_BLEND_OP_ADD;
                    // Keep final image alpha opaque for ImGui composition. The
                    // SSS diffuse attachment instead clears its encoded profile.
                    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                    attachment.dstAlphaBlendFactor = subsurface && index == 0U
                        ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
                    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
                }
            }
            blend.pAttachments = attachments.data();
            info.pStages = stages.data();
            info.pDepthStencilState = &depth;
            info.pColorBlendState = &blend;
            return define_pipeline(info, name);
        };
        const auto create_water = [&](VkGraphicsPipelineCreateInfo info, const char* shader,
                                      const char* name, bool subsurface = false) {
            return WaterPipelines{create_ocean(info, shader, name, subsurface, false),
                                  create_ocean(info, shader, "inland water pipeline", subsurface, true)};
        };
        ocean_pipeline_ = create_water(
            sky_pipeline_info, "ocean.frag.spv", "ocean pipeline");
        smaa_geometry_.ocean = create_water(
            spatial_sky_info, "ocean.frag.spv", "spatial ocean pipeline");
        aa_ocean_pipeline_ = create_water(
            aa_sky_pipeline_info, "ocean_aa.frag.spv", "temporal ocean pipeline");
        subsurface_spatial_.ocean = create_water(
            sss_spatial_sky_info, "ocean_sss.frag.spv", "SSS spatial ocean pipeline", true);
        subsurface_temporal_.ocean = create_water(
            sss_temporal_sky_info, "ocean_aa_sss.frag.spv", "SSS temporal ocean pipeline", true);
        for (std::size_t index = 0U; index < msaa_samples.size(); ++index) {
            if ((msaa_supported_sample_counts_ & msaa_samples[index]) == 0U) continue;
            auto samples = multisampling;
            samples.rasterizationSamples = msaa_samples[index];
            samples.sampleShadingEnable = VK_FALSE;
            auto info = spatial_sky_info;
            info.pMultisampleState = &samples;
            msaa_geometry_[index].ocean = create_water(
                info, "ocean.frag.spv", index == 0U
                    ? "MSAA 2x ocean pipeline" : "MSAA 4x ocean pipeline");
        }

        const char* const transparent_frag_spv =
            "editor_model_transparent.frag.spv";
        const char* const transparent_aa_frag_spv =
            "editor_model_aa_transparent.frag.spv";
        const char* const transparent_sss_frag_spv =
            "editor_model_transparent_sss.frag.spv";
        const char* const transparent_aa_sss_frag_spv =
            "editor_model_aa_transparent_sss.frag.spv";
        std::array<VkVertexInputBindingDescription, 2U> transparent_aa_bindings{};
        std::array<VkVertexInputAttributeDescription, 5U> transparent_aa_attributes{};
        const VkPipelineVertexInputStateCreateInfo transparent_aa_vertex_input =
            build_aa_editor_model_vertex_input(
                editor_model_vertex_input,
                transparent_aa_bindings,
                transparent_aa_attributes);
        // Indexed knots share both vertex shader invocations at each join.
        std::array<VkVertexInputAttributeDescription,10> fiber_attributes{};
        const auto fiber_attribute = [&](unsigned location, unsigned vertex, unsigned attribute) {
            auto desc = editor_model_vertex_attributes[attribute];
            desc.location = location;
            desc.offset += vertex * model_vertex_stride_;
            fiber_attributes[location] = desc;
        };
        for (unsigned i=0; i<3; ++i) {
            fiber_attribute(i,i,0);
            fiber_attribute(7+i,i,2);
        }
        for (unsigned i=0; i<2; ++i) {
            fiber_attribute(3+i,i,1);
            fiber_attribute(5+i,i,3);
        }
        const VkPipelineVertexInputStateCreateInfo fiber_input{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1,
            .pVertexBindingDescriptions = &editor_model_vertex_binding,
            .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(fiber_attributes.size()),
            .pVertexAttributeDescriptions = fiber_attributes.data()};
        const auto create_transparent =
            [&](const VkGraphicsPipelineCreateInfo& base_info,
                const char* const fragment_shader,
                const char* const debug_name,
                const bool temporal,
                const bool subsurface,
                const bool spom_model,
                const VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
                const bool fibers = false) {
                const auto vertex = fibers ? (temporal ? "tressfx_aa.vert.spv" : "tressfx.vert.spv")
                                           : (temporal ? "editor_model_aa.vert.spv" : "editor_model.vert.spv");
                const auto stages = model_stages_for(
                    spom_model, temporal, vertex, std::string(fragment_shader),
                    &gi_specialization);
                VkPipelineDepthStencilStateCreateInfo depth = depth_stencil;
                depth.depthTestEnable = VK_TRUE;
                depth.depthWriteEnable = VK_FALSE;
                depth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

                VkPipelineMultisampleStateCreateInfo sample_state = multisampling;
                sample_state.rasterizationSamples = samples;
                sample_state.sampleShadingEnable = VK_FALSE;

                auto blend = *base_info.pColorBlendState;
                std::array<VkPipelineColorBlendAttachmentState, 4U> attachments{};
                assert(blend.attachmentCount <= attachments.size());
                std::copy_n(blend.pAttachments, blend.attachmentCount, attachments.begin());
                const std::uint32_t active_color_attachments = subsurface ? 2U : 1U;
                if (context_->independent_blend_enabled()) {
                    for (std::uint32_t idx = 0U; idx < blend.attachmentCount; ++idx) {
                        auto& attachment = attachments[idx];
                        if (idx < active_color_attachments) {
                            const bool sss_diffuse = subsurface && idx == 0U;
                            attachment.blendEnable = VK_TRUE;
                            attachment.srcColorBlendFactor =
                                sss_diffuse ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
                            attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                            attachment.colorBlendOp = VK_BLEND_OP_ADD;
                            attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                            attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                            attachment.alphaBlendOp = VK_BLEND_OP_ADD;
                            attachment.colorWriteMask = sss_diffuse
                                ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                   VK_COLOR_COMPONENT_B_BIT)
                                : (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                   VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
                        } else {
                            attachment.blendEnable = VK_FALSE;
                            attachment.colorWriteMask = 0U;
                        }
                    }
                } else {
                    for (std::uint32_t idx = 0U; idx < blend.attachmentCount; ++idx) {
                        auto& attachment = attachments[idx];
                        attachment.blendEnable = VK_TRUE;
                        attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                        attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                        attachment.colorBlendOp = VK_BLEND_OP_ADD;
                        attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                        attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                        attachment.alphaBlendOp = VK_BLEND_OP_ADD;
                        attachment.colorWriteMask =
                            VK_COLOR_COMPONENT_R_BIT |
                            VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT |
                            VK_COLOR_COMPONENT_A_BIT;
                    }
                }
                if (std::string_view(fragment_shader).starts_with("editor_model_wboit")) {
                    auto& sum = attachments[0];
                    sum.srcColorBlendFactor = sum.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
                    sum.srcAlphaBlendFactor = sum.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    auto& reveal = attachments[1];
                    reveal = sum;
                    reveal.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                    reveal.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    reveal.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
                }
                blend.pAttachments = attachments.data();

                VkGraphicsPipelineCreateInfo info = base_info;
                info.stageCount = 2U;
                info.pStages = stages.data();
                info.pVertexInputState = fibers ? &fiber_input : temporal
                    ? &transparent_aa_vertex_input
                    : &editor_model_vertex_input;
                info.pInputAssemblyState = &input_assembly;
                info.pRasterizationState = &rasterization;
                info.pMultisampleState = &sample_state;
                info.pDepthStencilState = &depth;
                info.pColorBlendState = &blend;
                info.pDynamicState = &model_dynamic_state;
                return define_pipeline(info, debug_name);
            };
        const auto create_transparent_pair =
            [&](TransparentModelPipelines& target,
                const VkGraphicsPipelineCreateInfo& base_info,
                const char* const fragment_shader,
                const char* const debug_prefix,
                const bool temporal,
                const bool subsurface,
                const VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
                const std::string model_name =
                    std::string(debug_prefix) + " transparent model pipeline";
                target.models = create_transparent(
                    base_info, fragment_shader, model_name.c_str(),
                    temporal, subsurface, false, samples);
                if (authored_scene_enabled_) {
                    const std::string spom_name =
                        std::string(debug_prefix) + " transparent SPOM model pipeline";
                    target.spom_models = create_transparent(
                        base_info, fragment_shader, spom_name.c_str(),
                        temporal, subsurface, true, samples);
                    if (enable_tressfx_detail_) {
                        const std::string name = std::string(debug_prefix) + " TressFX fiber pipeline";
                        target.fibers = create_transparent(
                            base_info, fragment_shader, name.c_str(),
                            temporal, subsurface, false, samples, true);
                    }
                }
            };
        VkFormatProperties reveal_features{};
        vkGetPhysicalDeviceFormatProperties(context_->physical_device(), smaa_weights_format, &reveal_features);
        if (fog_supported_ && context_->independent_blend_enabled() &&
            (reveal_features.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
            const std::array formats{aa_color_format, smaa_weights_format};
            auto rendering = spatial_rendering_info;
            rendering.colorAttachmentCount = 2;
            rendering.pColorAttachmentFormats = formats.data();
            auto info = spatial_sky_info;
            info.pNext = &rendering;
            auto blend = *info.pColorBlendState;
            const std::array attachments{blend.pAttachments[0], blend.pAttachments[0]};
            blend.attachmentCount = 2;
            blend.pAttachments = attachments.data();
            info.pColorBlendState = &blend;
            create_transparent_pair(transparent_wboit_, info,
                "editor_model_wboit.frag.spv",
                "Weighted blended", false, false);
        }
        create_transparent_pair(
            transparent_direct_, sky_pipeline_info, transparent_frag_spv,
            "Direct", false, false);
        create_transparent_pair(
            transparent_spatial_, spatial_sky_info, transparent_frag_spv,
            "Spatial", false, false);
        create_transparent_pair(
            transparent_temporal_, aa_sky_pipeline_info, transparent_aa_frag_spv,
            "Temporal", true, false);
        create_transparent_pair(
            transparent_subsurface_spatial_, sss_spatial_sky_info, transparent_sss_frag_spv,
            "SSS spatial", false, true);
        create_transparent_pair(
            transparent_subsurface_temporal_, sss_temporal_sky_info, transparent_aa_sss_frag_spv,
            "SSS temporal", true, true);
        for (std::size_t index = 0U; index < msaa_samples.size(); ++index) {
            if ((msaa_supported_sample_counts_ & msaa_samples[index]) == 0U) continue;
            create_transparent_pair(
                transparent_msaa_[index], spatial_sky_info, transparent_frag_spv,
                index == 0U ? "MSAA 2x" : "MSAA 4x", false, false, msaa_samples[index]);
        }
    }
#endif

    if (shadow_map_format_ == VK_FORMAT_UNDEFINED) {
        fatal("Shadow-map format was not selected before pipeline creation.");
    }
    VkPipelineRasterizationStateCreateInfo shadow_rasterization =
        rasterization;
    shadow_rasterization.depthBiasEnable = VK_TRUE;
    shadow_rasterization.depthBiasConstantFactor = 1.25F;
    shadow_rasterization.depthBiasSlopeFactor = 1.75F;
    const VkPipelineColorBlendStateCreateInfo shadow_color_blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 0,
        .pAttachments = nullptr,
    };
    const VkPipelineRenderingCreateInfo shadow_rendering_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 0,
        .pColorAttachmentFormats = nullptr,
        .depthAttachmentFormat = shadow_map_format_,
    };
    VkPipelineVertexInputStateCreateInfo shadow_vertex_input =
        terrain_vertex_input;
    shadow_vertex_input.vertexAttributeDescriptionCount = 1;
    VkGraphicsPipelineCreateInfo shadow_pipeline_info = pipeline_info;
    // Shadow projections, comparison samplers and positive bias retain the
    // conventional depth contract independently of the reverse-Z camera.
    auto shadow_depth_stencil = depth_stencil;
    shadow_depth_stencil.depthCompareOp = VK_COMPARE_OP_LESS;
    shadow_pipeline_info.pDepthStencilState = &shadow_depth_stencil;
    shadow_pipeline_info.pNext = &shadow_rendering_info;
    shadow_pipeline_info.stageCount = 1;
    shadow_pipeline_info.pVertexInputState = &shadow_vertex_input;
    shadow_pipeline_info.pInputAssemblyState = &terrain_input_assembly;
    shadow_pipeline_info.pRasterizationState = &shadow_rasterization;
    shadow_pipeline_info.pColorBlendState = &shadow_color_blend;
    const VkShaderModule terrain_shadow_vertex_module = cached_shader("terrain_shadow.vert.spv");
    const VkPipelineShaderStageCreateInfo terrain_shadow_stage{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = terrain_shadow_vertex_module,
        .pName = "main",
    };
    VkGraphicsPipelineCreateInfo terrain_shadow_pipeline_info =
        shadow_pipeline_info;
    terrain_shadow_pipeline_info.pStages = &terrain_shadow_stage;
    terrain_shadow_pipeline_ = define_pipeline(terrain_shadow_pipeline_info, "simplified heightfield shadow pipeline");

    VkPipelineVertexInputStateCreateInfo scene_shadow_vertex_input =
        vertex_input;
    scene_shadow_vertex_input.vertexAttributeDescriptionCount = 1U;
    const VkShaderModule scene_shadow_vertex_module = cached_shader("shadow.vert.spv");
    const VkPipelineShaderStageCreateInfo scene_shadow_stage{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = scene_shadow_vertex_module,
        .pName = "main",
    };
    VkGraphicsPipelineCreateInfo scene_shadow_pipeline_info =
        shadow_pipeline_info;
    scene_shadow_pipeline_info.pStages = &scene_shadow_stage;
    scene_shadow_pipeline_info.pVertexInputState =
        &scene_shadow_vertex_input;
    scene_shadow_pipeline_info.pInputAssemblyState = &input_assembly;
    scene_shadow_pipeline_ = define_pipeline(scene_shadow_pipeline_info, "PBR demo sample shadow pipeline");

#if NANE_EDITOR_ENABLED
    const auto authored_shadow_shader = cached_shader("editor_shadow.vert.spv");
    auto authored_shadow_stage = terrain_shadow_stage;
    authored_shadow_stage.module = authored_shadow_shader;
    auto authored_shadow_info = scene_shadow_pipeline_info;
    authored_shadow_info.pStages = &authored_shadow_stage;
    authored_shadow_pipeline_ = define_pipeline(authored_shadow_info, "authored cube shadow pipeline");
    const auto model_shadow_shader = cached_shader("editor_model_shadow.vert.spv");
    const VkShaderModule model_shadow_fragment = cached_shader("editor_model_depth.frag.spv");
    const std::array model_shadow_stages{
        VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = model_shadow_shader, .pName = "main"},
        VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = model_shadow_fragment, .pName = "main"},
    };
    VkGraphicsPipelineCreateInfo model_shadow_info = authored_shadow_info;
    model_shadow_info.pVertexInputState = &editor_model_depth_vertex_input;
    model_shadow_info.stageCount = static_cast<std::uint32_t>(model_shadow_stages.size());
    model_shadow_info.pStages = model_shadow_stages.data();
    model_shadow_info.pDynamicState = &model_dynamic_state;
    model_shadow_pipeline_ = define_geometry(model_shadow_info, "imported model shadow pipeline");
    if (authored_scene_enabled_) {
        auto point_stages = model_shadow_stages;
        point_stages[0].module = cached_shader("point_shadow.vert.spv");
        point_stages[1].module = cached_shader("point_shadow.frag.spv");
        auto point_info = model_shadow_info;
        point_info.pStages = point_stages.data();
        point_shadow_pipeline_ = define_pipeline(point_info, "Omnidirectional shadow faces");
        auto opaque_point_info = point_info;
        opaque_point_info.stageCount = 1U;
        point_shadow_pipeline_->opaque = define_pipeline(opaque_point_info, "Opaque point shadow depth");
        point_stages[0].module = cached_shader("octahedral_point.vert.spv");
        point_stages[1].module = cached_shader("octahedral_depth.frag.spv");
        point_shadow_pipeline_->card = define_pipeline(point_info,"Octahedral point shadow faces");
        auto relief_stages = model_shadow_stages;
        relief_stages[0].module = cached_shader("spom_shadow.vert.spv");
        relief_stages[1].module = cached_shader("spom_shadow.frag.spv");
        auto relief_input = editor_model_vertex_input;
        relief_input.vertexAttributeDescriptionCount = 3U;
        model_shadow_info.pVertexInputState = &relief_input;
        model_shadow_info.pStages = relief_stages.data();
        spom_model_shadow_pipeline_ = define_pipeline(model_shadow_info, "SPOM model shadow pipeline");
        relief_stages[0].module = cached_shader("spom_point.vert.spv");
        relief_stages[1].module = cached_shader("spom_point.frag.spv");
        point_cutout_spom_pipeline_ = define_pipeline(model_shadow_info, "Cutout SPOM point light faces");
    }
#endif

    const VkShaderModule fullscreen_vertex_module =
        cached_shader("fullscreen.vert.spv");
    const VkPipelineRasterizationStateCreateInfo
        fullscreen_rasterization{
            .sType =
                VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
            .lineWidth = 1.0F,
        };
    const VkPipelineDepthStencilStateCreateInfo no_depth_stencil{
        .sType =
            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_FALSE,
        .depthWriteEnable = VK_FALSE,
    };
    const VkPipelineColorBlendAttachmentState post_blend_attachment{
        .blendEnable = VK_FALSE,
        .colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT |
            VK_COLOR_COMPONENT_G_BIT |
            VK_COLOR_COMPONENT_B_BIT |
            VK_COLOR_COMPONENT_A_BIT,
    };
    const VkPipelineColorBlendAttachmentState hud_blend_attachment{
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT |
            VK_COLOR_COMPONENT_G_BIT |
            VK_COLOR_COMPONENT_B_BIT |
            VK_COLOR_COMPONENT_A_BIT,
    };
    enum class Mask { off, write, read };
    const auto create_fullscreen_pipeline =
        [this, &define_pipeline, &gi_specialization, fullscreen_vertex_module, &sky_vertex_input, &input_assembly,
         &viewport_state, &fullscreen_rasterization, &multisampling, &no_depth_stencil,
         &dynamic_state, &cached_shader](
            const std::filesystem::path &fragment_path, const VkFormat output_format,
            const VkPipelineLayout layout,
            const VkPipelineColorBlendAttachmentState &attachment_blend,
            const VkFormat depth_format, const char *const debug_name,
            const VkShaderModule vertex_override = VK_NULL_HANDLE,
            const VkPipelineVertexInputStateCreateInfo* vertex_input_override = nullptr,
            Mask mask = Mask::off) {
            auto depth_state = no_depth_stencil;
            const bool masked = post_stencil_supported_ && mask != Mask::off;
            if (masked) {
                const bool write = mask == Mask::write;
                depth_state.stencilTestEnable = VK_TRUE;
                depth_state.front = depth_state.back = VkStencilOpState{
                    .failOp = VK_STENCIL_OP_KEEP, .passOp = write ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
                    .depthFailOp = VK_STENCIL_OP_KEEP, .compareOp = write ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL,
                    .compareMask = 1U, .writeMask = write ? 1U : 0U, .reference = 1U};
            }
            const VkShaderModule fullscreen_fragment_module =
                cached_shader(fragment_path);
            const std::array shader_stages{
                VkPipelineShaderStageCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_VERTEX_BIT,
                    .module = vertex_override ? vertex_override : fullscreen_vertex_module,
                    .pName = "main",
                },
                VkPipelineShaderStageCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = fullscreen_fragment_module,
                    .pName = "main",
                    .pSpecializationInfo = &gi_specialization,
                },
            };
            const VkPipelineColorBlendStateCreateInfo blend_state{
                .sType =
                    VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = 1,
                .pAttachments = &attachment_blend,
            };
            const VkPipelineRenderingCreateInfo pass_rendering_info{
                .sType =
                    VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &output_format,
                .depthAttachmentFormat = depth_format,
                .stencilAttachmentFormat = masked ? VK_FORMAT_S8_UINT : VK_FORMAT_UNDEFINED,
            };
            const VkGraphicsPipelineCreateInfo info{
                .sType =
                    VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .pNext = &pass_rendering_info,
                .stageCount =
                    static_cast<std::uint32_t>(shader_stages.size()),
                .pStages = shader_stages.data(),
                .pVertexInputState = vertex_input_override ? vertex_input_override : &sky_vertex_input,
                .pInputAssemblyState = &input_assembly,
                .pViewportState = &viewport_state,
                .pRasterizationState = &fullscreen_rasterization,
                .pMultisampleState = &multisampling,
                .pDepthStencilState = &depth_state,
                .pColorBlendState = &blend_state,
                .pDynamicState = &dynamic_state,
                .layout = layout,
            };
            return define_pipeline(info, debug_name);
        };

#if NANE_EDITOR_ENABLED
    if ((editor_output_enabled_ || overlay_picking) && authored_scene_enabled_) {
        constexpr VkFormat mask_format = VK_FORMAT_R32_UINT;
        auto target = rendering_info;
        target.pColorAttachmentFormats = &mask_format;
        auto depth = depth_stencil;
        depth.depthWriteEnable = VK_FALSE;
        depth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        const std::array entries{VkSpecializationMapEntry{11U, 0U, sizeof(VkBool32)},
                                 VkSpecializationMapEntry{7U, sizeof(VkBool32), sizeof(VkBool32)}};
        auto samples = multisampling;
        const auto make_mask = [&](const char* vertex, const char* fragment,
                                   VkPipelineVertexInputStateCreateInfo input, std::uint32_t attributes,
                                   bool procedural = false) {
            const bool terrain = input.pVertexBindingDescriptions == &terrain_vertex_binding;
            auto mask_stages = stages;
            mask_stages[0].module = cached_shader(vertex);
            const std::array<VkBool32, 2> values{depth.depthWriteEnable, VK_TRUE};
            const VkSpecializationInfo specialize{procedural ? 2U : 1U, entries.data(), sizeof(values), values.data()};
            mask_stages[0].pSpecializationInfo = &specialize;
            mask_stages[1].module = cached_shader(fragment);
            mask_stages[1].pSpecializationInfo = nullptr;
            input.vertexAttributeDescriptionCount = attributes;
            auto info = pipeline_info;
            info.pStages = mask_stages.data();
            info.pNext = &target;
            info.pMultisampleState = &samples;
            info.pDepthStencilState = &depth;
            info.pVertexInputState = &input;
            if (terrain) info.pInputAssemblyState = &terrain_input_assembly;
            if (attributes > 1U) info.pDynamicState = &model_dynamic_state;
            auto* result = define_pipeline(info, depth.depthWriteEnable ? "editor pixel pick" : "editor selection mask");
            result->compile();
            return result;
        };
        const auto make_geometry = [&](SpatialPipelines& mask, VkSampleCountFlagBits count) {
            samples.rasterizationSamples = count;
            mask.scene = make_mask("selection.vert.spv", "selection.frag.spv", vertex_input, 1);
            mask.terrain = make_mask("selection_terrain.vert.spv", "selection.frag.spv", terrain_vertex_input, 1);
            mask.models = make_mask("selection_model.vert.spv", "selection_model.frag.spv", editor_model_depth_vertex_input, 2);
            mask.models->grass = make_mask("selection_model.vert.spv", "selection_model.frag.spv", editor_model_depth_vertex_input, 2, true);
            mask.models->card = make_mask("selection_card.vert.spv", "selection_card.frag.spv", editor_model_depth_vertex_input, 2);
            mask.spom_models = make_mask("selection_spom.vert.spv", "selection_spom.frag.spv", editor_model_vertex_input, 3);
        };
        if (editor_output_enabled_) {
            make_geometry(selection_geometry_, VK_SAMPLE_COUNT_1_BIT);
            for (std::size_t i = 0; i < msaa_samples.size(); ++i)
                if (msaa_supported_sample_counts_ & msaa_samples[i])
                    make_geometry(selection_msaa_geometry_[i], msaa_samples[i]);
            selection_outline_ = create_fullscreen_pipeline("selection_outline.frag.spv", color_format,
                pipeline_layout_, hud_blend_attachment, VK_FORMAT_UNDEFINED, "editor selection outline");
            selection_outline_->compile();
        }
        // Resolve the nearest fragment, including overlapping transparent surfaces,
        // without changing scene depth or requiring per-sample ID readbacks.
        depth.depthWriteEnable = VK_TRUE;
        depth.depthCompareOp = VK_COMPARE_OP_GREATER;
        make_geometry(pick_geometry_, VK_SAMPLE_COUNT_1_BIT);
    }
#endif

    if (fog_supported_) {
        auto fog_blend_attachment = hud_blend_attachment;
        // Fog changes radiance only; preserve scene alpha used by other passes.
        fog_blend_attachment.colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
#if NANE_EDITOR_ENABLED
        if (transparent_wboit_.models) {
            wboit_composite_ = create_fullscreen_pipeline("wboit_composite.frag.spv", aa_color_format, post_process_pipeline_layout_,
                    fog_blend_attachment, VK_FORMAT_UNDEFINED, "Composite weighted transparency");
        }
        auto particle_blend = fog_blend_attachment;
        particle_blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        particle_pipeline_ = create_fullscreen_pipeline("particle.frag.spv", aa_color_format, effect_layout_.get(), particle_blend,
                VK_FORMAT_UNDEFINED, "Particle billboards", cached_shader("particle.vert.spv"));
        const VkVertexInputBindingDescription binding{0, sizeof(glm::vec4), VK_VERTEX_INPUT_RATE_INSTANCE};
        const VkVertexInputAttributeDescription attribute{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
        const VkPipelineVertexInputStateCreateInfo input{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &attribute};
        cpu_particle_pipeline_ = create_fullscreen_pipeline("particle.frag.spv", aa_color_format, effect_layout_.get(), particle_blend,
                VK_FORMAT_UNDEFINED, "CPU particle billboards", cached_shader("cpu_particle.vert.spv"), &input);
        decal_pipeline_ = create_fullscreen_pipeline("projected_decal.frag.spv", aa_color_format, effect_layout_.get(), fog_blend_attachment,
                VK_FORMAT_UNDEFINED, "Projected decals");
#endif
        auto cloud_blend = fog_blend_attachment;
        cloud_blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cloud_trace_pipeline_ = create_fullscreen_pipeline("cloud_trace.frag.spv", aa_color_format, post_process_pipeline_layout_,
                post_blend_attachment, VK_FORMAT_UNDEFINED, "Distant cloud integration");
        cloud_resolve_pipeline_ = create_fullscreen_pipeline("cloud_resolve.frag.spv", aa_color_format, post_process_pipeline_layout_,
                cloud_blend, VK_FORMAT_UNDEFINED, "Depth-aware cloud resolve");
        cloud_pipeline_ = create_fullscreen_pipeline("clouds.frag.spv", aa_color_format, post_process_pipeline_layout_,
                cloud_blend, VK_FORMAT_UNDEFINED, "Volumetric clouds");
        snow_pipeline_ = create_fullscreen_pipeline("snowfall.frag.spv", aa_color_format, post_process_pipeline_layout_,
                fog_blend_attachment, VK_FORMAT_UNDEFINED, "Wind-driven snow", cached_shader("snowfall.vert.spv"));
        const auto force_direct = SDL_getenv("NANE_PRECIPITATION_DIRECT");
        if (!surface_shader_directory_.empty() && !(force_direct && std::string_view(force_direct) == "1") &&
            std::filesystem::is_regular_file(surface_shader_directory_ / snowfall_cull) &&
            std::filesystem::is_regular_file(surface_shader_directory_ / snowfall_draw)) {
            const auto module = load_shader(snowfall_cull);
            const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                          .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module.get(), .pName = "main"},
                .layout = post_process_pipeline_layout_};
            VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &info, nullptr,
                snow_cull_.put(context_->device(), vkDestroyPipeline)));
            context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(snow_cull_.get()), "Precipitation culling");
            indirect_snow_pipeline_ = create_fullscreen_pipeline("snowfall.frag.spv", aa_color_format,
                post_process_pipeline_layout_, fog_blend_attachment, VK_FORMAT_UNDEFINED,
                "Visible precipitation", cached_shader(snowfall_draw));
            std::clog << "Project precipitation: compute + indirect draw\n";
        } else {
            std::clog << "Project precipitation: direct draw\n";
        }
        rain_pipeline_ = create_fullscreen_pipeline("rain.frag.spv", aa_color_format, post_process_pipeline_layout_,
                fog_blend_attachment, VK_FORMAT_UNDEFINED, "Wind-driven rain", cached_shader("rain.vert.spv"));
        auto additive = cloud_blend;
        additive.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        point_volume_pipeline_ = create_fullscreen_pipeline("point_volume.frag.spv", aa_color_format,
                post_process_pipeline_layout_, additive, VK_FORMAT_UNDEFINED,
                "Point light scattering", cached_shader("point_volume.vert.spv"));
        fog_trace_pipeline_ = create_fullscreen_pipeline("fog_trace.frag.spv", aa_color_format, post_process_pipeline_layout_,
                post_blend_attachment, VK_FORMAT_UNDEFINED, "Fog sun visibility");
        fog_resolve_pipeline_ = create_fullscreen_pipeline("fog_resolve.frag.spv", aa_color_format, post_process_pipeline_layout_,
                fog_blend_attachment, VK_FORMAT_UNDEFINED, "Depth-aware fog resolve");
        fog_pipeline_ = create_fullscreen_pipeline(
                "fog.frag.spv", aa_color_format, post_process_pipeline_layout_,
                fog_blend_attachment, VK_FORMAT_UNDEFINED, "Atmospheric height fog");
    }
    if (lens_supported_) {
        lens_pipeline_ = create_fullscreen_pipeline("camera_lens.frag.spv", aa_color_format, post_process_pipeline_layout_,
                post_blend_attachment, VK_FORMAT_UNDEFINED, "Camera lens and underwater color");
        auto glow = post_blend_attachment;
        glow.blendEnable = VK_TRUE;
        glow.srcColorBlendFactor = glow.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        glow.colorBlendOp = VK_BLEND_OP_ADD;
        glow.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
        bloom_resolve_pipeline_ = create_fullscreen_pipeline("bloom_resolve.frag.spv", aa_color_format,
            post_process_pipeline_layout_, glow, VK_FORMAT_UNDEFINED, "Bloom composite");
    }
    constexpr std::array<const char*, 4> edge_shader_paths{
        "smaa_edge_low.frag.spv",
        "smaa_edge_medium.frag.spv",
        "smaa_edge_high.frag.spv",
        "smaa_edge_ultra.frag.spv",
    };
    constexpr std::array<const char*, 4> blurred_edge_shader_paths{
        "smaa_edge_blurred_low.frag.spv",
        "smaa_edge_blurred_medium.frag.spv",
        "smaa_edge_blurred_high.frag.spv",
        "smaa_edge_blurred_ultra.frag.spv",
    };
    constexpr std::array<const char*, 4> blend_shader_paths{
        "smaa_blend_low.frag.spv",
        "smaa_blend_medium.frag.spv",
        "smaa_blend_high.frag.spv",
        "smaa_blend_ultra.frag.spv",
    };
    subsurface_horizontal_pipeline_ = create_fullscreen_pipeline(
            "subsurface_blur.frag.spv", aa_color_format,
            subsurface_pipeline_layout_, post_blend_attachment,
            VK_FORMAT_UNDEFINED, "SSS horizontal diffusion", VK_NULL_HANDLE, nullptr, Mask::write);
    auto scattering = post_blend_attachment;
    scattering.blendEnable = VK_TRUE;
    scattering.srcColorBlendFactor = scattering.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    scattering.colorBlendOp = VK_BLEND_OP_ADD;
    scattering.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    subsurface_vertical_pipeline_ = create_fullscreen_pipeline(
            "subsurface_blur_vertical.frag.spv", aa_color_format,
            subsurface_pipeline_layout_, scattering,
            VK_FORMAT_UNDEFINED, "SSS vertical diffusion and composition", VK_NULL_HANDLE, nullptr, Mask::read);
    for (std::size_t index = 0;
         index < smaa_edge_pipelines_.size();
         ++index) {
        smaa_edge_pipelines_[index] =
            create_fullscreen_pipeline(
                edge_shader_paths[index],
                smaa_edges_format,
                post_process_pipeline_layout_,
                post_blend_attachment,
                VK_FORMAT_UNDEFINED,
                "SMAA edge detection pipeline", VK_NULL_HANDLE, nullptr, Mask::write);
        smaa_blurred_edge_pipelines_[index] =
            create_fullscreen_pipeline(
                blurred_edge_shader_paths[index],
                smaa_edges_format,
                post_process_pipeline_layout_,
                post_blend_attachment,
                VK_FORMAT_UNDEFINED,
                "SMAA blurred-source edge detection pipeline", VK_NULL_HANDLE, nullptr, Mask::write);
        smaa_blend_pipelines_[index] =
            create_fullscreen_pipeline(
                blend_shader_paths[index],
                smaa_weights_format,
                post_process_pipeline_layout_,
                post_blend_attachment,
                VK_FORMAT_UNDEFINED,
                "SMAA blend weight pipeline", VK_NULL_HANDLE, nullptr, Mask::read);
    }
    smaa_neighborhood_pipeline_ = create_fullscreen_pipeline(
        "smaa_neighborhood.frag.spv",
        swapchain_.color_format(),
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "SMAA neighborhood pipeline");
    smaa_blurred_neighborhood_pipeline_ = create_fullscreen_pipeline(
        "smaa_neighborhood_blurred.frag.spv",
        swapchain_.color_format(),
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "SMAA blurred-source neighborhood pipeline");
    smaa_neighborhood_history_pipeline_ = create_fullscreen_pipeline(
        "smaa_neighborhood_history.frag.spv",
        aa_color_format,
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "SMAA T2x current-frame neighborhood pipeline");
    smaa_temporal_resolve_pipeline_ = create_fullscreen_pipeline(
        "smaa_temporal_resolve.frag.spv",
        swapchain_.color_format(),
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "SMAA T2x two-frame resolve pipeline");
    motion_blur_pipeline_ = create_fullscreen_pipeline(
        "motion_blur_scene.frag.spv",
        swapchain_.color_format(),
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "Depth-aware velocity motion blur pipeline");
    motion_blur_hdr_pipeline_ = create_fullscreen_pipeline(
        "motion_blur_scene.frag.spv",
        aa_color_format,
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "HDR depth-aware velocity motion blur pipeline");
    motion_blur_reconstructed_pipeline_ = create_fullscreen_pipeline(
        "motion_blur_reconstructed.frag.spv",
        swapchain_.color_format(),
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "Reconstructed depth-aware velocity motion blur pipeline");
    const auto create_motion_blur_compute_pipeline =
        [this](const char* shader_path, VkPipeline& destination,
               const char* debug_name) {
            const auto shader = load_shader(shader_path);
            const VkComputePipelineCreateInfo info{
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = VkPipelineShaderStageCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = shader.get(),
                    .pName = "main",
                },
                .layout = post_process_pipeline_layout_,
            };
            VK_CHECK(vkCreateComputePipelines(
                context_->device(), pipeline_cache_, 1U, &info, nullptr,
                &destination));
            context_->set_debug_name(
                VK_OBJECT_TYPE_PIPELINE, handle_value(destination), debug_name);
        };
    if (lens_supported_) {
        create_motion_blur_compute_pipeline("focus_tiles.comp.spv", focus_tiles_pipeline_, "Near focus footprint");
        create_motion_blur_compute_pipeline("bloom_upsample.comp.spv", bloom_upsample_pipeline_, "Bloom progressive tent");
        create_motion_blur_compute_pipeline("bloom_pyramid.comp.spv", bloom_pyramid_pipeline_, "Bloom reduction");
    }
    create_motion_blur_compute_pipeline(
        "motion_tile_max.comp.spv", motion_tile_max_pipeline_,
        "motion-blur TileMax pipeline");
    create_motion_blur_compute_pipeline(
        "motion_neighbor_max.comp.spv", motion_neighbor_max_pipeline_,
        "motion-blur NeighborMax pipeline");
    fsr_composite_pipeline_ = create_fullscreen_pipeline(
        "composite.frag.spv",
        swapchain_.color_format(),
        post_process_pipeline_layout_,
        post_blend_attachment,
        VK_FORMAT_UNDEFINED,
        "FSR 3 composite pipeline");
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup};
    vkGetPhysicalDeviceProperties2(context_->physical_device(), &properties);
    const bool quad = (subgroup.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) &&
                      (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT);
    if (quad) detail_tonemap_ = create_fullscreen_pipeline("tonemap_quad.frag.spv", swapchain_.color_format(),
        post_process_pipeline_layout_, post_blend_attachment, VK_FORMAT_UNDEFINED, "Vegetation display mapping");
    tonemap_pipeline_ = create_fullscreen_pipeline("tonemap.frag.spv",
                                   swapchain_.color_format(),
                                   post_process_pipeline_layout_, post_blend_attachment,
                                   VK_FORMAT_UNDEFINED, "HDR display mapping");
    const auto create_exposure_pipeline = [this](
                                             const char* shader_path,
                                             DeviceObject<VkPipeline>& destination,
                                             const char* debug_name) {
        const auto shader = load_shader(shader_path);
        const VkComputePipelineCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = VkPipelineShaderStageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = shader.get(),
                .pName = "main",
            },
            .layout = exposure_pipeline_layout_,
        };
        VK_CHECK(vkCreateComputePipelines(
            context_->device(), pipeline_cache_, 1U, &info, nullptr,
            destination.put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(
            VK_OBJECT_TYPE_PIPELINE, handle_value(destination.get()), debug_name);
    };
    create_exposure_pipeline(
        "exposure_histogram.comp.spv", exposure_histogram_pipeline_,
        "HDR exposure histogram");
    create_exposure_pipeline(
        "exposure_adapt.comp.spv", exposure_adapt_pipeline_,
        "HDR exposure adaptation");
    hud_pipeline_ = create_fullscreen_pipeline(
        "hud.frag.spv",
        swapchain_.color_format(),
        hud_pipeline_layout_,
        hud_blend_attachment,
        swapchain_.depth_format(),
        "anti-aliasing HUD pipeline");
#if NANE_EDITOR_ENABLED
    if (game_ui_pipeline_layout_.get() != VK_NULL_HANDLE) {
        const VkShaderModule ui_vert = cached_shader("game_ui.vert.spv");
        const VkShaderModule ui_frag = cached_shader("game_ui.frag.spv");
        const std::array ui_stages{
            VkPipelineShaderStageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = ui_vert,
                .pName = "main",
            },
            VkPipelineShaderStageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .module = ui_frag,
                .pName = "main",
            },
        };
        const VkVertexInputBindingDescription ui_binding{
            .binding = 0U,
            .stride = sizeof(GameUiVertex),
            .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
        };
        const std::array ui_attributes{
            VkVertexInputAttributeDescription{
                .location = 0U,
                .binding = 0U,
                .format = VK_FORMAT_R32G32_SFLOAT,
                .offset = static_cast<std::uint32_t>(offsetof(GameUiVertex, pos_px)),
            },
            VkVertexInputAttributeDescription{
                .location = 1U,
                .binding = 0U,
                .format = VK_FORMAT_R32G32_SFLOAT,
                .offset = static_cast<std::uint32_t>(offsetof(GameUiVertex, uv)),
            },
            VkVertexInputAttributeDescription{
                .location = 2U,
                .binding = 0U,
                .format = VK_FORMAT_R32_UINT,
                .offset = static_cast<std::uint32_t>(offsetof(GameUiVertex, rgba8)),
            },
        };
        const VkPipelineVertexInputStateCreateInfo ui_vertex_input{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1U,
            .pVertexBindingDescriptions = &ui_binding,
            .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(ui_attributes.size()),
            .pVertexAttributeDescriptions = ui_attributes.data(),
        };
        const VkPipelineColorBlendStateCreateInfo ui_blend_state{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1U,
            .pAttachments = &hud_blend_attachment,
        };
        const VkFormat ui_color_format = swapchain_.color_format();
        const auto build_ui_pipeline =
            [&](const VkFormat depth_format, GraphicsPipeline*& target, const char* debug_name) {
                const VkPipelineRenderingCreateInfo rendering_info{
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                    .colorAttachmentCount = 1U,
                    .pColorAttachmentFormats = &ui_color_format,
                    .depthAttachmentFormat = depth_format,
                };
                const VkGraphicsPipelineCreateInfo pipeline_info{
                    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                    .pNext = &rendering_info,
                    .stageCount = static_cast<std::uint32_t>(ui_stages.size()),
                    .pStages = ui_stages.data(),
                    .pVertexInputState = &ui_vertex_input,
                    .pInputAssemblyState = &input_assembly,
                    .pViewportState = &viewport_state,
                    .pRasterizationState = &fullscreen_rasterization,
                    .pMultisampleState = &multisampling,
                    .pDepthStencilState = &no_depth_stencil,
                    .pColorBlendState = &ui_blend_state,
                    .pDynamicState = &dynamic_state,
                    .layout = game_ui_pipeline_layout_.get(),
                };
                target = define_pipeline(pipeline_info, debug_name);
            };
        build_ui_pipeline(
            swapchain_.depth_format(),
            game_ui_direct_pipeline_,
            "game UI overlay direct pipeline");
        build_ui_pipeline(
            VK_FORMAT_UNDEFINED,
            game_ui_post_pipeline_,
            "game UI overlay postprocess pipeline");
    }
#endif

    const VkPushConstantRange compute_push_constants{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = 16,
    };
    const VkPipelineLayoutCreateInfo compute_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_set_layout_,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &compute_push_constants,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(),
        &compute_layout_info,
        nullptr,
        &compute_pipeline_layout_));
    const ShaderModule compute_module =
        load_shader("workload.comp.spv");
    const VkComputePipelineCreateInfo compute_info{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = VkPipelineShaderStageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = compute_module.get(),
            .pName = "main",
        },
        .layout = compute_pipeline_layout_,
    };
    VK_CHECK(vkCreateComputePipelines(
        context_->device(),
        pipeline_cache_,
        1,
        &compute_info,
        nullptr,
        &compute_pipeline_));
}

void VulkanRenderer::destroy_pipeline() noexcept {
    graphics_pipelines_.clear();
    pipeline_shaders_.clear();
#if NANE_EDITOR_ENABLED
    batch_compute_.reset();
    batch_compute_layout_.reset();
    batch_pool_.reset();
    batch_layout_.reset();
    for (auto& frame : frames_) {
        frame.visibility.batch_set = VK_NULL_HANDLE;
        frame.visibility.batch_revision = 0;
    }
    selection_geometry_ = {};
    pick_geometry_ = {};
    for (auto& mask : selection_msaa_geometry_) mask = {};
    selection_outline_ = nullptr;
    cpu_particle_pipeline_ = nullptr;
    particle_pipeline_ = nullptr;
    decal_pipeline_ = nullptr;
    effect_layout_.reset();
#endif
    lens_pipeline_ = nullptr;
    if (bloom_upsample_pipeline_) vkDestroyPipeline(context_->device(), bloom_upsample_pipeline_, nullptr);
    bloom_upsample_pipeline_ = VK_NULL_HANDLE;
    if (bloom_pyramid_pipeline_) vkDestroyPipeline(context_->device(), bloom_pyramid_pipeline_, nullptr);
    if (focus_tiles_pipeline_) vkDestroyPipeline(context_->device(), focus_tiles_pipeline_, nullptr);
    bloom_pyramid_pipeline_ = focus_tiles_pipeline_ = VK_NULL_HANDLE;
    bloom_resolve_pipeline_ = nullptr;
    cloud_pipeline_ = nullptr;
    cloud_trace_pipeline_ = nullptr;
    cloud_resolve_pipeline_ = nullptr;
    rain_pipeline_ = nullptr;
    snow_cull_.reset();
    indirect_snow_pipeline_ = nullptr;
    snow_pipeline_ = nullptr;
    point_shadow_pipeline_ = nullptr;
    point_cutout_spom_pipeline_ = nullptr;
    point_volume_pipeline_ = nullptr;
    fog_pipeline_ = nullptr;
    fog_trace_pipeline_ = nullptr;
    fog_resolve_pipeline_ = nullptr;
    for (std::size_t index = 0U; index < msaa_geometry_.size(); ++index) {
        msaa_geometry_[index] = {};
        depth_msaa_geometry_[index] = {};
        equal_msaa_[index] = {};
        lod_depth_msaa_model_[index] = {};
        lod_depth_msaa_spom_model_[index] = {};
    }
    subsurface_horizontal_pipeline_ = nullptr;
    subsurface_vertical_pipeline_ = nullptr;
    subsurface_spatial_ = {};
    subsurface_temporal_ = {};
    equal_subsurface_spatial_ = {};
    equal_subsurface_temporal_ = {};
    depth_geometry_ = {};
    depth_temporal_geometry_ = {};
    lod_depth_model_ = {};
    lod_depth_temporal_model_ = {};
    lod_depth_spom_model_ = {};
    lod_depth_temporal_spom_model_ = {};
    equal_direct_ = {};
    equal_spatial_ = {};
    equal_temporal_ = {};
    exposure_adapt_pipeline_.reset();
    exposure_histogram_pipeline_.reset();
    tonemap_pipeline_ = detail_tonemap_ = nullptr;
    authored_shadow_pipeline_ = {};
    model_shadow_pipeline_ = {};
    spom_model_shadow_pipeline_ = {};
    smaa_geometry_ = {};
    if (compute_pipeline_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(context_->device(), compute_pipeline_, nullptr);
        compute_pipeline_ = VK_NULL_HANDLE;
    }
    if (compute_pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(
            context_->device(), compute_pipeline_layout_, nullptr);
        compute_pipeline_layout_ = VK_NULL_HANDLE;
    }
#if NANE_EDITOR_ENABLED
    game_ui_direct_pipeline_ = nullptr;
    game_ui_post_pipeline_ = nullptr;
#endif
    hud_pipeline_ = nullptr;
    fsr_composite_pipeline_ = nullptr;
    smaa_neighborhood_pipeline_ = nullptr;
    smaa_blurred_neighborhood_pipeline_ = nullptr;
    motion_blur_pipeline_ = nullptr;
    motion_blur_reconstructed_pipeline_ = nullptr;
    motion_blur_hdr_pipeline_ = nullptr;
    if (motion_tile_max_pipeline_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(context_->device(), motion_tile_max_pipeline_, nullptr);
        motion_tile_max_pipeline_ = VK_NULL_HANDLE;
    }
    if (motion_neighbor_max_pipeline_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(context_->device(), motion_neighbor_max_pipeline_, nullptr);
        motion_neighbor_max_pipeline_ = VK_NULL_HANDLE;
    }
    smaa_temporal_resolve_pipeline_ = nullptr;
    smaa_neighborhood_history_pipeline_ = nullptr;
    smaa_blend_pipelines_ = {};
    smaa_edge_pipelines_ = {};
    smaa_blurred_edge_pipelines_ = {};
    aa_sky_pipeline_ = {};
    smaa_geometry_.ocean = {};
    ocean_pipeline_ = {};
    aa_ocean_pipeline_ = {};
#if NANE_EDITOR_ENABLED
    aa_editor_model_pipeline_ = {};
    aa_spom_editor_model_pipeline_ = {};
    transparent_wboit_ = {};
    wboit_composite_ = nullptr;
    transparent_direct_ = {};
    transparent_spatial_ = {};
    transparent_temporal_ = {};
    transparent_subsurface_spatial_ = {};
    transparent_subsurface_temporal_ = {};
    for (auto& transparent : transparent_msaa_) {
        transparent = {};
    }
#endif
    aa_scene_pipeline_ = {};
    aa_terrain_pipeline_ = {};
    aa_pipeline_ = {};
    sky_pipeline_ = nullptr;
    terrain_shadow_pipeline_ = nullptr;
    scene_shadow_pipeline_ = nullptr;
    scene_pipeline_ = nullptr;
#if NANE_EDITOR_ENABLED
    spom_visibility_depth_ = nullptr;
    spom_editor_model_pipeline_ = nullptr;
    editor_model_pipeline_ = nullptr;
#endif
    terrain_pipeline_ = nullptr;
    pipeline_ = nullptr;
    if (pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(context_->device(), pipeline_layout_, nullptr);
        pipeline_layout_ = VK_NULL_HANDLE;
    }
    if (hud_pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(
            context_->device(), hud_pipeline_layout_, nullptr);
        hud_pipeline_layout_ = VK_NULL_HANDLE;
    }
    if (post_process_pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(
            context_->device(),
            post_process_pipeline_layout_,
            nullptr);
        post_process_pipeline_layout_ = VK_NULL_HANDLE;
    }
    if (exposure_pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(
            context_->device(), exposure_pipeline_layout_, nullptr);
        exposure_pipeline_layout_ = VK_NULL_HANDLE;
    }
    if (subsurface_pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(
            context_->device(), subsurface_pipeline_layout_, nullptr);
        subsurface_pipeline_layout_ = VK_NULL_HANDLE;
    }
    if (subsurface_descriptor_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(
            context_->device(), subsurface_descriptor_set_layout_, nullptr);
        subsurface_descriptor_set_layout_ = VK_NULL_HANDLE;
    }
    if (anti_aliasing_descriptor_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(
            context_->device(),
            anti_aliasing_descriptor_set_layout_,
            nullptr);
        anti_aliasing_descriptor_set_layout_ = VK_NULL_HANDLE;
    }
    if (descriptor_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(
            context_->device(), descriptor_set_layout_, nullptr);
        descriptor_set_layout_ = VK_NULL_HANDLE;
    }
}

bool VulkanRenderer::draw_frame(
    FrameTimings& timings,
    const glm::mat4& view_matrix, SpotShadowSelector spot_selector
#if NANE_EDITOR_ENABLED
    ,
    ImDrawData* editor_draw_data
#endif
) {
    using Clock = std::chrono::steady_clock;
#if NANE_EDITOR_ENABLED
    if (editor_output_enabled_ && !draw_ui) {
        fatal("Editor renderer requires an initialized GUI backend.");
    }
#endif
    const auto milliseconds = [](const Clock::time_point begin,
                                 const Clock::time_point end) {
        return std::chrono::duration<double, std::milli>(end - begin).count();
    };
    const auto frame_now = Clock::now();
    if (last_frame_time_.time_since_epoch().count() != 0) {
        fsr_frame_time_ms_ = static_cast<float>(
            std::chrono::duration<double, std::milli>(
                frame_now - last_frame_time_).count());
    }
    last_frame_time_ = frame_now;
    if (vegetation_ && !lighting_paused_ && (gpu_grass_instances_ || has_grass_waves_ || scene_wind_.canopy > 0.F) &&
        std::isfinite(fsr_frame_time_ms_)) {
        const float rate = weather_.available() ? wind_clock_rate(weather_.clouds().wind_speed) : 1.F;
        gpu_grass_elapsed_seconds_ += rate * std::clamp(static_cast<double>(fsr_frame_time_ms_) * 0.001, 0.0, 0.25);
    }
    // Double accumulation avoids frame-rate-dependent loss of small deltas.
#if NANE_EDITOR_ENABLED
    const double dt = !lighting_paused_ && std::isfinite(fsr_frame_time_ms_)
        ? std::clamp(fsr_frame_time_ms_, 0.F, 250.F) * 0.001 : 0.0;
    surface_time_seconds_ += dt;
    if (has_scene_effects()) {
        particle_time_seconds_ += dt;
        particle_bursts_.advance(dt);
    }
#endif
    if (motion_blur_mode_actual() != MotionBlurMode::off &&
        (!std::isfinite(fsr_frame_time_ms_) || fsr_frame_time_ms_ > 250.0F)) {
        invalidate_temporal_history();
    }

    auto& frame = frames_[frame_index_];
    auto begin = Clock::now();
    VK_CHECK(vkWaitForFences(
        context_->device(), 1, &frame.fence, VK_TRUE, UINT64_MAX));
    timings.fence_wait_ms = milliseconds(begin, Clock::now());
    if (frame.submitted_serial > completed_graphics_serial_) {
        completed_graphics_serial_ = frame.submitted_serial;
    }
    sync_bg_gi_mode();
    sync_bg_cloud_mode();
    sync_bg_snow_mode();
    poll_bg_gi(false);
    poll_bg_cloud(false);
    sync_frame_gi_probe_descriptor(frame);
    sync_frame_cloud_descriptors(frame, frame_index_);
    if (mode_ == RunMode::instancing) {
        const auto capacity = static_cast<std::uint32_t>(instance_buffer_.size() / sizeof(InstanceData));
        if (instancing_count_ > capacity)
            prepare_instance_buffer(std::max(instancing_count_, std::min(max_instance_capacity_, capacity * 2U)));
    }
    if (bg_snow_enabled()) {
        snow_mesher_.poll_async(snow_surface_);
        snow_mesher_.async.frame_bound_slot[frame_index_] = snow_mesher_.async.published_slot;
    } else {
        snow_mesher_.slots[frame_index_].collect(snow_surface_);
    }
    if (snow_surface_.drawable()) {
        if (!lighting_paused_ && !weather_.paused()) {
            const auto revision = snow_surface_.revision();
            snow_surface_.refill(fsr_frame_time_ms_ * 0.000001F * weather_.snowfall() * (1.0F + 6.0F * weather_.snow().blizzard));
            shadow_dirty_ |= snow_surface_.revision() != revision;
        }
        if (bg_snow_enabled()) {
            snow_mesher_.dispatch_async_if_ready(snow_surface_, completed_graphics_serial_);
        }
        std::size_t first = 0;
        const auto dirty = snow_surface_.changed_vertices(frame.snow_revision, first);
        if (!dirty.empty()) frame.snow_vertices.write(std::as_bytes(dirty), first * sizeof(TerrainVertex));
        frame.snow_revision = snow_surface_.computed()?0:snow_surface_.revision();
        const auto& detail=snow_surface_.detail();
        if (frame.snow_detail_revision!=detail.revision) {
            if (!detail.order.empty()) frame.snow_order.write(std::as_bytes(std::span{detail.order}));
            if (!detail.points.empty()) frame.snow_vertices.write(std::as_bytes(std::span{detail.points}),
                std::size_t{WideSnowGrid::count}*sizeof(TerrainVertex));
            frame.snow_detail_revision=detail.revision;
        }
        auto revision = frame.snow_batch_revisions.begin();
        for (const auto& batch : snow_surface_.batches()) {
            auto& seen = *revision++;
            if (seen != batch.revision && !batch.vertices.empty()) {
                frame.snow_vertices.write(std::as_bytes(std::span{batch.vertices}),
                    static_cast<std::size_t>(batch.offset)*sizeof(TerrainVertex));
            }
            seen = batch.revision;
        }
    }
    complete_screenshot(frame);
#if NANE_EDITOR_ENABLED
    if (frame.pick) {
        auto pick = *frame.pick;
        frame.pick.reset();
        // The normal frame fence also owns this four-byte readback. A scene
        // rebuild may have assigned the same source index to another node.
        if (frame.pick_generation == pick_generation_) {
            std::uint32_t id{};
            frame.pick_readback.invalidate(0, sizeof(id));
            std::memcpy(&id, frame.pick_readback.mapped_data(), sizeof(id));
            if (id == 0) pick.result = ScenePick{};
            else if (id == 1) pick.result = ScenePick{terrain_id_};
            else if (id - 2U < scene_metadata_.size()) {
                const auto& meta = scene_metadata_[id - 2U];
                pick.result = ScenePick{meta.selection_id(), meta.placement};
            }
        }
        completed_pick_ = pick;
    }
#endif
    read_gpu_timestamps(frame, timings);
    read_gpu_visibility(frame);
    read_local_light_statistics(frame);
    read_exposure_state(frame);

    if (resize_requested_) {
        rebuild_swapchain();
        return false;
    }

    // Resource reconfiguration is reflected in total CPU frame time, outside
    // the ordinary fence/acquire timings (which must not include allocation).
    if (shadow_map_.width() != lighting_settings_.shadow_resolution)
        apply_shadow_resolution();
    prepare_msaa_targets_for_frame(frame_index_);
    bool need_lens = camera_focus_state_.active;
#if NANE_EDITOR_ENABLED
    need_lens |= editor_ocean_visible_ || ocean_reflections_active();
#endif
    auto& aa = anti_aliasing_frames_[frame_index_];
    if (need_lens && lens_supported_ && !aa.lens_target && aa.color && aa.lens_set) {
        // Only provision on entering a lens configuration, after this slot's fence.
        aa.lens_target.create_render_target(*context_, aa.color.width(), aa.color.height(), aa_color_format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_FILTER_LINEAR, "Lens HDR ping-pong");
        const VkDescriptorImageInfo input{aa.color.sampler(), aa.lens_target.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = aa.lens_set, .dstBinding = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &input};
        vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
    }
    if (subsurface_provision_pending_) provision_subsurface_resources();
#if NANE_EDITOR_ENABLED
    prepare_shadow_capacity(frame);
    // A rigid scene or a project without GPU visibility needs no second atlas.
    if (!static_shadow_map_ && enable_static_shadows_ && static_shadow_copy_ &&
        (!skinned_node_slots_.empty() || moving_shadow_casters_))
        allocate_static_shadows(shadow_map_.width());
    prepare_skinning_resources_for_frame(frame);
    prepare_spom_visibility(frame);
#endif

    // Offscreen color and depth belong to the same frame as the fence just waited on.
    bool present_surface = !swapchain_.is_offscreen();
#if NANE_EDITOR_ENABLED
    const bool scene_only = editor_output_enabled_ && !editor_draw_data;
    if (scene_only) present_surface = false;
#endif
    std::uint32_t image_index = swapchain_.is_offscreen() ? frame_index_ : 0;
    std::uint64_t acquire_timeout = UINT64_MAX;
#if NANE_EDITOR_ENABLED
    // An editor host displaying only panels must never stall a detached scene.
    if (editor_output_enabled_ && main_ui_revision_ && !main_scene_rect_.extent.width && !screenshot_requested_)
        acquire_timeout = 0;
#endif
    begin = Clock::now();
    const VkResult acquire = !present_surface ? VK_SUCCESS : vkAcquireNextImageKHR(
        context_->device(),
        swapchain_.handle(),
        acquire_timeout,
        frame.image_available,
        VK_NULL_HANDLE,
        &image_index);
    timings.acquire_ms = milliseconds(begin, Clock::now());
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        rebuild_swapchain();
        return false;
    }
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
#if NANE_EDITOR_ENABLED
        if (!acquire_timeout && (acquire == VK_NOT_READY || acquire == VK_TIMEOUT)) {
            present_surface = false;
            editor_draw_data = nullptr;
            image_index = 0;
        } else
#endif
        {
            VK_CHECK(acquire);
        }
    }

    begin = Clock::now();
    if (editor_scene_visible_) update_frame_uniform(frame, view_matrix, spot_selector);
    if (editor_scene_visible_ && shadow_peer_) {
        // Propagate only the new edit. Never bounce a stale peer's catch-up
        // mask back into the slot that already processed the edit.
        const unsigned changed = shadow_dirty_ ? 15U : shadow_matrix_dirty_mask_;
        for (auto& pending : pending_cascades_) pending |= changed;
        shadow_matrix_dirty_mask_ = pending_cascades_[frame_index_];
        if (changed) peer_clean_mask_ &= ~changed;
    }
    timings.scene_prepare_ms = milliseconds(begin, Clock::now());
#if NANE_EDITOR_ENABLED
    frame.game_ui_vertex_count = static_cast<std::uint32_t>(
        std::min<std::size_t>(game_ui_pending_vertices_.size(), game_ui_max_vertices));
    if (frame.game_ui_vertex_count > 0U && frame.game_ui_vertex_buffer) {
        frame.game_ui_vertex_buffer.write(std::as_bytes(
            std::span{game_ui_pending_vertices_.data(), frame.game_ui_vertex_count}));
    }
#endif
    VK_CHECK(vkResetFences(context_->device(), 1, &frame.fence));
    VK_CHECK(vkResetCommandPool(
        context_->device(), frame.command_pool, 0));
    if (screenshot_requested_ && !prepare_screenshot_buffer()) {
        screenshot_requested_ = false;
    }
    begin = Clock::now();
    record_commands(
        frame.command_buffer,
        image_index
#if NANE_EDITOR_ENABLED
        ,
        editor_draw_data
#endif
    );
    timings.command_record_ms = milliseconds(begin, Clock::now());

    const VkSemaphoreSubmitInfo wait_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = frame.image_available,
        .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
    };
    const VkCommandBufferSubmitInfo command_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = frame.command_buffer,
    };
    if (image_index >= present_complete_semaphores_.size()) {
        fatal("Acquired swapchain image has no present semaphore.");
    }
    const VkSemaphore present_complete =
        present_complete_semaphores_[image_index];
    const VkSemaphoreSubmitInfo signal_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = present_complete,
        // Present must follow the final layout transition (dst stage NONE),
        // including capture/compute commands. This is the submission's final
        // signal, not an ALL_COMMANDS barrier between render passes.
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    const VkSubmitInfo2 submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = present_surface ? 1U : 0U,
        .pWaitSemaphoreInfos = &wait_info,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &command_info,
        .signalSemaphoreInfoCount = present_surface ? 1U : 0U,
        .pSignalSemaphoreInfos = &signal_info,
    };
    begin = Clock::now();
    VK_CHECK(vkQueueSubmit2(context_->graphics_queue(), 1, &submit_info, frame.fence));
    frame.submitted_serial = frame_serial_ + 1U;
    timings.queue_submit_ms = milliseconds(begin, Clock::now());
#if NANE_EDITOR_ENABLED
    if (editor_scene_visible_ && authored_scene_enabled_ && mode_ != RunMode::instancing) {
        prev_committed_runtime_revision_ = runtime_transforms_.revision();
        runtime_transforms_.commit();
    }
#endif
    frame.timestamps_valid = editor_scene_visible_ && frame.timestamp_queries != VK_NULL_HANDLE;
    frame.workload_was_enabled =
        mode_ == RunMode::gpu_saturation &&
        gpu_workload_iterations_ > 0U;
    ++frame_serial_;
    if (editor_scene_visible_ && is_temporal_smaa(anti_aliasing_)) {
        smaa_t2x_history_valid_ = true;
        smaa_t2x_phase_ ^= 1U;
    }

    const VkSwapchainKHR swapchain_handle = swapchain_.handle();
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_complete,
        .swapchainCount = 1,
        .pSwapchains = &swapchain_handle,
        .pImageIndices = &image_index,
    };
    begin = Clock::now();
    const VkResult present =
        !present_surface ? VK_SUCCESS : vkQueuePresentKHR(context_->present_queue(), &present_info);
    timings.present_ms = milliseconds(begin, Clock::now());
    if (first_present_pending_ && present_surface && (present == VK_SUCCESS || present == VK_SUBOPTIMAL_KHR)) {
        first_present_pending_ = false;
        trace_startup("first frame presented");
    }
    if (present == VK_ERROR_OUT_OF_DATE_KHR ||
        present == VK_SUBOPTIMAL_KHR ||
        resize_requested_) {
        rebuild_swapchain();
    } else if (present != VK_SUCCESS) {
        VK_CHECK(present);
    }
    frame_index_ = (frame_index_ + 1U) % max_frames_in_flight;
    return true;
}

void VulkanRenderer::read_gpu_timestamps(
    FrameContext& frame,
    FrameTimings& timings) const {
    if (!frame.timestamps_valid ||
        frame.timestamp_queries == VK_NULL_HANDLE) {
        return;
    }
    std::array<std::uint64_t, timestamp_query_count> timestamps{};
    const VkResult result = vkGetQueryPoolResults(
        context_->device(), frame.timestamp_queries, 0, timestamp_shadow_begin,
        timestamp_shadow_begin * sizeof(std::uint64_t), timestamps.data(), sizeof(std::uint64_t),
        VK_QUERY_RESULT_64_BIT);
    if (result != VK_SUCCESS) {
        if (result != VK_NOT_READY) {
            VK_CHECK(result);
        }
        return;
    }

    const std::uint32_t valid_bits = context_->timestamp_valid_bits();
    const std::uint64_t mask = valid_bits >= 64U
        ? ~std::uint64_t{0}
        : (std::uint64_t{1} << valid_bits) - 1U;
    const double milliseconds_per_tick =
        static_cast<double>(context_->timestamp_period()) / 1'000'000.0;
    const auto elapsed = [&](const std::uint32_t first,
                             const std::uint32_t second) {
        return static_cast<double>(
            (timestamps[second] - timestamps[first]) & mask) *
            milliseconds_per_tick;
    };
    timings.gpu_frame_ms =
        elapsed(timestamp_frame_begin, timestamp_frame_end);
    if (frame.spot_shadow && frame.spot_shadow->recorded) {
        const auto result = vkGetQueryPoolResults(context_->device(), frame.timestamp_queries, timestamp_spot_begin,
            2, 2*sizeof(std::uint64_t), timestamps.data()+timestamp_spot_begin, sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (result == VK_SUCCESS) timings.gpu_spot_raster_ms = elapsed(timestamp_spot_begin,timestamp_spot_end);
        else if (result != VK_NOT_READY) VK_CHECK(result);
    }
    if (frame.hair_queries_recorded) {
        const VkResult hair = vkGetQueryPoolResults(context_->device(), frame.timestamp_queries,
            timestamp_hair_begin, 2U, 2U * sizeof(std::uint64_t), timestamps.data() + timestamp_hair_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (hair == VK_SUCCESS)
            timings.gpu_hair_color_ms = elapsed(timestamp_hair_begin, timestamp_hair_end);
        else if (hair != VK_NOT_READY)
            VK_CHECK(hair);
    }
    if (frame.tressfx_queries_recorded) {
        const VkResult hair = vkGetQueryPoolResults(context_->device(), frame.timestamp_queries,
            timestamp_tressfx_begin, 2U, 2U * sizeof(std::uint64_t), timestamps.data() + timestamp_tressfx_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (hair == VK_SUCCESS)
            timings.gpu_tressfx_ms = elapsed(timestamp_tressfx_begin, timestamp_tressfx_end);
        else if (hair != VK_NOT_READY)
            VK_CHECK(hair);
    }
    timings.gpu_geometry_ms =
        elapsed(timestamp_geometry_begin, timestamp_geometry_end);
    timings.gpu_light_culling_ms = 0.0;
    if (frame.local_light_culling_was_updated) {
        const auto local_light_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_local_light_begin, 2,
            2 * sizeof(std::uint64_t), timestamps.data() + timestamp_local_light_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (local_light_result == VK_SUCCESS) {
            timings.gpu_light_culling_ms =
                elapsed(timestamp_local_light_begin, timestamp_local_light_end);
        } else if (local_light_result == VK_NOT_READY) {
            timings.gpu_light_culling_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(local_light_result);
        }
    }
    timings.gpu_depth_prepass_ms = 0.0;
    if (frame.depth_prepass_was_enabled) {
        const auto depth_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_depth_prepass_end, 1,
            sizeof(std::uint64_t), timestamps.data() + timestamp_depth_prepass_end,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (depth_result == VK_SUCCESS)
            timings.gpu_depth_prepass_ms = elapsed(timestamp_geometry_begin, timestamp_depth_prepass_end);
        else if (depth_result == VK_NOT_READY)
            timings.gpu_depth_prepass_ms = unavailable_timing_ms;
        else
            VK_CHECK(depth_result);
    }
    timings.gpu_postprocess_ms = 0.0;
    if (frame.postprocess_was_enabled) {
        const auto postprocess_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_postprocess_end, 3,
            3 * sizeof(std::uint64_t), timestamps.data() + timestamp_postprocess_end,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (postprocess_result == VK_SUCCESS) {
            timings.gpu_postprocess_ms = elapsed(timestamp_geometry_end, timestamp_postprocess_end);
            timings.gpu_display_ms = elapsed(timestamp_display_begin, timestamp_display_end);
        } else if (postprocess_result == VK_NOT_READY) {
            timings.gpu_postprocess_ms = unavailable_timing_ms;
            timings.gpu_display_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(postprocess_result);
        }
    } else {
        timings.gpu_display_ms = 0.0;
    }
    timings.gpu_exposure_ms = 0.0;
    if (frame.exposure_was_updated) {
        const auto exposure_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_exposure_begin, 2,
            2 * sizeof(std::uint64_t), timestamps.data() + timestamp_exposure_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (exposure_result == VK_SUCCESS) {
            timings.gpu_exposure_ms =
                elapsed(timestamp_exposure_begin, timestamp_exposure_end);
        } else if (exposure_result == VK_NOT_READY) {
            timings.gpu_exposure_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(exposure_result);
        }
    }
    timings.gpu_subsurface_ms = 0.0;
    if (frame.subsurface_was_enabled) {
        const auto subsurface_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_subsurface_begin, 2,
            2 * sizeof(std::uint64_t), timestamps.data() + timestamp_subsurface_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (subsurface_result == VK_SUCCESS) {
            timings.gpu_subsurface_ms =
                elapsed(timestamp_subsurface_begin, timestamp_subsurface_end);
        } else if (subsurface_result == VK_NOT_READY) {
            timings.gpu_subsurface_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(subsurface_result);
        }
    }
    timings.gpu_motion_blur_ms = 0.0;
    if (frame.motion_blur_was_enabled) {
        const auto motion_blur_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries,
            timestamp_motion_blur_begin, 2,
            2 * sizeof(std::uint64_t),
            timestamps.data() + timestamp_motion_blur_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (motion_blur_result == VK_SUCCESS) {
            timings.gpu_motion_blur_ms = elapsed(
                timestamp_motion_blur_begin, timestamp_motion_blur_end);
        } else if (motion_blur_result == VK_NOT_READY) {
            timings.gpu_motion_blur_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(motion_blur_result);
        }
    }
    timings.gpu_shadow_ms = 0.0;
    if (frame.shadow_was_updated) {
        const auto shadow_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_shadow_begin, 2,
            2 * sizeof(std::uint64_t), timestamps.data() + timestamp_shadow_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (shadow_result == VK_SUCCESS) {
            timings.gpu_shadow_ms = elapsed(timestamp_shadow_begin, timestamp_shadow_end);
        } else if (shadow_result == VK_NOT_READY) {
            timings.gpu_shadow_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(shadow_result);
        }
    }
    timings.gpu_workload_ms = frame.workload_was_enabled
        ? elapsed(timestamp_workload_begin, timestamp_workload_end)
        : unavailable_timing_ms;
    timings.gpu_visibility_ms = 0.0;
    if (frame.visibility_was_updated) {
        const auto visibility_result = vkGetQueryPoolResults(
            context_->device(), frame.timestamp_queries, timestamp_visibility_begin, 2,
            2 * sizeof(std::uint64_t), timestamps.data() + timestamp_visibility_begin,
            sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        if (visibility_result == VK_SUCCESS) {
            timings.gpu_visibility_ms =
                elapsed(timestamp_visibility_begin, timestamp_visibility_end);
        } else if (visibility_result == VK_NOT_READY) {
            timings.gpu_visibility_ms = unavailable_timing_ms;
        } else {
            VK_CHECK(visibility_result);
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto &value = i == 0 ? timings.gpu_voxel_geometry_ms : timings.gpu_voxel_light_ms;
        value = 0;
        if (i == 0 ? frame.voxel_geometry_was_updated : frame.voxel_light_was_updated) {
            const unsigned query =
                i == 0 ? timestamp_voxel_geometry_begin : timestamp_voxel_light_begin;
            const auto query_result = vkGetQueryPoolResults(
                context_->device(), frame.timestamp_queries, query, 2, 2 * sizeof(std::uint64_t),
                timestamps.data() + query, sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
            if (query_result == VK_SUCCESS)
                value = elapsed(query, query + 1);
            else if (query_result == VK_NOT_READY)
                value = unavailable_timing_ms;
            else
                VK_CHECK(query_result);
        }
    }
    frame.timestamps_valid = false;
}

bool VulkanRenderer::prepare_screenshot_buffer() {
    const VkExtent2D extent = swapchain_.extent();
    constexpr std::uint64_t bytes_per_pixel = 4U;
    constexpr std::uint64_t maximum_capture_bytes =
        256ULL * 1024ULL * 1024ULL;
    const std::uint64_t pixel_count =
        static_cast<std::uint64_t>(extent.width) * extent.height;
    if (extent.width == 0U || extent.height == 0U ||
        pixel_count >
            std::numeric_limits<std::uint64_t>::max() / bytes_per_pixel) {
        ScreenshotCapture failure{};
        failure.error = "invalid screenshot extent";
        completed_screenshot_ = std::move(failure);
        return false;
    }
    const std::uint64_t byte_count = pixel_count * bytes_per_pixel;
    if (byte_count > maximum_capture_bytes ||
        byte_count > std::numeric_limits<VkDeviceSize>::max()) {
        ScreenshotCapture failure{};
        failure.error =
            "screenshot exceeds the 256 MiB readback limit";
        completed_screenshot_ = std::move(failure);
        return false;
    }
    const VkDeviceSize required_size =
        static_cast<VkDeviceSize>(byte_count);
    if (screenshot_readback_.size() == required_size) {
        return true;
    }
    screenshot_readback_.create(
        *context_,
        required_size,
        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
            VMA_ALLOCATION_CREATE_MAPPED_BIT,
        "MCP screenshot readback");
    return true;
}

void VulkanRenderer::complete_screenshot(FrameContext& frame) {
    if (!frame.screenshot_capture) {
        return;
    }
    frame.screenshot_capture = false;
    screenshot_in_flight_ = false;

    ScreenshotCapture capture{};
    capture.width = frame.screenshot_width;
    capture.height = frame.screenshot_height;
    constexpr std::size_t bytes_per_pixel = 4U;
    const std::size_t pixel_count =
        static_cast<std::size_t>(capture.width) * capture.height;
    const std::size_t byte_count = pixel_count * bytes_per_pixel;
    if (!screenshot_readback_ ||
        screenshot_readback_.mapped_data() == nullptr ||
        static_cast<VkDeviceSize>(byte_count) !=
            screenshot_readback_.size()) {
        capture.error = "screenshot readback buffer invariant failed";
        completed_screenshot_ = std::move(capture);
        return;
    }
    screenshot_readback_.invalidate(
        0, static_cast<VkDeviceSize>(byte_count));
    capture.rgba.resize(byte_count);
    std::memcpy(
        capture.rgba.data(),
        screenshot_readback_.mapped_data(),
        byte_count);

    const bool bgra =
        frame.screenshot_format == VK_FORMAT_B8G8R8A8_UNORM ||
        frame.screenshot_format == VK_FORMAT_B8G8R8A8_SRGB;
    const bool rgba =
        frame.screenshot_format == VK_FORMAT_R8G8B8A8_UNORM ||
        frame.screenshot_format == VK_FORMAT_R8G8B8A8_SRGB;
    if (!bgra && !rgba) {
        capture.rgba.clear();
        capture.error = "unsupported screenshot color format";
        completed_screenshot_ = std::move(capture);
        return;
    }
    if (bgra) {
        for (std::size_t offset = 0;
             offset < capture.rgba.size();
             offset += bytes_per_pixel) {
            std::swap(
                capture.rgba[offset],
                capture.rgba[offset + 2U]);
        }
    }
    completed_screenshot_ = std::move(capture);
}

void VulkanRenderer::record_commands(
    const VkCommandBuffer command_buffer,
    const std::uint32_t image_index
#if NANE_EDITOR_ENABLED
    ,
    ImDrawData* const editor_draw_data
#endif
) {
    mesh_draws_ = mesh_terrain_draws_ = 0;
    static_batches_ = static_groups_ = hiz_dispatches_ = 0;
    const VkCommandBufferBeginInfo begin_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vkBeginCommandBuffer(command_buffer, &begin_info));

#if NANE_EDITOR_ENABLED
    if (auto& shadows = frames_[frame_index_].spot_shadow) shadows->recorded = false;
    frames_[frame_index_].pick = std::exchange(pending_pick_, std::nullopt);
    frames_[frame_index_].pick_generation = 0;
    if (!editor_scene_visible_) {
        auto& slot = frames_[frame_index_];
        slot.local_light_culling_was_updated = false;
        slot.exposure_was_updated = false;
        record_frame_output(command_buffer, image_index, editor_draw_data);
        return;
    }
#endif
    const DepthPrepass active_depth_prepass = depth_prepass_actual();
    auto& frame = frames_[frame_index_];
    frame.postprocess_was_enabled = false;
    frame.subsurface_was_enabled = false;
    frame.motion_blur_was_enabled = false;
    frame.hair_queries_recorded = false;
    frame.tressfx_queries_recorded = false;
    hair_draw_stats_ = {};
    frame.depth_prepass_was_enabled = active_depth_prepass != DepthPrepass::off;
    vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 2, 1,
                            &frame.lighting_descriptor_set, 0, nullptr);
    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(command_buffer, frame.timestamp_queries, 0, timestamp_query_count);
        vkCmdWriteTimestamp2(
            command_buffer,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
            frame.timestamp_queries,
            timestamp_frame_begin);
    }
    if (bg_snow_enabled()) {
        if (!snow_surface_.computed()) {
            snow_mesher_.wait_idle(&snow_surface_);
            snow_mesher_.async.initialized = false;
        } else if (!snow_mesher_.async.initialized) {
            snow_mesher_.record(command_buffer, 0U, snow_surface_, frame.snow_vertices, SnowMesher::Pass::seed);
            snow_mesher_.async.published_slot = 0U;
            snow_mesher_.async.frame_bound_slot[frame_index_] = 0U;
            snow_mesher_.async.initialized = true;
            snow_mesher_.async.init_wait_frame = frame_serial_ + 1U;
        }
        snow_mesher_.record_moving(command_buffer, frame_index_, snow_surface_);
    } else {
        snow_mesher_.record(command_buffer, frame_index_, snow_surface_, frame.snow_vertices);
    }
#if NANE_EDITOR_ENABLED
    record_editor_scene_upload(command_buffer, frame);
    if (selection_.visible && frame.selection_revision != selection_.revision) {
        // This frame's fence has completed. Other frames keep their previous tags.
        frame.selection_tags.write(std::as_bytes(std::span{selection_.instance_tags}));
        frame.selection_revision = selection_.revision;
    }
    frame.visibility_was_updated = gpu_visibility_active() && !gpu_visibility_bypassed_ &&
                                   (frame.visibility.scene_revision != gpu_scene_revision_ ||
                                    frame.visibility.view_revision != gpu_visibility_revision_);
    if (frame.visibility_was_updated && frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             frame.timestamp_queries, timestamp_visibility_begin);
    }
    record_gpu_visibility(command_buffer, frame);
    if (frame.shadow_gpu_visibility && mode_ != RunMode::instancing &&
        (!lighting_settings_.dynamic ||
         (lighting_uniforms_.sun_direction_intensity.w > 0.F && !directional_shadows_occluded_by_clouds_))) {
        const auto cascades = lighting_settings_.dynamic ? 4U : 1U;
        record_shadow_visibility(command_buffer, frame, shadow_update_mask(), cascades,
            cascades == 4 ? shadow_map_.width() / 2U : shadow_map_.width());
    }
    if (frame.visibility_was_updated && frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             frame.timestamp_queries, timestamp_visibility_end);
    }
    record_model_skinning(command_buffer, frame);
#endif
#if NANE_EDITOR_ENABLED
    if (frame.spot_shadow && frame.spot_shadow->spots.count)
        record_spot_shadow(command_buffer,frame,timestamp_spot_begin);
#endif
    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            frame.timestamp_queries,
            timestamp_workload_begin);
    }

    const bool workload_enabled =
        mode_ == RunMode::gpu_saturation &&
        gpu_workload_iterations_ > 0U;
    if (workload_enabled) {
        struct ComputePushConstants {
            std::uint32_t iterations;
            std::uint32_t element_count;
            std::uint32_t frame_seed;
            std::uint32_t padding;
        };
        const ComputePushConstants compute_push{
            gpu_workload_iterations_,
            workload_element_count,
            frame_serial_,
            0,
        };
        vkCmdBindPipeline(
            command_buffer,
            VK_PIPELINE_BIND_POINT_COMPUTE,
            compute_pipeline_);
        vkCmdBindDescriptorSets(
            command_buffer,
            VK_PIPELINE_BIND_POINT_COMPUTE,
            compute_pipeline_layout_,
            0,
            1,
            &frame.descriptor_set,
            0,
            nullptr);
        vkCmdPushConstants(
            command_buffer,
            compute_pipeline_layout_,
            VK_SHADER_STAGE_COMPUTE_BIT,
            0,
            sizeof(compute_push),
            &compute_push);
        vkCmdDispatch(
            command_buffer,
            (workload_element_count + 255U) / 256U,
            1,
            1);
    }
    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            frame.timestamp_queries,
            timestamp_workload_end);
    }
    if (workload_enabled) {
        const VkBufferMemoryBarrier2 workload_barrier{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = frame.workload_buffer.handle(),
            .offset = 0,
            .size = frame.workload_buffer.size(),
        };
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1,
            .pBufferMemoryBarriers = &workload_barrier,
        };
        vkCmdPipelineBarrier2(command_buffer, &dependency);
    }

#if NANE_EDITOR_ENABLED
    const bool sun_shadows_inactive =
        (lighting_settings_.dynamic &&
         (lighting_uniforms_.sun_direction_intensity.w <= 0.0F || directional_shadows_occluded_by_clouds_));
    if (sun_shadows_inactive) {
        frame.shadow_was_updated = false;
        if (live_shadow_layout() == VK_IMAGE_LAYOUT_UNDEFINED) {
            transition_image(
                command_buffer,
                shadow_for(frame_index_).image(),
                VK_IMAGE_ASPECT_DEPTH_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE,
                VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            live_shadow_layout() = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
        }
    } else {
        frame.shadow_was_updated =
            (shadow_dirty_ || shadow_matrix_dirty_mask_ != 0) && mode_ != RunMode::instancing;
        if (frame.shadow_was_updated) {
            if (frame.timestamp_queries != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                     frame.timestamp_queries, timestamp_shadow_begin);
            }
            if (shadow_peer_ && frame_index_) std::swap(peer_clean_mask_, static_shadow_clean_live_mask_);
            record_shadow_map(command_buffer, frame);
            if (shadow_peer_ && frame_index_) std::swap(peer_clean_mask_, static_shadow_clean_live_mask_);
            pending_cascades_[frame_index_] = 0;
            if (frame.timestamp_queries != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                     frame.timestamp_queries, timestamp_shadow_end);
            }
        }
    }
#endif
    record_point_shadows(command_buffer, frame);
    record_cloud_cache(command_buffer, frame);
    if (bg_gi_enabled()) {
        if (bg_gi_.probe_read_layouts[0] == VK_IMAGE_LAYOUT_UNDEFINED) {
            constexpr VkClearColorValue zero{};
            constexpr VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0U, 1U, 0U, 1U};
            for (std::size_t i = 0; i < bg_gi_.probe_reads.size(); ++i) {
                auto& tex = bg_gi_.probe_reads[i];
                transition_image(command_buffer, tex.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_NONE, 0,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                vkCmdClearColorImage(command_buffer, tex.image(),
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1U, &range);
                transition_image(command_buffer, tex.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                bg_gi_.probe_read_layouts[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            bg_gi_.probe_init_wait_frame = frame_serial_ + 1U;
        }
        frame.voxel_geometry_was_updated = false;
        frame.voxel_light_was_updated = false;
    } else {
        const bool geometry_update = gi_provisioned_ && lighting_settings_.dynamic && voxel_job_active_ &&
                                     lighting_settings_.voxel_gi && mode_ != RunMode::instancing;
        const bool light_update = gi_provisioned_ && voxel_light_due_ && lighting_settings_.voxel_gi &&
                                  mode_ != RunMode::instancing;
        // ALL_COMMANDS timestamps bracket a pass spanning compute and volume initialization.
        // No query wait/readback is added; inactive GI records no timestamp commands.
        if (frame.timestamp_queries && geometry_update)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_voxel_geometry_begin);
        record_voxel_geometry(command_buffer, frame);
        if (frame.timestamp_queries && geometry_update)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_voxel_geometry_end);
        if (frame.timestamp_queries && light_update)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_voxel_light_begin);
        record_voxel_light(command_buffer, frame);
        if (frame.timestamp_queries && light_update)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_voxel_light_end);
    }
    const bool cluster_local_lights =
        local_light_backend_actual() == LocalLightBackend::clustered;
    if (cluster_local_lights && frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            frame.timestamp_queries, timestamp_local_light_begin);
    }
    record_clustered_lights(command_buffer, frame);
    if (cluster_local_lights && frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            frame.timestamp_queries, timestamp_local_light_end);
    }
    if (frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                             frame.timestamp_queries, timestamp_geometry_begin);
    }
    struct GraphicsPushConstants {
        std::uint32_t workload_elements;
        float workload_mix;
        std::uint32_t frame_index;
        std::uint32_t padding;
    };
    const GraphicsPushConstants push_constants{
        workload_enabled ? workload_element_count : 0U,
        workload_enabled ? 0.08F : 0.0F,
        frame_serial_,
        0,
    };

    const auto set_viewport =
        [command_buffer](const VkExtent2D extent) {
            const VkViewport viewport{
                .x = 0.0F,
                .y = 0.0F,
                .width = static_cast<float>(extent.width),
                .height = static_cast<float>(extent.height),
                .minDepth = 0.0F,
                .maxDepth = 1.0F,
            };
            const VkRect2D scissor{{0, 0}, extent};
            vkCmdSetViewport(command_buffer, 0, 1, &viewport);
            vkCmdSetScissor(command_buffer, 0, 1, &scissor);
        };
#if NANE_EDITOR_ENABLED
    wboit_last_frame_ = false;
#endif
    bool wboit_recorded = false;
    const bool resolve_vegetation_aa = vegetation_aa_active();
#if NANE_EDITOR_ENABLED
    const bool reuse_hits = frame.spom_visibility_bound && spom_material_count_ && !wireframe_ &&
        active_depth_prepass == DepthPrepass::full && !is_msaa(anti_aliasing_.method) &&
        mode_ != RunMode::instancing;
#else
    constexpr bool reuse_hits = false;
#endif
    const auto draw_geometry =
        [this,
         command_buffer,
         &frame,
         &push_constants,
         &wboit_recorded,
         resolve_vegetation_aa,
         &set_viewport,
         active_depth_prepass, reuse_hits](
            const VkExtent2D extent,
            GraphicsPipeline* const cube_pipeline,
            GraphicsPipeline* const scene_pipeline,
            GraphicsPipeline* const editor_model_pipeline,
            GraphicsPipeline* const spom_editor_model_pipeline,
            GraphicsPipeline* const terrain_pipeline,
            GraphicsPipeline* const sky_pipeline,
            const WaterPipelines* water_pipelines,
            const bool depth_only = false,
            const TransparentModelPipelines* const transparent_pipelines = nullptr,
            GraphicsPipeline* const depth_write_editor_model_pipeline = nullptr,
            GraphicsPipeline* const depth_write_spom_editor_model_pipeline = nullptr,
            bool visibility_only = false,
            bool selection_pass = false,
            std::optional<VkOffset2D> pick_pixel = std::nullopt) {
#if !NANE_EDITOR_ENABLED
            static_cast<void>(pick_pixel);
            static_cast<void>(editor_model_pipeline);
            static_cast<void>(spom_editor_model_pipeline);
            static_cast<void>(transparent_pipelines);
            static_cast<void>(depth_write_editor_model_pipeline);
            static_cast<void>(depth_write_spom_editor_model_pipeline);
            static_cast<void>(selection_pass);
#endif
            const bool instancing = mode_ == RunMode::instancing;
            bool draw_sky = !depth_only && !instancing;
            bool draw_terrain = !visibility_only && !instancing && fixture_ != RenderFixture::material_spheres &&
                                fixture_ != RenderFixture::subsurface_profiles;
#if NANE_EDITOR_ENABLED
            draw_sky &= !authored_scene_enabled_ || editor_sky_visible_ || studio_grid_metres_ != 0.F;
            draw_terrain &= !authored_scene_enabled_ || editor_terrain_visible_ || snow_surface_.drawable();
            const auto& model_draws = gpu_visibility_active_ ? editor_model_draws_ : visible_model_draws_;
            const bool include_models = !depth_only || active_depth_prepass == DepthPrepass::full;
            const auto skip_model_prepass = [&](const EditorModelDraw& draw, bool strand_hair) {
                // Cards write corrected depth in the color pass. A second evaluation of
                // all three views cannot give that shader early Z rejection.
                if (depth_prepass_ == DepthPrepass::automatic &&
                    is_card(editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index].impostor_type))
                    return true;
                const auto coverage = foliage_draw_coverage(draw.coverage, visibility_settings_.foliage_alpha.mode);
                return strand_hair || (is_msaa(anti_aliasing_.method) && (coverage & material_coverage_alpha_mask_bit));
            };
            const bool fast_outdoor = !depth_only && use_fast_outdoor_lighting();
            const auto select_model_pipeline = [&](bool spom, bool skip_prepass, const EditorModelDraw& draw) {
                auto* base = spom ? spom_editor_model_pipeline : editor_model_pipeline;
                if (spom && !depth_only && reuse_hits && base->visibility_resolve && !skip_prepass)
                    base = base->visibility_resolve;
                auto* write = spom ? depth_write_spom_editor_model_pipeline : depth_write_editor_model_pipeline;
                return model_geometry_pipeline(!depth_only && skip_prepass && write ? write : base, draw);
            };
#endif
            auto* primary = visibility_only ? spom_editor_model_pipeline : instancing ? cube_pipeline : scene_pipeline;
            if (!primary->ready()) {
                // Only on first use of this attachment/prepass configuration.
                // A streamed or edited material can still compile on its first bind.
                std::vector<GraphicsPipeline*> pending;
                const auto add = [&](GraphicsPipeline* pipeline) {
                    if (pipeline && !pipeline->ready() && std::ranges::find(pending, pipeline) == pending.end())
                        pending.push_back(pipeline);
                };
                add(primary);
                if (draw_sky) add(sky_pipeline);
                if (draw_terrain) add(terrain_pipeline);
#if NANE_EDITOR_ENABLED
                if (authored_scene_enabled_ && !instancing) {
                    if (!depth_only && editor_ocean_visible_) add(water_pipelines->ocean);
                    if (!depth_only && inland_water_count_) add(water_pipelines->inland);
                    if (include_models) for (const auto& draw : model_draws) {
                        const auto add_model = [&](GraphicsPipeline* pipeline) {
                            if (pipeline && mesh_drawing_enabled_ && gpu_visibility_active_ && draw.mesh_shader_eligible &&
                                !cluster_lod_enabled_ && pipeline->mesh) pipeline = pipeline->mesh;
                            add(pipeline);
                        };
                        const bool spom = draw.tessellation.enabled();
                        if (depth_only && reuse_hits && spom != visibility_only) continue;
                        if (draw.coverage & material_coverage_transparent_mask) {
                            if (transparent_pipelines)
                                add_model(spom ? transparent_pipelines->spom_models : transparent_pipelines->models);
                        } else {
                            const auto& material = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index].material;
                            const bool skip = skip_model_prepass(draw, material.model == MaterialModel::strand_hair);
                            if (!depth_only || !skip) {
                                auto* pipeline = select_model_pipeline(spom, skip, draw);
                                // Rain or a local light can change the selection during gameplay.
                                // Warm both variants for materials actually present in this pass.
                                add_model(pipeline);
                                if (pipeline && pipeline->fast_outdoor) add_model(pipeline->fast_outdoor);
                            }
                        }
                    }
                }
#endif
                run_loading_job([&] {
                    parallel_for_jobs(pending.size(), [&](std::size_t i) { pending[i]->compile(); }, 8U);
                }, []() noexcept { SDL_PumpEvents(); });
            }
            set_viewport(extent);
            const VkDescriptorSet descriptor_set =
                mode_ == RunMode::instancing
                ? frame.descriptor_set
                : frame.scene_descriptor_set;
            vkCmdBindDescriptorSets(
                command_buffer,
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                pipeline_layout_,
                0,
                1,
                &descriptor_set,
                0,
                nullptr);
            primary->bind(command_buffer);
            vkCmdPushConstants(
                command_buffer,
                pipeline_layout_,
                VK_SHADER_STAGE_FRAGMENT_BIT,
                0,
                sizeof(push_constants),
                &push_constants);
            const VkDeviceSize vertex_offset = 0;
#if NANE_EDITOR_ENABLED
            struct ModelDrawState {
                VkCullModeFlags cull = VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
                std::optional<std::uint32_t> coverage;
                GraphicsPipeline* pipeline = nullptr;
                VkDescriptorSet material_set = VK_NULL_HANDLE;
                std::size_t asset_bind_key = std::numeric_limits<std::size_t>::max();
                std::size_t spom_asset = std::numeric_limits<std::size_t>::max();
                std::uint32_t spom_submesh = std::numeric_limits<std::uint32_t>::max();
            };
            const auto record_model_draw =
                [this, command_buffer, &frame, vertex_offset, resolve_vegetation_aa](
                    const EditorModelDraw& draw,
                    const std::size_t draw_index,
                    GraphicsPipeline* const desired_pipeline,
                    const VkCullModeFlags cull_mode,
                    const bool spom_draw,
                    const bool interleave_masked_lods,
                    const std::size_t lod_band,
                    const bool skip_fragment_material,
                    ModelDrawState& state) {
                    const EditorModelAsset& asset =
                        editor_model_assets_[draw.asset_index];
                    const auto& submesh = asset.submeshes[draw.submesh_index];
                    if (interleave_masked_lods) {
                        if (spom_draw || (draw.uses_skinned_pool && !asset.skinned_lods)) {
                            if (lod_band > 0U) return;
                        } else if (submesh.lod_count[lod_band] == 0U) {
                            return;
                        }
                    }
                    if (state.cull != cull_mode) {
                        vkCmdSetCullMode(command_buffer, cull_mode);
                        state.cull = cull_mode;
                    }
                    const bool use_mesh = mesh_drawing_enabled_ && gpu_visibility_active_ && !cluster_lod_enabled_ &&
                        draw.mesh_shader_eligible && desired_pipeline->mesh;
                    auto* pipeline = use_mesh ? desired_pipeline->mesh : desired_pipeline;
                    if (pipeline != state.pipeline) {
                        pipeline->bind(command_buffer);
                        state.pipeline = pipeline;
                    }
                    if (!skip_fragment_material || use_mesh) {
                        auto material_coverage = foliage_draw_coverage(draw.coverage, visibility_settings_.foliage_alpha.mode);
                        // Cards have a fixed 0.5 threshold. Reuse the cutoff low bits only
                        // on their dedicated pipelines to avoid a new descriptor per mode.
                        if (is_card(submesh.impostor_type)) {
                            const auto debug = wireframe_ ? ImpostorDebug::wireframe : visibility_settings_.impostor_debug;
                            material_coverage |= (static_cast<unsigned>(debug) << 16U) |
                                                 (static_cast<unsigned>(visibility_settings_.impostor_quality) << 19U);
                        }
                        const auto coverage = resolve_vegetation_aa && (material_coverage & material_coverage_detail_aa_bit)
                            ? material_coverage | material_coverage_local_resolve_bit
                            : material_coverage & ~material_coverage_local_resolve_bit;
                        if (state.coverage != coverage) {
                            vkCmdPushConstants(command_buffer, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                                               12U, sizeof(coverage), &coverage);
                            state.coverage = coverage;
                        }
                    }
                    if (draw.material_descriptor_set != state.material_set) {
                        vkCmdBindDescriptorSets(
                            command_buffer,
                            VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipeline_layout_,
                            1U,
                            1U,
                            &draw.material_descriptor_set,
                            0U,
                            nullptr);
                        state.material_set = draw.material_descriptor_set;
                    }
                    if (use_mesh) {
                        draw_meshlets(command_buffer, frame.visibility, draw, draw_index, interleave_masked_lods, lod_band);
                        return;
                    }
                    if (spom_draw &&
                        (draw.asset_index != state.spom_asset ||
                         draw.submesh_index != state.spom_submesh)) {
                        push_spom(command_buffer, draw);
                        state.spom_asset = draw.asset_index;
                        state.spom_submesh = draw.submesh_index;
                    }
                    const std::size_t draw_bind_key =
                        (static_cast<std::size_t>(draw.asset_index) << 1U) |
                        (draw.uses_skinned_pool ? 1U : 0U);
                    if (draw_bind_key != state.asset_bind_key) {
                        const VkBuffer curr_vb =
                            draw.uses_skinned_pool &&
                                    skinned_vertex_pool_[0].handle() != VK_NULL_HANDLE
                                ? skinned_vertex_pool_[skinning_pool_parity_].handle()
                                : asset.vertex_buffer.handle();
                        const VkBuffer prev_vb =
                            draw.uses_skinned_pool &&
                                    skinned_vertex_pool_[0].handle() != VK_NULL_HANDLE
                                ? skinned_vertex_pool_[1U - skinning_pool_parity_].handle()
                                : curr_vb;
                        const std::array<VkBuffer, 2U> model_vertex_buffers{
                            curr_vb, prev_vb};
                        const std::array<VkDeviceSize, 2U> model_vertex_offsets{
                            vertex_offset, vertex_offset};
                        vkCmdBindVertexBuffers(
                            command_buffer,
                            0U,
                            2U,
                            model_vertex_buffers.data(),
                            model_vertex_offsets.data());
                        vkCmdBindIndexBuffer(
                            command_buffer,
                            asset.index_buffer.handle(),
                            0U,
                            VK_INDEX_TYPE_UINT32);
                        state.asset_bind_key = draw_bind_key;
                    }
                    if (gpu_visibility_active_ && draw_clusters(command_buffer, frame.visibility, draw_index, 0U)) return;
                    if (gpu_visibility_active_) {
                        const VkDeviceSize group_base =
                            (draw_index + 2U) * model_lod_count *
                            sizeof(VkDrawIndexedIndirectCommand);
                        if (interleave_masked_lods) {
                            const std::size_t active_lod =
                                (spom_draw || (draw.uses_skinned_pool && !asset.skinned_lods)) ? 0U : lod_band;
                            vkCmdDrawIndexedIndirect(
                                command_buffer, frame.visibility.indirect.handle(),
                                group_base + active_lod * sizeof(VkDrawIndexedIndirectCommand),
                                1U, sizeof(VkDrawIndexedIndirectCommand));
                        } else if (spom_draw || (draw.uses_skinned_pool && !asset.skinned_lods)) {
                            vkCmdDrawIndexedIndirect(
                                command_buffer, frame.visibility.indirect.handle(),
                                group_base, 1U, sizeof(VkDrawIndexedIndirectCommand));
                        } else {
                            std::uint32_t contiguous_lods = 0U;
                            bool sparse = false;
                            for (std::size_t lod = 0U; lod < model_lod_count; ++lod) {
                                if (submesh.lod_count[lod] > 0U) {
                                    if (lod == contiguous_lods) {
                                        ++contiguous_lods;
                                    } else {
                                        sparse = true;
                                    }
                                }
                            }
                            if (context_->multi_draw_indirect() && !sparse &&
                                contiguous_lods > 0U) {
                                vkCmdDrawIndexedIndirect(
                                    command_buffer, frame.visibility.indirect.handle(),
                                    group_base, contiguous_lods,
                                    sizeof(VkDrawIndexedIndirectCommand));
                            } else {
                                for (std::size_t lod = 0U; lod < model_lod_count; ++lod) {
                                    if (submesh.lod_count[lod] > 0U) {
                                        vkCmdDrawIndexedIndirect(
                                            command_buffer,
                                            frame.visibility.indirect.handle(),
                                            group_base +
                                                lod * sizeof(VkDrawIndexedIndirectCommand),
                                            1U, sizeof(VkDrawIndexedIndirectCommand));
                                    }
                                }
                            }
                        }
                    } else {
                        vkCmdDrawIndexed(
                            command_buffer, draw.index_count, draw.instance_count,
                            draw.first_index, draw.vertex_offset, draw.first_instance);
                    }
                };
#endif
#if NANE_EDITOR_ENABLED
            const auto draw_builtin_instances = [&]() {
                if (gpu_visibility_active_ && gpu_visibility_bypassed_) {
                    if (editor_ground_count_) {
                        vkCmdDrawIndexed(command_buffer, plane_index_count,
                                         editor_ground_count_, plane_first_index,
                                         plane_vertex_offset, 0);
                    }
                    if (editor_cube_count_) {
                        vkCmdDrawIndexed(command_buffer, cube_index_count, editor_cube_count_,
                                         0, 0, editor_ground_count_);
                    }
                } else if (gpu_visibility_active_) {
                    if (context_->multi_draw_indirect()) {
                        vkCmdDrawIndexedIndirect(
                            command_buffer, frame.visibility.indirect.handle(), 0, 2U,
                            static_cast<std::uint32_t>(
                                model_lod_count * sizeof(VkDrawIndexedIndirectCommand)));
                    } else {
                        vkCmdDrawIndexedIndirect(
                            command_buffer, frame.visibility.indirect.handle(), 0, 1U,
                            sizeof(VkDrawIndexedIndirectCommand));
                        vkCmdDrawIndexedIndirect(
                            command_buffer, frame.visibility.indirect.handle(),
                            model_lod_count * sizeof(VkDrawIndexedIndirectCommand), 1U,
                            sizeof(VkDrawIndexedIndirectCommand));
                    }
                } else if (frame.scene_ground_count > 0U) {
                    vkCmdDrawIndexed(command_buffer, plane_index_count,
                                     frame.scene_ground_count, plane_first_index,
                                     plane_vertex_offset, frame.scene_color_first_instance);
                }
                if (!gpu_visibility_active_ && frame.scene_cube_count > 0U) {
                    vkCmdDrawIndexed(
                        command_buffer, cube_index_count, frame.scene_cube_count, 0U, 0,
                        frame.scene_color_first_instance + frame.scene_ground_count);
                }
            };
#endif
            const auto emit_terrain = [&](GraphicsPipeline* pipeline) {
                if (snow_surface_.drawable()) {
                    // Depth-only and wireframe use their ordinary position-only pipelines.
                    (pipeline->snow ? pipeline->snow : pipeline)->bind(command_buffer);
                    draw_snow(command_buffer,snow_surface_,snow_indices_.handle(),frame,snow_mesher_,frame_index_,bg_snow_enabled());
                    if (!editor_terrain_visible_) return;
                }
                pipeline->bind(command_buffer);
                const VkBuffer terrain_vertex_buffer =
                    terrain_vertex_buffer_.handle();
                vkCmdBindVertexBuffers(
                    command_buffer,
                    0,
                    1,
                    &terrain_vertex_buffer,
                    &vertex_offset);
                vkCmdBindIndexBuffer(
                    command_buffer,
                    terrain_index_buffer_.handle(),
                    0,
                    VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(command_buffer, terrain_lod_count_[terrain_lod_], 1,
                                 terrain_lod_first_[terrain_lod_], 0, 0);
            };
            const auto bind_builtin_meshes = [&]() {
                const VkBuffer vertex_buffer = vertex_buffer_.handle();
                vkCmdBindVertexBuffers(
                    command_buffer,
                    0,
                    1,
                    &vertex_buffer,
                    &vertex_offset);
                vkCmdBindIndexBuffer(
                    command_buffer,
                    index_buffer_.handle(),
                    0,
                    VK_INDEX_TYPE_UINT16);
            };
            bind_builtin_meshes();
#if NANE_EDITOR_ENABLED
            if (selection_pass) {
                ModelDrawState state{};
                const auto emit_model = [&](std::size_t i) {
                    assert(i < model_draws.size());
                    const auto& draw = model_draws[i];
                    const bool spom = draw.tessellation.enabled();
                    const auto cull = (draw.coverage & material_coverage_two_sided_bit)
                        ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
                    auto* pipeline = model_geometry_pipeline(spom ? spom_editor_model_pipeline : editor_model_pipeline, draw);
                    record_model_draw(draw, i, pipeline, cull, spom, false, 0U, false, state);
                };
                if (pick_pixel) {
                    // Translate the viewport, keeping perspective, derivatives and
                    // the LOD dither phase of the clicked pixel. Only shade that pixel.
                    const auto local = pick_tile_pixel(*pick_pixel);
                    const VkViewport viewport{static_cast<float>(local.x - pick_pixel->x),
                                              static_cast<float>(local.y - pick_pixel->y),
                                              static_cast<float>(extent.width), static_cast<float>(extent.height), 0.F, 1.F};
                    const VkRect2D scissor{local, {1, 1}};
                    vkCmdSetViewport(command_buffer, 0, 1, &viewport);
                    vkCmdSetScissor(command_buffer, 0, 1, &scissor);
                    draw_builtin_instances();
                    if (draw_terrain) emit_terrain(terrain_pipeline);
                    for (std::size_t i = 0; i < model_draws.size(); ++i) emit_model(i);
                    return;
                }
                // GPU draws refer to stable source ranges. CPU draws use compacted
                // indices, so refresh their membership when the visible packet changes.
                if (selection_.batches_dirty || selection_.gpu != gpu_visibility_active_ ||
                    (!gpu_visibility_active_ && selection_.packet != packet_revision_)) {
                    const auto selected_batch = [&](std::uint32_t first, std::uint32_t count) {
                        const std::size_t end = std::size_t{first} + count;
                        assert(end <= (gpu_visibility_active_ ? scene_metadata_.size() : visible_indices_.size()));
                        for (std::size_t i = first; i < end; ++i) {
                            const auto source = gpu_visibility_active_ ? i : lod_visibility_source(visible_indices_[i]);
                            assert(source < scene_metadata_.size());
                            if (selection_.instance_tags[source + 1U]) return true;
                        }
                        return false;
                    };
                    const auto builtins = gpu_visibility_active_ ? editor_ground_count_ + editor_cube_count_
                                                                 : frame.scene_ground_count + frame.scene_cube_count;
                    selection_.builtins = selected_batch(0, builtins);
                    selection_.draws.clear();
                    for (std::uint32_t i = 0; i < model_draws.size(); ++i) {
                        const auto& draw = model_draws[i];
                        if (selected_batch(draw.first_instance, draw.instance_count)) selection_.draws.push_back(i);
                    }
                    selection_.packet = packet_revision_;
                    selection_.gpu = gpu_visibility_active_;
                    selection_.batches_dirty = false;
                }
                if (selection_.builtins) draw_builtin_instances();
                if (selection_.instance_tags[0]) emit_terrain(terrain_pipeline);
                for (const auto i : selection_.draws) emit_model(i);
                return;
            }
#endif
            if (mode_ == RunMode::instancing) {
                vkCmdDrawIndexed(
                    command_buffer,
                    cube_index_count,
                    instancing_count_,
                    0,
                    0,
                    0);
            } else {
#if NANE_EDITOR_ENABLED
                if (authored_scene_enabled_) {
                    if (!visibility_only) draw_builtin_instances();
                    ModelDrawState opaque_draw_state{};
                    const bool profile = profile_hair_ && !depth_only && frame.timestamp_queries != VK_NULL_HANDLE;
                    for (std::uint32_t coverage_pass = 0U; coverage_pass < (profile ? 3U : 2U); ++coverage_pass) {
                        const bool hair_pass = coverage_pass == 2U;
                        if (hair_pass)
                            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                                 frame.timestamp_queries, timestamp_hair_begin);
                        const bool interleave_masked_lods =
                            coverage_pass != 0U && gpu_visibility_active_ && !cluster_lod_enabled_ &&
                            !gpu_visibility_bypassed_ &&
                            (visibility_settings_.coarse_front_to_back ||
                             model_draws.size() <= 12U);
                        const std::size_t lod_band_count =
                            interleave_masked_lods ? model_lod_count : 1U;
                        for (std::size_t lod_band = 0U; lod_band < lod_band_count; ++lod_band) {
                            const auto emit_model_draw = [&](const std::size_t draw_index) {
                                const auto &draw = model_draws[draw_index];
                                if (depth_only && reuse_hits && draw.tessellation.enabled() != visibility_only) return;
                                if ((draw.coverage & material_coverage_transparent_mask) != 0U) {
                                    return;
                                }
                                const auto &submesh =
                                    editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
                                const bool is_strand_hair =
                                    submesh.material.model == MaterialModel::strand_hair;
                                const bool skip_depth_prepass_for_draw = skip_model_prepass(draw, is_strand_hair);
                                if (depth_only && skip_depth_prepass_for_draw) {
                                    return;
                                }
                                const bool alpha_masked =
                                    (draw.coverage & material_coverage_alpha_mask_bit) != 0U ||
                                    is_strand_hair;
                                if (alpha_masked != (coverage_pass != 0U) ||
                                    (profile && is_strand_hair != hair_pass)) {
                                    return;
                                }
                                const bool spom_draw =
                                    draw.tessellation.enabled();
                                auto* desired_pipeline = select_model_pipeline(spom_draw, skip_depth_prepass_for_draw, draw);
                                if (fast_outdoor && desired_pipeline->fast_outdoor)
                                    desired_pipeline = desired_pipeline->fast_outdoor;
                                const bool skip_fragment_material =
                                    depth_only && !spom_draw && !alpha_masked &&
                                    desired_pipeline == editor_model_pipeline->opaque;
                                const VkCullModeFlags cull_mode =
                                    (draw.coverage & material_coverage_two_sided_bit) != 0U
                                        ? VK_CULL_MODE_NONE
                                        : VK_CULL_MODE_BACK_BIT;
                                if (gpu_visibility_active_ && !gpu_visibility_bypassed_ && batch_count_ &&
                                    !coverage_pass && !spom_draw && (skip_fragment_material || desired_pipeline->batch)) {
                                    const auto id = draw_batches_[draw_index];
                                    if (id != UINT32_MAX) {
                                        const auto& batch = batch_lookup_.batches[id];
                                        if (batch.z != draw_index) return;
                                        ++static_batches_;
                                        static_groups_ += batch.y;
                                        const auto& vis = frame.visibility;
                                        auto* pipeline = (skip_fragment_material || batch.w == 1U) ? desired_pipeline :
                                            batch.w == 2U ? desired_pipeline->batch_shared_maps : desired_pipeline->batch;
                                        pipeline->bind(command_buffer);
                                        vkCmdSetCullMode(command_buffer, cull_mode);
                                        const auto bits = foliage_draw_coverage(draw.coverage, visibility_settings_.foliage_alpha.mode);
                                        const auto coverage = resolve_vegetation_aa && (bits & material_coverage_detail_aa_bit)
                                            ? bits | material_coverage_local_resolve_bit : bits & ~material_coverage_local_resolve_bit;
                                        vkCmdPushConstants(command_buffer, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 12, 4, &coverage);
                                        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                                                                1, 1, &draw.material_descriptor_set, 0, nullptr);
                                        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                                                                3, 1, &vis.batch_set, 0, nullptr);
                                        const std::array vertices{vis.batch_vb, vis.batch_vb};
                                        constexpr VkDeviceSize offsets[2]{};
                                        vkCmdBindVertexBuffers(command_buffer, 0, 2, vertices.data(), offsets);
                                        vkCmdBindIndexBuffer(command_buffer, vis.batch_ib, 0, VK_INDEX_TYPE_UINT32);
                                        constexpr auto stride = sizeof(VkDrawIndexedIndirectCommand);
                                        const auto offset = max_batches * sizeof(unsigned) + VkDeviceSize{batch.x} * model_lod_count * stride;
                                        vkCmdDrawIndexedIndirectCount(command_buffer, vis.batch_commands.handle(), offset,
                                            vis.batch_commands.handle(), id * sizeof(unsigned), batch.y * model_lod_count, stride);
                                        opaque_draw_state = {};
                                        opaque_draw_state.cull = cull_mode;
                                        return;
                                    }
                                }
                                record_model_draw(
                                    draw,
                                    draw_index,
                                    desired_pipeline,
                                    cull_mode,
                                    spom_draw,
                                    interleave_masked_lods,
                                    lod_band,
                                    skip_fragment_material,
                                    opaque_draw_state);
                            };
                            if (!include_models) {
                                continue;
                            }
                            if (gpu_visibility_active_) {
                                if (coverage_pass == 0U) {
                                    if (!depth_only || !reuse_hits || !visibility_only) {
                                        for (const std::uint32_t draw_index : opaque_model_draw_order_) {
                                            emit_model_draw(draw_index);
                                        }
                                    }
                                    if (!depth_only || !reuse_hits || visibility_only) {
                                        for (const std::uint32_t draw_index : spom_opaque_model_draw_order_) {
                                            emit_model_draw(draw_index);
                                        }
                                    }
                                } else {
                                    for (const std::uint32_t draw_index : masked_model_draw_order_) {
                                        emit_model_draw(draw_index);
                                    }
                                }
                            } else {
                                for (std::size_t draw_index = 0U; draw_index < model_draws.size();
                                     ++draw_index) {
                                    emit_model_draw(draw_index);
                                }
                            }
                        }
                        if (hair_pass) {
                            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                                                 frame.timestamp_queries, timestamp_hair_end);
                            frame.hair_queries_recorded = true;
                        }
                        if (coverage_pass == 0U && draw_terrain) {
                            emit_terrain(terrain_pipeline);
                            draw_terrain = false;
                            opaque_draw_state = {};
                        }
                    }
                } else
#endif
                {
                    if (fixture_ != RenderFixture::material_spheres &&
                        fixture_ != RenderFixture::subsurface_profiles) vkCmdDrawIndexed(
                        command_buffer,
                        plane_index_count,
                        1,
                        plane_first_index,
                        plane_vertex_offset,
                        demo_ground_instance);
                    const VkBuffer sample_vertex_buffer =
                        pbr_sample_vertex_buffer_.handle();
                    vkCmdBindVertexBuffers(
                        command_buffer,
                        0,
                        1,
                        &sample_vertex_buffer,
                        &vertex_offset);
                    vkCmdBindIndexBuffer(
                        command_buffer,
                        pbr_sample_index_buffer_.handle(),
                        0,
                        VK_INDEX_TYPE_UINT16);
                    vkCmdDrawIndexed(
                        command_buffer,
                        pbr_sample_index_count,
                        pbr_sample_instance_count_,
                        0,
                        0,
                        demo_sample_first_instance);
                }
                if (draw_terrain) {
                    emit_terrain(terrain_pipeline);
                }
            }
            if (draw_sky) {
                // Fill the background before compositing translucent water.
                sky_pipeline->bind(command_buffer);
#if NANE_EDITOR_ENABLED
                // Mesh coverage can overwrite the last push word. Use the sky's
                // two fragment words here and restore the frame index afterwards.
                const bool backdrop = studio_grid_metres_ != 0.F;
                if (backdrop || !model_draws.empty()) {
                    const std::array sky_settings{studio_contact_radius_, studio_grid_metres_};
                    vkCmdPushConstants(command_buffer, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                                       8U, sizeof(sky_settings), sky_settings.data());
                }
#endif
                vkCmdDraw(command_buffer, 3, 1, 0, 0);
#if NANE_EDITOR_ENABLED
                if (backdrop || !model_draws.empty()) {
                    vkCmdPushConstants(command_buffer, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                                       0, sizeof(push_constants), &push_constants);
                }
#endif
            }
#if NANE_EDITOR_ENABLED
            if (wireframe_ && !depth_only && mode_ != RunMode::instancing && authored_scene_enabled_) {
                if (scene_pipeline->wireframe && (editor_ground_count_ || editor_cube_count_)) {
                    scene_pipeline->wireframe->bind(command_buffer);
                    bind_builtin_meshes();
                    draw_builtin_instances();
                }
                if ((editor_terrain_visible_ || snow_surface_.drawable()) && terrain_pipeline->wireframe)
                    emit_terrain(terrain_pipeline->wireframe);
                const auto& draws = gpu_visibility_active_ ? editor_model_draws_ : visible_model_draws_;
                ModelDrawState line_state{};
                for (std::size_t i = 0; i < draws.size(); ++i) {
                    const auto& draw = draws[i];
                    const bool displaced = draw.tessellation.enabled();
                    auto* base = displaced ? depth_write_spom_editor_model_pipeline : depth_write_editor_model_pipeline;
                    if (!base || !base->wireframe) continue;
                    const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
                    if (is_card(part.impostor_type)) continue;
                    const auto pipeline = part.material.model == MaterialModel::gpu_grass
                        ? base->wireframe->grass : base->wireframe;
                    if (!pipeline) continue;
                    const auto cull = (draw.coverage & material_coverage_two_sided_bit) ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
                    record_model_draw(draw, i, pipeline, cull, displaced, false, 0, false, line_state);
                }
            }
            if (!depth_only && mode_ != RunMode::instancing &&
                authored_scene_enabled_ && editor_ocean_visible_) {
                water_pipelines->ocean->bind(command_buffer);
                vkCmdDraw(command_buffer, 3, 1, 0, 0);
            }
            if (!depth_only && mode_ != RunMode::instancing && authored_scene_enabled_ && inland_water_count_) {
                water_pipelines->inland->bind(command_buffer);
                vkCmdDraw(command_buffer, inland_grid_vertices, inland_water_count_, 0, 0);
            }
            if (!depth_only && mode_ != RunMode::instancing &&
                authored_scene_enabled_ &&
                transparent_pipelines != nullptr &&
                transparent_pipelines->models != nullptr) {
                transparent_draw_order_.clear();
                const auto instance_world_bounds =
                    [this](const std::uint32_t src_instance) noexcept -> Bounds {
                    if (const auto id = scene_metadata_[src_instance].id;
                        id && runtime_transforms_.contains(id)) {
                        const auto t = runtime_transforms_.current(id);
                        return transform_bounds(
                            scene_metadata_[src_instance].local_bounds,
                            t.x, t.y, t.z);
                    }
                    return world_bounds_[src_instance];
                };
                if (gpu_visibility_active_) {
                    std::optional<ViewFrustum> transparent_frustum{};
                    if (visibility_settings_.frustum &&
                        !transparent_model_draw_indices_.empty()) {
                        const glm::vec2 guard =
                            glm::vec2(2.0F) /
                            glm::vec2(
                                static_cast<float>(std::max(extent.width, 1U)),
                                static_cast<float>(std::max(extent.height, 1U)));
                        glm::mat4 padded_vp = frame.rendered_view_projection;
                        for (int c = 0; c < 4; ++c) {
                            padded_vp[c][0] *= 1.0F - guard.x;
                            padded_vp[c][1] *= 1.0F - guard.y;
                        }
                        transparent_frustum.emplace(padded_vp);
                    }
                    for (const std::uint32_t draw_index :
                         transparent_model_draw_indices_) {
                        const auto& draw = model_draws[draw_index];
                        if (draw.instance_count == 0U) {
                            continue;
                        }
                        const Bounds draw_bounds =
                            instance_world_bounds(draw.first_instance);
                        if (draw.instance_count == 1U &&
                            transparent_frustum.has_value()) {
                            Bounds test_bounds = draw_bounds;
                            if (draw.uses_skinned_pool) {
                                test_bounds.extent += glm::vec3(1.5F);
                            }
                            if (!transparent_frustum->intersects(test_bounds)) {
                                continue;
                            }
                        }
                        const glm::vec3 delta =
                            draw_bounds.center - frame.rendered_camera_position;
                        transparent_draw_order_.push_back(TransparentDrawOrderEntry{
                            .draw_index = draw_index,
                            .distance_sq = glm::dot(delta, delta),
                        });
                    }
                } else {
                    for (std::size_t draw_index = 0U;
                         draw_index < model_draws.size();
                         ++draw_index) {
                        const auto& draw = model_draws[draw_index];
                        const bool is_strand_hair =
                            editor_model_assets_[draw.asset_index]
                                .submeshes[draw.submesh_index]
                                .material.model == MaterialModel::strand_hair;
                        if (((draw.coverage & material_coverage_transparent_mask) == 0U && !is_strand_hair) ||
                            draw.instance_count == 0U) {
                            continue;
                        }
                        const std::uint32_t src_instance =
                            lod_visibility_source(visible_indices_[draw.first_instance]);
                        const Bounds draw_bounds =
                            instance_world_bounds(src_instance);
                        const glm::vec3 delta =
                            draw_bounds.center - frame.rendered_camera_position;
                        transparent_draw_order_.push_back(TransparentDrawOrderEntry{
                            .draw_index = static_cast<std::uint32_t>(draw_index),
                            .distance_sq = glm::dot(delta, delta),
                        });
                    }
                }
                if (!transparent_draw_order_.empty()) {
                    if (transparent_pipelines == &transparent_wboit_) {
                        vkCmdEndRendering(command_buffer);
                        begin_wboit(command_buffer, extent);
                        wboit_recorded = wboit_last_frame_ = true;
                    } else std::sort(
                        transparent_draw_order_.begin(),
                        transparent_draw_order_.end(),
                        [](const TransparentDrawOrderEntry& left,
                           const TransparentDrawOrderEntry& right) {
                            if (left.distance_sq != right.distance_sq) {
                                return left.distance_sq > right.distance_sq;
                            }
                            return left.draw_index < right.draw_index;
                        });
                    vkCmdBindDescriptorSets(
                        command_buffer,
                        VK_PIPELINE_BIND_POINT_GRAPHICS,
                        pipeline_layout_,
                        0U,
                        1U,
                        &descriptor_set,
                        0U,
                        nullptr);
                    vkCmdPushConstants(
                        command_buffer,
                        pipeline_layout_,
                        VK_SHADER_STAGE_FRAGMENT_BIT,
                        0U,
                        sizeof(push_constants),
                        &push_constants);
                    ModelDrawState transparent_state{};
                    for (const TransparentDrawOrderEntry& entry : transparent_draw_order_) {
                        const auto& draw = model_draws[entry.draw_index];
                        const bool is_strand_hair =
                            editor_model_assets_[draw.asset_index]
                                .submeshes[draw.submesh_index]
                                .material.model == MaterialModel::strand_hair;
                        const bool spom_draw =
                            draw.tessellation.enabled() &&
                            transparent_pipelines->spom_models != nullptr;
                        GraphicsPipeline* const desired_pipeline = spom_draw
                            ? transparent_pipelines->spom_models
                            : transparent_pipelines->models;
                        if (is_strand_hair) {
                            record_model_draw(
                                draw,
                                entry.draw_index,
                                desired_pipeline,
                                VK_CULL_MODE_NONE,
                                spom_draw,
                                false,
                                0U,
                                false,
                                transparent_state);
                            if (!spom_draw && transparent_pipelines->fibers &&
                                record_tressfx_fibers(command_buffer,*transparent_pipelines->fibers,
                                                      draw,extent,entry.distance_sq)) {
                                // The child draw changes indices and reuses the
                                // SPOM push range. Rebind both on the next draw.
                                transparent_state = {};
                            }
                        } else if ((draw.coverage & material_coverage_two_sided_bit) != 0U) {
                            record_model_draw(
                                draw,
                                entry.draw_index,
                                desired_pipeline,
                                VK_CULL_MODE_FRONT_BIT,
                                spom_draw,
                                false,
                                0U,
                                false,
                                transparent_state);
                            record_model_draw(
                                draw,
                                entry.draw_index,
                                desired_pipeline,
                                VK_CULL_MODE_BACK_BIT,
                                spom_draw,
                                false,
                                0U,
                                false,
                                transparent_state);
                        } else {
                            record_model_draw(
                                draw,
                                entry.draw_index,
                                desired_pipeline,
                                VK_CULL_MODE_BACK_BIT,
                                spom_draw,
                                false,
                                0U,
                                false,
                                transparent_state);
                        }
                    }
                }
            }
#else
            static_cast<void>(water_pipelines);
#endif
        };

#if NANE_EDITOR_ENABLED
    const bool highlight = selection_.visible && mode_ == RunMode::scene;
    const auto record_selection_mask = [&](const GpuTexture& depth) {
        // Keep one single-sample ID per visible pixel. Reuse the renderer's
        // actual visibility lists, deformations and material coverage tests.
        const auto& mask = editor_viewport_.selection_mask;
        const bool multisampled = depth.samples() != VK_SAMPLE_COUNT_1_BIT;
        const auto& msaa = anti_aliasing_frames_[frame_index_].msaa.selection_mask;
        constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                               VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        transition_image(command_buffer, depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            tests | output, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
            tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        // Keep the exact per-sample depth test on slopes. Resolve IDs only after
        // masking, since comparing center depth to sample zero loses whole faces.
        if (multisampled) {
            transition_image(command_buffer, msaa.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, output, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        transition_image(command_buffer, mask.image(), VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            output, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        const VkRenderingAttachmentInfo ids{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = multisampled ? msaa.view() : mask.view(),
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .resolveMode = multisampled ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE,
            .resolveImageView = multisampled ? mask.view() : VK_NULL_HANDLE,
            .resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = multisampled ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = {.color = {.uint32 = {0, 0, 0, 0}}}};
        const VkRenderingAttachmentInfo loaded{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = depth.view(), .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        const VkRenderingInfo rendering{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, current_render_extent_}, .layerCount = 1,
            .colorAttachmentCount = 1, .pColorAttachments = &ids, .pDepthAttachment = &loaded};
        vkCmdBeginRendering(command_buffer, &rendering);
        const auto& pipelines = multisampled ? selection_msaa_geometry_[msaa_index(anti_aliasing_.method)]
                                             : selection_geometry_;
        draw_geometry(current_render_extent_, nullptr, pipelines.scene, pipelines.models,
                      pipelines.spom_models, pipelines.terrain, nullptr, nullptr, true,
                      nullptr, nullptr, nullptr, false, true);
        vkCmdEndRendering(command_buffer);
        transition_image(command_buffer, mask.image(), VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            output, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    const auto composite_selection = [&] {
        // Display space keeps the accent independent of exposure, bloom and temporal history.
        const auto jitter = vulkan_pixel_jitter(current_jitter_);
        const std::array params{static_cast<float>(current_render_extent_.width),
                                static_cast<float>(current_render_extent_.height), jitter.x, jitter.y};
        selection_outline_->bind(command_buffer);
        vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 0,
                                1, &frame.scene_descriptor_set, 0, nullptr);
        vkCmdPushConstants(command_buffer, pipeline_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), params.data());
        vkCmdDraw(command_buffer, 3, 1, 0, 0);
    };
#else
    constexpr bool highlight = false;
#endif

    const auto prepassed_pipeline = [active_depth_prepass](
                                        GraphicsPipeline* normal,
                                        GraphicsPipeline* equal,
                                        bool imported_model = false) {
        return active_depth_prepass != DepthPrepass::off &&
                       (!imported_model || active_depth_prepass == DepthPrepass::full)
                   ? equal : normal;
    };
    const auto record_depth_prepass = [&](VkImage image, VkImageView view, VkExtent2D extent,
                                         bool temporal) {
        if (active_depth_prepass == DepthPrepass::off) return;
        const VkRenderingAttachmentInfo attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = VkClearValue{.depthStencil = {0.0F, 0}},
        };
        const VkRenderingInfo rendering{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = VkRect2D{{0, 0}, extent},
            .layerCount = 1,
            .pDepthAttachment = &attachment,
        };
        const bool multisampled = is_msaa(anti_aliasing_.method);
        const std::size_t sample_index = multisampled
            ? msaa_index(anti_aliasing_.method) : 0U;
        const auto &pipelines = multisampled
            ? depth_msaa_geometry_[sample_index]
            : temporal ? depth_temporal_geometry_ : depth_geometry_;
        vkCmdBeginRendering(command_buffer, &rendering);
        const auto model_depth = lod_fade_actual() != LodFadePattern::off
            ? (multisampled ? lod_depth_msaa_model_[sample_index]
                            : temporal ? lod_depth_temporal_model_
                                       : lod_depth_model_)
            : pipelines.models;
        const auto spom_model_depth =
            lod_fade_actual() != LodFadePattern::off
            ? (multisampled
                   ? lod_depth_msaa_spom_model_[sample_index]
                   : temporal
                   ? lod_depth_temporal_spom_model_
                   : lod_depth_spom_model_)
            : pipelines.spom_models;
        draw_geometry(extent, pipelines.cubes, pipelines.scene, model_depth,
                      spom_model_depth, pipelines.terrain,
                      VK_NULL_HANDLE, VK_NULL_HANDLE, true);
        vkCmdEndRendering(command_buffer);
        if (reuse_hits) {
            // Rasterize displaced shells only after ordinary opaque depth.
            // Reusing a single target is safe on the graphics queue: order
            // the preceding resolve's last sample before discarding contents.
            constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            transition_image(command_buffer, image, VK_IMAGE_ASPECT_DEPTH_BIT,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            transition_image(command_buffer, frame.spom_visibility.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            auto loaded = attachment;
            loaded.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            const VkRenderingAttachmentInfo ids{
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = frame.spom_visibility.view(), .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .clearValue = {.color = {.uint32 = {UINT32_MAX, UINT32_MAX, 0, 0}}}};
            auto vis = rendering;
            vis.pDepthAttachment = &loaded;
            vis.colorAttachmentCount = 1;
            vis.pColorAttachments = &ids;
            vkCmdBeginRendering(command_buffer, &vis);
            draw_geometry(extent, pipelines.cubes, pipelines.scene, model_depth,
                          spom_visibility_depth_, pipelines.terrain, nullptr, nullptr, true,
                          nullptr, nullptr, nullptr, true);
            vkCmdEndRendering(command_buffer);
            transition_image(command_buffer, frame.spom_visibility.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        // STORE/LOAD crosses dynamic rendering instances: make depth writes
        // visible to EQUAL tests, and serialize the non-prepassed model writes.
        transition_image(command_buffer, image, VK_IMAGE_ASPECT_DEPTH_BIT,
                         VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                         VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                         VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                         VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        if (frame.timestamp_queries != VK_NULL_HANDLE)
            // ALL_COMMANDS orders this completion timestamp after the shared
            // geometry-begin write (which may execute later than its named stage).
            // This is query ordering, not an added resource barrier or queue wait.
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_depth_prepass_end);
    };

    struct PostProcessPushConstants {
        float inverse_resolution[2];
        std::uint32_t method;
        std::uint32_t display_mapping;
        std::uint32_t exposure_mode;
        float fixed_exposure;
        std::uint32_t grading;
        std::uint32_t lut_size;
        std::uint32_t motion_blur_flags;
        std::uint32_t motion_blur_samples;
        float shutter_fraction;
        float maximum_radius_pixels;
        float camera_fade_start;
        float camera_fade_end;
        float camera_near_plane;
        float camera_far_plane;
    };
    static_assert(sizeof(PostProcessPushConstants) == display_push_constant_bytes);
    const VkExtent2D display_extent = scene_output_extent();
#if NANE_EDITOR_ENABLED
    const bool editor_frame = editor_output_enabled_;
#endif
    bool scene_effects_active = false;
    bool underwater = false;
    float shore_reflections = 0.0F;
#if NANE_EDITOR_ENABLED
    scene_effects_active = authored_scene_enabled_ && has_scene_effects() && mode_ == RunMode::scene;
    underwater = authored_scene_enabled_ && editor_ocean_visible_ &&
        frame.rendered_camera_position.y < editor_ocean_height_;
    if (ocean_reflections_active() && !underwater) shore_reflections = editor_ocean_.shore_reflections;
#endif
    const bool lens_active = lens_supported_ && mode_ != RunMode::instancing &&
        (bloom_enabled_ || camera_focus_state_.active || underwater || shore_reflections > 0.0F);
    bool weighted_transparency = false;
#if NANE_EDITOR_ENABLED
    weighted_transparency = use_wboit_ && wboit_composite_ && !transparent_model_draw_indices_.empty() &&
        mode_ == RunMode::scene && !is_msaa(anti_aliasing_.method) && anti_aliasing_.method != AntiAliasingMethod::fsr3 &&
        !is_temporal_smaa(anti_aliasing_) && motion_blur_mode_actual() == MotionBlurMode::off &&
        subsurface_mode_actual() != SubsurfaceMode::full_resolution;
#endif
    // point_volume.vert reads the light buffer backwards. Skip the entire
    // surface-only suffix. Cull authored volumes by view, never by scene order.
    const auto counts = lighting_uniforms_.local_light_counts;
    const auto shadowed = counts.z ? runtime_shadow_count_ : 0U;
    const auto volume_count = fog_supported_ && mode_ == RunMode::scene
        ? shadowed + (snow_active() || spot_impostors_active_ ? counts.x - counts.z : 0U) : 0U;
    const bool sample_scene_depth = volume_count != 0U || clouds_active() || rain_active() || snow_active() || fog_active() || lens_active || scene_effects_active || weighted_transparency;
    const bool motion_blur_active =
        motion_blur_mode_actual() != MotionBlurMode::off;
    const bool motion_blur_before_smaa =
        motion_blur_active && anti_aliasing_.method == AntiAliasingMethod::smaa;
    std::uint32_t motion_blur_flags =
        static_cast<std::uint32_t>(motion_blur_mode_actual());
    if (anti_aliasing_.method == AntiAliasingMethod::fsr3) {
        motion_blur_flags |= 1U << 2U;
    }
    if (motion_blur_settings_.shutter == MotionBlurShutter::trailing) {
        motion_blur_flags |= 1U << 3U;
    }
    if (motion_blur_before_smaa) {
        motion_blur_flags |= 1U << 5U;
    }
    ExposureSettings effective_exposure = exposure_settings_;
    effective_exposure.compensation_ev = std::clamp(
        effective_exposure.compensation_ev + camera_exposure_offset_ev_,
        -24.0F,
        24.0F);
    const PostProcessPushConstants post_process_push{
        {1.0F / static_cast<float>(display_extent.width),
         1.0F / static_cast<float>(display_extent.height)},
        is_temporal_smaa(anti_aliasing_)
            ? 2U | (smaa_t2x_history_valid_ ? 1U : 0U) |
                  ((smaa_t2x_phase_ & 1U) != 0U ? 4U : 0U)
            : (resolve_vegetation_aa ? 8U : 0U),
        lighting_settings_.dynamic && mode_ != RunMode::instancing
            ? static_cast<std::uint32_t>(tone_mapper_) : 0U,
        static_cast<std::uint32_t>(exposure_mode_actual()),
        fixed_exposure_multiplier(effective_exposure),
        static_cast<std::uint32_t>(color_grading_actual()),
        grading_lut_size(color_grading_lut_size_),
        motion_blur_flags,
        motion_blur_sample_count(motion_blur_settings_.quality),
        motion_blur_settings_.shutter_angle_degrees / 360.0F,
        motion_blur_settings_.maximum_radius_pixels,
        motion_blur_settings_.camera_fade_start,
        motion_blur_settings_.camera_fade_end,
        camera_near,
        camera_far,
    };
    auto& aa_resources = anti_aliasing_frames_[frame_index_];
    const bool subsurface_active =
        subsurface_mode_actual() == SubsurfaceMode::full_resolution;
    const auto draw_post_process =
        [this,
         command_buffer,
         &aa_resources,
         &post_process_push](
            GraphicsPipeline* pipeline,
            const PostProcessPushConstants* const override_push = nullptr) {
            const auto& push = override_push != nullptr
                ? *override_push : post_process_push;
            pipeline->bind(command_buffer);
            vkCmdBindDescriptorSets(
                command_buffer,
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                post_process_pipeline_layout_,
                0,
                1,
                &aa_resources.descriptor_set,
                0,
                nullptr);
            vkCmdPushConstants(
                command_buffer,
                post_process_pipeline_layout_,
                VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
                0,
                sizeof(push),
                &push);
            vkCmdDraw(command_buffer, 3, 1, 0, 0);
        };
    const auto record_motion_blur_tiles =
        [this, command_buffer, &frame, &aa_resources, &post_process_push]() {
            if (frame.timestamp_queries != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp2(
                    command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    frame.timestamp_queries, timestamp_motion_blur_begin);
            }
            transition_tracked_image(
                command_buffer,
                aa_resources.motion_tile_max,
                aa_resources.motion_tile_max_layout,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            transition_tracked_image(
                command_buffer,
                aa_resources.motion_neighbor_max,
                aa_resources.motion_neighbor_max_layout,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            vkCmdBindDescriptorSets(
                command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                post_process_pipeline_layout_, 0U, 1U,
                &aa_resources.descriptor_set, 0U, nullptr);
            vkCmdPushConstants(
                command_buffer, post_process_pipeline_layout_,
                VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0U,
                sizeof(post_process_push), &post_process_push);
            vkCmdBindPipeline(
                command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                motion_tile_max_pipeline_);
            vkCmdDispatch(
                command_buffer,
                aa_resources.motion_tile_max.width(),
                aa_resources.motion_tile_max.height(), 1U);
            transition_tracked_image(
                command_buffer,
                aa_resources.motion_tile_max,
                aa_resources.motion_tile_max_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            vkCmdBindPipeline(
                command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                motion_neighbor_max_pipeline_);
            vkCmdDispatch(
                command_buffer,
                (aa_resources.motion_neighbor_max.width() + 7U) / 8U,
                (aa_resources.motion_neighbor_max.height() + 7U) / 8U,
                1U);
            transition_tracked_image(
                command_buffer,
                aa_resources.motion_neighbor_max,
                aa_resources.motion_neighbor_max_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        };
    const auto draw_hud =
        [this, command_buffer, display_extent
#if NANE_EDITOR_ENABLED
         ,
         &frame
#endif
        ]() {
#if NANE_EDITOR_ENABLED
            if ((authored_scene_enabled_ && !scene_diagnostic_hud_) ||
                frame.game_ui_vertex_count > 0U || !game_ui_pending_vertices_.empty()) {
                return;
            }
#endif
            if (display_extent.width <= 12U || display_extent.height <= 12U) {
                return;
            }
            struct HudPushConstants {
                std::uint32_t method;
                std::uint32_t quality;
                std::uint32_t fsr_available;
                std::uint32_t padding;
            };
            const HudPushConstants hud_push{
                static_cast<std::uint32_t>(anti_aliasing_.method),
                is_msaa(anti_aliasing_.method)
                    ? anti_aliasing_sample_count(anti_aliasing_.method)
                    : anti_aliasing_.method == AntiAliasingMethod::smaa
                    ? static_cast<std::uint32_t>(
                          anti_aliasing_.smaa_quality)
                    : static_cast<std::uint32_t>(
                          anti_aliasing_.fsr3_quality),
                fsr3_upscaler_.available() ? 1U : 0U,
                anti_aliasing_.method == AntiAliasingMethod::smaa
                    ? static_cast<std::uint32_t>(anti_aliasing_.smaa_mode)
                    : 0U,
            };
            hud_pipeline_->bind(command_buffer);
            vkCmdPushConstants(
                command_buffer,
                hud_pipeline_layout_,
                VK_SHADER_STAGE_FRAGMENT_BIT,
                0,
                sizeof(hud_push),
                &hud_push);
            // Match hud.frag's pixel rectangle. Raster clipping avoids
            // shading the full display only to discard outside this panel.
            const VkRect2D hud_scissor{
                {12, 12},
                {std::min(468U, display_extent.width > 12U
                                   ? display_extent.width - 12U : 0U),
                 std::min(44U, display_extent.height > 12U
                                  ? display_extent.height - 12U : 0U)},
            };
            vkCmdSetScissor(command_buffer, 0, 1, &hud_scissor);
            vkCmdDraw(command_buffer, 3, 1, 0, 0);
        };
#if NANE_EDITOR_ENABLED
    const auto draw_game_ui =
        [this, command_buffer, display_extent, &frame, &set_viewport](const bool direct_pass) {
            if (frame.game_ui_vertex_count == 0U || !game_ui_atlas_ ||
                !frame.game_ui_vertex_buffer ||
                game_ui_set_ == VK_NULL_HANDLE ||
                game_ui_pipeline_layout_.get() == VK_NULL_HANDLE) {
                return;
            }
            GraphicsPipeline* pipeline = direct_pass
                ? game_ui_direct_pipeline_
                : game_ui_post_pipeline_;
            if (pipeline == VK_NULL_HANDLE) {
                return;
            }
            set_viewport(display_extent);
            const std::array<float, 4U> ui_push{
                1.0F / static_cast<float>(std::max(display_extent.width, 1U)),
                1.0F / static_cast<float>(std::max(display_extent.height, 1U)),
                game_ui_sdf_enabled_ ? 1.0F : 0.0F,
                1.15F,
            };
            pipeline->bind(command_buffer);
            vkCmdBindDescriptorSets(
                command_buffer,
                VK_PIPELINE_BIND_POINT_GRAPHICS,
                game_ui_pipeline_layout_.get(),
                0U,
                1U,
                &game_ui_set_,
                0U,
                nullptr);
            vkCmdPushConstants(
                command_buffer,
                game_ui_pipeline_layout_.get(),
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                0U,
                sizeof(ui_push),
                ui_push.data());
            const VkBuffer vb = frame.game_ui_vertex_buffer.handle();
            const VkDeviceSize vb_offset = 0U;
            vkCmdBindVertexBuffers(command_buffer, 0U, 1U, &vb, &vb_offset);
            vkCmdDraw(command_buffer, frame.game_ui_vertex_count, 1U, 0U, 0U);
        };
#endif

    if (anti_aliasing_.method == AntiAliasingMethod::off &&
        (!lighting_settings_.dynamic || mode_ == RunMode::instancing) &&
        !subsurface_active && !motion_blur_active && !sample_scene_depth && !resolve_vegetation_aa) {
#if NANE_EDITOR_ENABLED
        hiz_valid_ = false;
#endif
#if NANE_EDITOR_ENABLED
        if (editor_frame) {
            transition_tracked_image(
                command_buffer,
                editor_viewport_.color,
                editor_viewport_.color_layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            transition_tracked_image(
                command_buffer,
                editor_viewport_.depth,
                editor_viewport_.depth_layout,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        } else
#endif
        {
        transition_acquired_image(
            command_buffer, swapchain_.images()[image_index]);
        transition_image(
            command_buffer,
            swapchain_.depth_target(image_index).image,
            VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            // Depth targets follow swapchain images, not frame slots. A
            // frame fence alone cannot guard reuse of this image's depth.
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        }
        VkImageView scene_color_view =
            swapchain_.image_view(image_index);
        VkImageView scene_depth_view =
            swapchain_.depth_target(image_index).view;
        VkImage scene_depth_image = swapchain_.depth_target(image_index).image;
#if NANE_EDITOR_ENABLED
        if (editor_frame) {
            scene_color_view = editor_viewport_.color.view();
            scene_depth_view = editor_viewport_.depth.view();
            scene_depth_image = editor_viewport_.depth.image();
        }
#endif
        record_depth_prepass(scene_depth_image, scene_depth_view, display_extent, false);
        const VkRenderingAttachmentInfo color_attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = scene_color_view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = VkClearValue{
                .color = VkClearColorValue{
                    {0.015F, 0.025F, 0.055F, 1.0F}},
            },
        };
        const VkRenderingAttachmentInfo depth_attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = scene_depth_view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = active_depth_prepass == DepthPrepass::off
                ? VK_ATTACHMENT_LOAD_OP_CLEAR
                : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = highlight ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue = VkClearValue{.depthStencil = {0.0F, 0}},
        };
        const VkRenderingInfo rendering_info{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = VkRect2D{
                .offset = {0, 0},
                .extent = display_extent,
            },
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_attachment,
            .pDepthAttachment = &depth_attachment,
        };
        vkCmdBeginRendering(command_buffer, &rendering_info);
        draw_geometry(
            display_extent,
            prepassed_pipeline(pipeline_, equal_direct_.cubes),
            prepassed_pipeline(scene_pipeline_, equal_direct_.scene),
#if NANE_EDITOR_ENABLED
            authored_scene_enabled_
                ? prepassed_pipeline(editor_model_pipeline_, equal_direct_.models, true)
                : prepassed_pipeline(scene_pipeline_, equal_direct_.scene),
            authored_scene_enabled_
                ? prepassed_pipeline(
                      spom_editor_model_pipeline_,
                      equal_direct_.spom_models, true)
                : prepassed_pipeline(scene_pipeline_, equal_direct_.scene),
#else
            prepassed_pipeline(scene_pipeline_, equal_direct_.scene),
            prepassed_pipeline(scene_pipeline_, equal_direct_.scene),
#endif
#if NANE_EDITOR_ENABLED
            prepassed_pipeline(terrain_pipeline_, equal_direct_.terrain),
            sky_pipeline_, &ocean_pipeline_, false, &transparent_direct_,
            authored_scene_enabled_ ? editor_model_pipeline_ : scene_pipeline_,
            authored_scene_enabled_ ? spom_editor_model_pipeline_ : scene_pipeline_);
#else
            prepassed_pipeline(terrain_pipeline_, equal_direct_.terrain),
            sky_pipeline_, &ocean_pipeline_, false, nullptr);
#endif
        if (frame.timestamp_queries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp2(
                command_buffer,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                frame.timestamp_queries,
                timestamp_geometry_end);
        }
#if NANE_EDITOR_ENABLED
        if (!editor_frame)
#endif
        {
            draw_hud();
        }
#if NANE_EDITOR_ENABLED
        draw_game_ui(true);
#endif
        vkCmdEndRendering(command_buffer);
#if NANE_EDITOR_ENABLED
        if (highlight) {
            record_selection_mask(editor_viewport_.depth);
            transition_image(command_buffer, editor_viewport_.color.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            auto loaded = color_attachment;
            loaded.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            auto overlay = rendering_info;
            overlay.pColorAttachments = &loaded;
            overlay.pDepthAttachment = nullptr;
            vkCmdBeginRendering(command_buffer, &overlay);
            composite_selection();
            vkCmdEndRendering(command_buffer);
        }
        if (editor_frame) {
            transition_tracked_image(
                command_buffer,
                editor_viewport_.color,
                editor_viewport_.color_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
#endif
    } else {
        const bool temporal =
            anti_aliasing_.method == AntiAliasingMethod::fsr3 ||
            is_temporal_smaa(anti_aliasing_) || motion_blur_active;
        const bool multisampled = is_msaa(anti_aliasing_.method);
        const std::size_t sample_index = multisampled
            ? msaa_index(anti_aliasing_.method) : 0U;
        auto& msaa_targets = aa_resources.msaa;
        if (multisampled && (temporal || subsurface_active)) {
            fatal("MSAA cannot share the current temporal or SSS attachment contract.");
        }
        frame.postprocess_was_enabled = true;
        constexpr VkPipelineStageFlags2 previous_read_stages =
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        bool hiz_build_this_frame = false;
#if NANE_EDITOR_ENABLED
        hiz_build_this_frame =
            should_use_hiz_occlusion() &&
            (!hiz_valid_ || hiz_view_projection_ != frame.rendered_view_projection ||
             hiz_source_extent_.width != current_render_extent_.width ||
             hiz_source_extent_.height != current_render_extent_.height ||
             hiz_runtime_revision_ != runtime_transforms_.revision() ||
             hiz_document_revision_ != editor_scene_revision_);
#endif
        // Slot-private targets are discarded only after the slot fence.
        // History and shared maps retain their cross-frame dependencies.
        std::array<VkImageMemoryBarrier2, 6> clears{};
        unsigned clear_count = 0;
        const auto discard = [&](const GpuTexture& image, VkImageLayout& layout, bool depth) {
            layout = depth ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            const bool resolve = depth && multisampled && image.image() == aa_resources.depth_attachment.image();
            clears[clear_count++] = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .dstStageMask = depth && !resolve ? tests : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstAccessMask = depth && !resolve
                    ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                    : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image.image(), .subresourceRange = {image.aspect_mask(), 0, 1, 0, 1}};
        };
        discard(aa_resources.color, aa_resources.color_layout, false);
        if (subsurface_active) discard(aa_resources.subsurface_base, aa_resources.subsurface_base_layout, false);
        if (temporal) discard(aa_resources.motion_vectors, aa_resources.motion_layout, false);
        if (multisampled) {
            discard(msaa_targets.color, msaa_targets.color_layout, false);
            discard(msaa_targets.depth, msaa_targets.depth_layout, true);
        }
        if (!multisampled || sample_scene_depth || hiz_build_this_frame)
            discard(aa_resources.depth_attachment, aa_resources.depth_attachment_layout, true);
        const VkDependencyInfo discard_info{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = clear_count, .pImageMemoryBarriers = clears.data()};
        vkCmdPipelineBarrier2(command_buffer, &discard_info);

        const VkClearValue empty_color{
            .color = VkClearColorValue{{0.0F, 0.0F, 0.0F, 0.0F}}};
        const VkClearValue hdr_background{
            .color = VkClearColorValue{{0.015F, 0.025F, 0.055F, 1.0F}}};
        const auto make_color_attachment = [](
                                               const VkImageView view,
                                               const VkClearValue clear) {
            return VkRenderingAttachmentInfo{
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = view,
                .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .clearValue = clear,
            };
        };
        std::array<VkRenderingAttachmentInfo, 4> offscreen_color_attachments{};
        std::uint32_t offscreen_color_count = 1U;
        if (subsurface_active) {
            offscreen_color_attachments[0] =
                make_color_attachment(aa_resources.subsurface_base.view(), empty_color);
            offscreen_color_attachments[1] =
                make_color_attachment(aa_resources.color.view(), hdr_background);
            if (temporal) {
                offscreen_color_attachments[2] =
                    make_color_attachment(aa_resources.motion_vectors.view(), empty_color);
                offscreen_color_count = 3U;
            } else {
                offscreen_color_count = 2U;
            }
        } else {
            offscreen_color_attachments[0] =
                make_color_attachment(
                    multisampled ? msaa_targets.color.view()
                                 : aa_resources.color.view(),
                    hdr_background);
            if (multisampled) {
                offscreen_color_attachments[0].resolveMode =
                    VK_RESOLVE_MODE_AVERAGE_BIT;
                offscreen_color_attachments[0].resolveImageView =
                    aa_resources.color.view();
                offscreen_color_attachments[0].resolveImageLayout =
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                offscreen_color_attachments[0].storeOp =
                    VK_ATTACHMENT_STORE_OP_DONT_CARE;
            }
            if (temporal) {
                offscreen_color_attachments[1] =
                    make_color_attachment(aa_resources.motion_vectors.view(), empty_color);
                offscreen_color_count = 2U;
            }
        }
        const VkImage offscreen_depth_image = multisampled
            ? msaa_targets.depth.image() : aa_resources.depth_attachment.image();
        const VkImageView offscreen_depth_view = multisampled
            ? msaa_targets.depth.view() : aa_resources.depth_attachment.view();
        const VkRenderingAttachmentInfo offscreen_depth_attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = offscreen_depth_view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .resolveMode = multisampled
                ? (sample_scene_depth
                       ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT
                       : (hiz_build_this_frame ? VK_RESOLVE_MODE_MIN_BIT
                                               : VK_RESOLVE_MODE_NONE))
                : VK_RESOLVE_MODE_NONE,
            .resolveImageView = multisampled &&
                    (sample_scene_depth || hiz_build_this_frame)
                ? aa_resources.depth_attachment.view() : VK_NULL_HANDLE,
            .resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = active_depth_prepass == DepthPrepass::off
                ? VK_ATTACHMENT_LOAD_OP_CLEAR
                : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = highlight || temporal || subsurface_active || ((sample_scene_depth || hiz_build_this_frame) && !multisampled)
                ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue = VkClearValue{.depthStencil = {0.0F, 0}},
        };
        const VkRenderingInfo offscreen_rendering_info{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = VkRect2D{
                .offset = {0, 0},
                .extent = current_render_extent_,
            },
            .layerCount = 1,
            .colorAttachmentCount = offscreen_color_count,
            .pColorAttachments =
                offscreen_color_attachments.data(),
            .pDepthAttachment = &offscreen_depth_attachment,
        };
        record_depth_prepass(
            offscreen_depth_image, offscreen_depth_view,
            current_render_extent_, temporal);
        vkCmdBeginRendering(
            command_buffer, &offscreen_rendering_info);
        if (subsurface_active) {
            const auto& pipelines = temporal
                ? subsurface_temporal_ : subsurface_spatial_;
            const auto& equal = temporal
                ? equal_subsurface_temporal_ : equal_subsurface_spatial_;
            draw_geometry(
                current_render_extent_,
                prepassed_pipeline(pipelines.cubes, equal.cubes),
                prepassed_pipeline(pipelines.scene, equal.scene),
#if NANE_EDITOR_ENABLED
                authored_scene_enabled_
                    ? prepassed_pipeline(pipelines.models, equal.models, true)
                    : prepassed_pipeline(pipelines.scene, equal.scene),
                authored_scene_enabled_
                    ? prepassed_pipeline(
                          pipelines.spom_models,
                          equal.spom_models, true)
                    : prepassed_pipeline(pipelines.scene, equal.scene),
#else
                prepassed_pipeline(pipelines.scene, equal.scene),
                prepassed_pipeline(pipelines.scene, equal.scene),
#endif
#if NANE_EDITOR_ENABLED
                prepassed_pipeline(pipelines.terrain, equal.terrain),
                pipelines.sky, &pipelines.ocean, false,
                &(temporal ? transparent_subsurface_temporal_ : transparent_subsurface_spatial_),
                (authored_scene_enabled_ ? pipelines.models : pipelines.scene),
                (authored_scene_enabled_ ? pipelines.spom_models : pipelines.scene));
#else
                prepassed_pipeline(pipelines.terrain, equal.terrain),
                pipelines.sky, &pipelines.ocean, false, nullptr);
#endif
        } else {
            const auto& pipelines = multisampled
                ? msaa_geometry_[sample_index] : smaa_geometry_;
            const auto& equal = multisampled
                ? equal_msaa_[sample_index]
                : temporal ? equal_temporal_ : equal_spatial_;
            draw_geometry(
                current_render_extent_,
                prepassed_pipeline((temporal ? aa_pipeline_ : pipelines.cubes), equal.cubes),
                prepassed_pipeline((temporal ? aa_scene_pipeline_ : pipelines.scene), equal.scene),
#if NANE_EDITOR_ENABLED
                authored_scene_enabled_
                    ? prepassed_pipeline((temporal ? aa_editor_model_pipeline_ : pipelines.models), equal.models, true)
                    : prepassed_pipeline((temporal ? aa_scene_pipeline_ : pipelines.scene), equal.scene),
                authored_scene_enabled_
                    ? prepassed_pipeline(
                          (temporal
                               ? aa_spom_editor_model_pipeline_
                               : pipelines.spom_models),
                          equal.spom_models, true)
                    : prepassed_pipeline(
                          (temporal ? aa_scene_pipeline_ : pipelines.scene),
                          equal.scene),
#else
                prepassed_pipeline((temporal ? aa_scene_pipeline_ : pipelines.scene), equal.scene),
                prepassed_pipeline((temporal ? aa_scene_pipeline_ : pipelines.scene), equal.scene),
#endif
                prepassed_pipeline((temporal ? aa_terrain_pipeline_ : pipelines.terrain), equal.terrain),
                (temporal ? aa_sky_pipeline_ : pipelines.sky),
#if NANE_EDITOR_ENABLED
                &(temporal ? aa_ocean_pipeline_ : pipelines.ocean),
                false,
                &(multisampled
                    ? transparent_msaa_[sample_index]
                    : (temporal ? transparent_temporal_ : weighted_transparency ? transparent_wboit_ : transparent_spatial_)),
                authored_scene_enabled_
                    ? (temporal ? aa_editor_model_pipeline_ : pipelines.models)
                    : (temporal ? aa_scene_pipeline_ : pipelines.scene),
                authored_scene_enabled_
                    ? (temporal ? aa_spom_editor_model_pipeline_ : pipelines.spom_models)
                    : (temporal ? aa_scene_pipeline_ : pipelines.scene));
#else
                &(temporal ? aa_ocean_pipeline_ : pipelines.ocean),
                false,
                nullptr);
#endif
        }
        vkCmdEndRendering(command_buffer);
#if NANE_EDITOR_ENABLED
        if (highlight) record_selection_mask(multisampled ? msaa_targets.depth : aa_resources.depth_attachment);
#endif
        if (frame.timestamp_queries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp2(
                command_buffer,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                frame.timestamp_queries,
                timestamp_geometry_end);
        }

        const auto flakes = snow_active() ? static_cast<std::uint32_t>(
            snow_candidate_capacity * std::clamp(displayed_weather_.snowfall, 0.F, 1.F)) : 0U;
        const bool indirect_snow = flakes && snow_cull_.get();
        if (indirect_snow || temporal || subsurface_active || (lens_active && camera_focus_state_.active)) {
            // The depth attachment already contains displaced surfaces and water.
            transition_tracked_image(command_buffer, aa_resources.depth_attachment,
                aa_resources.depth_attachment_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, previous_read_stages,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        if (indirect_snow) record_snow_cull(command_buffer, aa_resources, flakes);
        const bool has_color_depth_effects =
            wboit_recorded || scene_effects_active || clouds_active() ||
            volume_count != 0U || fog_active() || snow_active() || rain_active();
        if (subsurface_active) {
            record_subsurface(
                command_buffer, frame, aa_resources, current_render_extent_,
                has_color_depth_effects);
        } else {
            frame.subsurface_was_enabled = false;
            if (!has_color_depth_effects) {
                transition_tracked_image(
                    command_buffer,
                    aa_resources.color,
                    aa_resources.color_layout,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    previous_read_stages,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
        }
        if (temporal) {
            transition_tracked_image(
                command_buffer,
                aa_resources.motion_vectors,
                aa_resources.motion_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                previous_read_stages,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

#if NANE_EDITOR_ENABLED
        if (wboit_recorded) {
            const auto finish = [&](GpuTexture& texture, VkImageLayout& layout) {
                transition_tracked_image(command_buffer, texture, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            };
            finish(aa_resources.fsr_output, aa_resources.fsr_output_layout);
            finish(aa_resources.smaa_weights, aa_resources.weights_layout);
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, wboit_composite_, {}, false, 3, 1, true);
        }
#endif
        // Pretrace into disjoint rectangles before opening the full-size
        // blend chain. WBOIT, when present, first resolves its accumulator
        // because it aliases this same scratch allocation.
        bool distant = false, trace_sun = false;
        FogPushConstants fog_push{};
        if (clouds_active()) {
            const unsigned divisor = lighting_uniforms_.cloud_storm.w > 0.F ? 4U : 2U;
            const VkExtent2D weather_extent{(current_render_extent_.width + divisor - 1U) / divisor,
                                            (current_render_extent_.height + divisor - 1U) / divisor};
            const bool can_filter_weather = weather_extent.width >= 2U && weather_extent.height >= 2U;
            const auto& layer = lighting_uniforms_.cloud_variation;
            const float eye_y = frame.rendered_camera_position.y;
            distant = can_filter_weather && (eye_y < layer.z || eye_y > layer.w);
            if (distant) {
                record_depth_effect(command_buffer, aa_resources, weather_extent, cloud_trace_pipeline_, {}, false);
            }
        }
        if (fog_active()) {
            const auto& fog = displayed_weather_.fog;
            const auto& [red, green, blue] = fog.color;
            const glm::vec3 illumination = fog_illumination(lighting_uniforms_);
            const float g = static_cast<float>(fog.sun_directionality) / 100.0F;
            fog_push = FogPushConstants{
                .color_density = glm::vec4(glm::vec3(red, green, blue) * illumination, fog.density),
                .height_distance = glm::vec4(
                    fog.base_height, fog.height_falloff, fog.start_distance, fog.maximum_distance),
                .viewport_opacity = glm::vec4(
                    1.0F / static_cast<float>(current_render_extent_.width),
                    1.0F / static_cast<float>(current_render_extent_.height), fog.maximum_opacity,
                    lighting_settings_.dynamic ? fog.sun_scattering : 0.0F),
                .sun_phase = glm::vec4(1.0F - g * g, 1.0F + g * g, 2.0F * g,
                    fog.filter_light_shafts ? 1.0F : 0.0F),
            };
            const auto constants = std::as_bytes(std::span{&fog_push, 1U});
            const VkExtent2D shadow_extent{(current_render_extent_.width + 3U) / 4U,
                                           (current_render_extent_.height + 3U) / 4U};
            const bool fog_blocked_by_clouds = lighting_uniforms_.cloud_wind_shadow.z >= 1.0F &&
                cloud_deck_blocks_range(lighting_uniforms_,
                    frame.rendered_camera_position.y - fog.maximum_distance,
                    frame.rendered_camera_position.y + fog.maximum_distance);
            trace_sun = shadow_extent.width >= 2U && shadow_extent.height >= 2U && fog_push.viewport_opacity.w > 0.0F &&
                lighting_uniforms_.sun_direction_intensity.w > 0.0F && !fog_blocked_by_clouds;
            if (trace_sun) {
                record_depth_effect(command_buffer, aa_resources, shadow_extent, fog_trace_pipeline_, constants, false);
            }
        }
        // Reflect the scene before adding atmosphere, particle sprites and precipitation.
        if (lens_active && shore_reflections > 0.0F) {
            const std::array<glm::vec4, 4> reflection{{
                {current_render_extent_.width, current_render_extent_.height, camera_near, camera_far},
                {}, {}, {0.F, shore_reflections, 0.F, 0.F}
            }};
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, lens_pipeline_,
                std::as_bytes(std::span{reflection}), true, 3, 1, true);
        }
        if (scene_effects_active) {
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, VK_NULL_HANDLE, {}, false, 3, 1, true);
        }
        if (clouds_active())
            record_depth_effect(command_buffer, aa_resources, current_render_extent_,
                distant ? cloud_resolve_pipeline_ : cloud_pipeline_, {}, false, 3, 1, true);
        if (fog_active())
            record_depth_effect(command_buffer, aa_resources, current_render_extent_,
                trace_sun ? fog_resolve_pipeline_ : fog_pipeline_, std::as_bytes(std::span{&fog_push, 1U}), false, 3, 1, true);
        // Composite distant snow extinction behind local sources. Otherwise
        // the same shaft disappears exactly at the silhouette of a building
        // against opaque distant haze. Flakes stay in front of the shaft.
        const bool split_snow = (indirect_snow || volume_count != 0U) && snow_active();
        if (split_snow)
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, snow_pipeline_, {}, false, 3, 1, true);
        if (volume_count != 0U) {
            record_depth_effect(command_buffer, aa_resources, current_render_extent_,
                point_volume_pipeline_, {}, false, 6, volume_count, true, counts.z - shadowed);
        }
        if (indirect_snow) {
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, indirect_snow_pipeline_, {}, false, 3, 1, true);
        } else if (snow_active()) {
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, snow_pipeline_, {}, false, 3, flakes + (split_snow ? 0U : 1U), true, split_snow ? 1U : 0U);
        }
        if (rain_active()) {
            const auto drops = static_cast<std::uint32_t>(18'000.0F * weather_.rainfall());
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, rain_pipeline_, {}, false, 6, drops + 1, true);
        }
        if (aa_resources.effects_open) {
            vkCmdEndRendering(command_buffer);
            aa_resources.effects_open = false;
        }
        const auto compute_post = [&](VkPipeline pipeline, GpuTexture& target, VkImageLayout& layout,
                                      const auto& push, unsigned x, unsigned y) {
            const auto sampled = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            transition_tracked_image(command_buffer, target, layout, VK_IMAGE_LAYOUT_GENERAL,
                sampled | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, post_process_pipeline_layout_,
                0, 1, &aa_resources.descriptor_set, 0, nullptr);
            vkCmdPushConstants(command_buffer, post_process_pipeline_layout_,
                VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vkCmdDispatch(command_buffer, x, y, 1);
            if (pipeline == bloom_pyramid_pipeline_)
                record_bloom_upsample(command_buffer, current_render_extent_);
            transition_tracked_image(command_buffer, target, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                sampled, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        };
        if (lens_active && (camera_focus_state_.active || underwater)) {
            const float focal_length = 0.012F / std::tan(glm::radians(vertical_fov_degrees_) * 0.5F);
            const float focus = std::max(camera_focus_state_.focus_distance_meters, focal_length + 0.001F);
            const float coc_pixels = camera_focus_state_.active
                ? focal_length * focal_length * static_cast<float>(current_render_extent_.height) /
                    (0.048F * std::max(0.7F, camera_focus_state_.aperture_fstop) * (focus - focal_length))
                : 0.0F;
            const std::array<glm::vec4, 4> push{{
                {current_render_extent_.width, current_render_extent_.height, camera_near, camera_far},
                {focus, coc_pixels, 0.0F, underwater ? 1.0F : 0.0F},
#if NANE_EDITOR_ENABLED
                {editor_ocean_.color[0], editor_ocean_.color[1], editor_ocean_.color[2], editor_ocean_height_},
#else
                {},
#endif
                {static_cast<float>(std::fmod(ocean_time_seconds_, 640.0)), 0, 0, 0}
            }};
            if (coc_pixels > 0.F) {
                compute_post(focus_tiles_pipeline_, aa_resources.motion_tile_max, aa_resources.motion_tile_max_layout,
                    push, (current_render_extent_.width + 15U) / 16U, (current_render_extent_.height + 15U) / 16U);
            }
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, lens_pipeline_,
                std::as_bytes(std::span{push}), true);
        }
        if (aa_resources.color_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            transition_tracked_image(
                command_buffer,
                aa_resources.color,
                aa_resources.color_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
#if NANE_EDITOR_ENABLED
        if (hiz_build_this_frame) {
            record_hiz_pyramid(command_buffer, frame, aa_resources, current_render_extent_);
        }
#endif
        record_auto_exposure(
            command_buffer, frame, current_render_extent_,
            aa_resources.descriptor_set);

        if (lens_active && bloom_enabled_) {
            // Meter the original HDR image so the glow cannot feed back into exposure.
            // The scratch image is free after weather and before temporal reconstruction.
            const VkExtent2D reduced{(current_render_extent_.width + 3U) / 4U,
                                     (current_render_extent_.height + 3U) / 4U};
            const glm::vec4 bloom{
                current_render_extent_.width, current_render_extent_.height,
                post_process_push.display_mapping == 0U ? 1.F :
                    (post_process_push.exposure_mode == static_cast<unsigned>(ExposureMode::automatic)
                        ? 0.F : post_process_push.fixed_exposure),
                0.216F}; // Integrated gain of the original 5x5 Gaussian.
            const auto constants = std::as_bytes(std::span{&bloom, 1U});
            compute_post(bloom_pyramid_pipeline_, aa_resources.fsr_output, aa_resources.fsr_output_layout,
                bloom, (reduced.width + 7U) / 8U, (reduced.height + 7U) / 8U);
            record_depth_effect(command_buffer, aa_resources, current_render_extent_, bloom_resolve_pipeline_, constants, false);
        }

        if (motion_blur_before_smaa) {
            record_motion_blur_tiles();
            transition_tracked_image(
                command_buffer,
                aa_resources.fsr_output,
                aa_resources.fsr_output_layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            const VkRenderingAttachmentInfo blur_attachment{
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = aa_resources.fsr_output.view(),
                .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            };
            const VkRenderingInfo blur_rendering_info{
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .renderArea = VkRect2D{{0, 0}, display_extent},
                .layerCount = 1U,
                .colorAttachmentCount = 1U,
                .pColorAttachments = &blur_attachment,
            };
            auto hdr_blur_push = post_process_push;
            hdr_blur_push.motion_blur_flags |= 1U << 4U;
            vkCmdBeginRendering(command_buffer, &blur_rendering_info);
            set_viewport(display_extent);
            draw_post_process(motion_blur_hdr_pipeline_, &hdr_blur_push);
            vkCmdEndRendering(command_buffer);
            transition_tracked_image(
                command_buffer,
                aa_resources.fsr_output,
                aa_resources.fsr_output_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            if (frame.timestamp_queries != VK_NULL_HANDLE) {
                vkCmdWriteTimestamp2(
                    command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    frame.timestamp_queries, timestamp_motion_blur_end);
            }
            frame.motion_blur_was_enabled = true;
        }

        if (anti_aliasing_.method == AntiAliasingMethod::smaa) {
            transition_tracked_image(
                command_buffer,
                aa_resources.smaa_edges,
                aa_resources.edges_layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            const auto edge_mask = post_mask(command_buffer, aa_resources.post_stencil, true, subsurface_active);
            const VkRenderingAttachmentInfo edge_attachment{
                .sType =
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = aa_resources.smaa_edges.view(),
                .imageLayout =
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .clearValue = VkClearValue{
                    .color = VkClearColorValue{
                        {0.0F, 0.0F, 0.0F, 0.0F}},
                },
            };
            const VkRenderingInfo edge_rendering_info{
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .renderArea = VkRect2D{
                    .offset = {0, 0},
                    .extent = display_extent,
                },
                .layerCount = 1,
                .colorAttachmentCount = 1,
                .pColorAttachments = &edge_attachment,
                .pStencilAttachment = post_stencil_supported_ ? &edge_mask : nullptr,
            };
            vkCmdBeginRendering(
                command_buffer, &edge_rendering_info);
            set_viewport(display_extent);
            const auto edge_index = static_cast<std::size_t>(
                anti_aliasing_.smaa_quality);
            draw_post_process(
                motion_blur_before_smaa
                    ? smaa_blurred_edge_pipelines_[edge_index]
                    : smaa_edge_pipelines_[edge_index]);
            vkCmdEndRendering(command_buffer);
            transition_tracked_image(
                command_buffer,
                aa_resources.smaa_edges,
                aa_resources.edges_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

            transition_tracked_image(
                command_buffer,
                aa_resources.smaa_weights,
                aa_resources.weights_layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            const auto weight_mask = post_mask(command_buffer, aa_resources.post_stencil, false, false);
            const VkRenderingAttachmentInfo weights_attachment{
                .sType =
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = aa_resources.smaa_weights.view(),
                .imageLayout =
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .clearValue = VkClearValue{
                    .color = VkClearColorValue{
                        {0.0F, 0.0F, 0.0F, 0.0F}},
                },
            };
            const VkRenderingInfo weights_rendering_info{
                .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                .renderArea = VkRect2D{
                    .offset = {0, 0},
                    .extent = display_extent,
                },
                .layerCount = 1,
                .colorAttachmentCount = 1,
                .pColorAttachments = &weights_attachment,
                .pStencilAttachment = post_stencil_supported_ ? &weight_mask : nullptr,
            };
            vkCmdBeginRendering(
                command_buffer, &weights_rendering_info);
            set_viewport(display_extent);
            draw_post_process(smaa_blend_pipelines_[
                static_cast<std::size_t>(
                    anti_aliasing_.smaa_quality)]);
            vkCmdEndRendering(command_buffer);
            transition_tracked_image(
                command_buffer,
                aa_resources.smaa_weights,
                aa_resources.weights_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            if (is_temporal_smaa(anti_aliasing_)) {
                auto& previous_history = anti_aliasing_frames_[
                    (frame_index_ + max_frames_in_flight - 1U) %
                    max_frames_in_flight];
                // The descriptor is dynamically unused on the first temporal
                // frame, but keeping every bound history image in its declared
                // layout also satisfies validation and makes the first-frame
                // contract independent of shader control-flow analysis.
                if (is_temporal_smaa(anti_aliasing_)) {
                    transition_tracked_image(
                        command_buffer,
                        previous_history.fsr_output,
                        previous_history.fsr_output_layout,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                }
                transition_tracked_image(
                    command_buffer,
                    aa_resources.fsr_output,
                    aa_resources.fsr_output_layout,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                const VkRenderingAttachmentInfo history_attachment{
                    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                    .imageView = aa_resources.fsr_output.view(),
                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                };
                const VkRenderingInfo history_rendering_info{
                    .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                    .renderArea = VkRect2D{
                        .offset = {0, 0},
                        .extent = display_extent,
                    },
                    .layerCount = 1,
                    .colorAttachmentCount = 1,
                    .pColorAttachments = &history_attachment,
                };
                vkCmdBeginRendering(command_buffer, &history_rendering_info);
                set_viewport(display_extent);
                draw_post_process(smaa_neighborhood_history_pipeline_);
                vkCmdEndRendering(command_buffer);
                transition_tracked_image(
                    command_buffer,
                    aa_resources.fsr_output,
                    aa_resources.fsr_output_layout,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
        } else if (anti_aliasing_.method == AntiAliasingMethod::fsr3) {
            transition_tracked_image(
                command_buffer,
                aa_resources.fsr_output,
                aa_resources.fsr_output_layout,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            fsr3_upscaler_.dispatch(Fsr3Dispatch{
                .command_buffer = command_buffer,
                .color = &aa_resources.color,
                .depth = &aa_resources.depth_attachment,
                .motion_vectors = &aa_resources.motion_vectors,
                .exposure = &frame.exposure_value,
                .output = &aa_resources.fsr_output,
                .render_extent = current_render_extent_,
                .display_extent = display_extent,
                .jitter = current_jitter_,
                .frame_time_ms = fsr_frame_time_ms_,
                .vertical_fov_degrees = vertical_fov_degrees_,
            });
            transition_tracked_image(
                command_buffer,
                aa_resources.fsr_output,
                aa_resources.fsr_output_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

        const bool motion_blur_at_display =
            motion_blur_active && !motion_blur_before_smaa;
        if (motion_blur_at_display) {
            record_motion_blur_tiles();
        }

#if NANE_EDITOR_ENABLED
        if (editor_frame) {
            transition_tracked_image(
                command_buffer,
                editor_viewport_.color,
                editor_viewport_.color_layout,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        } else
#endif
        {
            transition_acquired_image(
                command_buffer, swapchain_.images()[image_index]);
        }
        VkImageView final_image_view =
            swapchain_.image_view(image_index);
#if NANE_EDITOR_ENABLED
        if (editor_frame) {
            final_image_view = editor_viewport_.color.view();
        }
#endif
        const VkRenderingAttachmentInfo final_attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = final_image_view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            // Every pixel/channel is written by the oversized postprocess
            // triangle (no depth, discard or blending), before HUD blending.
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = VkClearValue{
                .color = VkClearColorValue{
                    {0.015F, 0.025F, 0.055F, 1.0F}},
            },
        };
        const VkRenderingInfo final_rendering_info{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = VkRect2D{
                .offset = {0, 0},
                .extent = display_extent,
            },
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &final_attachment,
        };
        vkCmdBeginRendering(
            command_buffer, &final_rendering_info);
        set_viewport(display_extent);
        if (frame.timestamp_queries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_display_begin);
        }
        draw_post_process(
            motion_blur_at_display                              ?
                (anti_aliasing_.method == AntiAliasingMethod::fsr3
                    ? motion_blur_reconstructed_pipeline_
                    : motion_blur_pipeline_)
            : is_temporal_smaa(anti_aliasing_)                  ? smaa_temporal_resolve_pipeline_
            : anti_aliasing_.method == AntiAliasingMethod::smaa ?
                (motion_blur_before_smaa
                    ? smaa_blurred_neighborhood_pipeline_
                    : smaa_neighborhood_pipeline_)
            : anti_aliasing_.method == AntiAliasingMethod::fsr3 ? fsr_composite_pipeline_
                  : resolve_vegetation_aa && detail_tonemap_ ? detail_tonemap_ : tonemap_pipeline_);
        if (motion_blur_at_display && frame.timestamp_queries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp2(
                command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                frame.timestamp_queries, timestamp_motion_blur_end);
        }
        frame.motion_blur_was_enabled = motion_blur_active;
        if (frame.timestamp_queries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_display_end);
        }
        // Reuse geometry_end as the start: include transitions and AA/upscaling,
        // then finish after display mapping, before HUD/editor/capture work.
        if (frame.timestamp_queries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 frame.timestamp_queries, timestamp_postprocess_end);
        }
#if NANE_EDITOR_ENABLED
        if (!editor_frame)
#endif
        {
            draw_hud();
        }
#if NANE_EDITOR_ENABLED
        if (highlight) composite_selection();
        draw_game_ui(false);
#endif
        vkCmdEndRendering(command_buffer);
        if (aa_resources.lens_swapped) aa_resources.swap_lens();
#if NANE_EDITOR_ENABLED
        if (editor_frame) {
            transition_tracked_image(
                command_buffer,
                editor_viewport_.color,
                editor_viewport_.color_layout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
#endif
    }

#if NANE_EDITOR_ENABLED
    if (frame.pick && mode_ == RunMode::scene) {
        const auto jitter = vulkan_pixel_jitter(current_jitter_);
        const auto pixel = [](float uv, std::uint32_t extent, float offset) {
            const auto size = static_cast<float>(extent);
            return static_cast<std::int32_t>(std::clamp(uv * size + offset, 0.F, size - 1.F));
        };
        const VkOffset2D at{pixel(frame.pick->uv.x, current_render_extent_.width, jitter.x),
                            pixel(frame.pick->uv.y, current_render_extent_.height, jitter.y)};
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                               VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        // These attachments belong exclusively to the frame whose fence we waited on.
        transition_image(command_buffer, frame.pick_ids.image(), VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, output, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_image(command_buffer, frame.pick_depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, tests,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        const VkRenderingAttachmentInfo ids{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = frame.pick_ids.view(), .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = {.color = {.uint32 = {0, 0, 0, 0}}}};
        const VkRenderingAttachmentInfo depth{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = frame.pick_depth.view(), .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .clearValue = {.depthStencil = {0.F, 0}}};
        const VkRenderingInfo rendering{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, {pick_tile_size, pick_tile_size}}, .layerCount = 1,
            .colorAttachmentCount = 1, .pColorAttachments = &ids, .pDepthAttachment = &depth};
        vkCmdBeginRendering(command_buffer, &rendering);
        draw_geometry(current_render_extent_, nullptr, pick_geometry_.scene, pick_geometry_.models,
                      pick_geometry_.spom_models, pick_geometry_.terrain, nullptr, nullptr, true,
                      nullptr, nullptr, nullptr, false, true, at);
        vkCmdEndRendering(command_buffer);
        transition_image(command_buffer, frame.pick_ids.image(), VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            output, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const auto local = pick_tile_pixel(at);
        const VkBufferImageCopy copy{
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {local.x, local.y, 0},
            .imageExtent = {1, 1, 1}};
        vkCmdCopyImageToBuffer(command_buffer, frame.pick_ids.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               frame.pick_readback.handle(), 1, &copy);
        const VkBufferMemoryBarrier2 host{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = frame.pick_readback.handle(), .size = sizeof(std::uint32_t)};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &host};
        vkCmdPipelineBarrier2(command_buffer, &dependency);
        frame.pick_generation = pick_generation_;
    }
#endif
    record_frame_output(command_buffer, image_index
#if NANE_EDITOR_ENABLED
        , editor_draw_data
#endif
    );
}

void VulkanRenderer::record_frame_output(
    const VkCommandBuffer command_buffer,
    const std::uint32_t image_index
#if NANE_EDITOR_ENABLED
    ,
    ImDrawData* const editor_draw_data
#endif
) {
    auto& frame = frames_[frame_index_];
#if NANE_EDITOR_ENABLED
    const bool editor_frame = editor_output_enabled_;
    if (editor_frame && !editor_draw_data) {
        // The detached scene samples editor_viewport_. No main image was acquired.
        if (editor_scene_visible_ && frame.timestamp_queries != VK_NULL_HANDLE)
            vkCmdWriteTimestamp2(command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                frame.timestamp_queries, timestamp_frame_end);
        VK_CHECK(vkEndCommandBuffer(command_buffer));
        return;
    }
    if (editor_frame) {
        // Each acquired image retains its own copy of the panels. Repaint the
        // scene and any overlapping UI until a new layout needs the whole image.
        const VkExtent2D ui_extent = swapchain_.extent();
        const bool reuse_panels = main_scene_rect_.extent.width && main_scene_rect_.extent.height &&
            main_ui_revision_ && presented_ui_revisions_[image_index] == main_ui_revision_ &&
            !swapchain_.is_offscreen();
        const VkRect2D redraw = reuse_panels ? main_scene_rect_ : VkRect2D{{0, 0}, ui_extent};
        presented_ui_revisions_[image_index] = main_ui_revision_;
        transition_acquired_image(command_buffer, swapchain_.images()[image_index],
            reuse_panels ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED);
        const VkRenderingAttachmentInfo ui_attachment{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = swapchain_.image_view(image_index),
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = VkClearValue{
                .color = VkClearColorValue{
                    {0.025F, 0.03F, 0.04F, 1.0F}},
            },
        };
        const VkRenderingInfo ui_rendering{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = redraw,
            .layerCount = 1U,
            .colorAttachmentCount = 1U,
            .pColorAttachments = &ui_attachment,
        };
        vkCmdBeginRendering(command_buffer, &ui_rendering);
        const VkViewport ui_viewport{
            .x = 0.0F,
            .y = 0.0F,
            .width = static_cast<float>(ui_extent.width),
            .height = static_cast<float>(ui_extent.height),
            .minDepth = 0.0F,
            .maxDepth = 1.0F,
        };
        const VkRect2D ui_scissor{{0, 0}, ui_extent};
        vkCmdSetViewport(command_buffer, 0U, 1U, &ui_viewport);
        vkCmdSetScissor(command_buffer, 0U, 1U, &ui_scissor);
        draw_ui(editor_draw_data, command_buffer, reuse_panels ? &redraw : nullptr);
        vkCmdEndRendering(command_buffer);
    } else if (editor_draw_data && draw_ui) {
        // Overlay the final game image after HUD and AA. Both game output
        // paths finish in COLOR_ATTACHMENT_OPTIMAL, before capture/present.
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        transition_image(command_buffer,swapchain_.images()[image_index],VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            output,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,output,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        const VkRenderingAttachmentInfo color{
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = swapchain_.image_view(image_index),
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        const VkRenderingInfo rendering{
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0,0},swapchain_.extent()}, .layerCount = 1,
            .colorAttachmentCount = 1, .pColorAttachments = &color};
        vkCmdBeginRendering(command_buffer,&rendering);
        draw_ui(editor_draw_data,command_buffer,nullptr);
        vkCmdEndRendering(command_buffer);
    }
#endif

    auto& capture_frame = frames_[frame_index_];
    const bool capture_this_frame =
        screenshot_requested_ && static_cast<bool>(screenshot_readback_);
    if (capture_this_frame) {
        transition_image(
            command_buffer,
            swapchain_.images()[image_index],
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferImageCopy copy_region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = VkImageSubresourceLayers{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = VkExtent3D{
                swapchain_.extent().width,
                swapchain_.extent().height,
                1,
            },
        };
        vkCmdCopyImageToBuffer(
            command_buffer,
            swapchain_.images()[image_index],
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            screenshot_readback_.handle(),
            1,
            &copy_region);
        const VkBufferMemoryBarrier2 host_barrier{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .pNext = nullptr,
            .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
            .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = screenshot_readback_.handle(),
            .offset = 0,
            .size = screenshot_readback_.size(),
        };
        const VkDependencyInfo host_dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .pNext = nullptr,
            .dependencyFlags = 0,
            .memoryBarrierCount = 0,
            .pMemoryBarriers = nullptr,
            .bufferMemoryBarrierCount = 1,
            .pBufferMemoryBarriers = &host_barrier,
            .imageMemoryBarrierCount = 0,
            .pImageMemoryBarriers = nullptr,
        };
        vkCmdPipelineBarrier2(command_buffer, &host_dependency);
        transition_image(
            command_buffer,
            swapchain_.images()[image_index],
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            swapchain_.is_offscreen() ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_NONE,
            VK_ACCESS_2_NONE);
        capture_frame.screenshot_capture = true;
        capture_frame.screenshot_width = swapchain_.extent().width;
        capture_frame.screenshot_height = swapchain_.extent().height;
        capture_frame.screenshot_format = swapchain_.color_format();
        screenshot_requested_ = false;
        screenshot_in_flight_ = true;
    } else {
        transition_image(
            command_buffer,
            swapchain_.images()[image_index],
            VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            swapchain_.is_offscreen() ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_NONE,
            VK_ACCESS_2_NONE);
    }
    if (editor_scene_visible_ && frame.timestamp_queries != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp2(
            command_buffer,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            frame.timestamp_queries,
            timestamp_frame_end);
    }
    VK_CHECK(vkEndCommandBuffer(command_buffer));
}

void VulkanRenderer::rebuild_swapchain() {
    recreate_swapchain(swapchain_.present_mode());
}

void VulkanRenderer::recreate_swapchain(
    const VkPresentModeKHR preferred_mode) {
    int width = 0;
    int height = 0;
    SDL_GetWindowSizeInPixels(window_, &width, &height);
    if (width <= 0 || height <= 0) {
        resize_requested_ = true;
        return;
    }
    const VkFormat old_color = swapchain_.color_format();
    const VkFormat old_depth = swapchain_.depth_format();
    const VkExtent2D old_scene_extent = scene_output_extent();
    if (!swapchain_.recreate(preferred_mode)) {
        resize_requested_ = true;
        // SDL may still report the pre-minimize size for an empty surface.
        // Defer acquisition and resource retirement without busy-spinning.
        SDL_WaitEventTimeout(nullptr, 50);
        return;
    }
    resize_requested_ = false;
    destroy_present_semaphores();
    create_present_semaphores();

    const VkExtent2D new_scene_extent = scene_output_extent();
    const bool formats_changed =
        old_color != swapchain_.color_format() ||
        old_depth != swapchain_.depth_format();
#if NANE_EDITOR_ENABLED
    ++swapchain_generation_;
#endif
    if (!formats_changed &&
        old_scene_extent.width == new_scene_extent.width &&
        old_scene_extent.height == new_scene_extent.height) {
        // Present-mode switches (and editor window resizes with unchanged
        // scene viewport) do not invalidate offscreen images or FSR history.
        return;
    }

    // Swapchain::recreate waits for device idle, so descriptor sets, the FFX
    // context, and all extent-dependent images can now be retired safely.
    destroy_subsurface_descriptors();
    destroy_anti_aliasing_descriptors();
    fsr3_upscaler_.shutdown();
    destroy_anti_aliasing_targets();
    if (formats_changed) {
#if NANE_EDITOR_ENABLED
        if (editor_output_enabled_) {
            const VkExtent2D editor_extent{
                editor_viewport_.color.width(),
                editor_viewport_.color.height(),
            };
            destroy_editor_viewport();
            create_editor_viewport(editor_extent);
        }
#endif
        if (descriptor_pool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(
                context_->device(), descriptor_pool_, nullptr);
            descriptor_pool_ = VK_NULL_HANDLE;
            for (auto& frame : frames_) {
                frame.descriptor_set = VK_NULL_HANDLE;
                frame.scene_descriptor_set = VK_NULL_HANDLE;
            }
        }
        destroy_pipeline();
        create_pipeline();
        create_descriptors();
    }
    create_anti_aliasing_resources();
    if (subsurface_provision_pending_) provision_subsurface_resources();
    create_anti_aliasing_descriptors();
    invalidate_temporal_history();
}

void VulkanRenderer::toggle_vsync() {
    set_vsync(
        swapchain_.present_mode() != VK_PRESENT_MODE_FIFO_KHR);
}

void VulkanRenderer::set_present_mode(const PresentPreference preference) {
    VkPresentModeKHR requested = VK_PRESENT_MODE_IMMEDIATE_KHR;
    switch (preference) {
    case PresentPreference::automatic:
    case PresentPreference::immediate:
        requested = VK_PRESENT_MODE_IMMEDIATE_KHR;
        break;
    case PresentPreference::mailbox:
        requested = VK_PRESENT_MODE_MAILBOX_KHR;
        break;
    case PresentPreference::fifo:
        requested = VK_PRESENT_MODE_FIFO_KHR;
        break;
    }
    const VkPresentModeKHR resolved =
        swapchain_.resolve_present_mode(requested);
    if (resolved != swapchain_.present_mode()) {
        recreate_swapchain(resolved);
    }
}

void VulkanRenderer::set_vsync(const bool enabled) {
    set_present_mode(
        enabled
            ? PresentPreference::fifo
            : PresentPreference::automatic);
}

void VulkanRenderer::set_ocean_surface(const OceanSettings& ocean) noexcept {
#if NANE_EDITOR_ENABLED
    if (valid_ocean_settings(ocean)) editor_ocean_ = ocean;
#else
    static_cast<void>(ocean);
#endif
}

WaterSoundMix VulkanRenderer::water_sound(glm::vec3 listener) const noexcept {
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_ && !weather_.paused() && !lighting_paused_ && mode_ != RunMode::instancing) {
        const auto sea = ocean_at_sea_state(editor_ocean_, weather_.sea_state());
        return water_sound_at(listener, editor_ocean_visible_ ? &sea : nullptr, editor_ocean_height_,
            ocean_spectra_[0], std::span{inland_waters_}.first(inland_water_count_));
    }
#else
    static_cast<void>(listener);
#endif
    return {};
}

std::uint32_t VulkanRenderer::instance_count() const noexcept {
    if (mode_ == RunMode::instancing) {
        return instancing_count_;
    }
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        return authored_scene_object_count_;
    }
#endif
    return fixture_ == RenderFixture::material_spheres ||
                   fixture_ == RenderFixture::subsurface_profiles
        ? pbr_sample_instance_count_ : scene_object_count;
}

std::uint64_t VulkanRenderer::triangle_count() const noexcept {
    if (mode_ == RunMode::instancing) {
        return static_cast<std::uint64_t>(cube_triangle_count) *
               instancing_count_;
    }
#if NANE_EDITOR_ENABLED
    if (authored_scene_enabled_) {
        const std::uint64_t terrain_triangles =
            editor_terrain_visible_
                ? static_cast<std::uint64_t>(terrain_triangle_count) / (1ULL << (2U * terrain_lod_))
                : 0U;
        return visibility_statistics_.triangles + terrain_triangles + (snow_surface_.drawable() ? snow_surface_.triangle_count() : 0U) +
               (editor_sky_visible_ ? 1U : 0U) +
               (editor_ocean_visible_ ? 1U : 0U) + inland_water_count_ * (inland_grid_vertices / 3);
    }
#endif
    return fixture_ == RenderFixture::material_spheres ||
                   fixture_ == RenderFixture::subsurface_profiles ?
        sky_triangle_count + std::uint64_t(pbr_sample_triangle_count) * pbr_sample_instance_count_ :
        scene_triangle_count;
}

void VulkanRenderer::invalidate_temporal_history() noexcept {
    temporal_history_valid_ = false;
    smaa_t2x_history_valid_ = false;
    smaa_t2x_phase_ = 0U;
    fsr3_upscaler_.request_reset();
#if NANE_EDITOR_ENABLED
    runtime_transforms_.snap_history();
    prev_committed_runtime_revision_ = 0U;
    for (SkinnedNodeSlot& slot : skinned_node_slots_) {
        slot.initialized_prev_pool = false;
    }
    hiz_valid_ = false;
#endif
}

void VulkanRenderer::set_mode(const RunMode mode) noexcept {
    if (mode_ != mode) {
#if NANE_EDITOR_ENABLED
        reset_lod_fades_ = true;
        reset_lod_history_ = true;
        lod_camera_valid_ = false;
#endif
    }
    if (mode_ != mode) {
        invalidate_temporal_history();
        exposure_reset_pending_ = true;
    }
    mode_ = mode;
}

bool VulkanRenderer::set_subsurface_mode(const SubsurfaceMode mode) noexcept {
    if (mode != SubsurfaceMode::off && mode != SubsurfaceMode::full_resolution) {
        return false;
    }
    if (mode == SubsurfaceMode::full_resolution &&
        is_msaa(anti_aliasing_.method)) {
        return false;
    }
    if (subsurface_mode_ == mode) return true;
    subsurface_mode_ = mode;
    subsurface_provision_pending_ = mode == SubsurfaceMode::full_resolution &&
        !subsurface_resources_provisioned_;
    invalidate_temporal_history();
    exposure_reset_pending_ = true;
    return true;
}

bool VulkanRenderer::set_fog_settings(const FogSettings& settings) noexcept {
    if (!valid_fog_settings(settings) || (settings.enabled && !fog_supported_)) return false;
    if (settings == fog_settings_) return true;
    // Interpolating density every tick must not restart exposure adaptation.
    if (settings.enabled != fog_settings_.enabled) {
        invalidate_temporal_history();
        exposure_reset_pending_ = true;
    }
    fog_settings_ = settings;
    return true;
}

bool VulkanRenderer::set_motion_blur_settings(
    const MotionBlurSettings settings) noexcept {
    if (!valid_motion_blur_settings(settings)) return false;
    if (settings.mode != MotionBlurMode::off &&
        (is_msaa(anti_aliasing_.method) ||
         is_temporal_smaa(anti_aliasing_) ||
         (anti_aliasing_.method == AntiAliasingMethod::fsr3 &&
          anti_aliasing_.fsr3_quality != Fsr3Quality::native_aa))) {
        return false;
    }
    if (motion_blur_settings_ == settings) return true;
    motion_blur_settings_ = settings;
    invalidate_temporal_history();
    return true;
}

std::uint64_t VulkanRenderer::subsurface_resident_bytes() const noexcept {
    if (!subsurface_resources_provisioned_) return 0U;
    const VkExtent2D extent = scene_output_extent();
    return static_cast<std::uint64_t>(extent.width) * extent.height * 8U * 2U *
        max_frames_in_flight;
}

bool VulkanRenderer::supports_msaa(const AntiAliasingMethod method) const noexcept {
    if (!is_msaa(method)) return false;
    return (msaa_supported_sample_counts_ & vk_msaa_samples(method)) != 0U;
}

std::uint64_t VulkanRenderer::msaa_resident_bytes() const noexcept {
    std::uint64_t result = 0U;
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(scene_output_extent().width) *
        scene_output_extent().height;
    const std::uint64_t depth_bytes =
        swapchain_.depth_format() == VK_FORMAT_D16_UNORM ? 2U
      : swapchain_.depth_format() == VK_FORMAT_D32_SFLOAT_S8_UINT ? 8U
                                                                  : 4U;
    for (const auto& resources : anti_aliasing_frames_) {
        if (!resources.msaa.color) continue;
        const std::uint64_t samples = resources.msaa.color.samples() ==
                VK_SAMPLE_COUNT_4_BIT
            ? 4U : 2U;
        result += pixels * samples * (8U + depth_bytes + (resources.msaa.selection_mask ? 4U : 0U));
    }
    return result;
}

VkExtent2D VulkanRenderer::msaa_target_extent() const noexcept {
    for (const auto& resources : anti_aliasing_frames_) {
        if (resources.msaa.color) {
            return VkExtent2D{
                resources.msaa.color.width(), resources.msaa.color.height()};
        }
    }
    return {};
}

std::string_view VulkanRenderer::msaa_depth_format_name() const noexcept {
    switch (swapchain_.depth_format()) {
    case VK_FORMAT_D32_SFLOAT: return "d32-sfloat";
    case VK_FORMAT_D24_UNORM_S8_UINT: return "d24-unorm-s8";
    case VK_FORMAT_D16_UNORM: return "d16-unorm";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "d32-sfloat-s8";
    default: return "unknown";
    }
}

bool VulkanRenderer::vegetation_aa_active() const noexcept {
    return vegetation_aa_enabled_ && has_local_aa_draws_ && mode_ != RunMode::instancing &&
           anti_aliasing_.method == AntiAliasingMethod::off && motion_blur_mode_actual() == MotionBlurMode::off;
}

bool VulkanRenderer::set_anti_aliasing(const AntiAliasingMethod method) noexcept {
    if (method != AntiAliasingMethod::off &&
        method != AntiAliasingMethod::smaa &&
        method != AntiAliasingMethod::fsr3 &&
        method != AntiAliasingMethod::msaa2x &&
        method != AntiAliasingMethod::msaa4x) {
        return false;
    }
    if (is_msaa(method) &&
        (!supports_msaa(method) ||
         subsurface_mode_ == SubsurfaceMode::full_resolution ||
         motion_blur_settings_.mode != MotionBlurMode::off)) {
        return false;
    }
    if (method == AntiAliasingMethod::fsr3 &&
        ((motion_blur_settings_.mode != MotionBlurMode::off &&
          anti_aliasing_.fsr3_quality != Fsr3Quality::native_aa) || !fsr3_upscaler_.activate())) {
        return false;
    }
    if (method == AntiAliasingMethod::smaa &&
        anti_aliasing_.smaa_mode == SmaaMode::t2x &&
        motion_blur_settings_.mode != MotionBlurMode::off) {
        return false;
    }
    anti_aliasing_requested_method_ = method;
    if (anti_aliasing_.method == method) return true;
    anti_aliasing_.method = method;
    invalidate_temporal_history();
    exposure_reset_pending_ = true;
    return true;
}

bool VulkanRenderer::set_smaa_mode(const SmaaMode mode) noexcept {
    if (mode != SmaaMode::x1 && mode != SmaaMode::t2x) return false;
    if (mode == SmaaMode::t2x &&
        motion_blur_settings_.mode != MotionBlurMode::off) return false;
    if (anti_aliasing_.smaa_mode == mode) return true;
    anti_aliasing_.smaa_mode = mode;
    if (anti_aliasing_.method == AntiAliasingMethod::smaa) {
        invalidate_temporal_history();
        exposure_reset_pending_ = true;
    }
    return true;
}

std::uint32_t VulkanRenderer::subsurface_active_material_count() const noexcept {
    if (fixture_ == RenderFixture::subsurface_profiles) return 20U;
    std::uint32_t count = 0U;
#if NANE_EDITOR_ENABLED
    for (const auto& instance : editor_scene_instances_) {
        count += (instance.material.model == MaterialModel::gpu_grass ||
                 (instance.material.model == MaterialModel::subsurface &&
                 instance.material.subsurface_profile != SubsurfaceProfile::none &&
                 instance.material.subsurface_strength > 0.0F)) ? 1U : 0U;
    }
#endif
    return count;
}

void VulkanRenderer::set_instance_count(const std::uint32_t count) noexcept {
    const std::uint32_t clamped = std::clamp(count, 1U, max_instance_capacity_);
    if (instancing_count_ != clamped) {
        invalidate_temporal_history();
    }
    instancing_count_ = clamped;
}

void VulkanRenderer::set_gpu_workload_iterations(
    const std::uint32_t iterations) noexcept {
    const std::uint32_t clamped =
        std::min(iterations, max_gpu_workload_iterations());
    if (gpu_workload_iterations_ != clamped) {
        invalidate_temporal_history();
    }
    gpu_workload_iterations_ = clamped;
}

bool VulkanRenderer::request_screenshot() noexcept {
    if (!screenshot_supported() ||
        screenshot_requested_ ||
        screenshot_in_flight_ ||
        completed_screenshot_.has_value()) {
        return false;
    }
    screenshot_requested_ = true;
    return true;
}

std::optional<ScreenshotCapture>
VulkanRenderer::take_completed_screenshot() noexcept {
    return std::exchange(completed_screenshot_, std::nullopt);
}

void VulkanRenderer::adjust_load(const int direction) noexcept {
    if (direction == 0) {
        return;
    }
    if (mode_ == RunMode::instancing) {
        const std::array levels{
            1U,
            1'000U,
            10'000U,
            100'000U,
            max_instance_capacity_,
        };
        std::uint32_t next = instancing_count_;
        if (direction > 0) {
            for (const auto level : levels) {
                if (level > instancing_count_) {
                    next = level;
                    break;
                }
            }
        } else {
            for (auto it = levels.rbegin(); it != levels.rend(); ++it) {
                if (*it < instancing_count_) {
                    next = *it;
                    break;
                }
            }
        }
        set_instance_count(next);
    } else if (mode_ == RunMode::gpu_saturation) {
        constexpr std::array levels{0U, 8U, 32U, 128U, 512U};
        std::uint32_t next = gpu_workload_iterations_;
        if (direction > 0) {
            for (const auto level : levels) {
                if (level > gpu_workload_iterations_) {
                    next = level;
                    break;
                }
            }
        } else {
            for (auto it = levels.rbegin(); it != levels.rend(); ++it) {
                if (*it < gpu_workload_iterations_) {
                    next = *it;
                    break;
                }
            }
        }
        set_gpu_workload_iterations(next);
    }
}

void VulkanRenderer::cycle_anti_aliasing() {
    constexpr std::array methods{
        AntiAliasingMethod::off,
        AntiAliasingMethod::smaa,
        AntiAliasingMethod::msaa2x,
        AntiAliasingMethod::msaa4x,
        AntiAliasingMethod::fsr3,
    };
    std::size_t current = 0U;
    for (std::size_t index = 0U; index < methods.size(); ++index) {
        if (methods[index] == anti_aliasing_.method) current = index;
    }
    for (std::size_t step = 1U; step <= methods.size(); ++step) {
        if (set_anti_aliasing(methods[(current + step) % methods.size()])) break;
    }
    std::cout
        << "Anti-aliasing: " << to_string(anti_aliasing_);
    if (anti_aliasing_.method == AntiAliasingMethod::smaa) {
        std::cout << ' ' << to_string(anti_aliasing_.smaa_quality);
    } else if (anti_aliasing_.method == AntiAliasingMethod::fsr3) {
        std::cout << ' ' << to_string(anti_aliasing_.fsr3_quality);
    }
    std::cout << '\n';
}

void VulkanRenderer::adjust_anti_aliasing_quality(
    const int direction) noexcept {
    if (direction == 0) {
        return;
    }
    if (anti_aliasing_.method == AntiAliasingMethod::smaa) {
        const SmaaQuality adjusted = adjust_quality(
            anti_aliasing_.smaa_quality,
            direction);
        if (adjusted == anti_aliasing_.smaa_quality) {
            return;
        }
        anti_aliasing_.smaa_quality = adjusted;
    } else if (anti_aliasing_.method == AntiAliasingMethod::fsr3) {
        const Fsr3Quality adjusted = adjust_quality(
            anti_aliasing_.fsr3_quality,
            direction);
        if (adjusted == anti_aliasing_.fsr3_quality) {
            return;
        }
        if (motion_blur_settings_.mode != MotionBlurMode::off &&
            adjusted != Fsr3Quality::native_aa) return;
        anti_aliasing_.fsr3_quality = adjusted;
    } else {
        return;
    }
    invalidate_temporal_history();
}

void VulkanRenderer::print_metrics() const {
    const auto stats = metrics_.snapshot();
    std::cout << std::fixed << std::setprecision(3)
              << "\nPerformance snapshot\n"
              << "  mode: " << to_string(mode_) << '\n'
              << "  present: "
              << Swapchain::present_mode_name(swapchain_.present_mode()) << '\n'
              << "  anti-aliasing: "
              << to_string(anti_aliasing_) << ' '
              << anti_aliasing_quality_name() << '\n'
              << "  frames: " << stats.frames_rendered << '\n'
              << "  FPS (1 s): " << stats.one_second_average_fps << '\n'
              << "  FPS (average): " << stats.average_fps << '\n'
              << "  FPS (1% low, rolling window): "
              << stats.one_percent_low_fps << '\n'
              << "  CPU frame: " << stats.average.cpu_frame_ms << " ms\n"
              << "  fence wait: " << stats.average.fence_wait_ms << " ms\n"
              << "  acquire: " << stats.average.acquire_ms << " ms\n"
              << "  command record: " << stats.average.command_record_ms
              << " ms\n"
              << "  queue submit: " << stats.average.queue_submit_ms << " ms\n"
              << "  present: " << stats.average.present_ms << " ms\n"
              << "  GPU frame: " << stats.average.gpu_frame_ms << " ms\n"
              << "  GPU geometry: " << stats.average.gpu_geometry_ms << " ms\n"
              << "  GPU local-light culling: " << stats.average.gpu_light_culling_ms << " ms\n"
              << "  GPU postprocess: " << stats.average.gpu_postprocess_ms << " ms\n"
              << "  GPU display: " << stats.average.gpu_display_ms << " ms\n"
              << "  GPU exposure: " << stats.average.gpu_exposure_ms << " ms\n"
              << "  GPU subsurface: " << stats.average.gpu_subsurface_ms << " ms\n"
              << "  GPU motion blur: " << stats.average.gpu_motion_blur_ms << " ms\n"
              << "  GPU depth prepass: " << stats.average.gpu_depth_prepass_ms << " ms\n"
              << "  GPU workload: " << stats.average.gpu_workload_ms << " ms\n"
              << "  instances: " << instance_count() << '\n'
              << "  max instance capacity: " << max_instance_capacity_ << '\n'
              << "  GPU workload iterations: "
              << gpu_workload_iterations_ << '\n'
              << "  triangles: " << triangle_count() << '\n'
              << std::flush;
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::set_game_overlay_vertices(const std::span<const GameUiVertex> vertices) {
    const std::size_t clamped_count =
        std::min<std::size_t>(vertices.size(), game_ui_max_vertices);
    game_ui_pending_vertices_.assign(
        vertices.begin(),
        vertices.begin() + static_cast<std::ptrdiff_t>(clamped_count));
}

void VulkanRenderer::set_game_ui_font_atlas(const GameUiFontAtlas& atlas) {
    if (context_ == nullptr) {
        return;
    }
    if (atlas.width == 0U || atlas.height == 0U ||
        atlas.pixels_r8.size() != static_cast<std::size_t>(atlas.width) * static_cast<std::size_t>(atlas.height)) {
        return;
    }
    if (game_ui_atlas_) {
        VK_CHECK(vkDeviceWaitIdle(context_->device()));
    }
    game_ui_atlas_ = GpuTexture{};
    game_ui_atlas_.create_sampled(
        *context_,
        atlas.width,
        atlas.height,
        VK_FORMAT_R8_UNORM,
        atlas.sdf ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        "game overlay font atlas");
    upload_to_device_texture(
        game_ui_atlas_,
        std::as_bytes(std::span{atlas.pixels_r8.data(), atlas.pixels_r8.size()}),
        1U,
        "game overlay font atlas");
    game_ui_sdf_enabled_ = atlas.sdf;

    if (game_ui_set_ != VK_NULL_HANDLE) {
        const VkDescriptorImageInfo image_info{
            .sampler = game_ui_atlas_.sampler(),
            .imageView = game_ui_atlas_.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = game_ui_set_,
            .dstBinding = 0U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &image_info,
        };
        vkUpdateDescriptorSets(context_->device(), 1U, &write, 0U, nullptr);
    }
}

void VulkanRenderer::create_game_ui_resources() {
    const VkDescriptorSetLayoutBinding binding{
        .binding = 0U,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1U,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo set_layout_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1U,
        .pBindings = &binding,
    };
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(),
        &set_layout_info,
        nullptr,
        game_ui_set_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));

    const VkDescriptorPoolSize pool_size{
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1U,
    };
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1U,
        .poolSizeCount = 1U,
        .pPoolSizes = &pool_size,
    };
    VK_CHECK(vkCreateDescriptorPool(
        context_->device(),
        &pool_info,
        nullptr,
        game_ui_pool_.put(context_->device(), vkDestroyDescriptorPool)));

    const VkDescriptorSetLayout layout_handle = game_ui_set_layout_.get();
    const VkDescriptorSetAllocateInfo alloc_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = game_ui_pool_.get(),
        .descriptorSetCount = 1U,
        .pSetLayouts = &layout_handle,
    };
    VK_CHECK(vkAllocateDescriptorSets(context_->device(), &alloc_info, &game_ui_set_));

    const VkPushConstantRange push_range{
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0U,
        .size = 16U,
    };
    const VkPipelineLayoutCreateInfo pipeline_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1U,
        .pSetLayouts = &layout_handle,
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &push_range,
    };
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(),
        &pipeline_layout_info,
        nullptr,
        game_ui_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
}

void VulkanRenderer::destroy_game_ui_resources() noexcept {
    game_ui_direct_pipeline_ = nullptr;
    game_ui_post_pipeline_ = nullptr;
    game_ui_pipeline_layout_.reset();
    game_ui_set_ = VK_NULL_HANDLE;
    game_ui_pool_.reset();
    game_ui_set_layout_.reset();
    game_ui_atlas_.destroy();
    game_ui_pending_vertices_.clear();
}
#endif

} // namespace nane
