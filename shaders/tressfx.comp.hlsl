// Vulkan adapter for AMD TressFX 4.1.0, TressFXSimulation.hlsl.
// Copyright (c) 2019 Advanced Micro Devices, Inc. All rights reserved.
// See third_party/tressfx/TressFXSimulation.hlsli and LICENSES/TressFX.txt.
// A group solves 2, 4 or 8 guides after Nane skinning. Reuse the two frame
// vertex pools for history. Each strip is a directly usable baked fallback.
struct Settings {
    uint first, stride, history, guides;
    uint followers, steps, flags, iterations;
    float damping, stiffness, gravity, wind;
    float phase, clearance, gravityX, gravityZ;
    uint boundFirst, boundCount, driver, particles;
    float4 priorX, priorY, priorZ;
};
[[vk::push_constant]] ConstantBuffer<Settings> cfg;
[[vk::binding(1,0)]] StructuredBuffer<uint> skin;
[[vk::binding(1,1)]] RWStructuredBuffer<uint> pool0;
[[vk::binding(2,1)]] RWStructuredBuffer<uint> pool1;

#define g_GravityMagnitude (cfg.gravity * 9.81f)
#define g_TimeStep (1.f/90.f)
#include "third_party/tressfx/TressFXSimulation.hlsli"

uint word(uint i, bool previous) {
    return (((cfg.flags & 1u) != 0) != previous) ? pool1[i] : pool0[i];
}
float3 pointAt(uint i, bool previous) {
    return asfloat(uint3(word(i, previous),word(i+1, previous),word(i+2, previous)));
}
float3 lastPosition(uint i) {
    float4 p=float4(pointAt(i,true),1.f);
    if ((cfg.flags & 4u)==0) return p.xyz;
    return float3(dot(cfg.priorX,p),dot(cfg.priorY,p),dot(cfg.priorZ,p));
}
void storeWord(uint i, uint value) {
    if (cfg.flags & 1u) pool1[i]=value;
    else pool0[i]=value;
}
void store3(uint i, float3 v) {
    storeWord(i,asuint(v.x));
    storeWord(i+1,asuint(v.y));
    storeWord(i+2,asuint(v.z));
}
float3 unit(float3 v, float3 alt) {
    float d=dot(v,v);
    return d>1e-12 ? v*rsqrt(max(d,1e-12)) : alt;
}
float3 limitDelta(float3 v,float cap) {
    return v*min(1.f,cap*rsqrt(max(dot(v,v),1e-14)));
}
float3 readNormal(uint addr) {
    if (cfg.stride!=7) return unit(pointAt(addr+3,false),float3(0,1,0));
    uint packed=word(addr+3,false);
    int3 n=int3(packed<<22,packed<<12,packed<<2)>>22;
    return unit(float3(n),float3(0,1,0));
}
float3 readAxis(uint addr) {
    if (cfg.stride!=7) return unit(pointAt(addr,false),float3(0,-1,0));
    uint packed=word(addr,false);
    int3 n=int3(packed<<22,packed<<12,packed<<2)>>22;
    return unit(float3(n),float3(0,-1,0));
}
void storeAxis(uint addr, float3 tangent) {
    if (cfg.stride!=7) {
        store3(addr,tangent);
        return;
    }
    uint3 v=uint3(int3(round(511.f*clamp(tangent,-1.f,1.f))))&1023u;
    storeWord(addr,v.x|(v.y<<10)|(v.z<<20)|(word(addr,false)&0xc0000000u));
}
groupshared float4 sharedPos[64];
groupshared float3 initial[64];
groupshared float lengths[64];
groupshared float4 contacts[32];

// Each sample follows an ordinary skinned vertex. Cache the transformed
// spheres once per group and project the free points out of the union.
float3 projectContacts(float3 p,uint count) {
    for (uint k=0;k<count;++k) {
        float4 s=contacts[k];
        float3 d=p-s.xyz;
        if (dot(d,d)<s.w*s.w)
            p=s.xyz+unit(d,float3(0,1,0))*s.w;
    }
    return p;
}

