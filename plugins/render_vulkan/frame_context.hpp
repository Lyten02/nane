#pragma once

#include "vulkan_common.hpp"
#include "gpu_buffer.hpp"
#include "gpu_texture.hpp"
#include "spot_shadow.hpp"
#include <memory>
#include "gpu_visibility.hpp"

#include <cstdint>
#include <array>

#if NANE_EDITOR_ENABLED
#include "renderer.hpp"
#endif

namespace nane {

inline constexpr std::uint32_t max_frames_in_flight = 2;

struct FrameContext {
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer command_buffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore image_available = VK_NULL_HANDLE;
    GpuBuffer uniform_buffer{};
    GpuBuffer snow_vertices{}, snow_order{};
    std::uint64_t snow_detail_revision = 0;
    std::uint64_t snow_revision = 0;
    std::array<std::uint64_t,2> snow_batch_revisions{};
    GpuBuffer lighting_uniform_buffer{}, voxel_job_buffer{}, voxel_dirty_buffer{};
    GpuBuffer local_light_buffer{};
    std::unique_ptr<SpotShadowFrame> spot_shadow;
    GpuBuffer surface_buffer{};
    std::uint64_t surface_revision = 0, surface_tail_revision = 0;
    GpuBuffer local_light_cluster_buffer{};
    GpuBuffer local_light_statistics_readback{};
    GpuBuffer exposure_readback{}, exposure_state{};
    GpuTexture exposure_value{}, spom_visibility{};
    VkImageLayout exposure_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkDescriptorSet lighting_descriptor_set = VK_NULL_HANDLE;
    std::uint64_t local_light_revision = 0U;
    bool local_lights_night = false;
    bool local_light_culling_was_updated = false;
    bool exposure_was_updated = false;
    GpuBuffer baked_probe_buffer{};
    std::uint64_t baked_probe_samples_revision = 0, baked_probe_pose_revision = 0;
    bool lighting_needs_static_reset = false;
    bool voxel_geometry_was_updated = false, voxel_light_was_updated = false;
    std::uint32_t bound_gi_probe_slot = 0U;
    std::uint32_t bound_cloud_density_slot = 0U;
    std::uint32_t bound_cloud_shadow_slot = 0U;
    std::uint64_t submitted_serial = 0U;
    GpuBuffer workload_buffer{};
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    VkDescriptorSet scene_descriptor_set = VK_NULL_HANDLE;
    VkQueryPool timestamp_queries = VK_NULL_HANDLE;
    bool hair_queries_recorded = false;
    bool tressfx_queries_recorded = false;
    bool timestamps_valid = false;
    bool workload_was_enabled = false;
    bool shadow_was_updated = false;
    bool shadow_gpu_visibility = false;
    VkImageView task_pyramid = VK_NULL_HANDLE;
    bool spom_visibility_bound = false;
    glm::mat4 rendered_view_projection{1.0F};
    glm::vec3 rendered_camera_position{0.0F};
    bool visibility_was_updated = false;
    bool postprocess_was_enabled = false;
    bool subsurface_was_enabled = false;
    bool motion_blur_was_enabled = false;
    bool depth_prepass_was_enabled = false;
    bool screenshot_capture = false;
    std::uint32_t screenshot_width = 0;
    std::uint32_t screenshot_height = 0;
    VkFormat screenshot_format = VK_FORMAT_UNDEFINED;
#if NANE_EDITOR_ENABLED
    GpuBuffer selection_tags{};
    std::uint64_t selection_revision = 0;
    GpuTexture pick_ids{}, pick_depth{};
    GpuBuffer pick_readback{};
    std::optional<ViewportPick> pick{};
    std::uint64_t pick_generation = 0;
    GpuBuffer scene_instance_buffer{};
    GpuBuffer scene_upload_buffer{};
    std::uint64_t scene_revision = 0U;
    bool ocean_bathymetry_dirty = true;
    std::uint64_t scene_source_revision = 0U;
    std::uint32_t scene_ground_count = 0U;
    std::uint32_t scene_cube_count = 0U;
    std::uint32_t scene_color_first_instance = 0U;
    GpuVisibilityFrame visibility{};
    GpuBuffer skin_palette_buffer{};
    GpuBuffer skin_ranges{}, skin_dispatches{};
    std::uint64_t skin_range_revision = 0;
    std::uint32_t skin_range_count = 0;
    VkDeviceSize skin_palette_capacity_bytes = 0U;
    std::uint64_t skin_uploaded_palette_revision = 0U;
    VkDescriptorSet skin_frame_set = VK_NULL_HANDLE;
    VkBuffer skin_bound_palette = VK_NULL_HANDLE;
    VkBuffer skin_bound_curr_pool = VK_NULL_HANDLE;
    VkBuffer skin_bound_prev_pool = VK_NULL_HANDLE;
    GpuBuffer game_ui_vertex_buffer{};
    std::uint32_t game_ui_vertex_count = 0U;
#endif
};

} // namespace nane
