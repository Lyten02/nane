#pragma once

#include "device_object.hpp"

#include <memory>
#include <string_view>

namespace nane {
class VulkanContext;

// The renderer owns this fixed set of permutations until its pipeline layouts retire.
// References stay stable as definitions are appended. Each entry has one compiler.
class GraphicsPipeline final {
public:
    GraphicsPipeline(VulkanContext& context, VkPipelineCache cache,
                     const VkGraphicsPipelineCreateInfo& info, std::string_view name);
    ~GraphicsPipeline();
    GraphicsPipeline(const GraphicsPipeline&) = delete;
    GraphicsPipeline& operator=(const GraphicsPipeline&) = delete;

    [[nodiscard]] bool ready() const noexcept { return pipeline_.get() != VK_NULL_HANDLE; }
    void compile();
    void bind(VkCommandBuffer command) {
        if (!ready()) compile();
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_.get());
    }

    // Observers of sibling entries in the renderer-owned pipeline table.
    GraphicsPipeline* mesh{};
    GraphicsPipeline* batch{};
    GraphicsPipeline* batch_shared_maps{};
    GraphicsPipeline* grass{};
    GraphicsPipeline* card{};
    GraphicsPipeline* snow{};
    GraphicsPipeline* wireframe{};
    GraphicsPipeline* visibility_resolve{};
    GraphicsPipeline* opaque{};
    GraphicsPipeline* standard{};
    GraphicsPipeline* skin{};
    GraphicsPipeline* covered_standard{};
    GraphicsPipeline* foliage{};
    GraphicsPipeline* fast_outdoor{};

private:
    struct Definition;
    std::unique_ptr<Definition> definition_;
    DeviceObject<VkPipeline> pipeline_;
};

} // namespace nane
