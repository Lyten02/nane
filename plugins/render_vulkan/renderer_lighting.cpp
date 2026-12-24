#include "image_barrier.hpp"
#include "vulkan_renderer.hpp"
#include "camera_projection.hpp"
#include "shadow_coverage.hpp"
#include "cloud_noise.hpp"
#include "texture_compression.hpp"
#include "scene_transform.hpp"
#include <algorithm>
#include <cassert>
#include <bit>
#include <cmath>
#include <cstring>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>

namespace nane {
namespace {
constexpr VkFormat radiance_format = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkExtent3D probe_extent{gi_probe_lobes * gi_probe_resolution, gi_probe_resolution,
                                  gi_probe_resolution * gi_cascade_count};
constexpr VkDeviceSize voxel_geometry_bytes = (gi_cascade_count + 1ULL) * sizeof(std::uint32_t) *
    gi_geometry_resolution * gi_geometry_resolution * gi_geometry_resolution;
constexpr unsigned radiance_groups = gi_radiance_resolution / 4;
constexpr float geometry_padding = 0.5F * (gi_geometry_resolution - gi_radiance_resolution);
constexpr unsigned gi_cluster_triangles = 256;
constexpr auto radiance_readers = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
struct VoxelPush {
    glm::uvec4 batch{};
    glm::vec4 origin_cell{};
    glm::uvec2 dirty_bounds{};
    std::uint32_t cascade = 0;
    std::uint32_t reserved = 0;
    glm::uvec4 child{};
};
static_assert(offsetof(VoxelPush, child) == 48 && sizeof(VoxelPush) == 64);
static_assert(offsetof(VoxelPush, dirty_bounds) == 32 && offsetof(VoxelPush, cascade) == 40);
constexpr VkExtent3D cloud_volume_extent{160, 160, 40};
constexpr unsigned cloud_shadow_size = 512;
constexpr VkPipelineStageFlags2 compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr VkAccessFlags2 storage_rw =
    VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
constexpr VkDeviceSize local_light_buffer_size =
    sizeof(GpuPunctualLight) * static_cast<VkDeviceSize>(maximum_local_lights);
constexpr VkDeviceSize local_light_cluster_header_bytes =
    sizeof(std::uint32_t) * 2ULL * local_light_cluster_count;
constexpr VkDeviceSize local_light_cluster_index_bytes =
    sizeof(std::uint32_t) * static_cast<VkDeviceSize>(local_light_cluster_count) *
    local_light_cluster_capacity;
constexpr VkDeviceSize local_light_cluster_statistics_offset =
    local_light_cluster_header_bytes + local_light_cluster_index_bytes;
constexpr VkDeviceSize local_light_cluster_buffer_size =
    local_light_cluster_statistics_offset + sizeof(LocalLightStatistics);
static_assert(sizeof(LocalLightStatistics) == 16U);
void memory_barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 source, VkAccessFlags2 reads,
                    VkPipelineStageFlags2 destination, VkAccessFlags2 writes) {
    const VkMemoryBarrier2 barrier{
        VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, source, reads, destination, writes};
    const VkDependencyInfo dependency{
        VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &barrier, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dependency);
}
} // namespace
bool VulkanRenderer::set_lighting_settings(LightingSettings settings) noexcept {
    if (!valid_lighting_settings(settings) || (settings.voxel_gi && !gi_provisioned_) ||
        !supports_shadow_resolution(settings.shadow_resolution))
        return false;
    // Depth format is a startup pipeline profile. Runtime resolution/cache
    // controls keep the already-created depth attachment format and pipelines.
    if (settings.shadow_depth != lighting_settings_.shadow_depth &&
        shadow_map_format_ != VK_FORMAT_UNDEFINED)
        return false;
    settings.hour = wrap_day_hour(settings.hour);
    if (settings.cascade_cache != lighting_settings_.cascade_cache)
        shadow_dirty_ = true;
    if (settings.dynamic != lighting_settings_.dynamic ||
        settings.hour != lighting_settings_.hour ||
        settings.sky_intensity != lighting_settings_.sky_intensity) {
        shadow_dirty_ = true;
        lighting_shadow_initialized_ = false;
        invalidate_temporal_history();
    }
    if (settings.sun_tint != lighting_settings_.sun_tint || settings.sky_tint != lighting_settings_.sky_tint) {
        invalidate_temporal_history();
        exposure_reset_pending_ = true;
    }
    if (settings.dynamic != lighting_settings_.dynamic) {
        exposure_reset_pending_ = true;
    }
    if (settings.gi_extent != lighting_settings_.gi_extent)
        gi_scene_revision_ = 0;
    if (settings.voxel_gi != lighting_settings_.voxel_gi ||
        (settings.background_gi != lighting_settings_.background_gi && bg_gi_supported()) ||
        (settings.background_clouds != lighting_settings_.background_clouds && bg_cloud_supported()) ||
        (settings.background_snow != lighting_settings_.background_snow && bg_snow_supported()) ||
        (settings.voxel_gi && (settings.gi_strength != lighting_settings_.gi_strength ||
                               settings.gi_distance != lighting_settings_.gi_distance ||
                               settings.gi_extent != lighting_settings_.gi_extent)))
        invalidate_temporal_history();
    for (auto &cascade : voxel_cascades_) cascade.light_elapsed = 1000;
    lighting_settings_ = settings;
    return true;
}
void VulkanRenderer::create_lighting_resources() {
    const VkDeviceSize surface_buffer_size = surface_shader_directory_.empty() ? 0U : SurfaceData::capacity;
    const auto &limits = context_->properties().limits;
    if (limits.maxStorageBufferRange < std::max({
            local_light_buffer_size, local_light_cluster_buffer_size, surface_buffer_size}) ||
        limits.maxPerStageDescriptorStorageBuffers < 6U ||
        limits.maxDescriptorSetStorageBuffers < (surface_buffer_size ? 10U : 9U) ||
        limits.maxComputeWorkGroupInvocations < 64U ||
        limits.maxComputeWorkGroupSize[0] < 64U ||
        limits.maxComputeWorkGroupCount[0] < maximum_local_lights) {
        fatal("Local lighting exceeds compute/storage descriptor limits");
    }
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(context_->physical_device(), radiance_format, &properties);
    constexpr auto features = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                              VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    VkImageFormatProperties image_properties{};
    const auto support = vkGetPhysicalDeviceImageFormatProperties(
        context_->physical_device(), radiance_format, VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        0, &image_properties);
    if (support != VK_SUCCESS && support != VK_ERROR_FORMAT_NOT_SUPPORTED)
        VK_CHECK(support);
    if (support != VK_SUCCESS || (properties.optimalTilingFeatures & features) != features)
        fatal("Lighting requires filterable RGBA16F 3D storage images");
    if (image_properties.maxExtent.width < cloud_volume_extent.width ||
        image_properties.maxExtent.height < cloud_volume_extent.height ||
        image_properties.maxExtent.depth < cloud_volume_extent.depth ||
        limits.maxComputeWorkGroupSize[1] < 8)
        fatal("Cloud cache exceeds storage volume or workgroup limits");
    const bool gi_supported =
        limits.maxStorageBufferRange >= voxel_geometry_bytes &&
        limits.maxStorageBufferRange >= sizeof(GiTriangle) * gi_max_triangles &&
        limits.maxComputeWorkGroupInvocations >= 64U &&
        limits.maxComputeWorkGroupSize[0] >= 64U &&
        limits.maxComputeWorkGroupCount[0] >= radiance_groups &&
        limits.maxComputeWorkGroupCount[1] >= radiance_groups &&
        limits.maxComputeWorkGroupCount[2] >= radiance_groups &&
        limits.maxComputeWorkGroupSize[2] >= 4U &&
        image_properties.maxExtent.width >= probe_extent.width &&
        image_properties.maxExtent.height >= gi_radiance_resolution &&
        image_properties.maxExtent.depth >= std::max(gi_radiance_resolution, probe_extent.depth) &&
        image_properties.maxMipLevels >= gi_radiance_mips;
    if (lighting_settings_.voxel_gi && !gi_supported) {
        fatal("Voxel GI exceeds compute/storage limits; start with --gi off");
    }
    gi_provisioned_ = lighting_settings_.voxel_gi
#if NANE_EDITOR_ENABLED
        || (editor_output_enabled_ && gi_supported)
#endif
        ;
    // RGBA8_UNORM is a mandatory filterable sampled format in Vulkan 1.3.
    cloud_noise_.create_sampled_volume(*context_, cloud_noise_size, VK_FORMAT_R8G8B8A8_UNORM,
        VK_FILTER_LINEAR, "Cloud density noise", VK_SAMPLER_ADDRESS_MODE_REPEAT, true);
    const auto noise = make_cloud_noise();
    upload_to_device_texture(cloud_noise_, std::as_bytes(std::span{noise}), 4, "Cloud density");
    cloud_density_caches_[0].create_storage_volume(
        *context_, cloud_volume_extent, radiance_format, "Baked cloud density 0", 0, true);
    cloud_shadow_caches_[0].create_render_target(
        *context_, cloud_shadow_size, cloud_shadow_size, radiance_format,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
        VK_FILTER_LINEAR, "Baked cloud sun visibility 0", 0, true);
    {
        // Dedicated immutable 1x1 fallback so spot_fallback_view_ never aliases cloud_shadow_caches_[0].
        constexpr std::array<std::uint8_t, 4> zero_pixel{0, 0, 0, 0};
        spot_fallback_texture_.create(*context_, 1U, 1U, VK_FORMAT_R8G8B8A8_UNORM, "Spot shadow fallback");
        upload_to_device_texture(spot_fallback_texture_, std::as_bytes(std::span{zero_pixel}), 4U,
                                 "Spot shadow fallback");
    }
    constexpr auto host =
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    voxel_geometry_.create(
        *context_, gi_provisioned_ ? voxel_geometry_bytes : 32ULL,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "GI voxel surfaces", 0, true);
    voxel_triangle_capacity_ = gi_provisioned_ ? gi_max_triangles : 1U;
    voxel_triangles_.create(*context_,
                            sizeof(GiTriangle) * voxel_triangle_capacity_,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "GI triangle cache", 0, true);
    voxel_radiance_.create_volume(*context_, gi_provisioned_ ? gi_radiance_resolution : 2U,
                                 gi_provisioned_ ? gi_radiance_mips : 1U, radiance_format,
                                  "GI radiance mip volume", true);
    voxel_probes_.create_storage_volume(*context_, gi_provisioned_ ? probe_extent : VkExtent3D{2, 2, 2},
                                        radiance_format, "GI directional probes",
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true);
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = voxel_radiance_.image();
    view.viewType = VK_IMAGE_VIEW_TYPE_3D;
    view.format = radiance_format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(context_->device(), &view, nullptr,
                               voxel_storage_view_.put(context_->device(), vkDestroyImageView)));
    context_->set_debug_name(VK_OBJECT_TYPE_IMAGE_VIEW, handle_value(voxel_storage_view_.get()),
                             "GI mip zero storage view");
    static_assert(gi_radiance_mips == 3 && gi_radiance_resolution % 8 == 0);
    if (gi_provisioned_) {
        for (auto& mip : radiance_mips_) {
            ++view.subresourceRange.baseMipLevel;
            VK_CHECK(vkCreateImageView(context_->device(), &view, nullptr,
                                       mip.put(context_->device(), vkDestroyImageView)));
            context_->set_debug_name(VK_OBJECT_TYPE_IMAGE_VIEW, handle_value(mip.get()), "GI reduced radiance");
        }
    }
    // Per-project maps share the shader family's asset path. Read through the
    // content loader so packaged and loose projects obey the same path rules.
    if (surface_buffer_size) {
        constexpr std::array names{"snow_base_color", "snow_normal", "snow_surface"};
        constexpr std::array semantics{CookedTextureSemantic::base_color, CookedTextureSemantic::normal,
                                       CookedTextureSemantic::data};
        const auto root = surface_shader_directory_.parent_path().parent_path();
        const auto folder = surface_shader_directory_.lexically_relative(root);
        const CookedTextureLoadOptions options{
            .maximum_source_file_bytes = 24ULL * 1024 * 1024, .maximum_pixels = 4096ULL * 4096,
            .maximum_dimension = std::min(4096U, limits.maxImageDimension2D),
            .maximum_decoded_bytes = 64ULL * 1024 * 1024};
        unsigned present = 0;
        for (std::size_t i = 0; i < names.size(); ++i) {
            const std::string label = names.at(i);
            const auto path = folder / (label + ".nanetexture.json");
            auto result = load_cooked_texture_asset(root, path, options);
            auto& gpu = snow_maps_.at(i);
            if (!result) {
                if (result.error().code != CookedTextureLoadErrorCode::file_not_found)
                    fatal("Failed to load " + label + ": " + result.error().message);
                continue;
            }
            const auto& tex = *result;
            const auto space = i == 0 ? CookedTextureColorSpace::srgb : CookedTextureColorSpace::linear;
            std::vector<std::size_t> offsets;
            std::uint64_t bytes = 0;
            if (tex.semantic != semantics.at(i) || tex.color_space != space ||
                tex.pixel_format != CookedTexturePixelFormat::bc7_unorm || tex.mip_levels < 2 ||
                tex.mip_levels != compute_full_mip_levels(tex.width, tex.height) ||
                !compute_bc_mip_layout(tex.width, tex.height, tex.mip_levels, tex.pixel_format, offsets, bytes) ||
                offsets != tex.mip_byte_offsets || bytes != tex.pixels.size())
                fatal("Expected a BC7 snow map with a complete mip chain: " + label);
            const auto format = i == 0 ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
            VkFormatProperties caps{};
            vkGetPhysicalDeviceFormatProperties(context_->physical_device(), format, &caps);
            constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            if (!context_->texture_compression_bc_enabled() || (caps.optimalTilingFeatures & required) != required)
                fatal("This device cannot sample the project's BC7 snow maps");
            gpu.create_precomputed_mipmapped(*context_, tex.width, tex.height, tex.mip_levels, format, label);
            upload_to_device_texture(gpu, std::as_bytes(std::span{tex.pixels}), 16U, label, offsets);
            std::clog << "Project snow map " << label << " " << tex.width << "x" << tex.height
                      << ", " << tex.mip_levels << " mips\n";
            ++present;
        }
        if (present && present != names.size()) fatal("Incomplete project snow texture set");
        if (!present) {
            // A single 1x1 image signals procedural fallback on older projects.
            constexpr std::array<std::uint8_t, 4> pixel{255,255,255,255};
            auto& fallback = snow_maps_.front();
            fallback.create(*context_, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, "No project snow maps");
            upload_to_device_texture(fallback, std::as_bytes(std::span{pixel}), 4, "No project snow maps");
        }
    }
    create_lighting_descriptor_layout();
    surface_data_.resize(static_cast<std::size_t>(surface_buffer_size));
    for (auto &frame : frames_) {
        frame.surface_revision = frame.surface_tail_revision = 0;
        if (surface_buffer_size)
            frame.surface_buffer.create(*context_, surface_buffer_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO, host, "project surface data");
        frame.baked_probe_pose_revision = 0;
        frame.baked_probe_samples_revision = 0;
        frame.baked_probe_buffer.create(*context_, sizeof(BakedProbeHeader) + sizeof(baked_probe_samples_),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO, host, "baked diffuse probes");
        frame.lighting_uniform_buffer.create(
            *context_, sizeof(LightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO, host, "lighting frame uniforms");
        const LightingUniforms initial{};
        frame.lighting_uniform_buffer.write(std::as_bytes(std::span{&initial, std::size_t{1}}));
        frame.lighting_needs_static_reset = false;
        frame.local_light_buffer.create(
            *context_, local_light_buffer_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO, host, "local punctual lights");
        frame.local_light_revision = 0U;
        frame.local_light_cluster_buffer.create(
            *context_, local_light_cluster_buffer_size,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "clustered local-light lists");
        frame.local_light_statistics_readback.create(
            *context_, sizeof(LocalLightStatistics), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            "clustered local-light statistics readback");
        frame.local_light_culling_was_updated = false;
        frame.voxel_job_buffer.create(
            *context_, sizeof(GiJob) * (gi_provisioned_ ? max_scene_nodes + 2ULL : 1ULL),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO, host,
            "GI frame triangle jobs");
        frame.voxel_dirty_buffer.create(*context_, sizeof(voxel_job_mask_),
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
                                        host, "GI frame dirty bricks");
    }
    if (gi_provisioned_) {
        voxel_jobs_.reserve(max_scene_nodes + 2ULL);
        voxel_batch_.reserve(max_scene_nodes + 2ULL);
        voxel_scene_.reserve();
        if (context_->compute_queue() != VK_NULL_HANDLE) {
            const auto dev = context_->device();
            const VkCommandPoolCreateInfo pool_info{
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                .queueFamilyIndex = context_->compute_family(),
            };
            VK_CHECK(vkCreateCommandPool(
                dev, &pool_info, nullptr, bg_gi_.pool.put(dev, vkDestroyCommandPool)));
            context_->set_debug_name(
                VK_OBJECT_TYPE_COMMAND_POOL, handle_value(bg_gi_.pool.get()),
                "Background GI compute pool");
            const VkCommandBufferAllocateInfo cmd_info{
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = bg_gi_.pool.get(),
                .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount = 1U,
            };
            VK_CHECK(vkAllocateCommandBuffers(dev, &cmd_info, &bg_gi_.cmd));
            context_->set_debug_name(
                VK_OBJECT_TYPE_COMMAND_BUFFER, handle_value(bg_gi_.cmd),
                "Background GI compute commands");
            const VkFenceCreateInfo fence_info{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VK_CHECK(vkCreateFence(
                dev, &fence_info, nullptr, bg_gi_.fence.put(dev, vkDestroyFence)));
            context_->set_debug_name(
                VK_OBJECT_TYPE_FENCE, handle_value(bg_gi_.fence.get()),
                "Background GI compute fence");
            bg_gi_.lighting_ubo.create(
                *context_, sizeof(LightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO, host, "BG GI lighting uniforms", 0, true);
            bg_gi_.local_lights.create(
                *context_, local_light_buffer_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO, host, "BG GI local lights", 0, true);
            bg_gi_.voxel_jobs.create(
                *context_, sizeof(GiJob) * (max_scene_nodes + 2ULL),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO, host,
                "BG GI triangle jobs", 0, true);
            bg_gi_.voxel_dirty.create(
                *context_, sizeof(voxel_job_mask_), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO, host, "BG GI dirty bricks", 0, true);
            bg_gi_.probe_reads[0].create_probe_read_volume(
                *context_, probe_extent, radiance_format, "GI probes read 0", true);
            bg_gi_.probe_reads[1].create_probe_read_volume(
                *context_, probe_extent, radiance_format, "GI probes read 1", true);
            bg_gi_.probe_read_layouts = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
            bg_gi_.probe_dirty_cascades = {0U, 0U};
            bg_gi_.published_slot = 0U;
            bg_gi_.published_grids = {};
            bg_gi_.published_ready_cascades = 0U;
            bg_gi_.in_flight = false;
            bg_gi_.has_pending_publish = false;
            bg_gi_.work_probe_initialized = false;
            bg_gi_.local_lights_revision = 0U;
            bg_gi_.local_lights_night = false;
            bg_gi_.cloud_shadow_wait_frame = 0U;
            bg_gi_.probe_init_wait_frame = 0U;
            bg_gi_.packets_submitted = 0U;
            bg_gi_.local_lights_scratch.reserve(maximum_local_lights);
        }
    }
    if (context_->compute_queue() != VK_NULL_HANDLE) {
        const auto dev = context_->device();
        cloud_density_caches_[1].create_storage_volume(
            *context_, cloud_volume_extent, radiance_format, "Baked cloud density 1", 0, true);
        cloud_shadow_caches_[1].create_render_target(
            *context_, cloud_shadow_size, cloud_shadow_size, radiance_format,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_FILTER_LINEAR, "Baked cloud sun visibility 1", 0, true);
        const VkCommandPoolCreateInfo pool_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = context_->compute_family(),
        };
        VK_CHECK(vkCreateCommandPool(
            dev, &pool_info, nullptr, bg_cloud_.pool.put(dev, vkDestroyCommandPool)));
        context_->set_debug_name(
            VK_OBJECT_TYPE_COMMAND_POOL, handle_value(bg_cloud_.pool.get()),
            "Background cloud compute pool");
        const VkCommandBufferAllocateInfo cmd_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = bg_cloud_.pool.get(),
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1U,
        };
        VK_CHECK(vkAllocateCommandBuffers(dev, &cmd_info, &bg_cloud_.cmd));
        context_->set_debug_name(
            VK_OBJECT_TYPE_COMMAND_BUFFER, handle_value(bg_cloud_.cmd),
            "Background cloud compute commands");
        const VkFenceCreateInfo fence_info{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(
            dev, &fence_info, nullptr, bg_cloud_.fence.put(dev, vkDestroyFence)));
        context_->set_debug_name(
            VK_OBJECT_TYPE_FENCE, handle_value(bg_cloud_.fence.get()),
            "Background cloud compute fence");
        bg_cloud_.lighting_ubo.create(
            *context_, sizeof(LightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO, host, "BG cloud lighting uniforms", 0, true);
        bg_cloud_.density_layouts = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
        bg_cloud_.shadow_layouts = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
        bg_cloud_.published_density_slot = 0U;
        bg_cloud_.published_shadow_slot = 0U;
        bg_cloud_.published_tile_origin = {};
        bg_cloud_.published_cache_width = 0.F;
        bg_cloud_.published_cache_y = 0.F;
        bg_cloud_.in_flight = false;
        bg_cloud_.pending_density = false;
        bg_cloud_.pending_shadow = false;
        bg_cloud_.init_wait_frame = 0U;
        bg_cloud_.mode_bound = false;
    }
}
void VulkanRenderer::create_lighting_descriptor_layout() {
    const std::array bindings{
        VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                     VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
                                     nullptr},
        VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
                                     nullptr},
        VkDescriptorSetLayoutBinding{8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
                                     nullptr},
        VkDescriptorSetLayoutBinding{9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        VkDescriptorSetLayoutBinding{12, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{13, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{14, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{15, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{16, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        VkDescriptorSetLayoutBinding{17, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        VkDescriptorSetLayoutBinding{19, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        // Optional project resources form the tail of the bindings and writes.
        VkDescriptorSetLayoutBinding{20, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        VkDescriptorSetLayoutBinding{21, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    const VkDescriptorSetLayoutCreateInfo layout{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
        static_cast<std::uint32_t>(bindings.size()) - (surface_shader_directory_.empty() ? 2U : 0U), bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(), &layout, nullptr,
        lighting_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
                             handle_value(lighting_layout_.get()), "lighting descriptors");
}
void VulkanRenderer::create_lighting_pipelines() {
    const bool has_bg_gi = bg_gi_supported();
    const bool has_bg_cloud = bg_cloud_supported();
    const bool use_bg_gi = bg_gi_enabled();
    bg_gi_.mode_bound = use_bg_gi;
    bg_cloud_.mode_bound = bg_cloud_enabled();
    const unsigned sets = (gi_provisioned_ ? 3U : 2U) + (has_bg_gi ? 1U : 0U) + (has_bg_cloud ? 2U : 0U);
    const std::array sizes{
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2U * sets},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * (surface_data_.empty() ? 6U : 9U)},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets * (surface_data_.empty() ? 6U : 7U)},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4U * sets},
    };
    const VkDescriptorPoolCreateInfo pool{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, sets,
        static_cast<std::uint32_t>(sizes.size()), sizes.data()};
    VK_CHECK(
        vkCreateDescriptorPool(context_->device(), &pool, nullptr,
                               lighting_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_POOL, handle_value(lighting_pool_.get()),
                             "lighting descriptor pool");
    const auto layout = lighting_layout_.get();
    // The lamp shader requires a 2D array even when the scene has no active lights.
    VkImageViewCreateInfo fallback_view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    fallback_view.image = spot_fallback_texture_.image();
    fallback_view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    fallback_view.format = spot_fallback_texture_.format();
    fallback_view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(context_->device(), &fallback_view, nullptr,
                               spot_fallback_view_.put(context_->device(), vkDestroyImageView)));
    const VkDescriptorImageInfo placeholder{spot_fallback_texture_.sampler(), spot_fallback_view_.get(),
                                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    for (auto &frame : frames_) {
        const VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                     nullptr, lighting_pool_.get(), 1, &layout};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocation,
                                          &frame.lighting_descriptor_set));
        context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,
                                 handle_value(frame.lighting_descriptor_set),
                                 "lighting frame descriptors");
        const std::array buffers{
            VkDescriptorBufferInfo{frame.lighting_uniform_buffer.handle(), 0,
                                   sizeof(LightingUniforms)},
            VkDescriptorBufferInfo{voxel_geometry_.handle(), 0, voxel_geometry_.size()},
            VkDescriptorBufferInfo{voxel_triangles_.handle(), 0, voxel_triangles_.size()},
            VkDescriptorBufferInfo{frame.voxel_job_buffer.handle(), 0,
                                   frame.voxel_job_buffer.size()},
            VkDescriptorBufferInfo{frame.voxel_dirty_buffer.handle(), 0,
                                   frame.voxel_dirty_buffer.size()},
            VkDescriptorBufferInfo{frame.local_light_buffer.handle(), 0,
                                   frame.local_light_buffer.size()},
            VkDescriptorBufferInfo{frame.local_light_cluster_buffer.handle(), 0,
                                   frame.local_light_cluster_buffer.size()},
        };
        const std::array images{
            VkDescriptorImageInfo{voxel_radiance_.sampler(), voxel_radiance_.view(),
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, voxel_storage_view_.get(),
                                  VK_IMAGE_LAYOUT_GENERAL},
        };
        std::array<VkWriteDescriptorSet, 19> writes{};
        std::array<VkDescriptorImageInfo, 3> snow_info{};
        if (!surface_data_.empty()) {
            for (std::size_t i = 0; i < snow_info.size(); ++i) {
                const auto& map = snow_maps_.at(i) ? snow_maps_.at(i) : snow_maps_.front();
                snow_info.at(i) = {map.sampler(), map.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            writes[18] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = frame.lighting_descriptor_set, .dstBinding = 21, .descriptorCount = 3,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = snow_info.data()};
        }
        const VkDescriptorBufferInfo surface_info{frame.surface_buffer.handle(), 0, frame.surface_buffer.size()};
        writes[17] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frame.lighting_descriptor_set, .dstBinding = 20, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &surface_info};
        const VkDescriptorImageInfo point_depth{point_shadow_map_.sampler(), point_shadow_map_.view(),
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL};
        writes[16] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frame.lighting_descriptor_set, .dstBinding = 19, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &point_depth};
        const VkDescriptorBufferInfo baked_info{frame.baked_probe_buffer.handle(), 0, frame.baked_probe_buffer.size()};
        writes[15] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frame.lighting_descriptor_set, .dstBinding = 18, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &baked_info};
        const std::array cache_images{
            VkDescriptorImageInfo{cloud_shadow_caches_[0].sampler(), cloud_shadow_caches_[0].view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, cloud_density_caches_[0].view(), VK_IMAGE_LAYOUT_GENERAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, cloud_shadow_caches_[0].view(), VK_IMAGE_LAYOUT_GENERAL},
            VkDescriptorImageInfo{
                use_bg_gi ? bg_gi_.probe_reads[0].sampler() : voxel_probes_.sampler(),
                use_bg_gi ? bg_gi_.probe_reads[0].view() : voxel_probes_.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, voxel_probes_.view(), VK_IMAGE_LAYOUT_GENERAL}};
        frame.bound_gi_probe_slot = 0U;
        frame.bound_cloud_density_slot = 0U;
        frame.bound_cloud_shadow_slot = 0U;
        for (unsigned i = 0; i < cache_images.size(); ++i) {
            const auto& image = cache_images.at(i);
            writes.at(10ULL + i) = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = frame.lighting_descriptor_set, .dstBinding = 13 + i, .descriptorCount = 1,
                .descriptorType = image.sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &image};
        }
        const VkDescriptorImageInfo noise_info{cloud_noise_.sampler(), cloud_noise_.view(),
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[9] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.lighting_descriptor_set,
            .dstBinding = 12U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &noise_info};
        for (unsigned i = 0; i < 9U; ++i) {
            auto &w = writes[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = frame.lighting_descriptor_set;
            w.dstBinding = i;
            w.descriptorCount = 1;
            if (i == 1 || i == 6) {
                w.descriptorType = i == 6 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                          : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &images[i == 1 ? 0 : 1];
            } else {
                w.descriptorType =
                    i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                const unsigned buffer_index =
                    i == 0 ? 0U : i >= 7 ? i - 2U : i - 1U;
                w.pBufferInfo = &buffers[buffer_index];
            }
        }
        vkUpdateDescriptorSets(
            context_->device(), static_cast<std::uint32_t>(writes.size()) - (surface_data_.empty() ? 2U : 0U),
            writes.data(), 0, nullptr);
        // A valid descriptor even in scenes with no downlights. It is never sampled
        // unless a marked light has a real per-flight depth image.
        const VkWriteDescriptorSet fallback{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
            frame.lighting_descriptor_set, 9, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &placeholder};
        vkUpdateDescriptorSets(context_->device(), 1, &fallback, 0, nullptr);
    }
    if (has_bg_gi) {
        const VkDescriptorSetAllocateInfo allocation{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, lighting_pool_.get(), 1, &layout};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocation, &bg_gi_.descriptor_set));
        context_->set_debug_name(
            VK_OBJECT_TYPE_DESCRIPTOR_SET, handle_value(bg_gi_.descriptor_set),
            "BG GI compute descriptors");
        const std::array buffers{
            VkDescriptorBufferInfo{bg_gi_.lighting_ubo.handle(), 0, sizeof(LightingUniforms)},
            VkDescriptorBufferInfo{voxel_geometry_.handle(), 0, voxel_geometry_.size()},
            VkDescriptorBufferInfo{voxel_triangles_.handle(), 0, voxel_triangles_.size()},
            VkDescriptorBufferInfo{bg_gi_.voxel_jobs.handle(), 0, bg_gi_.voxel_jobs.size()},
            VkDescriptorBufferInfo{bg_gi_.voxel_dirty.handle(), 0, bg_gi_.voxel_dirty.size()},
            VkDescriptorBufferInfo{bg_gi_.local_lights.handle(), 0, bg_gi_.local_lights.size()},
            VkDescriptorBufferInfo{frames_[0].local_light_cluster_buffer.handle(), 0,
                                   frames_[0].local_light_cluster_buffer.size()},
        };
        const std::array images{
            VkDescriptorImageInfo{voxel_radiance_.sampler(), voxel_radiance_.view(),
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, voxel_storage_view_.get(), VK_IMAGE_LAYOUT_GENERAL},
        };
        std::array<VkWriteDescriptorSet, 19> writes{};
        std::array<VkDescriptorImageInfo, 3> snow_info{};
        if (!surface_data_.empty()) {
            for (std::size_t i = 0; i < snow_info.size(); ++i) {
                const auto& map = snow_maps_.at(i) ? snow_maps_.at(i) : snow_maps_.front();
                snow_info.at(i) = {map.sampler(), map.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            }
            writes[18] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bg_gi_.descriptor_set, .dstBinding = 21, .descriptorCount = 3,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = snow_info.data()};
        }
        const VkDescriptorBufferInfo surface_info{
            frames_[0].surface_buffer.handle(), 0, frames_[0].surface_buffer.size()};
        writes[17] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = bg_gi_.descriptor_set, .dstBinding = 20, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &surface_info};
        const VkDescriptorImageInfo point_depth{point_shadow_map_.sampler(), point_shadow_map_.view(),
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL};
        writes[16] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = bg_gi_.descriptor_set, .dstBinding = 19, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &point_depth};
        const VkDescriptorBufferInfo baked_info{
            frames_[0].baked_probe_buffer.handle(), 0, frames_[0].baked_probe_buffer.size()};
        writes[15] = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = bg_gi_.descriptor_set, .dstBinding = 18, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &baked_info};
        const std::array cache_images{
            VkDescriptorImageInfo{cloud_shadow_caches_[0].sampler(), cloud_shadow_caches_[0].view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, cloud_density_caches_[0].view(), VK_IMAGE_LAYOUT_GENERAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, cloud_shadow_caches_[0].view(), VK_IMAGE_LAYOUT_GENERAL},
            VkDescriptorImageInfo{bg_gi_.probe_reads[0].sampler(), bg_gi_.probe_reads[0].view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, voxel_probes_.view(), VK_IMAGE_LAYOUT_GENERAL}};
        bg_gi_.bound_cloud_shadow_slot = 0U;
        for (unsigned i = 0; i < cache_images.size(); ++i) {
            const auto& image = cache_images.at(i);
            writes.at(10ULL + i) = VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bg_gi_.descriptor_set, .dstBinding = 13 + i, .descriptorCount = 1,
                .descriptorType = image.sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &image};
        }
        const VkDescriptorImageInfo noise_info{cloud_noise_.sampler(), cloud_noise_.view(),
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[9] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bg_gi_.descriptor_set,
            .dstBinding = 12U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &noise_info};
        for (unsigned i = 0; i < 9U; ++i) {
            auto& w = writes[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = bg_gi_.descriptor_set;
            w.dstBinding = i;
            w.descriptorCount = 1;
            if (i == 1 || i == 6) {
                w.descriptorType = i == 6 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                          : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &images[i == 1 ? 0 : 1];
            } else {
                w.descriptorType =
                    i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                const unsigned buffer_index =
                    i == 0 ? 0U : i >= 7 ? i - 2U : i - 1U;
                w.pBufferInfo = &buffers[buffer_index];
            }
        }
        vkUpdateDescriptorSets(
            context_->device(), static_cast<std::uint32_t>(writes.size()) - (surface_data_.empty() ? 2U : 0U),
            writes.data(), 0, nullptr);
        const VkWriteDescriptorSet fallback{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
            bg_gi_.descriptor_set, 9, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &placeholder};
        vkUpdateDescriptorSets(context_->device(), 1, &fallback, 0, nullptr);
    }
    if (has_bg_cloud) {
        for (std::uint32_t s = 0U; s < 2U; ++s) {
            const VkDescriptorSetAllocateInfo allocation{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, lighting_pool_.get(), 1U, &layout};
            VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocation, &bg_cloud_.descriptor_sets[s]));
            context_->set_debug_name(
                VK_OBJECT_TYPE_DESCRIPTOR_SET, handle_value(bg_cloud_.descriptor_sets[s]),
                s == 0U ? "BG cloud compute descriptors 0" : "BG cloud compute descriptors 1");
            const VkDescriptorBufferInfo ubo_info{bg_cloud_.lighting_ubo.handle(), 0, sizeof(LightingUniforms)};
            const VkDescriptorImageInfo noise_info{cloud_noise_.sampler(), cloud_noise_.view(),
                                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkDescriptorImageInfo density_info{VK_NULL_HANDLE, cloud_density_caches_[s].view(),
                                                     VK_IMAGE_LAYOUT_GENERAL};
            const VkDescriptorImageInfo shadow_info{VK_NULL_HANDLE, cloud_shadow_caches_[s].view(),
                                                    VK_IMAGE_LAYOUT_GENERAL};
            const std::array writes{
                VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bg_cloud_.descriptor_sets[s], .dstBinding = 0U, .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &ubo_info},
                VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bg_cloud_.descriptor_sets[s], .dstBinding = 12U, .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &noise_info},
                VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bg_cloud_.descriptor_sets[s], .dstBinding = 14U, .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &density_info},
                VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bg_cloud_.descriptor_sets[s], .dstBinding = 15U, .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &shadow_info},
            };
            vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                                   writes.data(), 0U, nullptr);
        }
    }
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VoxelPush)};
    const VkPipelineLayoutCreateInfo info{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &layout, 1, &push};
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(), &info, nullptr,
        lighting_compute_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT,
                             handle_value(lighting_compute_layout_.get()), "lighting compute layout");
    if (gi_provisioned_) for (unsigned i = 0; i < 2; ++i) {
        const auto shader =
            load_shader(i == 0 ? "voxel_geometry.comp.spv"
                               : "voxel_light.comp.spv");
        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                          nullptr,
                          0,
                          VK_SHADER_STAGE_COMPUTE_BIT,
                          shader.get(),
                          "main",
                          nullptr};
        pipeline.layout = lighting_compute_layout_.get();
        auto &destination = i == 0 ? voxel_geometry_pipeline_ : voxel_light_pipeline_;
        VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &pipeline,
                                          nullptr,
                                          destination.put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(destination.get()),
                                 i == 0 ? "GI voxelize triangles" : "GI relight voxels");
    }
    const auto make_compute = [&](const char* file, DeviceObject<VkPipeline>& destination, const char* name) {
        const auto shader = load_shader(file);
        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                          nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader.get(), "main", nullptr};
        pipeline.layout = lighting_compute_layout_.get();
        VK_CHECK(vkCreateComputePipelines(
            context_->device(), pipeline_cache_, 1, &pipeline, nullptr,
            destination.put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(destination.get()), name);
    };
    if (gi_provisioned_) {
        make_compute("voxel_mips.comp.spv", voxel_mip_pipeline_, "Reduce GI radiance");
        const VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                nullptr, lighting_pool_.get(), 1, &layout};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &alloc, &voxel_mip_set_));
        const std::array images{
            VkDescriptorImageInfo{voxel_radiance_.sampler(), voxel_storage_view_.get(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, radiance_mips_[0].get(), VK_IMAGE_LAYOUT_GENERAL},
            VkDescriptorImageInfo{VK_NULL_HANDLE, radiance_mips_[1].get(), VK_IMAGE_LAYOUT_GENERAL}};
        constexpr std::array slots{1U, 6U, 17U};
        std::array<VkWriteDescriptorSet, 3> writes{};
        for (unsigned i = 0; i < writes.size(); ++i)
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, voxel_mip_set_, slots[i], 0, 1,
                         i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &images[i]};
        vkUpdateDescriptorSets(context_->device(), 3, writes.data(), 0, nullptr);
    }
    if (authored_scene_enabled_) create_spot_shadows();
    make_compute("cluster_lights.comp.spv", local_light_cluster_pipeline_, "cluster local lights");
    make_compute("cloud_density_bake.comp.spv", cloud_density_bake_, "Bake cloud volume");
    make_compute("cloud_shadow_bake.comp.spv", cloud_shadow_bake_, "Bake cloud shadows");
    if (gi_provisioned_)
        make_compute("voxel_probes.comp.spv", voxel_probe_pipeline_, "Integrate GI hemispheres");
}
void VulkanRenderer::ensure_gi_triangle_capacity(const std::uint64_t required) {
    if (!gi_provisioned_ || required <= voxel_triangle_capacity_) return;
    const auto capacity = gi_cache_capacity(voxel_triangle_capacity_, required,
        context_->properties().limits.maxStorageBufferRange);
    if (capacity == 0)
        fatal("GI geometry exceeds the bounded cache or device storage-buffer range");
    // Only the submission owner calls this, before starting an asset batch or
    // recording the next frame. Retire all readers before replacing descriptors.
    assert(!asset_upload_.recording());
    asset_upload_.wait();
    wait_bg_gi_idle();
    std::array<VkFence, max_frames_in_flight> fences{};
    std::transform(frames_.begin(), frames_.end(), fences.begin(),
                   [](const FrameContext &frame) noexcept { return frame.fence; });
    VK_CHECK(vkWaitForFences(context_->device(), static_cast<std::uint32_t>(fences.size()),
                            fences.data(), VK_TRUE, UINT64_MAX));
    GpuBuffer replacement;
    replacement.create(*context_, sizeof(GiTriangle) * static_cast<VkDeviceSize>(capacity),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "GI triangle cache", 0, true);
    if (voxel_triangle_count_ != 0) {
        // Reuse the asset command pool; no readback or device-wide idle is needed.
        asset_upload_.begin(*context_, UploadBatch::alignment);
        const auto command = asset_upload_.command_buffer();
        memory_barrier(command, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy copy{0, 0,
            sizeof(GiTriangle) * static_cast<VkDeviceSize>(voxel_triangle_count_)};
        vkCmdCopyBuffer(command, voxel_triangles_.handle(), replacement.handle(), 1, &copy);
        memory_barrier(command, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       compute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        asset_upload_.submit();
        asset_upload_.wait();
    }
    const VkDescriptorBufferInfo buffer{replacement.handle(), 0, replacement.size()};
    for (const auto &frame : frames_) {
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frame.lighting_descriptor_set, .dstBinding = 3,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffer};
        vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
    }
    if (bg_gi_.descriptor_set != VK_NULL_HANDLE) {
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = bg_gi_.descriptor_set, .dstBinding = 3,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffer};
        vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
    }
    // The copy and every old descriptor user have completed. Moving retires the
    // old allocation now, while keeping all existing triangle offsets unchanged.
    voxel_triangles_ = std::move(replacement);
    voxel_triangle_capacity_ = capacity;
    std::clog << "GI triangle cache grew to " << capacity << " triangles\n";
}
std::uint32_t VulkanRenderer::append_gi_triangles(std::span<const GiTriangle> triangles) {
    if (!gi_provisioned_ || triangles.empty())
        return 0;
    wait_bg_gi_idle();
    if (triangles.size() > voxel_triangle_capacity_ - voxel_triangle_count_)
        fatal("GI triangle cache capacity was not reserved before asset publication");
    const auto first = voxel_triangle_count_;
    // Shared mesh-local clusters keep large terrain/submesh ranges outside
    // the incoming slabs from spending the per-frame triangle budget.
    const auto end = first + static_cast<std::uint32_t>(triangles.size());
    voxel_cluster_bounds_.resize((end + gi_cluster_triangles - 1) / gi_cluster_triangles);
    for (unsigned cursor = first; cursor < end;) {
        const unsigned cluster = cursor / gi_cluster_triangles;
        const unsigned next = std::min(end, (cluster + 1) * gi_cluster_triangles);
        glm::vec3 low(triangles[cursor - first].a), high = low;
        if (cursor % gi_cluster_triangles != 0) {
            const auto &prior = voxel_cluster_bounds_[cluster];
            low = glm::min(low, prior.center - prior.extent);
            high = glm::max(high, prior.center + prior.extent);
        }
        for (; cursor < next; ++cursor) {
            const auto &tri = triangles[cursor - first];
            low = glm::min(low, glm::min(glm::vec3(tri.a), glm::min(glm::vec3(tri.b), glm::vec3(tri.c))));
            high = glm::max(high, glm::max(glm::vec3(tri.a), glm::max(glm::vec3(tri.b), glm::vec3(tri.c))));
        }
        voxel_cluster_bounds_[cluster] = {0.5F * low + 0.5F * high, 0.5F * high - 0.5F * low};
    }
    if (asset_upload_.recording())
        memory_barrier(asset_upload_.command_buffer(), compute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    upload_to_device_buffer(voxel_triangles_, std::as_bytes(triangles), sizeof(GiTriangle) * first);
    voxel_triangle_count_ += static_cast<std::uint32_t>(triangles.size());
    lighting_statistics_.mesh_bytes = sizeof(GiTriangle) * voxel_triangle_count_;
    return first;
}
std::size_t VulkanRenderer::gi_model_upload_bytes(const PreparedModel &prepared) {
    if (!gi_provisioned_ || !prepared.model)
        return 0;
    std::uint64_t triangles = 0;
    for (const auto &submesh : prepared.model->submeshes) {
        if (submesh.material_index >= prepared.model->materials.size() ||
            !prepared.model->materials[submesh.material_index].grass_wind.deforms_geometry())
            triangles += submesh.index_count / 3 + gi_coarse_indices(*prepared.model, submesh) / 3;
    }
    // Every submesh is staged separately; its alignment gap also consumes the arena.
    const auto bytes = triangles * sizeof(GiTriangle) +
                       prepared.model->submeshes.size() * (UploadBatch::alignment - 1);
    if (prepared.upload_bytes + bytes > 512ULL * 1024 * 1024)
        fatal("GI asset upload exceeds the 512 MiB batch budget");
    ensure_gi_triangle_capacity(static_cast<std::uint64_t>(voxel_triangle_count_) + triangles);
    return static_cast<std::size_t>(bytes);
}
void VulkanRenderer::snapshot_voxel_scene() {
    voxel_scene_.begin_snapshot();
    const auto append = [&](std::uint32_t first, std::uint32_t count, std::uint32_t record,
                            glm::vec3 albedo = glm::vec3(1), float coverage = 1.0F,
                            std::uint32_t coarse_count = 0) {
        if (!count || coverage <= 0.0F)
            return;
        const auto &metadata = scene_metadata_[record];
        const auto &instance = editor_scene_instances_[record];
        const auto transform =
            metadata.id
                ? runtime_transforms_.current(metadata.id)
                : TransformRows{instance.model_row_0, instance.model_row_1, instance.model_row_2};
        voxel_scene_.append({metadata.id, first, count, transform, metadata.local_bounds,
                             glm::vec4(glm::vec3(instance.material.base_color) * albedo *
                                           (1 - instance.material.metallic), coverage), coarse_count});
    };
    for (unsigned i = 0; i < editor_ground_count_; ++i)
        append(gi_plane_first_, 2, i);
    for (unsigned i = 0; i < editor_cube_count_; ++i)
        append(gi_cube_first_, 12, editor_ground_count_ + i);
    for (const auto &draw : editor_model_draws_) {
        if ((draw.coverage & material_coverage_transparent_mask) != 0U) continue;
        const auto &submesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        if (!submesh.gi_count) continue;
        const float cutoff = static_cast<float>(draw.coverage >> 16U) / 65535.0F;
        for (unsigned i = 0; i < draw.instance_count; ++i) {
            const auto record = draw.first_instance + i;
            float coverage = 1.0F;
            if ((draw.coverage & material_coverage_alpha_mask_bit) != 0U) {
                const float alpha = editor_scene_instances_[record].material.base_color.a;
                coverage = alpha > 0.0F ? submesh.gi_alpha.coverage(cutoff / alpha) : (cutoff == 0.0F ? 1.0F : 0.0F);
            }
            append(submesh.gi_first, submesh.gi_count, record, submesh.gi_albedo, coverage,
                   submesh.gi_coarse_count);
        }
    }
    if (editor_terrain_visible_)
        voxel_scene_.append({{},
                             gi_terrain_first_,
                             gi_terrain_count_,
                             {},
                             terrain_bounds_,
                             glm::vec4(0.22F, 0.35F, 0.09F, 1)});
    voxel_scene_.finish_snapshot(voxel_dirty_);
}
void VulkanRenderer::start_voxel_job(unsigned cascade) {
    voxel_job_cascade_ = cascade;
    auto &dirty = voxel_dirty_[cascade];
    // Only one staging job exists, so this finer bank cannot be overwritten
    // between the candidate scan and the final reduction dispatch.
    voxel_job_overlap_ = {};
    if (cascade > 0) {
        const auto &child = voxel_cascades_[cascade - 1];
        voxel_job_overlap_ = voxel_overlap(dirty, child.grid, child.offset);
    }
    voxel_jobs_.clear();
    const auto bounds = voxel_scene_.world_bounds();
    const auto surfaces = voxel_scene_.surfaces();
    for (std::size_t index = 0; index < bounds.size(); ++index)
        if (dirty.resolves(bounds[index]) && dirty.intersects_dirty(bounds[index]) &&
            !voxel_job_overlap_.contains(bounds[index], dirty)) {
            const auto &surface = surfaces[index];
            const bool coarse = cascade != 0 && surface.coarse_count != 0;
            const auto first = coarse ? surface.first + surface.count : surface.first;
            const auto count = coarse ? surface.coarse_count : surface.count;
            voxel_jobs_.push_back({surface.transform, surface.color, {first, count, 0, 0}});
        }
    voxel_job_since_ = voxel_cascades_[cascade].dirty_since;
    voxel_cascades_[cascade].dirty_since = {};
    voxel_job_region_ = dirty;
    voxel_job_mask_ = dirty.take();
    glm::uvec3 low(gi_bricks_axis - 1), high(0);
    for (unsigned i = 0; i < gi_brick_count; ++i) {
        if (!voxel_job_mask_[i]) continue;
        const glm::uvec3 brick(i % gi_bricks_axis, (i / gi_bricks_axis) % gi_bricks_axis,
                               i / (gi_bricks_axis * gi_bricks_axis));
        low = glm::min(low, brick);
        high = glm::max(high, brick);
    }
    const auto pack = [](glm::uvec3 p) { return p.x | (p.y << 7U) | (p.z << 14U); };
    voxel_job_bounds_ = {pack(low * gi_brick_size), pack(high * gi_brick_size + gi_brick_size - 1U)};
    voxel_cascades_[cascade].geometry_elapsed = 0;
    voxel_cascades_[cascade].urgent = false;
    voxel_job_index_ = 0;
    voxel_job_triangle_ = 0;
    voxel_job_start_ = true;
    voxel_job_active_ = true;
}
void VulkanRenderer::update_baked_probe_volume(const SceneDocument& scene) {
    const auto& volume = scene.baked_probe_volume;
    if (!volume && !baked_probe_count_) return;
    const bool changed = baked_probe_scene_ != scene.instance_id() ||
        baked_probe_content_ != scene.content_revision();
    if (changed || (!volume && baked_probe_count_)) {
        baked_probe_scene_ = scene.instance_id();
        baked_probe_content_ = scene.content_revision();
        baked_probe_count_ = 0;
        if (volume && volume->valid()) {
            baked_probe_count_ = static_cast<std::uint32_t>(volume->samples.size());
            std::ranges::copy(volume->samples, baked_probe_samples_.begin());
        }
        ++baked_probe_samples_revision_;
        ++baked_probe_pose_revision_;
    }
    auto& header = baked_probe_header_;
    glm::mat4 world(1.0F);
    bool active = volume && volume->enabled && baked_probe_count_ > 0;
    if (active && volume->anchor) {
        const auto id = scene.find_by_uuid(volume->anchor);
        if (id && runtime_transforms_.contains(id)) {
            const auto rows = runtime_transforms_.current(id);
            world = glm::transpose(glm::mat4(rows.x, rows.y, rows.z, glm::vec4(0,0,0,1)));
        } else if (const auto pose = scene_world_matrix(scene, id)) {
            world = *pose;
        } else {
            active = false;
        }
        active = active && std::abs(glm::determinant(glm::mat3(world))) > 1.0e-8F;
    }
    if (!active) {
        if (header.dimensions.x) ++baked_probe_pose_revision_;
        header.dimensions = {};
        return;
    }
    const auto& dims = volume->dimensions;
    const glm::uvec4 dimensions(dims[0], dims[1], dims[2], 0);
    const glm::mat4 normal_to_local = glm::transpose(world);
    if (!changed && header.normal_to_local == normal_to_local && header.dimensions == dimensions) return;
    ++baked_probe_pose_revision_;
    header.dimensions = dimensions;
    header.normal_to_local = normal_to_local;
    header.world_to_local = glm::inverse(world);
    for (unsigned i = 0; i < 3; ++i) {
        header.minimum[i] = volume->minimum[i];
        header.inverse_extent[i] = 1.0F / (volume->maximum[i] - volume->minimum[i]);
    }
}

void VulkanRenderer::update_rain_shelters(const SceneDocument& scene, glm::vec3 camera) {
    auto& u = lighting_uniforms_;
    rain_sheltered_ = false;
    if ((!(weather_.channels().rain && scene.weather.rain.enabled) &&
         !(weather_.channels().snow && scene.weather.snow.enabled) && !scene.snow_cover.enabled &&
         !snow_active() && weather_.snowfall() == 0 && weather_.rainfall() == 0 && weather_.wetness() == 0) ||
        scene.colliders().owners().empty()) {
        u.rain_motion.w = 0;
        u.rain_velocity.w = 0;
        shelter_refresh_ = 0;
        return;
    }
    shelter_refresh_ -= fsr_frame_time_ms_ * 0.001F;
    const glm::vec3 travel = camera - shelter_origin_;
    if (shelter_refresh_ <= 0 || glm::dot(travel, travel) > 16 || scene.instance_id() != shelter_scene_) {
        shelter_refresh_ = 0.15F;
        shelter_origin_ = camera;
        shelter_scene_ = scene.instance_id();
        std::array<float, 8> distances;
        std::array<float, 8> shelter_widths{};
        distances.fill(std::numeric_limits<float>::max());
        std::size_t count = 0;
        for (auto id : scene.colliders().owners()) {
            const auto& box = scene.collider(id)->get();
            if (!box.enabled || box.is_trigger || box.shape != ColliderShape::box ||
                glm::any(glm::lessThanEqual(box.half_extents, glm::vec3(0)))) continue;
            glm::mat4 world;
            if (runtime_transforms_.contains(id)) {
                const auto rows = runtime_transforms_.current(id);
                world = glm::transpose(glm::mat4(rows.x, rows.y, rows.z, glm::vec4(0,0,0,1)));
            } else {
                const auto transform = scene_world_matrix(scene, id);
                if (!transform) continue;
                world = *transform;
            }
            const auto unit_box = glm::scale(glm::translate(world, box.center_offset), box.half_extents);
            const glm::vec3 extent = glm::abs(glm::vec3(unit_box[0])) + glm::abs(glm::vec3(unit_box[1])) +
                                     glm::abs(glm::vec3(unit_box[2]));
            const glm::vec3 delta = glm::max(glm::abs(camera - glm::vec3(unit_box[3])) - extent, glm::vec3(0));
            const float score = delta.x * delta.x + delta.z * delta.z + 0.001F * delta.y * delta.y;
            if (score > 40 * 40 || std::abs(glm::determinant(glm::mat3(unit_box))) < 1e-8F) continue;
            const auto slot = static_cast<std::size_t>(std::max_element(distances.begin(), distances.end()) - distances.begin());
            if (score >= distances[slot]) continue;
            distances[slot] = score;
            const auto rows = glm::transpose(glm::inverse(unit_box));
            u.rain_shelters[slot] = {rows[0], rows[1], rows[2]};
            // snowTrim feathers each upright slab by at most 0.6 m in
            // world space. Enclose its expanded footprint in an XZ box.
            // A tilted roof needs a projected hull, so assume full shelter.
            if (rows[0].y == 0.F && rows[2].y == 0.F) {
                const auto expanded = [&](int axis) {
                    return glm::abs(glm::vec2(unit_box[axis].x, unit_box[axis].z)) *
                        (1.F + .6F * glm::length(glm::vec3(rows[axis])));
                };
                shelter_widths[slot] = 2.F * glm::length(expanded(0) + expanded(2));
            } else {
                shelter_widths[slot] = 180.F;
            }
            count = std::min(count + 1, distances.size());
        }
        u.rain_motion.w = static_cast<float>(count);
        u.rain_velocity.w = 0;
        for (float width : shelter_widths) u.rain_velocity.w += width;
    }
    for (std::size_t i = 0; i < static_cast<std::size_t>(u.rain_motion.w); ++i) {
        const auto& r = u.rain_shelters[i];
        const glm::vec4 p(camera, 1);
        const glm::vec3 local(glm::dot(r.x, p), glm::dot(r.y, p), glm::dot(r.z, p));
        glm::vec3 dir(r.x.y, r.y.y, r.z.y);
        for (int axis = 0; axis < 3; ++axis)
            if (std::abs(dir[axis]) < 1e-7F) dir[axis] = 1e-7F;
        const glm::vec3 a = (-1.0F - local) / dir, b = (1.0F - local) / dir;
        const auto near = glm::min(a,b), far = glm::max(a,b);
        if (std::min({far.x, far.y, far.z}) > std::max({near.x, near.y, near.z, 0.04F})) {
            rain_sheltered_ = true;
            break;
        }
    }
}

void VulkanRenderer::prepare_lighting(FrameContext &frame, const glm::mat4 &view, VkExtent2D extent,
                                      SpotShadowSelector spot_selector) {
    // The frame fence has retired all reads of this copy. A new snapshot
    // reaches each in-flight slot independently, even when the clock stops.
    if (!surface_data_.empty() && frame.surface_revision != surface_revision_) {
        const auto bytes = std::span<const std::byte>{surface_data_};
        frame.surface_buffer.write(frame.surface_tail_revision != surface_tail_revision_ ?
                                   bytes : bytes.first(surface_header_size_));
        frame.surface_tail_revision = surface_tail_revision_;
        frame.surface_revision = surface_revision_;
    }
    if (frame.baked_probe_pose_revision != baked_probe_pose_revision_) {
        frame.baked_probe_buffer.write(std::as_bytes(std::span{&baked_probe_header_, 1U}));
        frame.baked_probe_pose_revision = baked_probe_pose_revision_;
    }
    if (frame.baked_probe_samples_revision != baked_probe_samples_revision_) {
        if (baked_probe_count_)
            frame.baked_probe_buffer.write(std::as_bytes(std::span{baked_probe_samples_}.first(baked_probe_count_)),
                                           sizeof(BakedProbeHeader));
        frame.baked_probe_samples_revision = baked_probe_samples_revision_;
    }
    auto &u = lighting_uniforms_;
    lighting_statistics_.ready_cascades = 0;
    lighting_statistics_.pending_bricks = 0;
    lighting_statistics_.processed_triangles = 0;
    lighting_statistics_.oldest_geometry_ms = 0;
    const double dt = std::max(0.0, static_cast<double>(fsr_frame_time_ms_) * 0.001);
    const auto& clouds = weather_.clouds();
    const auto& storm = weather_.storm();
    const float heading = glm::radians(clouds.wind_direction);
    const float drift = std::min(16.0F, clouds.wind_speed * 0.32F);
    u.rain = {rain_active() ? weather_.rainfall() : 0.0F,
              fog_supported_ && mode_ != RunMode::instancing ? weather_.wetness() : 0.0F,
              weather_.rain().splashes, static_cast<float>(weather_.rain_clock())};
    u.rain_motion = {static_cast<float>(weather_.rain_x()), static_cast<float>(weather_.rain_fall()),
                     static_cast<float>(weather_.rain_z()), u.rain_motion.w};
    u.rain_velocity = {std::cos(heading)*drift, -weather_.rain().fall_speed,
                       std::sin(heading)*drift, u.rain_velocity.w};
    const auto& snow_offset = weather_.snow_offset();
    u.snow_motion = glm::vec4(static_cast<float>(snow_offset[0]), static_cast<float>(snow_offset[1]),
                             static_cast<float>(snow_offset[2]), static_cast<float>(weather_.snow_phase()));
    const auto& snow = weather_.snow();
    u.snowfall = {displayed_weather_.snowfall, displayed_weather_.blizzard, std::cos(heading), std::sin(heading)};
    u.snow_flakes = {snow.flake_size_percent * .01F, snow.size_spread_percent * .01F,
                     snow.turbulence_percent * .01F, 0.F};
    const float wet = storm.rain_buildup;
    const float base = clouds.base_height - 0.24F * clouds.thickness * wet;
    const float thickness = clouds.thickness * (1.0F + 0.85F * wet);
    u.cloud_layer = {base, thickness, clouds_active() ? std::lerp(clouds.coverage, 1.0F, 0.82F * wet) : 0.0F,
                     clouds.density * (1.0F + 0.80F * wet)};
    const float margin = clouds.variation_chance > 0 ? thickness * clouds.variation_amount : 0.0F;
    u.cloud_variation = {clouds.variation_chance, clouds.variation_amount, base - margin, base + thickness + margin};
    const glm::mat3 rotation = glm::transpose(glm::mat3(view));
    const glm::vec3 eye = -(rotation * glm::vec3(view[3]));
    if (!weather_.paused() && clouds_active() && thunderstorm_.requested(storm)) {
        if (!lighting_paused_) {
            thunderstorm_.advance(dt, storm, eye, -rotation[2], base, thickness);
        }
    } else if (thunderstorm_.running()) {
        thunderstorm_.stop();
    }
    const float glow_radius = 330.0F + thickness * 0.82F;
    // cloudDeckIntegral: triangular area 0.30 * 1.50, extinction 12*density.
    // Use a coarser irradiance image only for a continuous, distant, opaque
    // deck. Keep the same scattering model when entering or leaving it.
    const float deck_depth = 5.4F * u.cloud_layer.w * glm::smoothstep(.92F, 1.F, u.cloud_layer.z);
    const bool overcast = deck_depth > 10.F && u.cloud_layer.z >= .97F &&
        clouds.gradient_strength == 0.F && margin == 0.F && base - eye.y > 800.F &&
        !thunderstorm_.running();
    u.cloud_storm = {wet, 1.0F / (glow_radius * glow_radius),
        clouds.gradient_strength > 0.0F ? clouds.gradient_blend : 0.0F, overcast ? 1.F : 0.F};
    u.cloud_flash = glm::vec4(thunderstorm_.center(), thunderstorm_.light());
    u.cloud_wind_shadow = glm::vec4(static_cast<float>(weather_.offset_x()),
        static_cast<float>(weather_.offset_z()), clouds.shadow_strength,
        clouds.enabled && fog_supported_ && mode_ != RunMode::instancing ? 1.0F : 0.0F);
    if (u.cloud_layer.z > 0.0F) {
        u.cloud_gradient = {};
        if (clouds.gradient_strength > 0.0F) {
            const double angle = glm::radians(static_cast<double>(clouds.gradient_heading));
            const double nx = std::cos(angle), nz = std::sin(angle);
            const double offset = clouds.gradient_offset + nx * weather_.wrapped_travel_x() +
                nz * weather_.wrapped_travel_z();
            u.cloud_gradient = {static_cast<float>(nx / clouds.gradient_width),
                static_cast<float>(nz / clouds.gradient_width), static_cast<float>(offset / clouds.gradient_width),
                clouds.gradient_strength};
        }
        const glm::vec2 wind{u.cloud_wind_shadow.x, u.cloud_wind_shadow.y};
        const float width = glm::mix(6400.0F, 25600.0F, glm::smoothstep(550.0F, 3800.0F, thickness));
        // Snap in advected space by an integer number of texels in both caches.
        // A wind change therefore translates the existing samples continuously.
        const float grid = width / 8.0F;
        cloud_tile_origin_ = glm::round((glm::vec2(eye.x, eye.z) - wind) / grid) * grid;
        u.cloud_cache = {cloud_tile_origin_ + wind, width, std::round(eye.y / 16.0F) * 16.0F};
    }
    const double hour = wrap_day_hour(lighting_settings_.hour);
    const auto daylight = lighting_settings_.dynamic ? evaluate_sun(hour, solar_orbit_, u, eye) : SunState{};
    const bool night = lighting_settings_.dynamic ? daylight.direction_intensity.y < 0 : hour < 6.0 || hour >= 18.0;
    bool spot_changed = false;
    if (frame.spot_shadow) {
        auto& shadows = *frame.spot_shadow;
        auto& requests = spot_shadow_->requests;
        requests.selected.count = 0;
        const auto size = lighting_settings_.shadow_resolution;
        const auto format = spot_shadow_->depth_format;
        if (has_shadow_spots_ && format != VK_FORMAT_UNDEFINED &&
            local_light_backend_actual() != LocalLightBackend::off && mode_ != RunMode::instancing) {
            const auto& limits = context_->properties().limits;
            const auto bytes = VkDeviceSize(size) * size * (format == VK_FORMAT_D16_UNORM ? 2U : 4U);
            const auto layers = std::min<VkDeviceSize>({limits.maxImageArrayLayers,
                spot_shadow_->max_allocation / bytes});
            requests.collect(spot_selector, std::span(local_lights_).first(local_lights_.size() - runtime_light_count_),
                             eye, -rotation[2], night, static_cast<unsigned>(layers));
        }
        requests.retain_layers(spot_shadow_->active_spots);
        spot_changed = !shadows.spots.same_layers(requests.selected);
        spot_shadow_->active_spots.assign(requests.selected);
        shadows.spots.assign(requests.selected);
        if (shadows.spots.count) {
            spot_shadow_->prepare_static_depth(*context_, size, shadows.spots.count, format);
            shadows.prepare_depth(*context_, frame.lighting_descriptor_set, size, format);
        }
    }
    const bool local_lights_changed = spot_changed ||
        frame.local_light_revision != local_light_revision_ ||
        frame.local_lights_night != night;
    if (local_lights_changed) {
        if (!local_lights_.empty()) {
            local_lights_upload_.assign(local_lights_.begin(), local_lights_.end());
            for (auto &light : local_lights_upload_) {
                if (!night && light.spot_scale_offset.z > 0.5F) light.color_intensity.w = 0.0F;
                if (light.spot_scale_offset.w == -2.F) {
                    light.spot_scale_offset.w = 0.F;
                    light.spot_scale_offset.z = 2.F; // Keep the same scattering profile with or without a shadow.
                }
            }
            if (frame.spot_shadow) {
                const auto& spots = frame.spot_shadow->spots;
                for (unsigned layer = 0; layer < spots.count; ++layer) {
                    const auto& light = spots.lights[layer];
                    auto& params = local_lights_upload_[light.index].spot_scale_offset;
                    params.z = 2.F + static_cast<float>(layer); // Preserve the downlight profile (z >= 2).
                    params.w = -1.F - light.slope;
                }
            }
            frame.local_light_buffer.write(
                std::as_bytes(std::span{local_lights_upload_}));
        }
        frame.local_light_revision = local_light_revision_;
        frame.local_lights_night = night;
    }
    const LocalLightBackend local_backend = local_light_backend_actual();
    const std::uint32_t active_local_lights = local_backend == LocalLightBackend::off
        ? 0U
        : static_cast<std::uint32_t>(local_lights_.size());
    u.local_light_counts = glm::uvec4(
        active_local_lights,
        local_backend == LocalLightBackend::clustered ? 2U
            : local_backend == LocalLightBackend::forward ? 1U : 0U,
        active_local_lights ? runtime_light_count_ : 0U,
        std::bit_cast<std::uint32_t>(runtime_emission_));
    const std::uint32_t viewport_width = std::max(extent.width, 1U);
    const std::uint32_t viewport_height = std::max(extent.height, 1U);
    const float aspect =
        static_cast<float>(viewport_width) / static_cast<float>(viewport_height);
    glm::mat4 projection = camera_projection(
        aspect, camera_near, camera_far, vertical_fov_degrees_);
    projection[1][1] *= -1.0F;
    if (local_backend == LocalLightBackend::clustered &&
        (local_lights_changed || u.camera_view != view)) {
        // Distribute depth slices across the lights' influence volumes in this view.
        const auto depths = clustered_light_depth_range(local_lights_, view);
        u.cluster_projection.z = depths.x;
        u.cluster_projection.w = depths.y;
        const float interval = std::log2(depths.y / depths.x) / static_cast<float>(local_light_cluster_z);
        u.cluster_log = {1.F / interval, -std::log2(depths.x) / interval, interval, 0.F};
    }
    u.camera_view = view;
    u.cluster_projection.x = projection[0][0];
    u.cluster_projection.y = projection[1][1];
    u.cluster_viewport = glm::vec4(
        static_cast<float>(viewport_width), static_cast<float>(viewport_height),
        1.0F / static_cast<float>(viewport_width),
        1.0F / static_cast<float>(viewport_height));
    u.cluster_dimensions = glm::uvec4(
        local_light_cluster_x, local_light_cluster_y, local_light_cluster_z,
        local_light_cluster_capacity);
    if (!lighting_settings_.dynamic) {
        if (bg_gi_enabled()) {
            wait_bg_gi_idle();
            bg_gi_.published_grids = {};
            bg_gi_.published_ready_cascades = 0U;
        }
        if (directional_shadows_occluded_by_clouds_) {
            directional_shadows_occluded_by_clouds_ = false;
            shadow_dirty_ = true;
            static_shadow_valid_ = static_shadow_seen_ = static_shadow_clean_live_mask_ = 0;
        }
        voxel_light_due_ = false;
        voxel_job_finishes_ = false;
        const glm::vec3 sun = glm::normalize(glm::vec3(sun_direction_x, sun_direction_y, sun_direction_z));
        u.moon = evaluate_moon(weather_.moon(), sun);
        u.stars = {};
        const bool weather_lighting = u.cloud_wind_shadow.w > 0 || u.rain.x > 0 || u.rain.y > 0 ||
                                      snow_active() || u.moon.direction_radius.w > 0;
        // Fog reads these values on the CPU even when no weather pass needs
        // a new copy of the static lighting buffer.
        if (weather_lighting || fog_active()) {
            u.sun_direction_intensity = glm::vec4(sun, 1.0F);
            if (authored_scene_enabled_ && !editor_sun_visible_) u.sun_direction_intensity.w = 0;
            u.sun_color = glm::vec4(1.0F, 0.91F, 0.74F, 1.0F);
            u.sky_horizon = glm::vec4(0.52F, 0.67F, 0.82F, 1.0F);
            u.sky_zenith = glm::vec4(0.12F, 0.32F, 0.72F, lighting_settings_.sky_intensity);
        }
        if (weather_lighting || frame.lighting_needs_static_reset || local_lights_changed ||
            local_backend == LocalLightBackend::clustered) {
            lighting_uniforms_.options = {};
            frame.lighting_uniform_buffer.write(
                std::as_bytes(std::span{&lighting_uniforms_, std::size_t{1}}));
            frame.lighting_needs_static_reset = weather_lighting;
        }
        return;
    }
    frame.lighting_needs_static_reset = true;
    const auto& sun = daylight;
    u.moon = evaluate_moon(weather_.moon(), glm::vec3(sun.direction_intensity), solar_orbit_);
    u.stars = evaluate_star_sky(glm::vec3(sun.direction_intensity), u.moon, std::max(u.rain.x, u.snowfall.x), solar_orbit_);
    u.sun_direction_intensity = sun.direction_intensity;
    const auto& key = lighting_settings_.sun_tint;
    const auto& sky = lighting_settings_.sky_tint;
    const glm::vec4 sky_tint{sky[0], sky[1], sky[2], 1.0F};
    u.sun_color = sun.color * glm::vec4(key[0], key[1], key[2], 1.0F);
    u.sky_zenith = sun.sky_zenith * sky_tint;
    u.sky_horizon = sun.sky_horizon * sky_tint;
    u.sky_zenith.w = lighting_settings_.sky_intensity;
    // Evaluate the indirect contribution before scaling the visible sky.
    const auto levels = weather_.target_.stars;
    if (weather_.starlight() && levels.fill != 0U)
        u.sky_zenith.w *= std::lerp(1.F, starlight_gain(sun, u.stars, u.cloud_layer), levels.fill * .01F);
    u.stars.center_stars.w *= levels.brightness * .01F;
    u.stars.longitude90_band.w *= levels.milky_way * .01F;
    if (authored_scene_enabled_ && !editor_sun_visible_)
        u.sun_direction_intensity.w = 0;
    const float moonlight = u.moon.night_weight();
    if (moonlight > 0) {
        // Reuse the directional path for clouds, water, surfaces and GI at night.
        u.sun_direction_intensity = glm::vec4(glm::vec3(u.moon.direction_radius), 0.045F * moonlight);
        u.sun_color = glm::vec4(glm::vec3(u.moon.radiance_sun_height), 1.0F);
    }
    const bool was_occluded = directional_shadows_occluded_by_clouds_;
    const float shadow_reach = u.shadow_splits.w;
    directional_shadows_occluded_by_clouds_ =
        u.sun_direction_intensity.w > 0.0F &&
        u.cloud_wind_shadow.z >= 1.0F &&
        cloud_deck_blocks_range(u, eye.y - shadow_reach, eye.y + shadow_reach);
    if (was_occluded && !directional_shadows_occluded_by_clouds_) {
        shadow_dirty_ = true;
        static_shadow_valid_ = static_shadow_seen_ = static_shadow_clean_live_mask_ = 0;
    }
    const double shadow_hour = std::floor(lighting_settings_.hour * 3600.0) / 3600.0;
    const float shadow_phase = moonlight > 0 ? weather_.moon().phase : -1.0F;
    if (mode_ != RunMode::instancing &&
        (!lighting_shadow_initialized_ || lighting_shadow_view_ != view ||
         lighting_shadow_hour_ != shadow_hour || lighting_shadow_moon_phase_ != shadow_phase ||
         lighting_shadow_aspect_ != aspect ||
         lighting_shadow_fov_ != vertical_fov_degrees_)) {
        // Both shadow casters follow the same one-second clock. A phase edit
        // must also move the cascades while the clock is stopped.
        glm::vec3 direction(evaluate_sun(shadow_hour, solar_orbit_).direction_intensity);
        if (moonlight > 0)
            direction = glm::vec3(evaluate_moon(weather_.moon(), direction, solar_orbit_).direction_radius);
        const auto tile_resolution = shadow_map_.width() / 2;
        auto matrices = shadow_cascades(view, aspect, direction, tile_resolution, vertical_fov_degrees_);
#if NANE_EDITOR_ENABLED
        // CPU visibility can choose camera-dependent caster LODs.
        if (stabilize_shadow_cascades_ && lighting_shadow_initialized_ &&
            lighting_shadow_hour_ == shadow_hour && lighting_shadow_moon_phase_ == shadow_phase &&
            lighting_shadow_aspect_ == aspect && lighting_shadow_fov_ == vertical_fov_degrees_ &&
            shadow_gpu_visibility_active()) {
            retain_covered_shadow_cascades(matrices, u.shadow_matrices, view, aspect,
                                           vertical_fov_degrees_, tile_resolution);
        }
#endif
        if (!lighting_shadow_initialized_ || matrices != u.shadow_matrices) {
            for (unsigned i = 0; i < matrices.size(); ++i) {
                if (!lighting_settings_.cascade_cache || !lighting_shadow_initialized_ ||
                    matrices[i] != u.shadow_matrices[i])
                    shadow_matrix_dirty_mask_ |= 1U << i;
                const auto &matrix = matrices[i];
                // Convert a world-space shadow texel to depth once per matrix
                // update, instead of multiplying two uniform arrays per fragment.
                u.shadow_texel_depth[static_cast<int>(i)] =
                    2.0F * glm::length(glm::vec3(matrix[0][2], matrix[1][2], matrix[2][2])) /
                    (static_cast<float>(tile_resolution) *
                     glm::length(glm::vec3(matrix[0][0], matrix[1][0], matrix[2][0])));
            }
            u.shadow_matrices = matrices;
        }
        lighting_shadow_initialized_ = true;
        lighting_shadow_view_ = view;
        lighting_shadow_hour_ = shadow_hour;
        lighting_shadow_moon_phase_ = shadow_phase;
        lighting_shadow_aspect_ = aspect;
        lighting_shadow_fov_ = vertical_fov_degrees_;
    }
    voxel_job_finishes_ = false;
    voxel_light_due_ = false;
    if (gi_provisioned_ && lighting_settings_.voxel_gi && authored_scene_enabled_ &&
        mode_ != RunMode::instancing) {
        sync_frame_gi_probe_descriptor(frame);
        prepare_voxel_cascades(frame, glm::vec3(glm::inverse(view)[3]), dt);
    }
    u.options = glm::vec4(1, lighting_statistics_.ready_cascades ? 1 : 0, lighting_settings_.gi_strength, 1);
    const glm::vec2 target_tile_origin = cloud_tile_origin_;
    const LightingUniforms target_cloud_u = u;
    if (bg_cloud_enabled() && cloud_cache_layout_ready_ &&
        bg_cloud_.published_cache_width > 0.F && u.cloud_layer.z > 0.F) {
        const glm::vec2 wind{u.cloud_wind_shadow.x, u.cloud_wind_shadow.y};
        u.cloud_cache = {bg_cloud_.published_tile_origin + wind,
                         bg_cloud_.published_cache_width, bg_cloud_.published_cache_y};
    }
    frame.lighting_uniform_buffer.write(std::as_bytes(std::span{&u, std::size_t{1}}));
    if (bg_cloud_enabled()) dispatch_bg_cloud_if_ready(target_cloud_u, target_tile_origin);
    if (bg_gi_enabled()) dispatch_bg_gi_if_ready(frame);
}

void VulkanRenderer::prepare_voxel_batch(FrameContext &frame) {
    voxel_batch_.clear();
    voxel_batch_triangles_ = 0;
    auto budget = lighting_settings_.triangle_budget;
    unsigned last_surface = std::numeric_limits<unsigned>::max();
    unsigned cluster_checks = 0;
    while (voxel_job_index_ < voxel_jobs_.size() && budget && cluster_checks < 4096 &&
           voxel_batch_.size() < max_scene_nodes + 2ULL) {
        auto job = voxel_jobs_[voxel_job_index_];
        const auto total = job.range.y;
        job.range.x += voxel_job_triangle_;
        unsigned count = total - voxel_job_triangle_;
        bool affected = true;
        if (total >= 2 * gi_cluster_triangles) {
            ++cluster_checks;
            count = std::min(count, gi_cluster_triangles - job.range.x % gi_cluster_triangles);
            const auto &local = voxel_cluster_bounds_[job.range.x / gi_cluster_triangles];
            const auto &t = job.transform;
            const auto bounds = transform_bounds(local, t.x, t.y, t.z);
            affected = voxel_job_region_.intersects_dirty(bounds) &&
                       !voxel_job_overlap_.contains(bounds, voxel_job_region_);
        }
        if (affected) {
            count = std::min(budget, count);
            if (last_surface == voxel_job_index_ &&
                voxel_batch_.back().range.x + voxel_batch_.back().range.y == job.range.x) {
                voxel_batch_.back().range.y += count;
            } else {
                job.range.y = count;
                job.range.z = voxel_batch_triangles_;
                voxel_batch_.push_back(job);
                last_surface = voxel_job_index_;
            }
            voxel_batch_triangles_ += count;
            budget -= count;
        }
        voxel_job_triangle_ += count;
        if (voxel_job_triangle_ == total) {
            ++voxel_job_index_;
            voxel_job_triangle_ = 0;
        }
    }
    voxel_job_finishes_ = voxel_job_index_ == voxel_jobs_.size();
    GpuBuffer& job_buf = bg_gi_enabled() ? bg_gi_.voxel_jobs : frame.voxel_job_buffer;
    GpuBuffer& dirty_buf = bg_gi_enabled() ? bg_gi_.voxel_dirty : frame.voxel_dirty_buffer;
    if (!voxel_batch_.empty())
        job_buf.write(std::as_bytes(std::span{voxel_batch_}));
    dirty_buf.write(std::as_bytes(std::span{voxel_job_mask_}));
}

void VulkanRenderer::prepare_voxel_cascades(FrameContext &frame, glm::vec3 camera, double dt) {
    auto &u = lighting_uniforms_;
    const float base_cell = lighting_settings_.gi_extent / gi_resolution;
    const bool reset = !gi_scene_revision_ || voxel_dirty_[0].cell() != base_cell;
    const bool structural_change = gi_scene_revision_ != editor_scene_revision_;
    if (structural_change) {
        snapshot_voxel_scene();
        gi_scene_revision_ = editor_scene_revision_;
    }
    const bool bg_active = bg_gi_enabled();
    if (reset) {
        if (bg_active) {
            wait_bg_gi_idle();
            bg_gi_.published_grids = {};
            bg_gi_.published_ready_cascades = 0U;
            bg_gi_.probe_dirty_cascades = {0U, 0U};
        }
        voxel_job_active_ = false;
        voxel_next_geometry_ = voxel_next_light_ = 0;
        voxel_cascades_ = {};
        voxel_job_since_ = {};
    }
    const glm::vec3 focus = voxel_scene_.grid_center(camera, base_cell);
    const float distance = gi_effective_distance(lighting_settings_);
    const unsigned levels = gi_cascades_for_distance(lighting_settings_.gi_extent,
        std::min(distance, voxel_scene_.coverage_radius(focus)));
    u.gi_focus = glm::vec4(focus, static_cast<float>(levels));
    u.volume_parameters = glm::vec4(camera, distance);
    if (voxel_job_active_ && voxel_job_cascade_ >= levels) voxel_job_active_ = false;
    for (unsigned i = levels; i < gi_cascade_count; ++i) {
        voxel_cascades_[i] = {};
        u.gi_grids[i] = {};
        if (bg_active) {
            bg_gi_.published_grids[i] = {};
            if (bg_gi_.has_pending_publish) bg_gi_.pending_grids[i] = {};
        }
    }
    const double interval = 1.0 / lighting_settings_.gi_update_hz;
    const auto now = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < levels; ++i) {
        auto &cascade = voxel_cascades_[i];
        auto &dirty = voxel_dirty_[i];
        const float cell = base_cell * static_cast<float>(1U << i);
        const float brick = gi_brick_size * cell;
        const float radius = gi_geometry_resolution * 0.5F * cell;
        const auto snapped = glm::floor(focus / brick + 0.5F) * brick;
        const auto center = dirty.origin() + radius;
        const bool building = voxel_job_active_ && voxel_job_cascade_ == i;
        const bool disjoint = glm::any(glm::greaterThanEqual(glm::abs(snapped - center), glm::vec3(2 * radius)));
        if (!cascade.initialized || disjoint) {
            if (building) voxel_job_active_ = false;
            dirty.reset(snapped - radius, cell);
            cascade = {};
            cascade.initialized = true;
            cascade.urgent = true;
            if (bg_active) {
                bg_gi_.published_grids[i] = {};
                if (bg_gi_.has_pending_publish) bg_gi_.pending_grids[i] = {};
            }
        } else if (!building) {
            // A one-cell dead band prevents oscillation across a brick seam.
            const auto target = glm::mix(center, snapped,
                glm::greaterThan(glm::abs(focus - center), glm::vec3(5 * cell)));
            if (target != center) {
                dirty.scroll(target - radius);
                cascade.urgent = true;
            }
        }
        cascade.urgent |= structural_change && dirty.count() != 0;
        cascade.geometry_elapsed += dt;
        cascade.light_elapsed += dt;
        if (dirty.count() && cascade.dirty_since == std::chrono::steady_clock::time_point{})
            cascade.dirty_since = now;
    }

    const bool bg_busy = bg_active && bg_gi_.in_flight;
    const std::uint32_t write_slot = bg_active ? (1U - bg_gi_.published_slot) : 0U;
    const bool can_publish_probes = !bg_active || (
        frames_[0].bound_gi_probe_slot != write_slot &&
        frames_[1].bound_gi_probe_slot != write_slot &&
        cloud_cache_layout_ready_ &&
        bg_gi_.probe_read_layouts[write_slot] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
        completed_graphics_serial_ >= bg_gi_.cloud_shadow_wait_frame &&
        completed_graphics_serial_ >= bg_gi_.probe_init_wait_frame);

    // One staging bank and one triangle budget for the whole frame. Rotate the
    // starting level so a moving scene cannot monopolize the queue.
    if (!bg_busy && !voxel_job_active_) {
        for (unsigned n = 0; n < levels; ++n) {
            const unsigned i = (voxel_next_geometry_ + n) % levels;
            const auto &cascade = voxel_cascades_[i];
            if (voxel_dirty_[i].count() && (cascade.urgent || cascade.geometry_elapsed >= interval)) {
                start_voxel_job(i);
                voxel_next_geometry_ = (i + 1) % levels;
                break;
            }
        }
    }
    if (!bg_busy && voxel_job_active_) prepare_voxel_batch(frame);

    const bool sun_changed =
        gi_last_sun_.w != u.sun_direction_intensity.w ||
        (u.sun_direction_intensity.w > 0 &&
         (gi_last_sun_ != u.sun_direction_intensity || gi_last_sun_color_ != u.sun_color));
    const bool sky_changed = gi_last_sky_zenith_ != u.sky_zenith ||
                             gi_last_sky_horizon_ != u.sky_horizon;
    // The direct shadow lookup still tracks continuous advection. Only
    // relight indirect radiance after accumulated motion of a fraction of
    // one cloud-shadow texel. Shape and strength edits remain immediate.
    const auto travel = glm::vec2(gi_last_cloud_wind_ - u.cloud_wind_shadow);
    const float threshold = u.cloud_cache.z / cloud_shadow_size *
        glm::mix(0.25F, 0.03125F, glm::clamp(u.cloud_wind_shadow.z, 0.F, 1.F));
    float gi_min_y = std::numeric_limits<float>::infinity();
    float gi_max_y = -std::numeric_limits<float>::infinity();
    for (unsigned i = 0; i < levels; ++i) {
        const auto &grid = voxel_cascades_[i].grid;
        if (grid.w <= 0.0F) continue;
        gi_min_y = std::min(gi_min_y, grid.y - 16.0F * grid.w);
        gi_max_y = std::max(gi_max_y, grid.y + static_cast<float>(gi_radiance_resolution - 16U) * grid.w);
    }
    const bool gi_cloud_black = gi_min_y <= gi_max_y && cloud_deck_blocks_range(u, gi_min_y, gi_max_y);
    const bool advected = !gi_cloud_black && u.cloud_wind_shadow.z > 0 && u.cloud_wind_shadow.w > 0 &&
        u.sun_direction_intensity.y > 0 && glm::dot(travel, travel) > threshold * threshold;
    const bool clouds_changed = gi_last_cloud_layer_ != u.cloud_layer ||
        (u.cloud_layer.z > 0.0F && (advected || gi_last_cloud_wind_.z != u.cloud_wind_shadow.z ||
                                   gi_last_cloud_wind_.w != u.cloud_wind_shadow.w ||
                                   gi_last_cloud_gradient_ != u.cloud_gradient ||
                                   gi_last_gradient_blend_ != u.cloud_storm.z ||
                                   gi_last_cloud_variation_ != u.cloud_variation));
    // Direct-only lamps and shadow slot edits still update the per-frame
    // light list, but cannot change the incident flux in voxel_light.comp.
    if (gi_local_dirty_ || gi_local_night_ != frame.local_lights_night || structural_change) {
        gi_local_dirty_ = false;
        gi_local_night_ = frame.local_lights_night;
        for (auto &cascade : voxel_cascades_) cascade.relight = true;
    }
    if (sun_changed || sky_changed || clouds_changed) {
        for (auto &cascade : voxel_cascades_) cascade.relight = true;
        gi_last_cloud_layer_ = u.cloud_layer;
        gi_last_cloud_wind_ = u.cloud_wind_shadow;
        gi_last_cloud_variation_ = u.cloud_variation;
        gi_last_cloud_gradient_ = u.cloud_gradient;
        gi_last_gradient_blend_ = u.cloud_storm.z;
        gi_last_sun_ = u.sun_direction_intensity;
        gi_last_sun_color_ = u.sun_color;
        gi_last_sky_zenith_ = u.sky_zenith;
        gi_last_sky_horizon_ = u.sky_horizon;
    }

    // Relight a committed scroll before exposing its new coordinates. Other
    // levels continue sampling their last complete geometry and probes.
    if (!bg_busy && voxel_job_finishes_) {
        voxel_light_cascade_ = voxel_job_cascade_;
        auto &cascade = voxel_cascades_[voxel_job_cascade_];
        const auto &dirty = voxel_dirty_[voxel_job_cascade_];
        constexpr float inset = (gi_geometry_resolution - gi_resolution) * 0.5F;
        cascade.grid = glm::vec4(dirty.origin() + inset * dirty.cell(), dirty.cell());
        cascade.offset = dirty.storage_offset();
        // A parent can have reused the previous snapshot while edits were still
        // queued here. Carry those changed rows up even when the scene stops.
        const unsigned parent = voxel_job_cascade_ + 1;
        if (parent < levels && voxel_cascades_[parent].grid.w > 0)
            voxel_job_region_.propagate_to(voxel_dirty_[parent]);
        if (can_publish_probes) {
            voxel_light_due_ = true;
        } else {
            cascade.relight = true;
            cascade.urgent_relight = true;
            voxel_light_due_ = false;
        }
    } else if (!bg_busy && can_publish_probes) {
        for (unsigned n = 0; n < levels; ++n) {
            const unsigned i = (voxel_next_light_ + n) % levels;
            const auto &cascade = voxel_cascades_[i];
            if (cascade.grid.w > 0 && cascade.urgent_relight) {
                voxel_light_cascade_ = i;
                voxel_light_due_ = true;
                break;
            }
        }
        if (!voxel_light_due_) {
            for (unsigned n = 0; n < levels; ++n) {
                const unsigned i = (voxel_next_light_ + n) % levels;
                const auto &cascade = voxel_cascades_[i];
                if (cascade.grid.w > 0 && cascade.relight && cascade.light_elapsed >= std::ldexp(interval, static_cast<int>(i))) {
                    voxel_light_cascade_ = i;
                    voxel_light_due_ = true;
                    break;
                }
            }
        }
    }
    if (voxel_light_due_) {
        auto &cascade = voxel_cascades_[voxel_light_cascade_];
        u.volume_origin_cell = cascade.grid;
        cascade.relight = false;
        cascade.urgent_relight = false;
        cascade.light_elapsed = 0;
        voxel_next_light_ = (voxel_light_cascade_ + 1) % levels;
    }

    auto &stats = lighting_statistics_;
    auto oldest = now;
    std::uint32_t live_ready = 0U;
    std::uint32_t bg_ready = 0U;
    for (unsigned i = 0; i < levels; ++i) {
        if (bg_active) {
            u.gi_grids[i] = bg_gi_.published_grids[i];
            if (bg_gi_.published_grids[i].w > 0.0F) ++bg_ready;
        } else {
            u.gi_grids[i] = voxel_cascades_[i].grid;
        }
        if (voxel_cascades_[i].grid.w > 0) ++live_ready;
        const auto count = voxel_dirty_[i].count();
        auto &since = voxel_cascades_[i].dirty_since;
        if (!count) since = {};
        else {
            if (since == std::chrono::steady_clock::time_point{}) since = now;
            oldest = std::min(oldest, since);
            stats.pending_bricks += static_cast<std::uint32_t>(count);
        }
    }
    if (bg_active) bg_gi_.published_ready_cascades = bg_ready;
    stats.ready_cascades = bg_active ? bg_ready : live_ready;
    if (voxel_job_active_ && !voxel_job_finishes_) {
        oldest = std::min(oldest, voxel_job_since_);
        stats.pending_bricks += static_cast<std::uint32_t>(voxel_job_region_.count());
    }
    stats.processed_triangles = voxel_job_active_ ? voxel_batch_triangles_ : 0;
    stats.oldest_geometry_ms = std::chrono::duration<double, std::milli>(now - oldest).count();
}

