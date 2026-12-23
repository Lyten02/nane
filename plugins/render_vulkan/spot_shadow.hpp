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
    SpotShadowRequests requests;
    SpotShadowSet reported_spots;
    VkDeviceSize max_allocation = 0;
    unsigned reported_size = 0;
    struct RasterDraw {
        VkBuffer vertex, index;
        unsigned first, count;
        Bounds bounds;
        std::int32_t offset;
        unsigned source;
        bool closed;
    };
    std::array<RasterDraw, SpotShadowFrame::max_parts> raster_draws{};
    std::array<SpotDepthCache::Caster, SpotShadowFrame::max_parts> casters{};
    std::array<SpotRegion, maximum_local_lights> regions{};
};

} // namespace nane
