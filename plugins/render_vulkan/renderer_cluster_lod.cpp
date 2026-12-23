#include "vulkan_renderer.hpp"
#include <algorithm>

namespace nane {
#if NANE_EDITOR_ENABLED
namespace {
void cluster_barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 src, VkAccessFlags2 src_access,
                     VkPipelineStageFlags2 dst, VkAccessFlags2 dst_access) {
    const VkMemoryBarrier2 memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src, .srcAccessMask = src_access, .dstStageMask = dst, .dstAccessMask = dst_access};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
    vkCmdPipelineBarrier2(cmd, &dependency);
}
} // namespace

void VulkanRenderer::create_cluster_pipelines() {
    if (!cluster_lod_supported())
        fatal("Cluster LOD requires indirect draw count, 9 compute storage buffers and sufficient dispatch capacity");
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (unsigned i = 0; i < bindings.size(); ++i)
        bindings[i] = {.binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                       .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<unsigned>(bindings.size()), .pBindings = bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(context_->device(), &layout, nullptr,
        cluster_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    for (unsigned variant = 0; variant < 2; ++variant) {
        const std::array sets{variant ? shadow_visibility_layout_.get() : visibility_layout_.get(), cluster_layout_.get()};
        const VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 2, .pSetLayouts = sets.data(), .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
        VK_CHECK(vkCreatePipelineLayout(context_->device(), &pl, nullptr,
            cluster_pipeline_layouts_[variant].put(context_->device(), vkDestroyPipelineLayout)));
        const auto shader = load_shader(variant ? "cluster_select_shadow.comp.spv" : "cluster_select.comp.spv");
        const VkComputePipelineCreateInfo pipeline{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader.get(), .pName = "main"},
            .layout = cluster_pipeline_layouts_[variant].get()};
        VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &pipeline, nullptr,
            cluster_pipelines_[variant].put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(cluster_pipelines_[variant].get()),
                                 variant ? "CLOD shadow cut" : "CLOD camera cut");
    }
    constexpr unsigned sets_count = 5 * max_frames_in_flight;
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets_count * 3};
    const VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = sets_count, .poolSizeCount = 1, .pPoolSizes = &size};
    VK_CHECK(vkCreateDescriptorPool(context_->device(), &pool, nullptr,
        cluster_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    for (auto& frame : frames_) {
        std::array<VkDescriptorSetLayout, 5> layouts;
        layouts.fill(cluster_layout_.get());
        const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = cluster_pool_.get(), .descriptorSetCount = 5, .pSetLayouts = layouts.data()};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocation, frame.visibility.cluster_sets.data()));
    }
}

void VulkanRenderer::build_cluster_scene() {
    cluster_nodes_.clear();
    cluster_lanes_ = 1;
    cluster_only_scene_ = !editor_model_draws_.empty();
    cluster_group_count_ = 0;
    cluster_groups_.assign(visibility_groups_.size(), glm::uvec4(UINT32_MAX, 0, 0, 0));
    const auto& limits = context_->properties().limits;
    // One command per selected node. A disjoint cut can never exceed the number
    // of leaves for this material multiplied by its instance count.
    const auto word_budget = std::min<VkDeviceSize>(limits.maxStorageBufferRange, 128ULL << 20) / sizeof(std::uint32_t);
    const auto headers = cluster_groups_.size() + 2ULL;
    const auto command_budget = word_budget > headers ? (word_budget - headers) / 5ULL : 0ULL;
    std::uint64_t capacity = 0;
    for (std::size_t i = 0; i < editor_model_draws_.size(); ++i) {
        const auto& draw = editor_model_draws_[i];
        const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        // An editor can enable SPOM after an ordinary mesh has resident clusters.
        // Their bounds cover the base mesh, while the relief shell needs the expanded bounds.
        if (part.clusters.empty() || draw.tessellation.enabled()) {
            cluster_only_scene_ = false;
            continue;
        }
        const auto& tree = part.clusters;
        const auto node_base = static_cast<unsigned>(cluster_nodes_.size());
        const auto count = tree.size() > 1 ? std::uint64_t(tree.front().leaves) * draw.instance_count : 0;
        if (cluster_nodes_.size() + tree.size() > limits.maxStorageBufferRange / sizeof(ClusterLodNode) ||
            count > limits.maxDrawIndirectCount || count > command_budget - capacity || headers > word_budget) {
            // The ordinary instanced draw still owns this part's complete LOD0.
            cluster_only_scene_ = false;
            continue;
        }
        // Keep enough work per lane to amortize traversal of the common ancestors.
        const auto leaves = tree.front().leaves;
        cluster_lanes_ = std::max(cluster_lanes_, leaves >= 64 ? 8U : leaves >= 16 ? 4U : leaves >= 8 ? 2U : 1U);
        ++cluster_group_count_;
        cluster_groups_[i + 2] = {node_base, draw.first_instance, static_cast<unsigned>(capacity), static_cast<unsigned>(count)};
        capacity += count;
        for (auto node : tree) {
            node.end += node_base;
            cluster_nodes_.push_back(node);
        }
    }
    const auto words = cluster_groups_.size() + 2ULL + 5ULL * capacity;
    cluster_stride_words_ = cluster_nodes_.empty() ? 0U : static_cast<unsigned>(words);
}

