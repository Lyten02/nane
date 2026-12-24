#pragma once
#include "device_object.hpp"
#include "frame_context.hpp"
#include "snow_surface.hpp"
#include <chrono>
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
    // Stage 5 belongs to the graphics frame. Its input and vertex output are
    // recycled only after that frame's fence, independent of async publication.
    struct Moving {
        GpuBuffer vertices,packet;
        std::array<VkDescriptorSet,max_frames_in_flight> sets{};
        std::uint64_t applied{},fixed_revision{};
        unsigned count{};
    };
    struct Slot {
        GpuBuffer cells,vertices,order,stats;
        GpuBuffer base;
        std::array<GpuBuffer,3> inputs;
        std::array<std::uint64_t,3> applied{};
        std::array<unsigned,3> patch_counts{};
        void patches(VkCommandBuffer cmd,const Moving* current) const {
            constexpr VkDeviceSize zero{};
            for(unsigned i=1;i<3;++i) {
                const bool foreground=i==2 && current;
                const auto count=foreground?current->count:patch_counts[i];
                if(!count) continue;
                const VkBuffer vb=foreground?current->vertices.handle():vertices.handle();
                vkCmdBindVertexBuffers(cmd,0,1,&vb,&zero);
                const auto start=patch_start+(i==1?0:SnowPatch::fixed_limit*SnowPatch::count);
                vkCmdDrawIndexed(cmd,count*SnowSurface::patch_stride-1,1,SnowSurface::patch_first,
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
    struct Async {
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        DeviceObject<VkCommandPool> pool{};
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        DeviceObject<VkFence> fence{};
        GpuBuffer staging{};
        std::uint32_t published_slot = 0U;
        std::uint32_t pending_write_slot = 0U;
        std::array<std::uint32_t,max_frames_in_flight> frame_bound_slot{0U,0U};
        bool in_flight = false;
        bool initialized = false;
        bool mode_bound = false;
        std::uint64_t init_wait_frame = 0U;
        std::chrono::steady_clock::time_point last_dispatch{};
    } async{};
    std::array<Slot,max_frames_in_flight> slots{};
    std::array<Moving,max_frames_in_flight> current{};
    DeviceObject<VkDescriptorSetLayout> bindings;
    DeviceObject<VkPipelineLayout> layout;
    DeviceObject<VkDescriptorPool> pool;
    DeviceObject<VkPipeline> pipeline;
    DeviceObject<VkPipeline> program;
    struct Push { glm::vec2 corner; float spacing; unsigned stage; };
    static_assert(sizeof(Push)==16);
    [[nodiscard]] bool supported() const noexcept {
        return async.queue != VK_NULL_HANDLE && async.cmd != VK_NULL_HANDLE && pipeline.get() != VK_NULL_HANDLE;
    }
    [[nodiscard]] const Slot& draw_slot(unsigned frame_index,bool async_active) const noexcept {
        return async_active ? slots[async.frame_bound_slot[frame_index]] : slots[frame_index];
    }
    void wait_idle(SnowSurface* snow=nullptr) {
        if(!async.in_flight || async.device==VK_NULL_HANDLE || async.fence.get()==VK_NULL_HANDLE) return;
        const VkFence f=async.fence.get();
        VK_CHECK(vkWaitForFences(async.device,1U,&f,VK_TRUE,UINT64_MAX));
        async.in_flight=false;
        auto& slot=slots[async.pending_write_slot];
        if(snow) slot.collect(*snow);
        else slot.pending=false;
        async.published_slot=async.pending_write_slot;
    }
    void poll_async(SnowSurface& snow) {
        if(!async.in_flight) return;
        const VkFence f=async.fence.get();
        const VkResult status=vkGetFenceStatus(async.device,f);
        if(status==VK_NOT_READY) return;
        VK_CHECK(status);
        async.in_flight=false;
        slots[async.pending_write_slot].collect(snow);
        async.published_slot=async.pending_write_slot;
    }
    void dispatch_async_if_ready(const SnowSurface& snow,std::uint64_t completed_graphics_serial) {
        if(!supported() || async.in_flight || !async.initialized || !snow.computed()) return;
        if(completed_graphics_serial<async.init_wait_frame) return;
        const std::uint32_t write_slot=1U-async.published_slot;
        if(async.frame_bound_slot[0]==write_slot || async.frame_bound_slot[1]==write_slot) return;
        const auto& slot=slots[write_slot];
        std::size_t first=0;
        const auto data=snow.changed_samples(slot.revision,first);
        const bool custom=snow.programmed();
        const auto& packets=snow.packets();
        const bool mesh=!data.empty() || (custom && packets[0].revision!=slot.applied[0]);
        const bool fixed=custom && packets[1].revision!=slot.applied[1];
        if(!mesh && !fixed) return;
        const auto now=std::chrono::steady_clock::now();
        if(data.empty() && async.last_dispatch!=std::chrono::steady_clock::time_point{} &&
           std::chrono::duration<double,std::milli>(now-async.last_dispatch).count()<16.666) return;
        VK_CHECK(vkResetCommandPool(async.device,async.pool.get(),0U));
        const VkCommandBufferBeginInfo begin_info{
            .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        VK_CHECK(vkBeginCommandBuffer(async.cmd,&begin_info));
        record(async.cmd,write_slot,snow,async.staging,Pass::background);
        VK_CHECK(vkEndCommandBuffer(async.cmd));
        const VkFence f=async.fence.get();
        VK_CHECK(vkResetFences(async.device,1U,&f));
        const VkCommandBufferSubmitInfo cmd_info{
            .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer=async.cmd,
        };
        const VkSubmitInfo2 submit{
            .sType=VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .commandBufferInfoCount=1U,
            .pCommandBufferInfos=&cmd_info,
        };
        VK_CHECK(vkQueueSubmit2(async.queue,1U,&submit,f));
        async.in_flight=true;
        async.pending_write_slot=write_slot;
        async.last_dispatch=now;
    }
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
        const bool split=work && context.compute_queue()!=VK_NULL_HANDLE;
        const std::uint32_t sets=max_frames_in_flight*(split?1U+max_frames_in_flight:1U);
        const VkDescriptorPoolSize size{storage,count*sets};
        const VkDescriptorPoolCreateInfo pool_info{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets=sets,.poolSizeCount=1,.pPoolSizes=&size};
        VK_CHECK(vkCreateDescriptorPool(dev,&pool_info,nullptr,pool.put(dev,vkDestroyDescriptorPool)));
        context.set_debug_name(VK_OBJECT_TYPE_PIPELINE,handle_value(pipeline.get()),"Snow grid generation");
        context.set_debug_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT,handle_value(layout.get()),"Snow compute layout");
        context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_POOL,handle_value(pool.get()),"Snow compute pool");
        context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,handle_value(set_layout),"Snow compute bindings");
        const auto make_set=[&](VkDescriptorSet& set,const std::array<VkBuffer,7>& buffers) {
            const VkDescriptorSetAllocateInfo alloc{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool=pool.get(),.descriptorSetCount=1,.pSetLayouts=&set_layout};
            VK_CHECK(vkAllocateDescriptorSets(dev,&alloc,&set));
            context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,handle_value(set),"Snow compute frame");
            std::array<VkDescriptorBufferInfo,7> info{};
            std::array<VkWriteDescriptorSet,7> writes{};
            for (unsigned i=0;i<count;++i) {
                info[i]={buffers[i],0,VK_WHOLE_SIZE};
                writes[i]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,.dstBinding=i,
                           .descriptorCount=1,.descriptorType=storage,.pBufferInfo=&info[i]};
            }
            vkUpdateDescriptorSets(dev,count,writes.data(),0,nullptr);
        };
        constexpr auto gpu=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        constexpr auto ssbo=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        const std::size_t extra=work?(SnowPatch::fixed_limit+SnowPatch::moving_limit)*SnowPatch::count:0;
        for (auto& slot:slots) {
            slot.cells.create(context,n*n*sizeof(SnowPrint),ssbo|VK_BUFFER_USAGE_TRANSFER_DST_BIT,gpu,0,"Snow heights",0,true);
            slot.vertices.create(context,(patch_start+extra)*sizeof(TerrainVertex),
                                 ssbo|VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,gpu,0,"Snow adaptive grid",0,true);
            slot.order.create(context,first_index+index_limit*sizeof(unsigned),ssbo|VK_BUFFER_USAGE_INDEX_BUFFER_BIT|
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                gpu,0,"Snow indirect strips",0,true);
            slot.stats.create(context,sizeof(unsigned),VK_BUFFER_USAGE_TRANSFER_DST_BIT,VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT,"Snow triangle statistics",0,true);
            std::array<VkBuffer,7> buffers{slot.cells.handle(),slot.vertices.handle(),slot.order.handle()};
            if(work) {
                for(unsigned i=0;i<3;++i) {
                    slot.inputs[i].create(context,SnowWork::capacity[i],ssbo,VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        "Snow work packet",0,true);
                    buffers[std::size_t{3}+i]=slot.inputs[i].handle();
                }
                slot.base.create(context,n*n*sizeof(SnowPrint),ssbo|VK_BUFFER_USAGE_TRANSFER_DST_BIT,gpu,0,"Undisturbed snow",0,true);
                buffers[6]=slot.base.handle();
            }
            make_set(slot.set,buffers);
        }
        if(split) for(auto& frame:current) {
            // Keep the project shader's existing absolute vertex offsets.
            frame.vertices.create(context,(patch_start+extra)*sizeof(TerrainVertex),
                ssbo|VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,gpu,0,"Current snow patches");
            frame.packet.create(context,SnowWork::capacity[2],ssbo,gpu,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT,
                "Current snow packet");
            // Read auxiliary tables from the slot pinned by this graphics frame.
            // Never update descriptor sets or reference a background write slot.
            for(std::size_t i=0;i<slots.size();++i) {
                const auto& s=slots[i];
                make_set(frame.sets[i],{s.cells.handle(),frame.vertices.handle(),s.order.handle(),
                    s.inputs[0].handle(),s.inputs[1].handle(),frame.packet.handle(),s.base.handle()});
            }
        }
        if(context.compute_queue()!=VK_NULL_HANDLE) {
            async.device=dev;
            async.queue=context.compute_queue();
            const VkCommandPoolCreateInfo pool_ci{
                .sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                .queueFamilyIndex=context.compute_family(),
            };
            VK_CHECK(vkCreateCommandPool(dev,&pool_ci,nullptr,async.pool.put(dev,vkDestroyCommandPool)));
            context.set_debug_name(VK_OBJECT_TYPE_COMMAND_POOL,handle_value(async.pool.get()),"Background snow compute pool");
            const VkCommandBufferAllocateInfo cmd_ci{
                .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool=async.pool.get(),
                .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount=1U,
            };
            VK_CHECK(vkAllocateCommandBuffers(dev,&cmd_ci,&async.cmd));
            context.set_debug_name(VK_OBJECT_TYPE_COMMAND_BUFFER,handle_value(async.cmd),"Background snow compute commands");
            const VkFenceCreateInfo fence_ci{.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VK_CHECK(vkCreateFence(dev,&fence_ci,nullptr,async.fence.put(dev,vkDestroyFence)));
            context.set_debug_name(VK_OBJECT_TYPE_FENCE,handle_value(async.fence.get()),"Background snow compute fence");
            constexpr auto host=VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT;
            async.staging.create(context,n*n*sizeof(SnowPrint),VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VMA_MEMORY_USAGE_AUTO,host,"Background snow staging",0,true);
            async.published_slot=0U;
            async.frame_bound_slot={0U,0U};
            async.in_flight=false;
            async.initialized=false;
            async.init_wait_frame=0U;
            async.last_dispatch={};
        }
    }
    void record_moving(VkCommandBuffer cmd,unsigned index,const SnowSurface& snow) {
        auto& frame=current[index];
        frame.count=0;
        if(!snow.computed() || !snow.programmed() || !program.get()) return;
        const auto& packet=snow.packets()[2];
        frame.count=packet.patches;
        if(!frame.count) return;
        const auto id=async.frame_bound_slot[index];
        if(frame.applied==packet.revision && frame.fixed_revision==slots[id].applied[1]) return;
        if(frame.applied!=packet.revision) frame.packet.write(std::span<const std::byte>{packet.data});
        frame.applied=packet.revision;
        frame.fixed_revision=slots[id].applied[1];
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,program.get());
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout.get(),0,1,&frame.sets[id],0,nullptr);
        const Push args{snow.tile_corner(),snow.tile_pitch(),5};
        vkCmdPushConstants(cmd,layout.get(),VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(args),&args);
        vkCmdDispatch(cmd,frame.count,1,1);
        const VkMemoryBarrier2 sync{.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,.srcAccessMask=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask=VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,.dstAccessMask=VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT};
        const VkDependencyInfo dep{.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&sync};
        vkCmdPipelineBarrier2(cmd,&dep);
    }
    enum class Pass { combined, seed, background };
    void record(VkCommandBuffer cmd,unsigned index,const SnowSurface& snow,GpuBuffer& staging,Pass pass=Pass::combined) {
        auto& slot=slots[index];
        if (!snow.computed()) {slot.revision=0;return;}
        std::size_t first=0;
        const auto data=snow.changed_samples(slot.revision,first);
        const bool custom=snow.programmed();
        const auto& packets=snow.packets();
        const bool mesh=!data.empty() || (custom && packets[0].revision!=slot.applied[0]);
        const bool fixed=custom && packets[1].revision!=slot.applied[1];
        const bool moving=pass==Pass::combined && custom && packets[2].revision!=slot.applied[2];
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
            for(unsigned i=0;i<(pass==Pass::combined?3U:2U);++i) {
                const auto& packet=packets[i];
                if(packet.revision==slot.applied[i]) continue;
                if(!packet.data.empty()) slot.inputs[i].write(std::span<const std::byte>{packet.data});
                slot.applied[i]=packet.revision;
                slot.patch_counts[i]=packet.patches;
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
        if(pass==Pass::background) {
            // Compute-only queues cannot reference VERTEX_INPUT, DRAW_INDIRECT or HOST stages.
            // The async fence synchronizes visibility to both graphics reads and host stats reads.
            if(mesh) {
                barrier(compute|upload,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT|VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_READ_BIT);
                const VkBufferCopy counter{sizeof(VkDrawIndexedIndirectCommand),0,sizeof(unsigned)};
                vkCmdCopyBuffer(cmd,slot.order.handle(),slot.stats.handle(),1,&counter);
                barrier(VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_NONE,0);
                slot.pending=true;
                slot.revision=snow.revision();
            } else {
                barrier(compute|upload,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT|VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_NONE,0);
            }
            return;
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
