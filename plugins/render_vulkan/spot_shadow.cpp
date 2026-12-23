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

bool SpotShadowFrame::overlaps(const Bounds& bounds) const noexcept {
    for (const auto& light : std::span(spots.lights).first(spots.count))
        if (intersects_spot(light, bounds)) return true;
    return false;
}

void SpotShadowFrame::prepare_depth(VulkanContext& context, VkDescriptorSet lighting, unsigned edge, VkFormat format) {
    if (depth.width() == edge && depth.format() == format && allocated_layers >= spots.count) return;
    depth_cache.initialized = false;
    layer_views.clear();
    allocated_layers = spots.count;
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
}

void VulkanRenderer::create_spot_shadows() {
    spot_shadow_ = std::make_unique<SpotShadowPipeline>();
    auto& p = *spot_shadow_;
    VkPhysicalDeviceMaintenance3Properties memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &memory};
    vkGetPhysicalDeviceProperties2(context_->physical_device(), &properties);
    p.max_allocation = memory.maxMemoryAllocationSize;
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
    // same_layers deliberately ignores positions for logging. A depth cache
    // hit additionally requires identical projections, scene and poses.
    if (f.depth_cache.initialized && f.depth_cache.revision == gpu_scene_revision_ &&
        f.versions == versions && f.spots.same_layers(f.depth_cache.previous) &&
        std::equal(f.spots.lights.begin(), f.spots.lights.begin()+f.spots.count,
            f.depth_cache.previous.lights.begin(), [](const auto& a, const auto& b) {
                return a.position_range == b.position_range;
            })) {
        stamp(0);
        stamp(1);
        return;
    }
    f.versions = versions;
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
            // Do not let a city-sized terrain mesh consume the whole budget.
            auto first = mesh.spot_count ? mesh.spot_first : draw.first_index;
            auto count = mesh.spot_count ? mesh.spot_count : draw.index_count;
            for (unsigned i=1; i<model_lod_count && count>3*16384; ++i) {
                if (mesh.lod_count[i]) { first=mesh.lod_first[i]; count=mesh.lod_count[i]; }
            }
            if (!count || (VkDeviceSize(first)+count)*4 > asset.index_buffer.size() ||
                parts >= f.max_parts || count/3 > f.max_triangles - triangles) { ++omitted; continue; }
            ++parts;
            triangles += count/3;
            p.casters[parts-1] = {order,src,index,first,count,draw.vertex_offset,
                                  draw.uses_skinned_pool ? skin_palette_revision_ : 0,
                                  caster,{m.x,m.y,m.z}};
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
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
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
