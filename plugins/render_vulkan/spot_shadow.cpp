#include "vulkan_renderer.hpp"
#include "spot_shadow.hpp"
#include "image_barrier.hpp"
#include <algorithm>
#include <iostream>

namespace nane {

static bool intersects_spot(const SpotShadowSet::Light& light, const Bounds& bounds) noexcept {
    const auto& lamp = light.position_range;
    const auto d = glm::vec3(lamp) - bounds.center;
    const float axial_distance = std::min(lamp.w, d.y + bounds.extent.y);
    if (axial_distance < .04F || d.y - bounds.extent.y > lamp.w) return false;
    const auto gap = glm::max(glm::abs(d) - bounds.extent, glm::vec3(0));
    const float width = axial_distance * light.slope;
    return gap.x*gap.x + gap.z*gap.z <= width*width && glm::dot(gap,gap) <= lamp.w*lamp.w;
}

static bool same_spot_projection(const SpotShadowSet::Light& a, const SpotShadowSet::Light& b) noexcept {
    return a.index == b.index && a.position_range == b.position_range && a.slope == b.slope;
}

static VkImageMemoryBarrier2 make_layer_barrier(
    VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
    std::uint32_t base_layer, std::uint32_t layer_count = 1U) noexcept {
    return VkImageMemoryBarrier2{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
            .baseMipLevel = 0U,
            .levelCount = 1U,
            .baseArrayLayer = base_layer,
            .layerCount = layer_count,
        },
    };
}

bool SpotShadowFrame::overlaps(const Bounds& bounds) const noexcept {
    for (const auto& light : std::span(spots.lights).first(spots.count))
        if (intersects_spot(light, bounds)) return true;
    return false;
}

void SpotShadowFrame::prepare_depth(VulkanContext& context, VkDescriptorSet lighting, unsigned edge,
                                    VkFormat format) {
    if (depth.width() == edge && depth.format() == format && allocated_layers >= spots.count) return;
    depth_cache.initialized = false;
    static_caster_revision = 0;
    layer_views.clear();
    allocated_layers = spots.count;
    // Keep both static and live depth arrays strictly SAMPLED | DEPTH_ATTACHMENT
    // so AMD/NVIDIA drivers preserve TC-compatible HTILE/HiZ compression.
    depth.create_render_target(context, edge, edge, format,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT, VK_FILTER_NEAREST, "Spot shadow depth", allocated_layers);
    {
        layer_views.resize(allocated_layers);
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = depth.image();
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        for (unsigned layer = 0; layer < allocated_layers; ++layer) {
            view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1};
            VK_CHECK(vkCreateImageView(context.device(), &view, nullptr,
                layer_views[layer].put(context.device(), vkDestroyImageView)));
        }
    }
    const VkDescriptorImageInfo sampled{depth.sampler(), depth.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, lighting, 9, 0, 1,
                                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampled};
    vkUpdateDescriptorSets(context.device(), 1, &write, 0, nullptr);
}

bool SpotShadowPipeline::prepare_static_depth(VulkanContext& context, unsigned edge, unsigned layers,
                                              VkFormat format) {
    const VkDeviceSize texel_bytes = format == VK_FORMAT_D16_UNORM ? 2ULL : 4ULL;
    const VkDeviceSize bytes = VkDeviceSize(edge) * VkDeviceSize(edge) * VkDeviceSize(layers) * texel_bytes;
    const bool allowed = restore_pipeline.get() != VK_NULL_HANDLE &&
                         restore_descriptor_set != VK_NULL_HANDLE &&
                         layers > 0 && format != VK_FORMAT_UNDEFINED &&
                         bytes <= max_allocation &&
                         (device_local_memory_bytes == 0 || bytes * 4ULL <= device_local_memory_bytes);
    if (!allowed) {
        if (static_depth.image() != VK_NULL_HANDLE) {
            VK_CHECK(vkDeviceWaitIdle(context.device()));
            static_layer_views.clear();
            static_depth.destroy();
            static_layer_layouts.clear();
            static_allocated_layers = 0;
            static_spots.count = 0;
            static_scene_revision = 0;
            static_caster_revision = 0;
        }
        static_cache_ready = false;
        return false;
    }
    if (static_depth.image() != VK_NULL_HANDLE && static_depth.width() == edge &&
        static_depth.format() == format && static_allocated_layers >= layers) {
        static_cache_ready = true;
        return true;
    }
    if (static_depth.image() != VK_NULL_HANDLE) {
        VK_CHECK(vkDeviceWaitIdle(context.device()));
        static_layer_views.clear();
        static_depth.destroy();
    }
    static_allocated_layers = layers;
    static_depth.create_render_target(
        context, edge, edge, format,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT, VK_FILTER_NEAREST, "Spot shadow static depth", static_allocated_layers);
    static_layer_views.resize(static_allocated_layers);
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = static_depth.image();
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    for (unsigned layer = 0; layer < static_allocated_layers; ++layer) {
        view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1};
        VK_CHECK(vkCreateImageView(context.device(), &view, nullptr,
            static_layer_views[layer].put(context.device(), vkDestroyImageView)));
    }
    const VkDescriptorImageInfo sampled{static_depth.sampler(), static_depth.view(),
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, restore_descriptor_set,
                                     0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampled};
    vkUpdateDescriptorSets(context.device(), 1, &write, 0, nullptr);
    static_layer_layouts.assign(static_allocated_layers, VK_IMAGE_LAYOUT_UNDEFINED);
    static_spots.count = 0;
    static_scene_revision = 0;
    static_caster_revision = 0;
    static_parts_count = 0;
    static_triangles_count = 0;
    static_omitted_count = 0;
    static_cache_ready = true;
    return true;
}

