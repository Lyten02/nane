#include "vulkan_renderer.hpp"

#include <algorithm>
#include <SDL3/SDL_stdinc.h>

namespace nane {
#if NANE_EDITOR_ENABLED
void VulkanRenderer::create_static_batches() {
    static_assert(batch_capacity == 256 && max_batches == 128 && model_lod_count == 6);
    const auto device = context_->device();
    constexpr auto images = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr auto fragment = VK_SHADER_STAGE_FRAGMENT_BIT;
    constexpr auto compute = VK_SHADER_STAGE_COMPUTE_BIT;
    constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    const std::array<VkDescriptorSetLayoutBinding, 8> bindings{{
        {0, images, batch_capacity, fragment}, {1, images, batch_capacity, fragment},
        {2, images, batch_capacity, fragment}, {4, images, batch_capacity, fragment},
        {5, storage, 1, fragment},
        {6, storage, 1, compute | VK_SHADER_STAGE_VERTEX_BIT}, {7, storage, 1, compute}, {8, storage, 1, compute}}};
    std::array<VkDescriptorBindingFlags, 8> flags{};
    std::fill_n(flags.begin(), 4, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
    const VkDescriptorSetLayoutBindingFlagsCreateInfo indexing{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 8, flags.data()};
    const VkDescriptorSetLayoutCreateInfo set_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &indexing, 0, 8, bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(device, &set_info, nullptr,
        batch_layout_.put(device, vkDestroyDescriptorSetLayout)));
    const std::array<VkDescriptorPoolSize, 2> sizes{{
        {images, max_frames_in_flight * batch_capacity * 4},
        {storage, max_frames_in_flight * 4}}};
    const VkDescriptorPoolCreateInfo pool{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, max_frames_in_flight, 2, sizes.data()};
    VK_CHECK(vkCreateDescriptorPool(device, &pool, nullptr, batch_pool_.put(device, vkDestroyDescriptorPool)));
    const auto layout = batch_layout_.get();
    const VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                                  batch_pool_.get(), 1, &layout};
    for (auto& frame : frames_)
        VK_CHECK(vkAllocateDescriptorSets(device, &allocation, &frame.visibility.batch_set));
    const VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &layout};
    VK_CHECK(vkCreatePipelineLayout(device, &info, nullptr, batch_compute_layout_.put(device, vkDestroyPipelineLayout)));
    const auto shader = load_shader("static_draws.comp.spv");
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, compute, shader.get(), "main"};
    pipeline.layout = batch_compute_layout_.get();
    VK_CHECK(vkCreateComputePipelines(device, pipeline_cache_, 1, &pipeline, nullptr,
                                     batch_compute_.put(device, vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(batch_compute_.get()), "Compact static draws");
}

void VulkanRenderer::build_static_batches() {
    batch_count_ = batch_entries_ = 0;
    batch_vertex_bytes_ = batch_index_bytes_ = 0;
    batch_assets_.clear();
    const auto& order = opaque_model_draw_order_;
    if (!batch_compute_.get() || order.size() < 4 || cluster_lod_enabled_ || !model_vertex_stride_) return;
    draw_batches_.assign(editor_model_draws_.size(), UINT32_MAX);
    batch_materials_.assign(scene_metadata_.size(), 0U);
    const char* mode = SDL_getenv("NANE_STATIC_BATCHES");
    const bool force_batches = mode && std::string_view(mode) == "1";
    const auto compatible = [&](const EditorModelDraw& draw) {
        const auto& mesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        return !draw.uses_skinned_pool && !draw.vertex_offset && !draw.tessellation.enabled() &&
               draw.material_descriptor_set && mesh.impostor_type == ImpostorType::off &&
               mesh.material.model == MaterialModel::standard &&
               !(draw.coverage & (material_grass_wind_bit | material_impostor_lighting_bit));
    };
    // Cap additional VRAM. A single asset can be submitted directly from its
    // existing allocations. Distinct assets are packed once at scene upload.
    constexpr VkDeviceSize budget = 64ULL << 20;
    for (std::size_t i = 0; i < order.size() && batch_entries_ < batch_capacity; ) {
        const auto first = order[i];
        const auto& head = editor_model_draws_[first];
        if (!compatible(head)) { ++i; continue; }
        const auto start = i++;
        while (i < order.size() && i - start < std::min(64U, batch_capacity - batch_entries_)) {
            const auto& next = editor_model_draws_[order[i]];
            if (next.coverage != head.coverage || next.opaque_surface != head.opaque_surface || !compatible(next)) break;
            ++i;
        }
        if (i - start < 4) continue;
        bool same_set = true, all_default = true, same_maps = true, one_asset = true;
        std::uint64_t instances = 0;
        const auto& maps = editor_model_assets_[head.asset_index].submeshes[head.submesh_index].sampled_maps;
        for (auto pos = start; pos < i; ++pos) {
            const auto& draw = editor_model_draws_[order[pos]];
            const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
            one_asset &= draw.asset_index == head.asset_index;
            same_set &= draw.material_descriptor_set == head.material_descriptor_set;
            all_default &= part.default_bindings;
            same_maps &= part.sampled_maps == maps;
            instances += draw.instance_count;
        }
        // A long instanced draw already amortizes its bind. RX 6800 A/B:
        // at 16 instances per distinct material the shader lookup cost
        // outweighed compaction. Shared descriptors avoid that lookup.
        const bool shared = same_set || all_default;
        const auto limit = shared ? 384ULL : 16ULL;
        // A single source with different maps saves no VB/IB switches.
        // On the 128-material fixture that path costs more than it saves,
        // even for one copy of the asset.
        // Non-uniform texture tables only pay back their extra GPU work
        // on long draw lists. Keep direct bindings for up to two full blocks.
        const bool small_table = !shared && !same_maps && order.size() <= 2U * 64U;
        if (!force_batches && ((!shared && one_asset) || small_table || instances >= limit * (i - start))) continue;
        batch_lookup_.batches[batch_count_] = {batch_entries_, static_cast<unsigned>(i - start), first,
                                                shared ? 1U : same_maps ? 2U : 0U};
        for (auto pos = start; pos < i; ++pos) {
            const unsigned id = order[pos];
            const auto& draw = editor_model_draws_[id];
            const auto& asset = editor_model_assets_[draw.asset_index];
            const auto& part = asset.submeshes[draw.submesh_index];
            auto found = std::ranges::find(batch_assets_, draw.asset_index, &StaticAsset::index);
            if (found == batch_assets_.end()) {
                if (asset.vertex_buffer.size() > budget || asset.index_buffer.size() > budget ||
                    batch_vertex_bytes_ + batch_index_bytes_ + asset.vertex_buffer.size() + asset.index_buffer.size() > budget) {
                    batch_count_ = 0;
                    return;
                }
                batch_assets_.push_back({draw.asset_index, batch_vertex_bytes_, batch_index_bytes_});
                batch_vertex_bytes_ += asset.vertex_buffer.size();
                batch_index_bytes_ += asset.index_buffer.size();
                found = batch_assets_.end() - 1;
            }
            batch_lookup_.entries[batch_entries_] = {static_cast<unsigned>((id + 2) * model_lod_count),
                static_cast<unsigned>(found->indices / 4), static_cast<unsigned>(found->vertices / model_vertex_stride_), id};
            // 8 bits select the sampler set. 24 bits address vec4s in the
            // bounded arena (4096 records with at most 16 KiB stride).
            const unsigned slot = batch_entries_++ | (part.material_record << 8U);
            std::fill_n(batch_materials_.begin() + draw.first_instance, draw.instance_count, slot);
            draw_batches_[id] = batch_count_;
        }
        ++batch_count_;
    }
}

void VulkanRenderer::prepare_static_batches(VkCommandBuffer cmd, GpuVisibilityFrame& frame) {
    const auto device = context_->device();
    const auto ensure = [&](GpuBuffer& buffer, VkDeviceSize bytes, VkBufferUsageFlags usage, const char* label) {
        if (buffer.size() < bytes)
            buffer.create(*context_, bytes, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                          0, label);
    };
    if (batch_assets_.size() == 1) {
        const auto& asset = editor_model_assets_[batch_assets_.front().index];
        frame.batch_vb = asset.vertex_buffer.handle();
        frame.batch_ib = asset.index_buffer.handle();
    } else {
        ensure(frame.batch_vertices, batch_vertex_bytes_, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, "Static vertex arena");
        ensure(frame.batch_indices, batch_index_bytes_, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, "Static index arena");
        frame.batch_vb = frame.batch_vertices.handle();
        frame.batch_ib = frame.batch_indices.handle();
        for (const auto& item : batch_assets_) {
            const auto& asset = editor_model_assets_[item.index];
            const VkBufferCopy vb{0, item.vertices, asset.vertex_buffer.size()};
            const VkBufferCopy ib{0, item.indices, asset.index_buffer.size()};
            vkCmdCopyBuffer(cmd, asset.vertex_buffer.handle(), frame.batch_vb, 1, &vb);
            vkCmdCopyBuffer(cmd, asset.index_buffer.handle(), frame.batch_ib, 1, &ib);
        }
        const VkMemoryBarrier2 transfer{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
            VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &transfer};
        vkCmdPipelineBarrier2(cmd, &dependency);
    }
    const auto ids = std::as_bytes(std::span{batch_materials_});
    const auto bytes = sizeof(StaticLookup) + ids.size();
    if (frame.batch_lookup.size() < bytes)
        frame.batch_lookup.create(*context_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, "Static draw lookup");
    frame.batch_lookup.write(std::as_bytes(std::span{&batch_lookup_, 1}));
    frame.batch_lookup.write(ids, sizeof(StaticLookup));
    ensure(frame.batch_commands, max_batches * sizeof(unsigned) + batch_entries_ * model_lod_count * sizeof(VkDrawIndexedIndirectCommand),
           VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "Packed static draws");
    const std::array<VkDescriptorBufferInfo, 4> infos{{{editor_material_emissive_factors_.handle(), 0, VK_WHOLE_SIZE},
        {frame.batch_lookup.handle(), 0, VK_WHOLE_SIZE},
        {frame.indirect.handle(), 0, VK_WHOLE_SIZE}, {frame.batch_commands.handle(), 0, VK_WHOLE_SIZE}}};
    std::array<VkWriteDescriptorSet, 4> writes{};
    for (unsigned i = 0; i < writes.size(); ++i)
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.batch_set,
            .dstBinding = 5U+i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]};
    std::array<VkCopyDescriptorSet, std::size_t{4} * 64> copies{};
    for (unsigned base = 0; base < batch_entries_; base += 64) {
        unsigned count = 0;
        for (unsigned i = base; i < std::min(batch_entries_, base+64); ++i) {
            const auto source = editor_model_draws_[batch_lookup_.entries[i].w].material_descriptor_set;
            for (const auto binding : {0U,1U,2U,4U})
                copies[count++] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, source, binding, 0,
                                   frame.batch_set, binding, i, 1};
        }
        vkUpdateDescriptorSets(device, base ? 0U : static_cast<unsigned>(writes.size()), writes.data(), count, copies.data());
    }
    frame.batch_revision = gpu_scene_revision_;
}

void VulkanRenderer::compact_static_draws(VkCommandBuffer command, GpuVisibilityFrame& frame) {
    const auto synchronize = [&](VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
        const VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, stage, access};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
        vkCmdPipelineBarrier2(command, &dependency);
    };
    synchronize(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, batch_compute_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, batch_compute_layout_.get(),
                            0, 1, &frame.batch_set, 0, nullptr);
    vkCmdDispatch(command, batch_count_, 1, 1);
    synchronize(VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}
#endif
} // namespace nane