// The plait, its band and tassels use the same swept curve. Recover the
// rest centre from each solved pair once per group. Interpolate rotations
// along the closest segment to preserve the woven cross-section at bends.
void bindPlait(uint tid, uint vertex) {
    uint pairs=cfg.particles*2;
    if (tid<cfg.particles) {
        uint pair=(cfg.first+cfg.driver*pairs*(1+cfg.followers)+2*tid)*cfg.stride;
        uint history=(cfg.history+cfg.driver*pairs+2*tid)*cfg.stride;
        float3 solved=.5f*(pointAt(pair,false)+pointAt(pair+cfg.stride,false));
        // A sub-tick pose may project the visible pair without changing the
        // history used by the integrator. Use the actual submitted offset.
        float3 offset=pointAt(history+9,false);
        initial[tid]=solved-offset;
        sharedPos[tid]=float4(solved,0);
        contacts[tid]=float4(offset,0);
    }
    GroupMemoryBarrierWithGroupSync();
    if (cfg.flags & 8u) {
        // A plait has a finite bending radius. Filter contact displacement
        // along its axis, keeping the first two anchors and authored bends.
        if (tid>=2 && tid<cfg.particles) {
            uint last=cfg.particles-1;
            float3 displacement=(contacts[tid-2].xyz+contacts[min(last,tid+2)].xyz+
                4.f*(contacts[tid-1].xyz+contacts[min(last,tid+1)].xyz)+6.f*contacts[tid].xyz)/16.f;
            sharedPos[tid].xyz=initial[tid]+displacement;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (vertex>=cfg.boundCount) return;
    uint addr=(cfg.boundFirst+vertex)*cfg.stride;
    float3 p=pointAt(addr,false);
    float best=1e20f, blend=0.f;
    uint first=0;
    for(uint i=0;i+1<cfg.particles;i++) {
        float3 d=initial[i+1]-initial[i];
        float k=saturate(dot(p-initial[i],d)/max(dot(d,d),1e-12f));
        float3 e=p-initial[i]-d*k;
        float score=dot(e,e);
        if (score<best) { best=score; blend=k; first=i; }
    }
    if (first==0) return;
    uint next=first+1,after=min(cfg.particles-1,next+1);
    float3 a=lerp(initial[first],initial[next],blend);
    float3 b=lerp(sharedPos[first].xyz,sharedPos[next].xyz,blend);
    float3 rest=unit(lerp(initial[next]-initial[first-1],initial[after]-initial[first],blend),float3(0,-1,0));
    float3 current=unit(lerp(sharedPos[next].xyz-sharedPos[first-1].xyz,
                             sharedPos[after].xyz-sharedPos[first].xyz,blend),rest);
    float4 rotation=QuatFromTwoUnitVectors(rest,current);
    if (first==1) rotation=NormalizeQuaternion(lerp(float4(0,0,0,1),rotation,blend));
    store3(addr,b+MultQuaternionAndVector(rotation,p-a));
    uint tangent=addr+(cfg.stride==7?6:8);
    storeAxis(addr+3,MultQuaternionAndVector(rotation,readNormal(addr)));
    storeAxis(tangent,MultQuaternionAndVector(rotation,readAxis(tangent)));
}

// TressFX local shape matching rotates a bind segment by the relative
// rotation of its predecessor. Bind positions here have already been
// transformed by the skinning pass, including morphs and bone blending.
void localShape(uint root,uint width) {
    float gain=.5f*min(.95f,.24f+cfg.stiffness*.71f);
    for (uint j=1;j+1<cfg.particles;j++) {
        uint i=root+j*width;
        float3 prior=unit(initial[i]-initial[i-width],float3(0,-1,0));
        float3 current=unit(sharedPos[i].xyz-sharedPos[i-width].xyz,prior);
        float4 rotation=QuatFromTwoUnitVectors(prior,current);
        float3 target=MultQuaternionAndVector(rotation,initial[i+width]-initial[i])+sharedPos[i].xyz;
        float3 correction=gain*(target-sharedPos[i+width].xyz);
        if (IsMovable(sharedPos[i])) sharedPos[i].xyz-=correction;
        if (IsMovable(sharedPos[i+width])) sharedPos[i+width].xyz+=correction;
    }
}
[numthreads(64,1,1)]
void main(uint tid : SV_GroupIndex, uint3 group : SV_GroupID) {
    if (cfg.boundCount!=0) {
        bindPlait(tid,group.x*64+tid);
        return;
    }
    const uint width=64/cfg.particles;
    const uint pairs=cfg.particles*2;
    const uint last=cfg.particles-1;
    const uint guide=group.x*width+tid%width;
    const uint j=tid/width;
    const bool live=guide<cfg.guides;
    const uint contactCount=cfg.flags>>8;
    if (tid<contactCount) {
        uint at=cfg.driver+tid*3;
        uint vertex=(cfg.boundFirst+skin[at])*cfg.stride;
        float3 c=pointAt(vertex,false)-readNormal(vertex)*asfloat(skin[at+2]);
        contacts[tid]=float4(c,asfloat(skin[at+1]));
    }
    const uint addr=(cfg.first+guide*pairs*(1+cfg.followers)+2*j)*cfg.stride;
    const uint state=(cfg.history+guide*pairs+2*j)*cfg.stride;
    float3 target=0,normal=float3(0,1,0);
    float3 start=0,cur=0,oldPos=0;
    if (live) {
        target=.5f*(pointAt(addr,false)+pointAt(addr+cfg.stride,false));
        normal=readNormal(addr);
        start=cur=oldPos=target;
        if ((cfg.flags & 2u)==0) {
            start=lastPosition(state+6);
            cur=lastPosition(state);
            oldPos=lastPosition(state+3);
            if (!(distance(start,target)<=.16f)) start=cur=oldPos=target;
        }
    }
    const float t=float(j)/float(last);
    const float maxDrift=.038f*t*t;
    const float3 motion=(target-start)/max(1.f,float(cfg.steps));
    const float vsp=lerp(.30f,1.f,smoothstep(.003f,.044f,length(motion)));
    for (uint step=0;step<cfg.steps;step++) {
        float3 rest=start+motion*float(step+1);
        float3 position=rest;
        if (j>=2) {
            position=Integrate(cur,oldPos,rest,cfg.damping)+vsp*motion;
            position.xz+=float2(cfg.gravityX,cfg.gravityZ)*(9.81f*g_TimeStep*g_TimeStep);
            float sway=sin(cfg.phase+target.z*14.f+target.x*9.f+t*.61f);
            position+=float3(.75f+.45f*sway,.11f*sway,.20f*sway)*cfg.wind*(g_TimeStep*g_TimeStep)*t;
            float global=lerp(cfg.stiffness*.84f+.1f,.035f+cfg.stiffness*.14f,t);
            position+=global*(rest-position);
        }
        initial[tid]=rest;
        sharedPos[tid]=float4(position,j<2?0.f:1.f);
        GroupMemoryBarrierWithGroupSync();
        lengths[tid]=j==last?0.f:distance(rest,initial[min(63u,tid+width)]);
        if (j==0) localShape(tid,width);
        GroupMemoryBarrierWithGroupSync();
        // Parallel even and odd distance constraints, as in TressFX.
        for (uint it=0;it<cfg.iterations;it++) {
            if ((j&1u)==0)
                ApplyDistanceConstraint(sharedPos[tid],sharedPos[tid+width],lengths[tid]);
            GroupMemoryBarrierWithGroupSync();
            if ((j&1u)!=0 && j<last)
                ApplyDistanceConstraint(sharedPos[tid],sharedPos[tid+width],lengths[tid]);
            GroupMemoryBarrierWithGroupSync();
        }
        float3 delta=limitDelta(sharedPos[tid].xyz-rest,maxDrift);
        // The root solver has already found the actual skin and clothing.
        // A local contact plane bounds the inward displacement at each knot.
        if (cfg.clearance>0) delta+=normal*max(0.f,-dot(delta,normal)-cfg.clearance);
        float3 next=rest+delta;
        if (contactCount && j>=2) {
            float3 outside=projectContacts(next,contactCount);
            next=rest+limitDelta(outside-rest,.060f);
        }
        oldPos=next-limitDelta(next-cur-vsp*motion,.016f);
        cur=next;
        GroupMemoryBarrierWithGroupSync();
    }
    if (cfg.steps) start=target;
    float3 offset=cur-start;
    if (contactCount && !cfg.steps) {
        // A high-refresh frame can still move the neck between two ticks.
        GroupMemoryBarrierWithGroupSync();
        if (j>=2) offset=limitDelta(projectContacts(target+offset,contactCount)-target,.060f);
    }
    sharedPos[tid]=float4(target+offset,1.f);
    GroupMemoryBarrierWithGroupSync();
    if (!live) return;
    store3(state,cur);
    store3(state+3,oldPos);
    store3(state+6,start);
    if (cfg.flags & 8u) store3(state+9,offset);
    const uint before=j>0?tid-width:tid;
    const uint after=j<last?tid+width:tid;
    float3 tangent=unit(sharedPos[after].xyz-sharedPos[before].xyz,float3(0,-1,0));
    // Follow strips retain their own authored offsets, widths and UVs.
    for (uint follower=0;follower<=cfg.followers;follower++) {
        uint first=addr+follower*pairs*cfg.stride;
        for (uint edge=0;edge<2;edge++) {
            uint v=first+edge*cfg.stride;
            store3(v,pointAt(v,false)+offset);
            storeAxis(v+(cfg.stride==7?6:8),tangent);
        }
    }
}