void VulkanRenderer::create_spot_depth_pipeline() {
    auto& p = *spot_shadow_;
    for (const auto format : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
        VkFormatProperties caps{};
        vkGetPhysicalDeviceFormatProperties(context_->physical_device(), format, &caps);
        constexpr auto required = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((caps.optimalTilingFeatures & required) == required) {
            p.depth_format = format;
            break;
        }
    }
    if (p.depth_format == VK_FORMAT_UNDEFINED) {
        std::clog << "No sampleable depth format for raster lamp shadows\n";
        return;
    }
    const auto device = context_->device();
    const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(glm::vec4)};
    const VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                             0, nullptr, 1, &push};
    VK_CHECK(vkCreatePipelineLayout(device, &layout, nullptr, p.depth_layout.put(device, vkDestroyPipelineLayout)));
    const auto shader = load_shader("spot_shadow.vert.spv");
    const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr,
        0, VK_SHADER_STAGE_VERTEX_BIT, shader.get(), "main", nullptr};
    const VkVertexInputBindingDescription bindings[]{
        {0, model_vertex_stride_, VK_VERTEX_INPUT_RATE_VERTEX}, {1, sizeof(RuntimeGpuInstance), VK_VERTEX_INPUT_RATE_INSTANCE}};
    const VkVertexInputAttributeDescription attributes[]{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
        {2, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 16}, {3, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 32}};
    const VkPipelineVertexInputStateCreateInfo vertices{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        nullptr, 0, 2, bindings, 4, attributes};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        nullptr, 0, 1, nullptr, 1, nullptr};
    const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        nullptr, 0, 3, states};
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.F;
    const VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        nullptr, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_GREATER;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.depthAttachmentFormat = p.depth_format;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    info.stageCount = 1;
    info.pStages = &stage;
    info.pVertexInputState = &vertices;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth;
    info.pDynamicState = &dynamic;
    info.layout = p.depth_layout.get();
    VK_CHECK(vkCreateGraphicsPipelines(device, pipeline_cache_, 1, &info, nullptr,
                                        p.depth_pipeline.put(device, vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(p.depth_pipeline.get()), "Raster lamp shadows");

    // Fullscreen shader restore copies static depth into dirty rectangles inside
    // the same DEPTH_ATTACHMENT pass, avoiding TRANSFER_* HTILE decompression.
    const VkDescriptorSetLayoutBinding binding{
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo set_layout_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VK_CHECK(vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr,
        p.restore_set_layout.put(device, vkDestroyDescriptorSetLayout)));
    const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    };
    VK_CHECK(vkCreateDescriptorPool(device, &pool_info, nullptr,
        p.restore_descriptor_pool.put(device, vkDestroyDescriptorPool)));
    const VkDescriptorSetLayout set_layout_handle = p.restore_set_layout.get();
    const VkDescriptorSetAllocateInfo alloc_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = p.restore_descriptor_pool.get(),
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout_handle,
    };
    VK_CHECK(vkAllocateDescriptorSets(device, &alloc_info, &p.restore_descriptor_set));

    const VkPushConstantRange restore_push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(std::uint32_t)};
    const VkPipelineLayoutCreateInfo restore_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout_handle,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &restore_push,
    };
    VK_CHECK(vkCreatePipelineLayout(device, &restore_layout_info, nullptr,
        p.restore_layout.put(device, vkDestroyPipelineLayout)));
    const auto restore_vert = load_shader("fullscreen.vert.spv");
    const auto restore_frag = load_shader("spot_depth_restore.frag.spv");
    const VkPipelineShaderStageCreateInfo restore_stages[]{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,
         restore_vert.get(), "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
         restore_frag.get(), "main", nullptr},
    };
    const VkPipelineVertexInputStateCreateInfo empty_vertices{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkDynamicState restore_dynamic_states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo restore_dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, restore_dynamic_states};
    VkPipelineDepthStencilStateCreateInfo restore_depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    restore_depth.depthTestEnable = restore_depth.depthWriteEnable = VK_TRUE;
    restore_depth.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkGraphicsPipelineCreateInfo restore_info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    restore_info.stageCount = 2;
    restore_info.pStages = restore_stages;
    restore_info.pVertexInputState = &empty_vertices;
    restore_info.pInputAssemblyState = &assembly;
    restore_info.pViewportState = &viewport;
    restore_info.pRasterizationState = &raster;
    restore_info.pMultisampleState = &samples;
    restore_info.pDepthStencilState = &restore_depth;
    restore_info.pDynamicState = &restore_dynamic;
    restore_info.layout = p.restore_layout.get();
    VK_CHECK(vkCreateGraphicsPipelines(device, pipeline_cache_, 1, &restore_info, nullptr,
                                        p.restore_pipeline.put(device, vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(p.restore_pipeline.get()),
                             "Raster lamp static depth restore");
}

void VulkanRenderer::create_spot_shadows() {
    spot_shadow_ = std::make_unique<SpotShadowPipeline>();
    auto& p = *spot_shadow_;
    VkPhysicalDeviceMaintenance3Properties memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &memory};
    vkGetPhysicalDeviceProperties2(context_->physical_device(), &properties);
    p.max_allocation = memory.maxMemoryAllocationSize;
    VkPhysicalDeviceMemoryProperties memory_props{};
    vkGetPhysicalDeviceMemoryProperties(context_->physical_device(), &memory_props);
    p.device_local_memory_bytes = 0;
    for (std::uint32_t i = 0; i < memory_props.memoryHeapCount; ++i) {
        if ((memory_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0U) {
            p.device_local_memory_bytes += memory_props.memoryHeaps[i].size;
        }
    }
    p.dirty_rects.reserve(maximum_local_lights);
    p.stale_layers.reserve(maximum_local_lights);
    p.layer_barriers.reserve(64U);
    p.static_raster_draws.reserve(SpotShadowFrame::max_parts);
    p.layer_dynamic_draws.reserve(SpotShadowFrame::max_parts);
    create_spot_depth_pipeline();
    for (auto& frame : frames_) frame.spot_shadow = std::make_unique<SpotShadowFrame>();
}

void VulkanRenderer::record_spot_shadow(VkCommandBuffer cmd, FrameContext& frame, unsigned timestamp) {
    auto& f = *frame.spot_shadow;
    auto& p = *spot_shadow_;
    const auto edge = f.depth.width();
    auto stamp = [&](unsigned i) {
        if (frame.timestamp_queries)
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, frame.timestamp_queries, timestamp+i);
    };
    f.recorded = true;
    const std::array<std::uint64_t, 4> versions{caster_revision_, runtime_transforms_.revision(),
        skin_palette_revision_, skinned_draw_revision_};
    const bool split = p.static_cache_ready && p.restore_pipeline.get() != VK_NULL_HANDLE &&
                       p.static_depth.image() != VK_NULL_HANDLE &&
                       p.static_depth.width() == edge && p.static_depth.format() == p.depth_format &&
                       p.static_allocated_layers >= f.spots.count;

    const auto same_lights_and_positions = [&] {
        return f.spots.same_layers(f.depth_cache.previous) &&
               std::equal(f.spots.lights.begin(), f.spots.lights.begin() + f.spots.count,
                          f.depth_cache.previous.lights.begin(), [](const auto& a, const auto& b) {
                              return a.position_range == b.position_range;
                          });
    };

    // same_layers deliberately ignores positions for logging. A depth cache
    // hit additionally requires identical projections, scene and poses.
    if (f.depth_cache.initialized && f.depth_cache.revision == gpu_scene_revision_ &&
        (!split || f.static_caster_revision == caster_revision_) &&
        f.versions == versions && same_lights_and_positions()) {
        stamp(0);
        stamp(1);
        return;
    }

    const auto pose_revision_for = [&](const EditorModelDraw& draw) noexcept -> std::uint64_t {
        if (!draw.uses_skinned_pool) return 0U;
        if (const auto slot = find_skinned_slot_index(draw.node_id))
            return skinned_node_slots_[*slot].pose_revision;
        return skin_palette_revision_;
    };

    const auto select_lod_range = [&](const EditorModelDraw& draw, const EditorModelSubmesh& mesh,
                                      unsigned& first, unsigned& count) noexcept {
        // Do not let a city-sized terrain mesh consume the whole budget.
        first = mesh.spot_count ? mesh.spot_first : draw.first_index;
        count = mesh.spot_count ? mesh.spot_count : draw.index_count;
        for (unsigned i = 1; i < model_lod_count && count > 3 * 16384; ++i) {
            if (mesh.lod_count[i]) { first = mesh.lod_first[i]; count = mesh.lod_count[i]; }
        }
    };

    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    if (split) {
        if (p.partition_scene_revision != gpu_scene_revision_ ||
            p.partition_caster_revision != caster_revision_ ||
            p.partition_skinned_draw_revision != skinned_draw_revision_) {
            p.static_draws.clear();
            p.dynamic_draws.clear();
            unsigned order = 0;
            for (const auto index : shadow_model_draw_order_) {
                ++order;
                const auto& draw = editor_model_draws_[index];
                const auto& asset = editor_model_assets_[draw.asset_index];
                const auto& mesh = asset.submeshes[draw.submesh_index];
                if (!asset.ready || !asset.vertex_count || draw.vertex_offset < 0 || !asset.index_buffer ||
                    mesh.material.model == MaterialModel::strand_hair || mesh.material.model == MaterialModel::gpu_grass ||
                    mesh.impostor_sphere.w < 0 || (draw.coverage & material_coverage_alpha_mask_bit)) continue;
                if (draw.static_caster && !draw.uses_skinned_pool)
                    p.static_draws.push_back({order, index});
                else
                    p.dynamic_draws.push_back({order, index});
            }
            p.partition_scene_revision = gpu_scene_revision_;
            p.partition_caster_revision = caster_revision_;
            p.partition_skinned_draw_revision = skinned_draw_revision_;
        }

        const bool static_scene_changed =
            p.static_scene_revision != gpu_scene_revision_ || p.static_caster_revision != caster_revision_;
        p.stale_layers.resize(f.spots.count);
        bool any_static_bake = false;
        for (unsigned i = 0; i < f.spots.count; ++i) {
            const bool stale = static_scene_changed || i >= p.static_spots.count ||
                               p.static_layer_layouts[i] == VK_IMAGE_LAYOUT_UNDEFINED ||
                               !same_spot_projection(f.spots.lights[i], p.static_spots.lights[i]);
            p.stale_layers[i] = stale ? 1U : 0U;
            any_static_bake |= stale;
        }

        // Collect only dynamic/skinned casters (typically a few dozen draws).
        unsigned dyn_parts = 0, dyn_triangles = 0, dyn_omitted = 0, deformed = 0;
        for (const auto& entry : p.dynamic_draws) {
            const auto& draw = editor_model_draws_[entry.draw_index];
            const auto& asset = editor_model_assets_[draw.asset_index];
            const auto& mesh = asset.submeshes[draw.submesh_index];
            const auto& vertices = draw.uses_skinned_pool ? skinned_vertex_pool_[skinning_pool_parity_] : asset.vertex_buffer;
            if (!vertices || (VkDeviceSize(draw.vertex_offset) + asset.vertex_count) * model_vertex_stride_ > vertices.size())
                continue;
            const std::uint64_t pose = pose_revision_for(draw);
            for (auto src = draw.first_instance; src < draw.first_instance + draw.instance_count; ++src) {
                const auto& inst = editor_scene_instances_[src];
                const auto id = scene_metadata_[src].id;
                const auto m = id && runtime_transforms_.contains(id) ? runtime_transforms_.current(id)
                    : TransformRows{inst.model_row_0, inst.model_row_1, inst.model_row_2};
                const auto bounds = src < visibility_sources_.size()
                    ? Bounds{glm::vec3(visibility_sources_[src].center), glm::vec3(visibility_sources_[src].extent)}
                    : scene_metadata_[src].local_bounds;
                const Bounds caster = transform_bounds(bounds, m.x, m.y, m.z);
                if (!f.overlaps(caster)) continue;
                unsigned first = 0, count = 0;
                select_lod_range(draw, mesh, first, count);
                if (!count || (VkDeviceSize(first) + count) * 4 > asset.index_buffer.size() ||
                    dyn_parts >= f.max_parts || count / 3 > f.max_triangles - dyn_triangles) {
                    ++dyn_omitted;
                    continue;
                }
                p.casters[dyn_parts] = {entry.order, src, entry.draw_index, first, count, draw.vertex_offset,
                                        pose, caster, {m.x, m.y, m.z}};
                p.raster_draws[dyn_parts] = {vertices.handle(), asset.index_buffer.handle(), first, count,
                                             caster, draw.vertex_offset, src, false};
                if (draw.uses_skinned_pool) ++deformed;
                ++dyn_parts;
                dyn_triangles += count / 3;
            }
        }

        const bool force_full_reset = f.static_caster_revision != caster_revision_;
        const auto prior_layout = f.depth_cache.initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                            : VK_IMAGE_LAYOUT_UNDEFINED;
        p.dirty_rects.resize(f.spots.count);
        f.depth_cache.update(f.spots, edge, gpu_scene_revision_, std::span(p.casters).first(dyn_parts),
                             std::span(p.dirty_rects).first(f.spots.count), force_full_reset);
        f.static_caster_revision = caster_revision_;
        f.versions = versions;

        bool any_dirty_rect = false;
        for (unsigned i = 0; i < f.spots.count; ++i) {
            if (!p.dirty_rects[i].empty()) { any_dirty_rect = true; break; }
        }

        if (!any_static_bake && !any_dirty_rect) {
            if (!p.reported_spots.same_layers(f.spots) || p.reported_size != edge) {
                std::clog << "Raster spots " << f.spots.count << " layers";
                for (unsigned i = 0; i < f.spots.count; ++i) std::clog << " " << f.spots.lights[i].index;
                std::clog << " size " << edge << " parts " << (p.static_parts_count + dyn_parts)
                          << " static " << p.static_parts_count << " dynamic " << dyn_parts
                          << " skinned " << deformed
                          << " triangles " << (p.static_triangles_count + dyn_triangles)
                          << " omitted " << (p.static_omitted_count + dyn_omitted) << '\n';
                p.reported_spots.assign(f.spots);
                p.reported_size = edge;
            }
            stamp(0);
            stamp(1);
            return;
        }

        stamp(0);

        const VkViewport viewport{0, 0, float(edge), float(edge), 0, 1};
        const VkBuffer transforms = frame.scene_instance_buffer.handle();
        constexpr VkDeviceSize base = 0;

        if (any_static_bake) {
            p.static_raster_draws.clear();
            unsigned static_triangles = 0, static_omitted = 0;
            const auto overlaps_stale = [&](const Bounds& bounds) noexcept {
                for (unsigned i = 0; i < f.spots.count; ++i)
                    if (p.stale_layers[i] && intersects_spot(f.spots.lights[i], bounds)) return true;
                return false;
            };
            for (const auto& entry : p.static_draws) {
                const auto& draw = editor_model_draws_[entry.draw_index];
                const auto& asset = editor_model_assets_[draw.asset_index];
                const auto& mesh = asset.submeshes[draw.submesh_index];
                const auto& vertices = asset.vertex_buffer;
                if (!vertices || (VkDeviceSize(draw.vertex_offset) + asset.vertex_count) * model_vertex_stride_ > vertices.size())
                    continue;
                for (auto src = draw.first_instance; src < draw.first_instance + draw.instance_count; ++src) {
                    const Bounds caster = world_bounds_[src];
                    if (!overlaps_stale(caster)) continue;
                    unsigned first = 0, count = 0;
                    select_lod_range(draw, mesh, first, count);
                    if (!count || (VkDeviceSize(first) + count) * 4 > asset.index_buffer.size() ||
                        p.static_raster_draws.size() >= f.max_parts ||
                        count / 3 > f.max_triangles - static_triangles) {
                        ++static_omitted;
                        continue;
                    }
                    const auto& inst = editor_scene_instances_[src];
                    const auto id = scene_metadata_[src].id;
                    const auto m = id && runtime_transforms_.contains(id) ? runtime_transforms_.current(id)
                        : TransformRows{inst.model_row_0, inst.model_row_1, inst.model_row_2};
                    const bool closed = mesh.closed_shadow_shell &&
                        !(draw.coverage & material_coverage_two_sided_bit) &&
                        first == mesh.first_index && count == mesh.index_count &&
                        glm::dot(glm::vec3(m.x), glm::cross(glm::vec3(m.y), glm::vec3(m.z))) > 0.F;
                    p.static_raster_draws.push_back({vertices.handle(), asset.index_buffer.handle(),
                                                     first, count, caster, draw.vertex_offset, src, closed});
                    static_triangles += count / 3;
                }
            }
            p.static_parts_count = static_cast<unsigned>(p.static_raster_draws.size());
            p.static_triangles_count = static_triangles;
            p.static_omitted_count = static_omitted;

            p.layer_barriers.clear();
            for (unsigned i = 0; i < f.spots.count; ++i) {
                if (!p.stale_layers[i]) continue;
                const bool was_valid = p.static_layer_layouts[i] != VK_IMAGE_LAYOUT_UNDEFINED;
                p.layer_barriers.push_back(make_layer_barrier(
                    p.static_depth.image(), p.static_layer_layouts[i], VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    was_valid ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_NONE,
                    was_valid ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_NONE,
                    tests,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    i));
            }
            if (!p.layer_barriers.empty()) {
                const VkDependencyInfo dep{
                    .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                    .imageMemoryBarrierCount = static_cast<std::uint32_t>(p.layer_barriers.size()),
                    .pImageMemoryBarriers = p.layer_barriers.data(),
                };
                vkCmdPipelineBarrier2(cmd, &dep);
            }

            VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.clearValue.depthStencil = {0.F, 0};
            VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rendering.renderArea = {{0, 0}, {edge, edge}};
            rendering.layerCount = 1;
            rendering.pDepthAttachment = &attachment;

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_pipeline.get());
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &rendering.renderArea);
            vkCmdBindVertexBuffers(cmd, 1, 1, &transforms, &base);
            VkBuffer last_vertex{}, last_index{};
            VkCullModeFlags last_cull = ~0U;

            for (unsigned i = 0; i < f.spots.count; ++i) {
                if (!p.stale_layers[i]) continue;
                attachment.imageView = p.static_layer_views[i].get();
                vkCmdBeginRendering(cmd, &rendering);
                const auto& lamp = f.spots.lights[i];
                const glm::vec4 projection{glm::vec3(lamp.position_range), 1.F / lamp.slope};
                vkCmdPushConstants(cmd, p.depth_layout.get(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(projection), &projection);
                unsigned first = 0, count = 0, source = 0, instances = 0;
                int vertex_offset = 0;
                const auto flush = [&] {
                    if (instances) vkCmdDrawIndexed(cmd, count, instances, first, vertex_offset, source);
                    instances = 0;
                };
                for (const auto& draw : p.static_raster_draws) {
                    if (!intersects_spot(lamp, draw.bounds)) continue;
                    const VkCullModeFlags cull = draw.closed &&
                        lamp.position_range.y - draw.bounds.center.y > draw.bounds.extent.y + .04F
                        ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
                    if (instances && last_cull == cull && last_vertex == draw.vertex && last_index == draw.index &&
                        first == draw.first && count == draw.count && vertex_offset == draw.offset && source + instances == draw.source) {
                        ++instances;
                        continue;
                    }
                    flush();
                    if (last_cull != cull) { vkCmdSetCullMode(cmd, cull); last_cull = cull; }
                    if (draw.vertex != last_vertex) {
                        last_vertex = draw.vertex;
                        constexpr VkDeviceSize zero = 0;
                        vkCmdBindVertexBuffers(cmd, 0, 1, &last_vertex, &zero);
                    }
                    if (draw.index != last_index) {
                        last_index = draw.index;
                        vkCmdBindIndexBuffer(cmd, last_index, 0, VK_INDEX_TYPE_UINT32);
                    }
                    first = draw.first;
                    count = draw.count;
                    vertex_offset = draw.offset;
                    source = draw.source;
                    instances = 1;
                }
                flush();
                vkCmdEndRendering(cmd);
            }

            p.layer_barriers.clear();
            for (unsigned i = 0; i < f.spots.count; ++i) {
                if (!p.stale_layers[i]) continue;
                p.layer_barriers.push_back(make_layer_barrier(
                    p.static_depth.image(), VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, tests,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, i));
                p.static_layer_layouts[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            for (unsigned j = f.spots.count; j < p.static_allocated_layers; ++j) {
                if (p.static_layer_layouts[j] != VK_IMAGE_LAYOUT_UNDEFINED) continue;
                p.layer_barriers.push_back(make_layer_barrier(
                    p.static_depth.image(), VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, j));
                p.static_layer_layouts[j] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            if (!p.layer_barriers.empty()) {
                const VkDependencyInfo dep{
                    .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                    .imageMemoryBarrierCount = static_cast<std::uint32_t>(p.layer_barriers.size()),
                    .pImageMemoryBarriers = p.layer_barriers.data(),
                };
                vkCmdPipelineBarrier2(cmd, &dep);
            }
            p.static_spots.assign(f.spots);
            p.static_scene_revision = gpu_scene_revision_;
            p.static_caster_revision = caster_revision_;
        }

        if (!p.reported_spots.same_layers(f.spots) || p.reported_size != edge) {
            std::clog << "Raster spots " << f.spots.count << " layers";
            for (unsigned i = 0; i < f.spots.count; ++i) std::clog << " " << f.spots.lights[i].index;
            std::clog << " size " << edge << " parts " << (p.static_parts_count + dyn_parts)
                      << " static " << p.static_parts_count << " dynamic " << dyn_parts
                      << " skinned " << deformed
                      << " triangles " << (p.static_triangles_count + dyn_triangles)
                      << " omitted " << (p.static_omitted_count + dyn_omitted) << '\n';
            p.reported_spots.assign(f.spots);
            p.reported_size = edge;
        }

        // Transition only dirty layers (or the entire array on first use out of UNDEFINED).
        const bool first_use = prior_layout == VK_IMAGE_LAYOUT_UNDEFINED;
        p.layer_barriers.clear();
        if (first_use) {
            p.layer_barriers.push_back(make_layer_barrier(
                f.depth.image(), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                0U, f.allocated_layers));
        } else {
            for (unsigned i = 0; i < f.spots.count; ++i) {
                if (p.dirty_rects[i].empty()) continue;
                p.layer_barriers.push_back(make_layer_barrier(
                    f.depth.image(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, tests,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    i));
            }
        }
        if (!p.layer_barriers.empty()) {
            const VkDependencyInfo dep{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .imageMemoryBarrierCount = static_cast<std::uint32_t>(p.layer_barriers.size()),
                .pImageMemoryBarriers = p.layer_barriers.data(),
            };
            vkCmdPipelineBarrier2(cmd, &dep);
        }

        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.layerCount = 1;
        rendering.pDepthAttachment = &attachment;
        vkCmdSetViewport(cmd, 0, 1, &viewport);

        for (unsigned i = 0; i < f.spots.count; ++i) {
            const auto& dirty = p.dirty_rects[i];
            if (dirty.empty()) continue;
            const auto& lamp = f.spots.lights[i];
            p.layer_dynamic_draws.clear();
            for (unsigned d = 0; d < dyn_parts; ++d) {
                const auto& bounds = p.raster_draws[d].bounds;
                if (!intersects_spot(lamp, bounds)) continue;
                const auto region = spot_region(lamp, bounds, edge);
                if (dirty.intersects(region)) p.layer_dynamic_draws.push_back({d, region});
            }

            const auto area = dirty.bounds();
            rendering.renderArea = {{static_cast<int>(area.left), static_cast<int>(area.top)},
                                    {area.right - area.left, area.bottom - area.top}};
            attachment.loadOp = (first_use || dirty.is_full(edge))
                ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.imageView = f.layer_views[i].get();
            vkCmdBeginRendering(cmd, &rendering);

            // Sub-pass 1: restore static depth inside dirty rectangles only.
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.restore_pipeline.get());
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.restore_layout.get(),
                                    0, 1, &p.restore_descriptor_set, 0, nullptr);
            const std::uint32_t layer_index = i;
            vkCmdPushConstants(cmd, p.restore_layout.get(), VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(layer_index), &layer_index);
            for (unsigned r = 0; r < dirty.count; ++r) {
                const auto rect = dirty.rects[r];
                if (rect.empty()) continue;
                const VkRect2D scissor{{static_cast<int>(rect.left), static_cast<int>(rect.top)},
                                       {rect.right - rect.left, rect.bottom - rect.top}};
                vkCmdSetScissor(cmd, 0, 1, &scissor);
                vkCmdDraw(cmd, 3, 1, 0, 0);
            }

            // Sub-pass 2: render overlapping dynamic casters in the same pass.
            if (!p.layer_dynamic_draws.empty()) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_pipeline.get());
                vkCmdBindVertexBuffers(cmd, 1, 1, &transforms, &base);
                vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
                const glm::vec4 projection{glm::vec3(lamp.position_range), 1.F / lamp.slope};
                vkCmdPushConstants(cmd, p.depth_layout.get(), VK_SHADER_STAGE_VERTEX_BIT,
                                   0, sizeof(projection), &projection);
                VkBuffer last_vertex{}, last_index{};
                for (unsigned r = 0; r < dirty.count; ++r) {
                    const auto rect = dirty.rects[r];
                    if (rect.empty()) continue;
                    const VkRect2D scissor{{static_cast<int>(rect.left), static_cast<int>(rect.top)},
                                           {rect.right - rect.left, rect.bottom - rect.top}};
                    vkCmdSetScissor(cmd, 0, 1, &scissor);
                    unsigned first = 0, count = 0, source = 0, instances = 0;
                    int vertex_offset = 0;
                    const auto flush = [&] {
                        if (instances) vkCmdDrawIndexed(cmd, count, instances, first, vertex_offset, source);
                        instances = 0;
                    };
                    for (const auto& item : p.layer_dynamic_draws) {
                        if (!rect.intersects(item.region)) continue;
                        const auto& draw = p.raster_draws[item.draw_pos];
                        if (instances && last_vertex == draw.vertex && last_index == draw.index &&
                            first == draw.first && count == draw.count && vertex_offset == draw.offset &&
                            source + instances == draw.source) {
                            ++instances;
                            continue;
                        }
                        flush();
                        if (draw.vertex != last_vertex) {
                            last_vertex = draw.vertex;
                            constexpr VkDeviceSize zero = 0;
                            vkCmdBindVertexBuffers(cmd, 0, 1, &last_vertex, &zero);
                        }
                        if (draw.index != last_index) {
                            last_index = draw.index;
                            vkCmdBindIndexBuffer(cmd, last_index, 0, VK_INDEX_TYPE_UINT32);
                        }
                        first = draw.first;
                        count = draw.count;
                        vertex_offset = draw.offset;
                        source = draw.source;
                        instances = 1;
                    }
                    flush();
                }
            }
            vkCmdEndRendering(cmd);
        }

        p.layer_barriers.clear();
        if (first_use) {
            p.layer_barriers.push_back(make_layer_barrier(
                f.depth.image(), VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                0U, f.allocated_layers));
        } else {
            for (unsigned i = 0; i < f.spots.count; ++i) {
                if (p.dirty_rects[i].empty()) continue;
                p.layer_barriers.push_back(make_layer_barrier(
                    f.depth.image(), VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, tests,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    i));
            }
        }
        if (!p.layer_barriers.empty()) {
            const VkDependencyInfo dep{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .imageMemoryBarrierCount = static_cast<std::uint32_t>(p.layer_barriers.size()),
                .pImageMemoryBarriers = p.layer_barriers.data(),
            };
            vkCmdPipelineBarrier2(cmd, &dep);
        }
        // Restore set 2 (lighting) on the main graphics pipeline layout since
        // restore_layout disturbed incompatible descriptor bindings.
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                                2U, 1U, &frame.lighting_descriptor_set, 0U, nullptr);
        stamp(1);
        return;
    }

    // Fallback unified path (when restore pipeline or VRAM budget prevent a shared static snapshot).
    f.versions = versions;
    f.static_caster_revision = caster_revision_;
    unsigned parts = 0, triangles = 0, omitted = 0;
    unsigned deformed = 0;
    // Submit opaque model triangles, including the live skinning pool. Thin
    // alpha cards need an opacity test and must not become solid rectangles.
    unsigned order = 0;
    for (auto index : shadow_model_draw_order_) {
        ++order;
        const auto& draw = editor_model_draws_[index];
        const auto& asset = editor_model_assets_[draw.asset_index];
        const auto& mesh = asset.submeshes[draw.submesh_index];
        if (!asset.ready || !asset.vertex_count || draw.vertex_offset < 0 ||
            mesh.material.model == MaterialModel::strand_hair || mesh.material.model == MaterialModel::gpu_grass ||
            mesh.impostor_sphere.w < 0 || (draw.coverage & material_coverage_alpha_mask_bit)) continue;
        const auto& vertices = draw.uses_skinned_pool ? skinned_vertex_pool_[skinning_pool_parity_] : asset.vertex_buffer;
        if (!vertices || !asset.index_buffer ||
            (VkDeviceSize(draw.vertex_offset) + asset.vertex_count)*model_vertex_stride_ > vertices.size()) continue;
        const std::uint64_t pose = pose_revision_for(draw);
        for (auto src = draw.first_instance; src < draw.first_instance + draw.instance_count; ++src) {
            Bounds caster{};
            if (draw.static_caster) {
                caster = world_bounds_[src];
                if (!f.overlaps(caster)) continue;
            }
            const auto& inst = editor_scene_instances_[src];
            const auto id = scene_metadata_[src].id;
            const auto m = id && runtime_transforms_.contains(id) ? runtime_transforms_.current(id)
                : TransformRows{inst.model_row_0, inst.model_row_1, inst.model_row_2};
            if (!draw.static_caster) {
                const auto bounds = src < visibility_sources_.size()
                    ? Bounds{glm::vec3(visibility_sources_[src].center),glm::vec3(visibility_sources_[src].extent)}
                    : scene_metadata_[src].local_bounds;
                caster = transform_bounds(bounds,m.x,m.y,m.z);
                if (!f.overlaps(caster)) continue;
            }
            unsigned first = 0, count = 0;
            select_lod_range(draw, mesh, first, count);
            if (!count || (VkDeviceSize(first)+count)*4 > asset.index_buffer.size() ||
                parts >= f.max_parts || count/3 > f.max_triangles - triangles) { ++omitted; continue; }
            ++parts;
            triangles += count/3;
            p.casters[parts-1] = {order,src,index,first,count,draw.vertex_offset,
                                  pose, caster,{m.x,m.y,m.z}};
            if (draw.uses_skinned_pool) ++deformed;
            p.raster_draws[parts-1] = {vertices.handle(), asset.index_buffer.handle(), first, count,
                                       caster, draw.vertex_offset, src,
                mesh.closed_shadow_shell && draw.static_caster && !(draw.coverage & material_coverage_two_sided_bit) &&
                first == mesh.first_index && count == mesh.index_count &&
                glm::dot(glm::vec3(m.x),glm::cross(glm::vec3(m.y),glm::vec3(m.z))) > 0.F};
        }
    }
    if (!p.reported_spots.same_layers(f.spots) || p.reported_size != edge) {
        std::clog << "Raster spots " << f.spots.count << " layers";
        for (unsigned i = 0; i < f.spots.count; ++i) std::clog << " " << f.spots.lights[i].index;
        std::clog << " size " << edge << " parts " << parts << " skinned " << deformed
                  << " triangles " << triangles << " omitted " << omitted << '\n';
        p.reported_spots.assign(f.spots);
        p.reported_size = edge;
    }
    const auto prior_layout = f.depth_cache.initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                        : VK_IMAGE_LAYOUT_UNDEFINED;
    const auto regions = std::span(p.regions).first(f.spots.count);
    f.depth_cache.update(f.spots,edge,gpu_scene_revision_,std::span(p.casters).first(parts),regions);
    if (std::ranges::all_of(regions, &SpotRegion::empty)) {
        // The frame fence has retired the previous read of this image. Keep
        // the normal query and queue submission contract on a complete hit.
        stamp(0);
        stamp(1);
        return;
    }
    stamp(0);
    transition_image(cmd, f.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT, prior_layout,
                     VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0, tests,
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                     0, 1, f.allocated_layers);
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.depthStencil = {0.F, 0};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.layerCount = 1;
    rendering.pDepthAttachment = &attachment;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_pipeline.get());
    const VkViewport viewport{0, 0, float(edge), float(edge), 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkBuffer last_vertex{}, last_index{};
    const VkBuffer transforms = frame.scene_instance_buffer.handle();
    constexpr VkDeviceSize base = 0;
    vkCmdBindVertexBuffers(cmd, 1, 1, &transforms, &base);
    VkCullModeFlags last_cull = ~0U;
    for (unsigned i = 0; i < f.spots.count; ++i) {
        const auto area = regions[i];
        if (area.empty()) continue;
        // CLEAR only inside renderArea. Replay all overlapping casters,
        // including the static background uncovered by a moving object.
        rendering.renderArea = {{static_cast<int>(area.left),static_cast<int>(area.top)},
                                {area.right-area.left,area.bottom-area.top}};
        vkCmdSetScissor(cmd, 0, 1, &rendering.renderArea);
        attachment.imageView = f.layer_views[i].get();
        vkCmdBeginRendering(cmd, &rendering);
        const auto& lamp = f.spots.lights[i];
        const glm::vec4 projection{glm::vec3(lamp.position_range), 1.F/lamp.slope};
        vkCmdPushConstants(cmd, p.depth_layout.get(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(projection), &projection);
        unsigned first = 0, count = 0, source = 0, instances = 0;
        int vertex_offset = 0;
        const auto flush = [&] {
            if (instances) vkCmdDrawIndexed(cmd, count, instances, first, vertex_offset, source);
            instances = 0;
        };
        for (const auto& draw : std::span(p.raster_draws).first(parts)) {
            if (!intersects_spot(lamp, draw.bounds) ||
                !area.intersects(spot_region(lamp,draw.bounds,edge))) continue;
            const VkCullModeFlags cull = draw.closed &&
                lamp.position_range.y - draw.bounds.center.y > draw.bounds.extent.y + .04F
                ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
            if (instances && last_cull == cull && last_vertex == draw.vertex && last_index == draw.index &&
                first == draw.first && count == draw.count && vertex_offset == draw.offset && source + instances == draw.source) {
                ++instances;
                continue;
            }
            flush();
            if (last_cull != cull) { vkCmdSetCullMode(cmd, cull); last_cull = cull; }
            if (draw.vertex != last_vertex) {
                last_vertex = draw.vertex;
                constexpr VkDeviceSize zero = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &last_vertex, &zero);
            }
            if (draw.index != last_index) {
                last_index = draw.index;
                vkCmdBindIndexBuffer(cmd, last_index, 0, VK_INDEX_TYPE_UINT32);
            }
            first = draw.first;
            count = draw.count;
            vertex_offset = draw.offset;
            source = draw.source;
            instances = 1;
        }
        flush();
        vkCmdEndRendering(cmd);
    }
    transition_image(cmd, f.depth.image(), VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                     0, 1, f.allocated_layers);
    stamp(1);
}
} // namespace nane
