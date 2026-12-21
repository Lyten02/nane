#pragma once
#include "device_object.hpp"
#include "frame_context.hpp"
#include "snow_surface.hpp"
#include <cstring>

namespace nane {

// One copy of both the persistent field and the generated draw per frame.
// No dispatch needs data written by another frame. The CPU never waits on
// the indirect count; the statistics copy is consumed at the normal fence.
struct SnowMesher {
    static constexpr unsigned n=ContactSnowGrid::width, side=(n-1)/2, near_side=64;
    static_assert(n==385 && sizeof(SnowPrint)==8 && offsetof(SnowPrint,detail)==6);
    // 5 indirect words, triangle counter, then the subdivision level per block.
    static constexpr VkDeviceSize first_index=(6+side*side)*sizeof(unsigned);
    // A coarse fan has <= 8 triangles of four indices each. A refined
    // block or its immediate neighbour has at most 24 (or 90 strip words).
    static constexpr unsigned index_limit=32*side*side+64*(near_side+2)*(near_side+2);
    static constexpr unsigned patch_start=n*n+near_side*near_side*49;
    struct Slot {
        GpuBuffer cells,vertices,order,stats;
        GpuBuffer base;
        std::array<GpuBuffer,3> inputs;
        std::array<std::uint64_t,3> applied{};
        void patches(VkCommandBuffer cmd,const SnowSurface& snow) const {
            constexpr VkDeviceSize zero{};
            const VkBuffer vb=vertices.handle();
            vkCmdBindVertexBuffers(cmd,0,1,&vb,&zero);
            for(unsigned i=1;i<3;++i) {
                const auto count=snow.packets()[i].patches;
                const auto start=patch_start+(i==1?0:SnowPatch::fixed_limit*SnowPatch::count);
                if(count) vkCmdDrawIndexed(cmd,count*SnowSurface::patch_stride-1,1,SnowSurface::patch_first,
                                           static_cast<int>(start),0);
            }
        }
        VkDescriptorSet set{};
        std::uint64_t revision{};
        bool pending{};
        void collect(SnowSurface& snow) {
            if (!pending) return;
            const auto bytes=stats.read_completed_bytes(sizeof(unsigned));
            unsigned faces{};
            std::memcpy(&faces,bytes.data(),sizeof(faces));
            if (snow.computed()) snow.completed_mesh(faces);
            pending=false;
        }
        void draw(VkCommandBuffer cmd) const {
            constexpr VkDeviceSize zero{};
            const VkBuffer vb=vertices.handle();
            vkCmdBindVertexBuffers(cmd,0,1,&vb,&zero);
            vkCmdBindIndexBuffer(cmd,order.handle(),first_index,VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexedIndirect(cmd,order.handle(),0,1,sizeof(VkDrawIndexedIndirectCommand));
        }
    };
    std::array<Slot,max_frames_in_flight> slots{};
    DeviceObject<VkDescriptorSetLayout> bindings;
    DeviceObject<VkPipelineLayout> layout;
    DeviceObject<VkDescriptorPool> pool;
    DeviceObject<VkPipeline> pipeline;
    DeviceObject<VkPipeline> program;
    struct Push { glm::vec2 corner; float spacing; unsigned stage; };
    static_assert(sizeof(Push)==16);
    void init(VulkanContext& context,VkPipelineCache cache,VkShaderModule shader,VkShaderModule work=VK_NULL_HANDLE) {
        const auto dev=context.device();
        const auto storage=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        const unsigned count=work?7U:3U;
        std::array<VkDescriptorSetLayoutBinding,7> entries{};
        for (unsigned i=0;i<count;++i) entries[i]={i,storage,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
        const VkDescriptorSetLayoutCreateInfo b{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount=count,.pBindings=entries.data()};
        VK_CHECK(vkCreateDescriptorSetLayout(dev,&b,nullptr,bindings.put(dev,vkDestroyDescriptorSetLayout)));
        const auto set_layout=bindings.get();
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(Push)};
        const VkPipelineLayoutCreateInfo l{.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount=1,.pSetLayouts=&set_layout,.pushConstantRangeCount=1,.pPushConstantRanges=&range};
        VK_CHECK(vkCreatePipelineLayout(dev,&l,nullptr,layout.put(dev,vkDestroyPipelineLayout)));
        const VkComputePipelineCreateInfo p{.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,
                    .module=shader,.pName="main"},.layout=layout.get()};
        VK_CHECK(vkCreateComputePipelines(dev,cache,1,&p,nullptr,pipeline.put(dev,vkDestroyPipeline)));
        if(work) {
            auto effect=p;
            effect.stage.module=work;
            VK_CHECK(vkCreateComputePipelines(dev,cache,1,&effect,nullptr,program.put(dev,vkDestroyPipeline)));
            context.set_debug_name(VK_OBJECT_TYPE_PIPELINE,handle_value(program.get()),"Project snow contacts and patches");
        }
        const VkDescriptorPoolSize size{storage,count*max_frames_in_flight};
        const VkDescriptorPoolCreateInfo pool_info{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets=max_frames_in_flight,.poolSizeCount=1,.pPoolSizes=&size};
        VK_CHECK(vkCreateDescriptorPool(dev,&pool_info,nullptr,pool.put(dev,vkDestroyDescriptorPool)));
        context.set_debug_name(VK_OBJECT_TYPE_PIPELINE,handle_value(pipeline.get()),"Snow grid generation");
        context.set_debug_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT,handle_value(layout.get()),"Snow compute layout");
        context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_POOL,handle_value(pool.get()),"Snow compute pool");
        context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,handle_value(set_layout),"Snow compute bindings");
        for (auto& slot:slots) {
            constexpr auto gpu=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            constexpr auto ssbo=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            slot.cells.create(context,n*n*sizeof(SnowPrint),ssbo|VK_BUFFER_USAGE_TRANSFER_DST_BIT,gpu,0,"Snow heights");
            const std::size_t extra=work?(SnowPatch::fixed_limit+SnowPatch::moving_limit)*SnowPatch::count:0;
            slot.vertices.create(context,(patch_start+extra)*sizeof(TerrainVertex),
                                 ssbo|VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,gpu,0,"Snow adaptive grid");
            slot.order.create(context,first_index+index_limit*sizeof(unsigned),ssbo|VK_BUFFER_USAGE_INDEX_BUFFER_BIT|
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                gpu,0,"Snow indirect strips");
            slot.stats.create(context,sizeof(unsigned),VK_BUFFER_USAGE_TRANSFER_DST_BIT,VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT,"Snow triangle statistics");
            const VkDescriptorSetAllocateInfo alloc{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool=pool.get(),.descriptorSetCount=1,.pSetLayouts=&set_layout};
            VK_CHECK(vkAllocateDescriptorSets(dev,&alloc,&slot.set));
            context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,handle_value(slot.set),"Snow compute frame");
            std::array<VkBuffer,7> buffers{slot.cells.handle(),slot.vertices.handle(),slot.order.handle()};
            if(work) {
                for(unsigned i=0;i<3;++i) {
                    slot.inputs[i].create(context,SnowWork::capacity[i],ssbo,VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT,"Snow work packet");
                    buffers[std::size_t{3}+i]=slot.inputs[i].handle();
                }
                slot.base.create(context,n*n*sizeof(SnowPrint),ssbo|VK_BUFFER_USAGE_TRANSFER_DST_BIT,gpu,0,"Undisturbed snow");
                buffers[6]=slot.base.handle();
            }
            std::array<VkDescriptorBufferInfo,7> info{};
            std::array<VkWriteDescriptorSet,7> writes{};
            for (unsigned i=0;i<count;++i) {
                info[i]={buffers[i],0,VK_WHOLE_SIZE};
                writes[i]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=slot.set,.dstBinding=i,
                           .descriptorCount=1,.descriptorType=storage,.pBufferInfo=&info[i]};
            }
            vkUpdateDescriptorSets(dev,count,writes.data(),0,nullptr);
        }
    }
    void record(VkCommandBuffer cmd,unsigned index,const SnowSurface& snow,GpuBuffer& staging) {
        auto& slot=slots[index];
        if (!snow.computed()) {slot.revision=0;return;}
        std::size_t first=0;
        const auto data=snow.changed_samples(slot.revision,first);
        const bool custom=snow.programmed();
        const auto& packets=snow.packets();
        const bool mesh=!data.empty() || (custom && packets[0].revision!=slot.applied[0]);
        const bool fixed=custom && packets[1].revision!=slot.applied[1];
        const bool moving=custom && packets[2].revision!=slot.applied[2];
        if(!mesh && !fixed && !moving) return;
        // The CPU bed region is unused while the compute grid is active.
        // Patch batches occupy a disjoint tail of the same frame allocation.
        static_assert(n*n*sizeof(SnowPrint)<SnowSurface::count*sizeof(TerrainVertex));
        if(!data.empty()) {
            staging.write(std::as_bytes(data));
            const VkBufferCopy copy{0,first*sizeof(SnowPrint),data.size_bytes()};
            vkCmdCopyBuffer(cmd,staging.handle(),custom?slot.base.handle():slot.cells.handle(),1,&copy);
        }
        constexpr std::array initial{0U,1U,0U,0U,0U,0U};
        if(mesh) vkCmdUpdateBuffer(cmd,slot.order.handle(),0,sizeof(initial),initial.data());
        const auto barrier=[&](VkPipelineStageFlags2 from,VkAccessFlags2 writes,VkPipelineStageFlags2 to,VkAccessFlags2 reads) {
            const VkMemoryBarrier2 sync{.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,.srcStageMask=from,
                .srcAccessMask=writes,.dstStageMask=to,.dstAccessMask=reads};
            const VkDependencyInfo dep{.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&sync};
            vkCmdPipelineBarrier2(cmd,&dep);
        };
        constexpr auto compute=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto rw=VK_ACCESS_2_SHADER_STORAGE_READ_BIT|VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        // vkCmdCopyBuffer and vkCmdUpdateBuffer are split into COPY and
        // CLEAR by synchronization2. Both the field and the indirect
        // header must be visible before the classifier can run.
        constexpr auto upload=VK_PIPELINE_STAGE_2_COPY_BIT|VK_PIPELINE_STAGE_2_CLEAR_BIT;
        barrier(upload,VK_ACCESS_2_TRANSFER_WRITE_BIT,compute,rw);
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout.get(),0,1,&slot.set,0,nullptr);
        const auto dispatch=[&](unsigned stage,unsigned groups,unsigned rows=0) {
            const Push args{snow.tile_corner(),snow.tile_pitch(),stage};
            vkCmdPushConstants(cmd,layout.get(),VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(args),&args);
            vkCmdDispatch(cmd,groups,rows?rows:groups,1);
        };
        if(custom) {
            vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,program.get());
            for(unsigned i=0;i<3;++i) {
                const auto& packet=packets[i];
                if(packet.revision==slot.applied[i]) continue;
                if(!packet.data.empty()) slot.inputs[i].write(std::span<const std::byte>{packet.data});
                slot.applied[i]=packet.revision;
            }
            if(fixed && packets[1].patches) dispatch(4,packets[1].patches,1);
            if(moving && packets[2].patches) dispatch(5,packets[2].patches,1);
            if(mesh) dispatch(3,(n+7)/8);
            if(mesh) barrier(compute,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,compute,rw);
        }
        if(mesh) {
            vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline.get());
            dispatch(0,(n+7)/8);
            barrier(compute,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,compute,rw);
            dispatch(1,side/8);
            dispatch(2,near_side);
        }
        barrier(compute|upload,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT|VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT|VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT|VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_INDEX_READ_BIT|VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT|VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT|
                VK_ACCESS_2_TRANSFER_READ_BIT);
        if(!mesh) return;
        const VkBufferCopy counter{sizeof(VkDrawIndexedIndirectCommand),0,sizeof(unsigned)};
        vkCmdCopyBuffer(cmd,slot.order.handle(),slot.stats.handle(),1,&counter);
        barrier(VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
        slot.pending=true;
        slot.revision=snow.revision();
    }
};
} // namespace nane