void VulkanRenderer::record_cloud_cache(VkCommandBuffer command, FrameContext& frame) {
    constexpr auto readers = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr auto sampled = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    constexpr auto read_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    bool first_init = false;
    if (!cloud_cache_layout_ready_) {
        first_init = true;
        for (std::size_t s = 0U; s < cloud_density_caches_.size(); ++s) {
            if (cloud_density_caches_[s].image() != VK_NULL_HANDLE) {
                transition_image(command, cloud_density_caches_[s].image(), VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, read_layout, VK_PIPELINE_STAGE_2_NONE, 0, readers, sampled);
                bg_cloud_.density_layouts[s] = read_layout;
            }
            if (cloud_shadow_caches_[s].image() != VK_NULL_HANDLE) {
                transition_image(command, cloud_shadow_caches_[s].image(), VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, read_layout, VK_PIPELINE_STAGE_2_NONE, 0, readers, sampled);
                bg_cloud_.shadow_layouts[s] = read_layout;
            }
        }
        cloud_cache_layout_ready_ = true;
        if (bg_gi_supported()) bg_gi_.cloud_shadow_wait_frame = frame_serial_ + 1U;
        if (bg_cloud_supported()) bg_cloud_.init_wait_frame = frame_serial_ + 1U;
    }
    if (!first_init && bg_cloud_enabled()) return;
    const auto& u = lighting_uniforms_;
    if (u.cloud_layer.z <= 0 || u.cloud_cache.z <= 0) return;
    const std::array shape{
        glm::vec4(cloud_tile_origin_, u.cloud_cache.z, u.cloud_layer.z),
        glm::vec4(glm::vec2(u.cloud_variation), u.cloud_storm.z, 0.0F), u.cloud_gradient};
    const bool density_dirty = first_init || shape != baked_cloud_shape_;
    // The normalized density grid is independent of base height, sun, density
    // multiplier and lightning. Ground transmittance additionally depends on
    // layer and receiver heights, optical density and the sun direction.
    const glm::vec4 layer{u.cloud_layer.x, u.cloud_layer.y, u.cloud_layer.w, u.cloud_cache.w};
    const glm::vec3 sun{u.sun_direction_intensity};
    bool shadow_dirty = false;
    if (u.cloud_wind_shadow.z > 0 && sun.y > 0.001F) {
        const glm::vec2 slope{sun.x / sun.y, sun.z / sun.y};
        const float height = std::max(u.cloud_layer.y, std::abs(u.cloud_variation.w - u.cloud_cache.w));
        // All four receivers see the entire deck. The analytic lower bound
        // exceeds the shader's 6.22 cutoff, hence every cached channel is zero
        // regardless of solar motion. Re-bake immediately on leaving this case.
        const float step = std::clamp(.025F * u.cloud_layer.y, 12.F, 160.F);
        const bool black = cloud_deck_blocks_range(u, u.cloud_cache.w - step, u.cloud_cache.w + step);
        shadow_dirty = !cloud_shadow_valid_ || density_dirty || black != (baked_shadow_sun_.z > 0.F) ||
            (!black && (layer != baked_shadow_layer_ ||
             glm::length(slope - glm::vec2(baked_shadow_sun_)) * height > 0.25F * u.cloud_cache.z / cloud_shadow_size));
        if (shadow_dirty) baked_shadow_sun_ = {slope, black ? 1.F : 0.F, 0};
    }
    if (!density_dirty && !shadow_dirty) return;
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, lighting_compute_layout_.get(),
        0, 1, &frame.lighting_descriptor_set, 0, nullptr);
    // Both frame slots submit to the same graphics queue. These barriers
    // retire earlier readers and publish the new contents without a CPU wait.
    const auto bake = [&](GpuTexture& texture, VkPipeline pipeline) {
        transition_image(command, texture.image(), VK_IMAGE_ASPECT_COLOR_BIT, read_layout, VK_IMAGE_LAYOUT_GENERAL,
            readers, sampled, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdDispatch(command, (texture.width() + 7) / 8, (texture.height() + 7) / 8, 1);
        transition_image(command, texture.image(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, read_layout,
            compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, readers, sampled);
    };
    if (density_dirty) {
        bake(cloud_density_caches_[0], cloud_density_bake_.get());
        baked_cloud_shape_ = shape;
        cloud_shadow_valid_ = false;
        bg_cloud_.published_tile_origin = cloud_tile_origin_;
        bg_cloud_.published_cache_width = u.cloud_cache.z;
        bg_cloud_.published_cache_y = u.cloud_cache.w;
        ++lighting_statistics_.cloud_density_bakes;
    }
    if (shadow_dirty) {
        if (bg_gi_enabled()) {
            wait_bg_gi_idle();
            bg_gi_.cloud_shadow_wait_frame = frame_serial_ + 1U;
        }
        bake(cloud_shadow_caches_[0], cloud_shadow_bake_.get());
        baked_shadow_layer_ = layer;
        cloud_shadow_valid_ = true;
        ++lighting_statistics_.cloud_shadow_bakes;
    }
}

void VulkanRenderer::record_clustered_lights(
    const VkCommandBuffer command_buffer,
    FrameContext& frame) {
    frame.local_light_culling_was_updated =
        local_light_backend_actual() == LocalLightBackend::clustered;
    if (!frame.local_light_culling_was_updated) {
        local_light_statistics_ = {};
        return;
    }
    vkCmdFillBuffer(
        command_buffer, frame.local_light_cluster_buffer.handle(), 0,
        local_light_cluster_header_bytes, 0U);
    vkCmdFillBuffer(
        command_buffer, frame.local_light_cluster_buffer.handle(),
        local_light_cluster_statistics_offset, sizeof(LocalLightStatistics), 0U);
    memory_barrier(
        command_buffer, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage_rw);
    vkCmdBindPipeline(
        command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
        local_light_cluster_pipeline_.get());
    vkCmdBindDescriptorSets(
        command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
        lighting_compute_layout_.get(), 0, 1, &frame.lighting_descriptor_set, 0, nullptr);
    vkCmdDispatch(
        command_buffer,
        static_cast<std::uint32_t>(local_lights_.size()),
        1U,
        1U);
    memory_barrier(
        command_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
    const VkBufferCopy statistics_copy{
        .srcOffset = local_light_cluster_statistics_offset,
        .dstOffset = 0U,
        .size = sizeof(LocalLightStatistics),
    };
    vkCmdCopyBuffer(
        command_buffer, frame.local_light_cluster_buffer.handle(),
        frame.local_light_statistics_readback.handle(), 1U, &statistics_copy);
}

void VulkanRenderer::read_local_light_statistics(FrameContext& frame) {
    if (!frame.local_light_culling_was_updated) return;
    frame.local_light_statistics_readback.invalidate(0, sizeof(LocalLightStatistics));
    std::memcpy(
        &local_light_statistics_, frame.local_light_statistics_readback.mapped_data(),
        sizeof(LocalLightStatistics));
}
void VulkanRenderer::record_voxel_geometry(VkCommandBuffer command, FrameContext &frame,
                                           bool on_bg_compute) {
    frame.voxel_geometry_was_updated = gi_provisioned_ && lighting_settings_.dynamic && voxel_job_active_ &&
                                       lighting_settings_.voxel_gi && mode_ != RunMode::instancing;
    if (!frame.voxel_geometry_was_updated)
        return;
    const VkDescriptorSet dst_set = on_bg_compute ? bg_gi_.descriptor_set : frame.lighting_descriptor_set;
    memory_barrier(command, compute, storage_rw, compute, storage_rw);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, voxel_geometry_pipeline_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, lighting_compute_layout_.get(),
                            0, 1, &dst_set, 0, nullptr);
    const auto &dirty = voxel_dirty_[voxel_job_cascade_];
    VoxelPush push{{0, 0, 0, dirty.storage_offset()}, {dirty.origin(), dirty.cell()},
                   voxel_job_bounds_, voxel_job_cascade_, 0,
                   {voxel_job_overlap_.first, voxel_job_overlap_.offset}};
    if (voxel_job_start_) {
        vkCmdPushConstants(command, lighting_compute_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(push), &push);
        vkCmdDispatch(command, gi_brick_count, 1, 1);
        memory_barrier(command, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, compute, storage_rw);
        voxel_job_start_ = false;
    }
    if (voxel_batch_triangles_) {
        // Small batches often consist of wall or terrain triangles covering thousands of cells.
        const unsigned lanes = voxel_batch_triangles_ <= 256 ? 64U : 1U;
        push.batch = {lanes, voxel_batch_triangles_, static_cast<unsigned>(voxel_batch_.size()),
                      dirty.storage_offset()};
        vkCmdPushConstants(command, lighting_compute_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(push), &push);
        vkCmdDispatch(command, (voxel_batch_triangles_ * lanes + 63) / 64, 1, 1);
    }
    if (voxel_job_finishes_) {
        memory_barrier(command, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, compute, storage_rw);
        push.batch.x = 2;
        vkCmdPushConstants(command, lighting_compute_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(push), &push);
        vkCmdDispatch(command, gi_brick_count, 1, 1);
        if (on_bg_compute) {
            bg_gi_.pending_geom_done = true;
        } else {
            voxel_job_active_ = false;
            ++lighting_statistics_.geometry_updates;
        }
    }
}
void VulkanRenderer::record_voxel_light(VkCommandBuffer command, FrameContext &frame,
                                        bool on_bg_compute) {
    const auto r_readers = on_bg_compute ? compute : radiance_readers;
    const auto p_readers = on_bg_compute ? compute : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    const VkDescriptorSet dst_set = on_bg_compute ? bg_gi_.descriptor_set : frame.lighting_descriptor_set;
    frame.voxel_light_was_updated = voxel_light_due_ && gi_provisioned_ &&
                                    lighting_settings_.voxel_gi && mode_ != RunMode::instancing;
    if (voxel_radiance_layout_ == VK_IMAGE_LAYOUT_UNDEFINED) {
        transition_image(command, voxel_radiance_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                         VK_ACCESS_2_TRANSFER_WRITE_BIT, 0, voxel_radiance_.mip_levels());
        const VkClearColorValue clear{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0,
                                            voxel_radiance_.mip_levels(), 0, 1};
        vkCmdClearColorImage(command, voxel_radiance_.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &clear, 1, &range);
        transition_image(command, voxel_radiance_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                         VK_ACCESS_2_TRANSFER_WRITE_BIT, r_readers,
                         VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0, voxel_radiance_.mip_levels());
        if (on_bg_compute) {
            transition_image(command, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_NONE, 0, compute,
                             VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            bg_gi_.work_probe_initialized = true;
        } else {
            // Materials sample probes only after the first complete bake.
            transition_image(command, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_NONE, 0, p_readers,
                             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        voxel_radiance_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    if (!frame.voxel_light_was_updated)
        return;
    memory_barrier(command, compute, storage_rw, compute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    transition_image(command, voxel_radiance_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                     r_readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                     compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 0, 1);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, voxel_light_pipeline_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, lighting_compute_layout_.get(),
                            0, 1, &dst_set, 0, nullptr);
    const auto &cascade = voxel_cascades_[voxel_light_cascade_];
    const VoxelPush push{{0, 0, 0, cascade.offset}, {glm::vec3(geometry_padding), 0}, {}, voxel_light_cascade_};
    vkCmdPushConstants(command, lighting_compute_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, radiance_groups, radiance_groups, radiance_groups);
    transition_image(command, voxel_radiance_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, compute,
                     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, r_readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0, 1);
    transition_image(command, voxel_radiance_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                     r_readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                     compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 1, gi_radiance_mips - 1);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, voxel_mip_pipeline_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, lighting_compute_layout_.get(),
                            0, 1, &voxel_mip_set_, 0, nullptr);
    constexpr unsigned tiles = gi_radiance_resolution / 8;
    vkCmdDispatch(command, tiles, tiles, tiles);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, lighting_compute_layout_.get(),
                            0, 1, &dst_set, 0, nullptr);
    transition_image(command, voxel_radiance_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, r_readers,
                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 1, gi_radiance_mips - 1);
    if (on_bg_compute) {
        if (!bg_gi_.work_probe_initialized) {
            transition_image(command, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_NONE, 0, compute,
                             VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            bg_gi_.work_probe_initialized = true;
        } else {
            memory_barrier(command, compute | VK_PIPELINE_STAGE_2_COPY_BIT,
                           VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                           compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        }
    } else {
        transition_image(command, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         p_readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                         compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    }
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, voxel_probe_pipeline_.get());
    static_assert(gi_probe_resolution % 4 == 0);
    constexpr unsigned groups = gi_probe_resolution / 4;
    vkCmdDispatch(command, groups, groups, groups);
    if (on_bg_compute) {
        bg_gi_.pending_light_done = true;
    } else {
        transition_image(command, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, compute,
                         VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, p_readers,
                         VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        ++lighting_statistics_.radiance_updates;
    }
}
bool VulkanRenderer::bg_snow_supported() const noexcept {
    return context_ && context_->compute_queue() != VK_NULL_HANDLE && snow_mesher_.supported();
}
void VulkanRenderer::poll_bg_cloud(bool wait) {
    if (!bg_cloud_.in_flight) return;
    const VkFence fence = bg_cloud_.fence.get();
    if (wait) {
        VK_CHECK(vkWaitForFences(context_->device(), 1U, &fence, VK_TRUE, UINT64_MAX));
    } else {
        const VkResult status = vkGetFenceStatus(context_->device(), fence);
        if (status == VK_NOT_READY) return;
        VK_CHECK(status);
    }
    bg_cloud_.in_flight = false;
    if (bg_cloud_.pending_density) {
        bg_cloud_.published_density_slot = bg_cloud_.pending_density_slot;
        bg_cloud_.published_tile_origin = bg_cloud_.pending_tile_origin;
        bg_cloud_.published_cache_width = bg_cloud_.pending_cache_width;
        bg_cloud_.published_cache_y = bg_cloud_.pending_cache_y;
        baked_cloud_shape_ = bg_cloud_.pending_cloud_shape;
        if (!bg_cloud_.pending_shadow) cloud_shadow_valid_ = false;
        ++lighting_statistics_.cloud_density_bakes;
        bg_cloud_.pending_density = false;
    }
    if (bg_cloud_.pending_shadow) {
        bg_cloud_.published_shadow_slot = bg_cloud_.pending_shadow_slot;
        baked_shadow_layer_ = bg_cloud_.pending_shadow_layer;
        baked_shadow_sun_ = bg_cloud_.pending_shadow_sun;
        cloud_shadow_valid_ = true;
        ++lighting_statistics_.cloud_shadow_bakes;
        bg_cloud_.pending_shadow = false;
    }
}
void VulkanRenderer::wait_bg_cloud_idle() {
    poll_bg_cloud(true);
}
void VulkanRenderer::sync_bg_cloud_mode() {
    if (!bg_cloud_supported()) return;
    const bool want = bg_cloud_enabled();
    if (want == bg_cloud_.mode_bound) return;
    wait_bg_cloud_idle();
    wait_bg_gi_idle();
    std::array<VkFence, max_frames_in_flight> fences{};
    std::transform(frames_.begin(), frames_.end(), fences.begin(),
                   [](const FrameContext& f) noexcept { return f.fence; });
    VK_CHECK(vkWaitForFences(context_->device(), static_cast<std::uint32_t>(fences.size()),
                             fences.data(), VK_TRUE, UINT64_MAX));
    for (const auto& f : frames_) {
        if (f.submitted_serial > completed_graphics_serial_) {
            completed_graphics_serial_ = f.submitted_serial;
        }
    }
    const VkDescriptorImageInfo density_info{
        cloud_density_caches_[0].sampler(), cloud_density_caches_[0].view(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo shadow_info{
        cloud_shadow_caches_[0].sampler(), cloud_shadow_caches_[0].view(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    std::vector<VkWriteDescriptorSet> writes;
    writes.reserve(10U);
    for (auto& f : frames_) {
        if (f.lighting_descriptor_set != VK_NULL_HANDLE) {
            writes.push_back(VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = f.lighting_descriptor_set, .dstBinding = 13U, .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &shadow_info});
        }
        f.bound_cloud_density_slot = 0U;
        f.bound_cloud_shadow_slot = 0U;
    }
    for (auto& aa : anti_aliasing_frames_) {
        if (aa.descriptor_set != VK_NULL_HANDLE) {
            writes.push_back(VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = aa.descriptor_set, .dstBinding = 21U, .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &density_info});
        }
        if (aa.lens_set != VK_NULL_HANDLE) {
            writes.push_back(VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = aa.lens_set, .dstBinding = 21U, .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &density_info});
        }
        if (aa.fog_set != VK_NULL_HANDLE) {
            writes.push_back(VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = aa.fog_set, .dstBinding = 21U, .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &shadow_info});
        }
        aa.bound_cloud_density_slot = 0U;
        aa.bound_cloud_shadow_slot = 0U;
    }
    if (bg_gi_.descriptor_set != VK_NULL_HANDLE) {
        writes.push_back(VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = bg_gi_.descriptor_set, .dstBinding = 13U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &shadow_info});
        bg_gi_.bound_cloud_shadow_slot = 0U;
    }
    if (!writes.empty()) {
        vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                               writes.data(), 0U, nullptr);
    }
    bg_cloud_.published_density_slot = 0U;
    bg_cloud_.published_shadow_slot = 0U;
    bg_cloud_.published_tile_origin = {};
    bg_cloud_.published_cache_width = 0.F;
    bg_cloud_.published_cache_y = 0.F;
    bg_cloud_.pending_density = false;
    bg_cloud_.pending_shadow = false;
    bg_cloud_.init_wait_frame = 0U;
    cloud_cache_layout_ready_ = false;
    cloud_shadow_valid_ = false;
    baked_cloud_shape_ = {};
    bg_cloud_.mode_bound = want;
}
void VulkanRenderer::sync_bg_snow_mode() {
    if (!bg_snow_supported()) return;
    const bool want = bg_snow_enabled();
    if (want == snow_mesher_.async.mode_bound) return;
    snow_mesher_.wait_idle(&snow_surface_);
    std::array<VkFence, max_frames_in_flight> fences{};
    std::transform(frames_.begin(), frames_.end(), fences.begin(),
                   [](const FrameContext& f) noexcept { return f.fence; });
    VK_CHECK(vkWaitForFences(context_->device(), static_cast<std::uint32_t>(fences.size()),
                             fences.data(), VK_TRUE, UINT64_MAX));
    for (const auto& f : frames_) {
        if (f.submitted_serial > completed_graphics_serial_) {
            completed_graphics_serial_ = f.submitted_serial;
        }
    }
    snow_mesher_.async.initialized = false;
    snow_mesher_.async.published_slot = 0U;
    snow_mesher_.async.frame_bound_slot = {0U, 0U};
    snow_mesher_.async.init_wait_frame = 0U;
    snow_mesher_.async.last_dispatch = {};
    for (auto& slot : snow_mesher_.slots) {
        slot.revision = 0U;
        slot.applied = {};
        slot.patch_counts = {};
        slot.pending = false;
    }
    for (auto& frame : snow_mesher_.current) {
        frame.applied = frame.fixed_revision = 0U;
        frame.count = 0U;
    }
    snow_mesher_.async.mode_bound = want;
}
void VulkanRenderer::sync_frame_cloud_descriptors(FrameContext& frame, std::size_t frame_index) {
    if (!bg_cloud_enabled()) return;
    auto& aa = anti_aliasing_frames_[frame_index];
    const std::uint32_t d_slot = bg_cloud_.published_density_slot;
    const std::uint32_t s_slot = bg_cloud_.published_shadow_slot;
    const VkDescriptorImageInfo density_info{
        cloud_density_caches_[d_slot].sampler(), cloud_density_caches_[d_slot].view(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo shadow_info{
        cloud_shadow_caches_[s_slot].sampler(), cloud_shadow_caches_[s_slot].view(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    std::array<VkWriteDescriptorSet, 4> writes{};
    std::uint32_t count = 0U;
    if (frame.bound_cloud_shadow_slot != s_slot) {
        writes[count++] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frame.lighting_descriptor_set, .dstBinding = 13U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &shadow_info};
        frame.bound_cloud_shadow_slot = s_slot;
    }
    if (aa.descriptor_set != VK_NULL_HANDLE && aa.bound_cloud_density_slot != d_slot) {
        writes[count++] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = aa.descriptor_set, .dstBinding = 21U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &density_info};
        if (aa.lens_set != VK_NULL_HANDLE) {
            writes[count++] = VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = aa.lens_set, .dstBinding = 21U, .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &density_info};
        }
        aa.bound_cloud_density_slot = d_slot;
    }
    if (aa.fog_set != VK_NULL_HANDLE && aa.bound_cloud_shadow_slot != s_slot) {
        writes[count++] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = aa.fog_set, .dstBinding = 21U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &shadow_info};
        aa.bound_cloud_shadow_slot = s_slot;
    }
    if (count > 0U) {
        vkUpdateDescriptorSets(context_->device(), count, writes.data(), 0U, nullptr);
    }
}
void VulkanRenderer::dispatch_bg_cloud_if_ready(const LightingUniforms& target_u, glm::vec2 target_tile_origin) {
    if (!bg_cloud_enabled() || bg_cloud_.in_flight || !cloud_cache_layout_ready_ ||
        completed_graphics_serial_ < bg_cloud_.init_wait_frame) {
        return;
    }
    if (target_u.cloud_layer.z <= 0.F || target_u.cloud_cache.z <= 0.F) return;
    const std::array shape{
        glm::vec4(target_tile_origin, target_u.cloud_cache.z, target_u.cloud_layer.z),
        glm::vec4(glm::vec2(target_u.cloud_variation), target_u.cloud_storm.z, 0.0F), target_u.cloud_gradient};
    const bool density_dirty = shape != baked_cloud_shape_;
    const glm::vec4 layer{target_u.cloud_layer.x, target_u.cloud_layer.y, target_u.cloud_layer.w, target_u.cloud_cache.w};
    const glm::vec3 sun{target_u.sun_direction_intensity};
    bool shadow_dirty = false;
    glm::vec4 next_shadow_sun = baked_shadow_sun_;
    if (target_u.cloud_wind_shadow.z > 0.F && sun.y > 0.001F) {
        const glm::vec2 slope{sun.x / sun.y, sun.z / sun.y};
        const float height = std::max(target_u.cloud_layer.y, std::abs(target_u.cloud_variation.w - target_u.cloud_cache.w));
        const float step = std::clamp(.025F * target_u.cloud_layer.y, 12.F, 160.F);
        const bool black = cloud_deck_blocks_range(target_u, target_u.cloud_cache.w - step, target_u.cloud_cache.w + step);
        shadow_dirty = !cloud_shadow_valid_ || density_dirty || black != (baked_shadow_sun_.z > 0.F) ||
            (!black && (layer != baked_shadow_layer_ ||
             glm::length(slope - glm::vec2(baked_shadow_sun_)) * height > 0.25F * target_u.cloud_cache.z / cloud_shadow_size));
        if (shadow_dirty) next_shadow_sun = {slope, black ? 1.F : 0.F, 0.F};
    }
    if (!density_dirty && !shadow_dirty) return;

    const std::uint32_t write_density = 1U - bg_cloud_.published_density_slot;
    const std::uint32_t write_shadow = 1U - bg_cloud_.published_shadow_slot;
    const bool can_write_density =
        bg_cloud_.density_layouts[write_density] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
        (anti_aliasing_frames_[0].descriptor_set == VK_NULL_HANDLE ||
         anti_aliasing_frames_[0].bound_cloud_density_slot != write_density) &&
        (anti_aliasing_frames_[1].descriptor_set == VK_NULL_HANDLE ||
         anti_aliasing_frames_[1].bound_cloud_density_slot != write_density);
    const bool can_write_shadow =
        bg_cloud_.shadow_layouts[write_shadow] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
        frames_[0].bound_cloud_shadow_slot != write_shadow &&
        frames_[1].bound_cloud_shadow_slot != write_shadow &&
        (anti_aliasing_frames_[0].fog_set == VK_NULL_HANDLE ||
         anti_aliasing_frames_[0].bound_cloud_shadow_slot != write_shadow) &&
        (anti_aliasing_frames_[1].fog_set == VK_NULL_HANDLE ||
         anti_aliasing_frames_[1].bound_cloud_shadow_slot != write_shadow) &&
        (!bg_gi_.in_flight || bg_gi_.bound_cloud_shadow_slot != write_shadow);
    const bool do_density = density_dirty && can_write_density;
    bool do_shadow = shadow_dirty && can_write_shadow;
    if (density_dirty && !do_density) do_shadow = false;
    if (!do_density && !do_shadow) return;

    bg_cloud_.lighting_ubo.write(std::as_bytes(std::span{&target_u, std::size_t{1}}));
    const auto dev = context_->device();
    VK_CHECK(vkResetCommandPool(dev, bg_cloud_.pool.get(), 0U));
    const VkCommandBufferBeginInfo begin_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vkBeginCommandBuffer(bg_cloud_.cmd, &begin_info));
    const auto bake_async = [&](GpuTexture& tex, VkDescriptorSet set, VkPipeline pipeline) {
        transition_image(bg_cloud_.cmd, tex.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_2_NONE, 0, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdBindDescriptorSets(bg_cloud_.cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                lighting_compute_layout_.get(), 0U, 1U, &set, 0U, nullptr);
        vkCmdBindPipeline(bg_cloud_.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdDispatch(bg_cloud_.cmd, (tex.width() + 7U) / 8U, (tex.height() + 7U) / 8U, 1U);
        transition_image(bg_cloud_.cmd, tex.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_NONE, 0);
    };
    bg_cloud_.pending_density = do_density;
    bg_cloud_.pending_shadow = do_shadow;
    if (do_density) {
        bake_async(cloud_density_caches_[write_density], bg_cloud_.descriptor_sets[write_density],
                   cloud_density_bake_.get());
        bg_cloud_.pending_density_slot = write_density;
        bg_cloud_.pending_tile_origin = target_tile_origin;
        bg_cloud_.pending_cache_width = target_u.cloud_cache.z;
        bg_cloud_.pending_cache_y = target_u.cloud_cache.w;
        bg_cloud_.pending_cloud_shape = shape;
    }
    if (do_shadow) {
        bake_async(cloud_shadow_caches_[write_shadow], bg_cloud_.descriptor_sets[write_shadow],
                   cloud_shadow_bake_.get());
        bg_cloud_.pending_shadow_slot = write_shadow;
        bg_cloud_.pending_shadow_layer = layer;
        bg_cloud_.pending_shadow_sun = next_shadow_sun;
    }
    VK_CHECK(vkEndCommandBuffer(bg_cloud_.cmd));
    const VkFence fence = bg_cloud_.fence.get();
    VK_CHECK(vkResetFences(dev, 1U, &fence));
    const VkCommandBufferSubmitInfo cmd_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = bg_cloud_.cmd,
    };
    const VkSubmitInfo2 submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = 1U,
        .pCommandBufferInfos = &cmd_info,
    };
    VK_CHECK(vkQueueSubmit2(context_->compute_queue(), 1U, &submit, fence));
    bg_cloud_.in_flight = true;
}
void VulkanRenderer::poll_bg_gi(bool wait) {
    if (!bg_gi_.in_flight) return;
    const VkFence fence = bg_gi_.fence.get();
    if (wait) {
        VK_CHECK(vkWaitForFences(context_->device(), 1U, &fence, VK_TRUE, UINT64_MAX));
    } else {
        const VkResult status = vkGetFenceStatus(context_->device(), fence);
        if (status == VK_NOT_READY) return;
        VK_CHECK(status);
    }
    bg_gi_.in_flight = false;
    if (bg_gi_.pending_geom_done) {
        voxel_job_active_ = false;
        ++lighting_statistics_.geometry_updates;
        bg_gi_.pending_geom_done = false;
    }
    if (bg_gi_.pending_light_done) {
        ++lighting_statistics_.radiance_updates;
        bg_gi_.pending_light_done = false;
    }
    if (bg_gi_.has_pending_publish) {
        bg_gi_.published_slot = bg_gi_.pending_write_slot;
        bg_gi_.published_grids = bg_gi_.pending_grids;
        std::uint32_t ready = 0U;
        for (const auto& grid : bg_gi_.published_grids) {
            if (grid.w > 0.0F) ++ready;
        }
        bg_gi_.published_ready_cascades = ready;
        bg_gi_.probe_dirty_cascades[bg_gi_.published_slot] = 0U;
        bg_gi_.probe_dirty_cascades[1U - bg_gi_.published_slot] |=
            static_cast<std::uint8_t>(1U << bg_gi_.pending_light_cascade);
        bg_gi_.has_pending_publish = false;
    }
}
void VulkanRenderer::wait_bg_gi_idle() {
    poll_bg_gi(true);
}
void VulkanRenderer::sync_bg_gi_mode() {
    if (!bg_gi_supported()) return;
    const bool want = bg_gi_enabled();
    if (want == bg_gi_.mode_bound) return;
    wait_bg_gi_idle();
    std::array<VkFence, max_frames_in_flight> fences{};
    std::transform(frames_.begin(), frames_.end(), fences.begin(),
                   [](const FrameContext& f) noexcept { return f.fence; });
    VK_CHECK(vkWaitForFences(context_->device(), static_cast<std::uint32_t>(fences.size()),
                             fences.data(), VK_TRUE, UINT64_MAX));
    for (const auto& f : frames_) {
        if (f.submitted_serial > completed_graphics_serial_) {
            completed_graphics_serial_ = f.submitted_serial;
        }
    }
    const auto& tex = want ? bg_gi_.probe_reads[0] : voxel_probes_;
    const VkDescriptorImageInfo info{
        tex.sampler(), tex.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    std::array<VkWriteDescriptorSet, max_frames_in_flight> writes{};
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        writes[i] = VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = frames_[i].lighting_descriptor_set,
            .dstBinding = 16U,
            .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &info,
        };
        frames_[i].bound_gi_probe_slot = 0U;
    }
    vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                           writes.data(), 0U, nullptr);
    bg_gi_.probe_read_layouts = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
    bg_gi_.probe_dirty_cascades = {0U, 0U};
    bg_gi_.published_slot = 0U;
    bg_gi_.published_grids = {};
    bg_gi_.published_ready_cascades = 0U;
    bg_gi_.has_pending_publish = false;
    bg_gi_.pending_geom_done = false;
    bg_gi_.pending_light_done = false;
    bg_gi_.work_probe_initialized = false;
    bg_gi_.cloud_shadow_wait_frame = 0U;
    bg_gi_.probe_init_wait_frame = 0U;
    voxel_radiance_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    gi_scene_revision_ = 0U;
    voxel_job_active_ = false;
    voxel_job_finishes_ = false;
    voxel_light_due_ = false;
    voxel_next_geometry_ = voxel_next_light_ = 0U;
    voxel_cascades_ = {};
    voxel_job_since_ = {};
    bg_gi_.mode_bound = want;
}
void VulkanRenderer::sync_frame_gi_probe_descriptor(FrameContext& frame) {
    if (!bg_gi_enabled()) return;
    if (frame.bound_gi_probe_slot == bg_gi_.published_slot) return;
    const auto& tex = bg_gi_.probe_reads[bg_gi_.published_slot];
    const VkDescriptorImageInfo info{
        tex.sampler(), tex.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = frame.lighting_descriptor_set,
        .dstBinding = 16U,
        .descriptorCount = 1U,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &info,
    };
    vkUpdateDescriptorSets(context_->device(), 1U, &write, 0U, nullptr);
    frame.bound_gi_probe_slot = bg_gi_.published_slot;
}
void VulkanRenderer::dispatch_bg_gi_if_ready(const FrameContext& frame) {
    if (!bg_gi_enabled() || bg_gi_.in_flight) return;
    const bool geometry_update = gi_provisioned_ && lighting_settings_.dynamic &&
                                 voxel_job_active_ && lighting_settings_.voxel_gi &&
                                 mode_ != RunMode::instancing;
    bool light_update = gi_provisioned_ && voxel_light_due_ &&
                        lighting_settings_.voxel_gi && mode_ != RunMode::instancing;
    const std::uint32_t write_slot = 1U - bg_gi_.published_slot;
    const bool can_publish_probes =
        frames_[0].bound_gi_probe_slot != write_slot &&
        frames_[1].bound_gi_probe_slot != write_slot &&
        cloud_cache_layout_ready_ &&
        bg_gi_.probe_read_layouts[write_slot] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
        completed_graphics_serial_ >= bg_gi_.cloud_shadow_wait_frame &&
        completed_graphics_serial_ >= bg_gi_.probe_init_wait_frame;
    if (light_update && !can_publish_probes) {
        voxel_cascades_[voxel_light_cascade_].relight = true;
        voxel_cascades_[voxel_light_cascade_].urgent_relight = true;
        voxel_light_due_ = false;
        light_update = false;
    }
    if (!geometry_update && !light_update) return;

    auto bg_u = lighting_uniforms_;
    if (light_update) {
        bg_u.volume_origin_cell = voxel_cascades_[voxel_light_cascade_].grid;
    }
    bg_u.options.y = 1.0F;
    bg_gi_.lighting_ubo.write(std::as_bytes(std::span{&bg_u, std::size_t{1}}));
    if (bg_gi_.local_lights_revision != local_light_revision_ ||
        bg_gi_.local_lights_night != frame.local_lights_night) {
        if (!local_lights_.empty()) {
            bg_gi_.local_lights_scratch.assign(local_lights_.begin(), local_lights_.end());
            if (!frame.local_lights_night) {
                for (auto& light : bg_gi_.local_lights_scratch) {
                    if (light.spot_scale_offset.z > 0.5F) light.color_intensity.w = 0.0F;
                }
            }
            bg_gi_.local_lights.write(std::as_bytes(std::span{bg_gi_.local_lights_scratch}));
        }
        bg_gi_.local_lights_revision = local_light_revision_;
        bg_gi_.local_lights_night = frame.local_lights_night;
    }

    const auto dev = context_->device();
    if (bg_cloud_supported() && bg_gi_.bound_cloud_shadow_slot != bg_cloud_.published_shadow_slot) {
        const auto& shadow = cloud_shadow_caches_[bg_cloud_.published_shadow_slot];
        const VkDescriptorImageInfo info{
            shadow.sampler(), shadow.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = bg_gi_.descriptor_set, .dstBinding = 13U, .descriptorCount = 1U,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &info};
        vkUpdateDescriptorSets(dev, 1U, &write, 0U, nullptr);
        bg_gi_.bound_cloud_shadow_slot = bg_cloud_.published_shadow_slot;
    }
    VK_CHECK(vkResetCommandPool(dev, bg_gi_.pool.get(), 0U));
    const VkCommandBufferBeginInfo begin_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vkBeginCommandBuffer(bg_gi_.cmd, &begin_info));
    bg_gi_.pending_geom_done = false;
    bg_gi_.pending_light_done = false;
    bg_gi_.has_pending_publish = false;
    FrameContext scratch{};
    if (geometry_update) record_voxel_geometry(bg_gi_.cmd, scratch, true);
    if (light_update) {
        record_voxel_light(bg_gi_.cmd, scratch, true);
        auto& dst = bg_gi_.probe_reads[write_slot];
        transition_image(bg_gi_.cmd, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        transition_image(bg_gi_.cmd, dst.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_PIPELINE_STAGE_2_NONE, 0,
                         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const std::uint8_t dirty_mask =
            static_cast<std::uint8_t>(bg_gi_.probe_dirty_cascades[write_slot] |
                                      (1U << voxel_light_cascade_));
        std::array<VkImageCopy, gi_cascade_count> copies{};
        std::uint32_t copy_count = 0U;
        for (std::uint32_t c = 0U; c < gi_cascade_count; ++c) {
            if ((dirty_mask & (1U << c)) == 0U) continue;
            const VkOffset3D offset{0, 0, static_cast<std::int32_t>(c * gi_probe_resolution)};
            copies[copy_count++] = VkImageCopy{
                .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0U, 0U, 1U},
                .srcOffset = offset,
                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0U, 0U, 1U},
                .dstOffset = offset,
                .extent = {probe_extent.width, probe_extent.height, gi_probe_resolution},
            };
        }
        vkCmdCopyImage(bg_gi_.cmd, voxel_probes_.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copy_count, copies.data());
        transition_image(bg_gi_.cmd, dst.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_NONE, 0);
        transition_image(bg_gi_.cmd, voxel_probes_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                         compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        bg_gi_.has_pending_publish = true;
        bg_gi_.pending_write_slot = write_slot;
        bg_gi_.pending_light_cascade = voxel_light_cascade_;
        bg_gi_.pending_grids = bg_gi_.published_grids;
        for (std::uint32_t c = 0U; c < gi_cascade_count; ++c) {
            if (voxel_cascades_[c].grid.w <= 0.0F) {
                bg_gi_.pending_grids[c] = {};
            }
        }
        bg_gi_.pending_grids[voxel_light_cascade_] = voxel_cascades_[voxel_light_cascade_].grid;
    }
    VK_CHECK(vkEndCommandBuffer(bg_gi_.cmd));
    const VkFence fence = bg_gi_.fence.get();
    VK_CHECK(vkResetFences(dev, 1U, &fence));
    const VkCommandBufferSubmitInfo cmd_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = bg_gi_.cmd,
    };
    const VkSubmitInfo2 submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = 1U,
        .pCommandBufferInfos = &cmd_info,
    };
    VK_CHECK(vkQueueSubmit2(context_->compute_queue(), 1U, &submit, fence));
    bg_gi_.in_flight = true;
    ++bg_gi_.packets_submitted;
}
void VulkanRenderer::destroy_lighting() noexcept {
    if (bg_cloud_.in_flight && context_ && context_->device() != VK_NULL_HANDLE &&
        bg_cloud_.fence.get() != VK_NULL_HANDLE) {
        const VkFence fence = bg_cloud_.fence.get();
        (void)vkWaitForFences(context_->device(), 1U, &fence, VK_TRUE, UINT64_MAX);
        bg_cloud_.in_flight = false;
    }
    bg_cloud_.lighting_ubo.destroy();
    bg_cloud_.fence.reset();
    bg_cloud_.pool.reset();
    bg_cloud_ = {};
    if (bg_gi_.in_flight && context_ && context_->device() != VK_NULL_HANDLE &&
        bg_gi_.fence.get() != VK_NULL_HANDLE) {
        const VkFence fence = bg_gi_.fence.get();
        (void)vkWaitForFences(context_->device(), 1U, &fence, VK_TRUE, UINT64_MAX);
        bg_gi_.in_flight = false;
    }
    for (auto& tex : bg_gi_.probe_reads) tex.destroy();
    bg_gi_.lighting_ubo.destroy();
    bg_gi_.local_lights.destroy();
    bg_gi_.voxel_jobs.destroy();
    bg_gi_.voxel_dirty.destroy();
    bg_gi_.fence.reset();
    bg_gi_.pool.reset();
    bg_gi_ = {};
    completed_graphics_serial_ = 0U;
    spot_shadow_.reset();
    for (auto& frame : frames_) frame.spot_shadow.reset();
    cloud_density_bake_.reset();
    cloud_shadow_bake_.reset();
    local_light_cluster_pipeline_.reset();
    voxel_geometry_pipeline_.reset();
    voxel_mip_pipeline_.reset();
    voxel_light_pipeline_.reset();
    voxel_probe_pipeline_.reset();
    lighting_compute_layout_.reset();
    lighting_pool_.reset();
    lighting_layout_.reset();
    voxel_mip_set_ = VK_NULL_HANDLE;
    for (auto& view : radiance_mips_) view.reset();
    voxel_storage_view_.reset();
    spot_fallback_view_.reset();
    for (auto& map : snow_maps_) map.destroy();
    cloud_noise_.destroy();
    spot_fallback_texture_.destroy();
    for (auto& tex : cloud_density_caches_) tex.destroy();
    for (auto& tex : cloud_shadow_caches_) tex.destroy();
    cloud_cache_layout_ready_ = false;
    cloud_shadow_valid_ = false;
    baked_cloud_shape_ = {};
    voxel_radiance_.destroy();
    voxel_probes_.destroy();
    voxel_geometry_.destroy();
    voxel_triangles_.destroy();
    for (auto &frame : frames_) {
        frame.lighting_descriptor_set = VK_NULL_HANDLE;
        frame.baked_probe_buffer.destroy();
        frame.lighting_uniform_buffer.destroy();
        frame.voxel_job_buffer.destroy();
        frame.voxel_dirty_buffer.destroy();
        frame.local_light_buffer.destroy();
        frame.surface_buffer.destroy();
        frame.local_light_cluster_buffer.destroy();
        frame.local_light_statistics_readback.destroy();
        frame.local_light_revision = 0U;
        frame.local_lights_night = false;
        frame.local_light_culling_was_updated = false;
    }
    voxel_jobs_.clear();
    voxel_batch_.clear();
    voxel_cluster_bounds_.clear();
    voxel_scene_.clear();
    gi_provisioned_ = false;
    voxel_cascades_ = {};
    voxel_job_since_ = {};
    voxel_job_active_ = false;
    voxel_radiance_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    voxel_triangle_count_ = 0;
    voxel_triangle_capacity_ = 0;
    gi_scene_revision_ = 0;
    lighting_shadow_initialized_ = false;
    local_light_bindings_.clear();
    local_lights_.clear();
    runtime_light_count_ = 0;
    runtime_shadow_count_ = 0;
    runtime_emission_ = 0.F;
    (void)set_surface_data({});
    local_lights_upload_.clear();
    local_light_revision_ = 1U;
    gi_local_dirty_ = true;
    local_light_statistics_ = {};
}
} // namespace nane
