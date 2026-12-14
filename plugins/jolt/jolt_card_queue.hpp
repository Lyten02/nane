#pragma once

#include <Jolt/Compute/CPU/ComputeBufferCPU.h>
#include <Jolt/Compute/CPU/ComputeShaderCPU.h>
#include <Jolt/Compute/CPU/HLSLToCPP.h>
#include <Jolt/Compute/CPU/ShaderWrapper.h>
#include <Jolt/Compute/ComputeQueue.h>
#include <Jolt/Physics/Hair/HairShaders.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <memory>

namespace nane {
// The upstream diagnostic CPU queue constructs a shader wrapper for each dispatch.
// These three-guide grooms use a fixed shader set and persistent buffers. Bind
// and dispatch synchronously so each groom can reuse its wrappers and bindings.
class CardHairQueue final : public JPH::ComputeQueue {
    struct Kernel {
        const JPH::ComputeShader* shader{};
        std::unique_ptr<JPH::ShaderWrapper> code;
    };
    std::array<Kernel,15> kernels_;
    Kernel* active_ = nullptr; // observes kernels_
public:
    void prepare(const JPH::HairShaders& s) {
        const std::array<const JPH::ComputeShader*,15> shaders{
            s.mTeleportCS,s.mApplyDeltaTransformCS,s.mSkinVerticesCS,s.mSkinRootsCS,
            s.mApplyGlobalPoseCS,s.mCalculateCollisionPlanesCS,s.mGridClearCS,s.mGridAccumulateCS,
            s.mGridNormalizeCS,s.mIntegrateCS,s.mUpdateRootsCS,s.mUpdateStrandsCS,
            s.mUpdateVelocityCS,s.mUpdateVelocityIntegrateCS,s.mCalculateRenderPositionsCS};
        for (std::size_t i=0;i<shaders.size();++i) {
            kernels_[i].shader=shaders[i];
            kernels_[i].code.reset(static_cast<const JPH::ComputeShaderCPU*>(shaders[i])->CreateWrapper());
        }
    }
    void SetShader(const JPH::ComputeShader* shader) override {
        const auto it=std::find_if(kernels_.begin(),kernels_.end(),[shader](const Kernel& k){ return k.shader==shader; });
        assert(it!=kernels_.end());
        active_=&*it;
    }
    void SetBuffer(const char* name,const JPH::ComputeBuffer* buffer) override {
        if (buffer) active_->code->Bind(name,static_cast<const JPH::ComputeBufferCPU*>(buffer)->GetData(),
                                        buffer->GetSize()*buffer->GetStride());
    }
    void SetConstantBuffer(const char* name,const JPH::ComputeBuffer* buffer) override { SetBuffer(name,buffer); }
    void SetRWBuffer(const char* name,JPH::ComputeBuffer* buffer,EBarrier) override { SetBuffer(name,buffer); }
    void Dispatch(JPH::uint x,JPH::uint y,JPH::uint z) override {
        const auto& shader=*active_->shader;
        for(JPH::uint k=0;k<z*shader.GetGroupSizeZ();++k)
            for(JPH::uint j=0;j<y*shader.GetGroupSizeY();++j)
                for(JPH::uint i=0;i<x*shader.GetGroupSizeX();++i)
                    active_->code->Main({i,j,k});
    }
    // CPU buffers are already directly readable after Dispatch returns.
    void ScheduleReadback(JPH::ComputeBuffer*,const JPH::ComputeBuffer*) override {}
    void Execute() override {}
    void Wait() override {}
};
} // namespace nane
