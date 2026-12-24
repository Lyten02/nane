#pragma once
#include "device_object.hpp"
#include "gpu_texture.hpp"
#include "scene_visibility.hpp"
#include "spot_depth_cache.hpp"
#include <array>
#include <vector>

namespace nane {

// A frame fence protects each slot's sampled depth array and draw history.
struct SpotShadowFrame {
    static constexpr unsigned max_parts = SpotShadowSet::max_parts, max_triangles = SpotShadowSet::max_triangles;
    SpotShadowSet spots;
    SpotDepthCache depth_cache;
    std::array<std::uint64_t, 4> versions{};
    std::uint64_t static_caster_revision = 0;
    bool recorded = false;
    GpuTexture depth;
    unsigned allocated_layers = 0;
    std::vector<DeviceObject<VkImageView>> layer_views;
    void prepare_depth(VulkanContext& context, VkDescriptorSet lighting, unsigned edge, VkFormat format);
    bool overlaps(const Bounds& bounds) const noexcept;
};

struct SpotShadowPipeline {
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    DeviceObject<VkPipelineLayout> depth_layout;
    DeviceObject<VkPipeline> depth_pipeline;
    DeviceObject<VkDescriptorSetLayout> restore_set_layout;
    DeviceObject<VkDescriptorPool> restore_descriptor_pool;
    VkDescriptorSet restore_descriptor_set = VK_NULL_HANDLE;
    DeviceObject<VkPipelineLayout> restore_layout;
    DeviceObject<VkPipeline> restore_pipeline;
    SpotShadowRequests requests;
    SpotShadowSet active_spots;
    SpotShadowSet reported_spots;
    VkDeviceSize max_allocation = 0;
    VkDeviceSize device_local_memory_bytes = 0;
    unsigned reported_size = 0;

    // Shared read-only static depth snapshot across frames in flight.
    // Declare static_layer_views after static_depth so views are destroyed first.
    GpuTexture static_depth;
    unsigned static_allocated_layers = 0;
    bool static_cache_ready = false;
    std::vector<DeviceObject<VkImageView>> static_layer_views;
    std::vector<VkImageLayout> static_layer_layouts;
    SpotShadowSet static_spots;
    std::uint64_t static_scene_revision = 0;
    std::uint64_t static_caster_revision = 0;
    unsigned static_parts_count = 0;
    unsigned static_triangles_count = 0;
    unsigned static_omitted_count = 0;

    bool prepare_static_depth(VulkanContext& context, unsigned edge, unsigned layers, VkFormat format);

    struct PartitionDraw {
        std::uint32_t order;
        std::uint32_t draw_index;
    };
    std::vector<PartitionDraw> static_draws;
    std::vector<PartitionDraw> dynamic_draws;
    std::uint64_t partition_scene_revision = 0;
    std::uint64_t partition_caster_revision = 0;
    std::uint64_t partition_skinned_draw_revision = 0;

    struct RasterDraw {
        VkBuffer vertex, index;
        unsigned first, count;
        Bounds bounds;
        std::int32_t offset;
        unsigned source;
        bool closed;
    };
    struct DynamicLayerDraw {
        std::uint32_t draw_pos;
        SpotRegion region;
    };
    std::array<RasterDraw, SpotShadowFrame::max_parts> raster_draws{};
    std::vector<RasterDraw> static_raster_draws;
    std::array<SpotDepthCache::Caster, SpotShadowFrame::max_parts> casters{};
    std::array<SpotRegion, maximum_local_lights> regions{};
    std::vector<SpotDirtyRects> dirty_rects;
    std::vector<VkImageMemoryBarrier2> layer_barriers;
    std::vector<DynamicLayerDraw> layer_dynamic_draws;
    std::vector<std::uint8_t> stale_layers;
};

} // namespace nane
