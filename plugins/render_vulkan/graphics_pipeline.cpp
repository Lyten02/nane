#include "graphics_pipeline.hpp"
#include "vulkan_context.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>

namespace nane {
namespace {
// These limits cover the render pass ABI (including tessellation, temporal
// vertex streams and SSS MRTs). Reject a new state shape before copying it.
template<class T, std::size_t N>
const T* own_array(std::array<T, N>& storage, const T* source, std::size_t count) {
    if (!count) return nullptr;
    if (!source || count > N) fatal("Unsupported graphics pipeline state array.");
    std::copy_n(source, count, storage.begin());
    return storage.data();
}
} // namespace

struct GraphicsPipeline::Definition {
    VulkanContext& context;
    VkPipelineCache cache;
    std::string name;
    VkGraphicsPipelineCreateInfo info;
    VkPipelineRenderingCreateInfo rendering{};
    VkPipelineVertexInputStateCreateInfo vertex{};
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    VkPipelineTessellationStateCreateInfo tessellation{};
    VkPipelineViewportStateCreateInfo viewport{};
    VkPipelineRasterizationStateCreateInfo raster{};
    VkPipelineMultisampleStateCreateInfo samples{};
    VkPipelineDepthStencilStateCreateInfo depth{};
    VkPipelineColorBlendStateCreateInfo blend{};
    VkPipelineDynamicStateCreateInfo dynamic{};
    std::array<VkFormat, 4> formats{};
    std::array<VkVertexInputBindingDescription, 2> bindings{};
    // TressFX reads the neighbouring vertices of a skinned knot.
    std::array<VkVertexInputAttributeDescription, 10> attributes{};
    std::array<VkPipelineColorBlendAttachmentState, 4> attachments{};
    std::array<VkDynamicState, 4> dynamic_states{};
    std::array<VkPipelineShaderStageCreateInfo, 4> stages{};
    struct Constants {
        VkSpecializationInfo info{};
        std::array<VkSpecializationMapEntry, 4> entries{};
        std::array<std::byte, 16> data{};
    };
    std::array<Constants, 4> constants{};

    Definition(VulkanContext& device, VkPipelineCache pipeline_cache,
               const VkGraphicsPipelineCreateInfo& source, std::string_view label)
        : context(device), cache(pipeline_cache), name(label), info(source) {
        const auto* target = static_cast<const VkPipelineRenderingCreateInfo*>(info.pNext);
        if (!target || target->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO ||
            target->pNext || (!source.pVertexInputState != !source.pInputAssemblyState) ||
            !source.pViewportState || !source.pRasterizationState || !source.pMultisampleState ||
            !source.pDepthStencilState || !source.pColorBlendState || !source.pDynamicState)
            fatal("Unexpected graphics pipeline definition.");
        rendering = *target;
        rendering.pColorAttachmentFormats = own_array(formats, target->pColorAttachmentFormats, target->colorAttachmentCount);
        info.pNext = &rendering;
        if (info.pVertexInputState) {
            vertex = *info.pVertexInputState;
            vertex.pVertexBindingDescriptions = own_array(bindings, vertex.pVertexBindingDescriptions, vertex.vertexBindingDescriptionCount);
            vertex.pVertexAttributeDescriptions = own_array(attributes, vertex.pVertexAttributeDescriptions, vertex.vertexAttributeDescriptionCount);
            info.pVertexInputState = &vertex;
            assembly = *info.pInputAssemblyState;
            info.pInputAssemblyState = &assembly;
        }
        if (info.pTessellationState) {
            tessellation = *info.pTessellationState;
            info.pTessellationState = &tessellation;
        }
        viewport = *info.pViewportState;
        raster = *info.pRasterizationState;
        samples = *info.pMultisampleState;
        depth = *info.pDepthStencilState;
        blend = *info.pColorBlendState;
        dynamic = *info.pDynamicState;
        if (vertex.pNext || assembly.pNext || tessellation.pNext || viewport.pNext ||
            raster.pNext || samples.pNext || depth.pNext || blend.pNext || dynamic.pNext ||
            viewport.pViewports || viewport.pScissors || samples.pSampleMask)
            fatal("Unsupported extension or static viewport in graphics pipeline.");
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pDepthStencilState = &depth;
        blend.pAttachments = own_array(attachments, blend.pAttachments, blend.attachmentCount);
        info.pColorBlendState = &blend;
        dynamic.pDynamicStates = own_array(dynamic_states, dynamic.pDynamicStates, dynamic.dynamicStateCount);
        info.pDynamicState = &dynamic;
        info.pStages = own_array(stages, info.pStages, info.stageCount);
        for (uint32_t i = 0; i < info.stageCount; ++i) {
            auto& stage = stages[i];
            if (stage.pNext || !stage.pName || std::strcmp(stage.pName, "main") != 0)
                fatal("Unsupported graphics shader stage.");
            stage.pName = "main";
            if (const auto* spec = stage.pSpecializationInfo) {
                auto& owned = constants[i];
                owned.info = *spec;
                owned.info.pMapEntries = own_array(owned.entries, spec->pMapEntries, spec->mapEntryCount);
                owned.info.pData = own_array(owned.data, static_cast<const std::byte*>(spec->pData), spec->dataSize);
                stage.pSpecializationInfo = &owned.info;
            }
        }
    }
};

GraphicsPipeline::GraphicsPipeline(VulkanContext& context, VkPipelineCache cache,
                                   const VkGraphicsPipelineCreateInfo& info, std::string_view name)
    : definition_(std::make_unique<Definition>(context, cache, info, name)) {}

GraphicsPipeline::~GraphicsPipeline() = default;

void GraphicsPipeline::compile() {
    if (ready()) return;
    const auto& d = *definition_;
    const auto device = d.context.device();
    DeviceObject<VkPipeline> compiled;
    VK_CHECK(vkCreateGraphicsPipelines(device, d.cache, 1, &d.info, nullptr,
                                       compiled.put(device, vkDestroyPipeline)));
    pipeline_ = std::move(compiled);
    d.context.set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(pipeline_.get()), d.name.c_str());
    definition_.reset();
}

} // namespace nane