void VulkanRenderer::upload_cluster_scene(GpuVisibilityFrame& frame) {
    // This frame slot's fence has completed. Only scene revisions update these
    // immutable inputs or resize outputs. Camera changes reuse all allocations.
    const auto upload = [this](GpuBuffer& buffer, std::span<const std::byte> bytes, const char* name) {
        if (buffer.size() < bytes.size())
            buffer.create(*context_, bytes.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
                          VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, name);
        buffer.write(bytes);
    };
    upload(frame.cluster_nodes, std::as_bytes(std::span{cluster_nodes_}), "CLOD hierarchy");
    upload(frame.cluster_groups, std::as_bytes(std::span{cluster_groups_}), "CLOD material groups");
    const VkDeviceSize bytes = cluster_stride_words_ * sizeof(std::uint32_t);
    for (std::size_t pass = 0; pass < frame.cluster_outputs.size(); ++pass) {
        auto& buffer = frame.cluster_outputs[pass];
        if (buffer.size() < bytes)
            buffer.create(*context_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                          VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                          0, pass ? "CLOD shadow draws" : "CLOD camera draws");
        const std::array<VkDescriptorBufferInfo, 3> infos{{{frame.cluster_nodes.handle(), 0, VK_WHOLE_SIZE},
            {frame.cluster_groups.handle(), 0, VK_WHOLE_SIZE}, {buffer.handle(), 0, VK_WHOLE_SIZE}}};
        std::array<VkWriteDescriptorSet, 3> writes;
        for (unsigned i = 0; i < writes.size(); ++i)
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.cluster_sets[pass],
                         .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]};
        vkUpdateDescriptorSets(context_->device(), static_cast<unsigned>(writes.size()), writes.data(), 0, nullptr);
    }
}

void VulkanRenderer::select_clusters(VkCommandBuffer command, GpuVisibilityFrame& frame, unsigned pass) {
    const unsigned groups = static_cast<unsigned>(cluster_groups_.size());
    vkCmdFillBuffer(command, frame.cluster_outputs[pass].handle(), 0, (groups + 2ULL) * sizeof(unsigned), 0);
    cluster_barrier(command, VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const unsigned variant = pass ? 1U : 0U;
    const auto layout = cluster_pipeline_layouts_[variant].get();
    const std::array sets{pass ? frame.shadow_descriptor : frame.descriptor, frame.cluster_sets[pass]};
    struct Parameters { unsigned sources, groups, cascade; float error_pixels; };
    static_assert(sizeof(Parameters) == 16);
    unsigned lanes = cluster_lanes_;
    while (lanes > 1 && scene_metadata_.size() > (64ULL / lanes) * context_->properties().limits.maxComputeWorkGroupCount[0])
        lanes /= 2;
    const auto sources_per_group = 64U / lanes;
    const Parameters push{static_cast<unsigned>(scene_metadata_.size()), groups, (pass ? pass - 1 : 0) | (lanes << 2U),
        visibility_settings_.lod ? visibility_settings_.cluster_error_pixels * (pass ? 1.25F : 1.F) : 0.F};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, cluster_pipelines_[variant].get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 2, sets.data(), 0, nullptr);
    vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, (push.sources + sources_per_group - 1U) / sources_per_group, 1, 1);
    cluster_barrier(command, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                    VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
}

bool VulkanRenderer::draw_clusters(VkCommandBuffer command, const GpuVisibilityFrame& frame,
                                   std::size_t draw, unsigned pass) const {
    if (!cluster_stride_words_) return false;
    const auto group = draw + 2;
    const auto& range = cluster_groups_[group];
    if (!range.w) return false;
    const auto buffer = frame.cluster_outputs[pass].handle();
    const auto offset = (cluster_groups_.size() + 2ULL) * sizeof(unsigned) + VkDeviceSize{range.z} * sizeof(VkDrawIndexedIndirectCommand);
    vkCmdDrawIndexedIndirectCount(command, buffer, offset, buffer, group * sizeof(unsigned), range.w, sizeof(VkDrawIndexedIndirectCommand));
    return true;
}
#endif
} // namespace nane
