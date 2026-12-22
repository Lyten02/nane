#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_TRESSFX_VERTEX
#include "third_party/tressfx/TressFXRendering.glsl"
#include "model_instance_data.glsl"

layout(set=0, binding=0, std140) uniform FrameUniforms {
    mat4 vp;
    mat4 inverseVp;
    vec4 rotation;
    vec4 camera;
    vec4 sun;
    vec4 sky;
    vec4 ambient;
    mat4 lightVp;
    vec4 shadow;
#ifdef NANE_TEMPORAL
    mat4 currentVp;
    mat4 previousVp;
#endif
} frame;

layout(push_constant) uniform Children {
    layout(offset=80) uint source;
    uint particles;
    uint groupSize;
    uint fibers;
    vec2 window;
    float radius;
    float opacity;
    int first;
    uint ringStride;
    uint salt;
    uint attached;
} pc;

// Extract the same left/right pair from both indexed edges.
layout(location=0) in vec3 prevPosition;
layout(location=1) in vec3 position;
layout(location=2) in vec3 nextPosition;
layout(location=3) in vec3 prevN;
layout(location=4) in vec3 currentN;
layout(location=5) in vec4 prevT;
layout(location=6) in vec4 currentT;
layout(location=7) in vec2 prevUv;
layout(location=8) in vec2 currentUv;
layout(location=9) in vec2 nextUv;

layout(location=0) out vec3 normal;
layout(location=1) out vec4 base;
layout(location=2) flat out uint instanceId;
layout(location=3) out vec4 edges;
#ifdef NANE_TEMPORAL
layout(location=4) out vec4 currentClip;
layout(location=5) out vec4 previousClip;
#define FIRST 6
#else
#define FIRST 4
#endif
layout(location=FIRST) out vec3 world;
layout(location=FIRST+1) out vec4 material;
layout(location=FIRST+2) out vec2 uv;
layout(location=FIRST+3) out vec3 tangent;
layout(location=FIRST+4) out vec3 bitangent;
layout(location=11) flat out float dielectric;
layout(location=12) flat out uint model;
layout(location=13) flat out uint lod;
layout(location=14) flat out uint profile;
layout(location=15) flat out float scattering;

float noise1u(uint i) {
    i ^= i >> 16;
    i *= 0x7feb352du;
    i ^= i >> 15;
    i *= 0x846ca68bu;
    i ^= i >> 16;
    return float(i>>8) * (1.0/16777216.0);
}
vec3 safeUnit(vec3 v, vec3 other) {
    float dist2=dot(v,v);
    return dist2 > 1.e-14 ? v * inversesqrt(dist2) : other;
}
void main() {
    uint n = uint(gl_VertexIndex-pc.first);
    uint knot = (n/2u) % pc.particles;
    uint strip = (n/2u) / pc.particles;
    uint child = uint(gl_InstanceIndex);
    bool woven = pc.ringStride != 0u;
    if (woven) {
        // Each lobe uses a row of adjacent pairs followed by the UV seam.
        // The ring is transformed with the plait before we expand fibers.
        knot = n / pc.ringStride;
        n %= pc.ringStride;
        strip = n / 2u;
    }
    bool second = (n&1u)!=0u;
    float edge = second ? 1.0 : -1.0;
    uint seed = (strip / pc.groupSize)*7919u+child*131u+pc.salt;
    float t = float(knot)/float(pc.particles-1u);
    vec3 left = second ? prevPosition : position;
    vec3 right = second ? position : nextPosition;
    vec3 up = second ? prevN : currentN;
    vec3 axis = second ? prevT.xyz : currentT.xyz;
    float id = noise1u(seed+1u);
    float phase = noise1u(seed+2u)*6.2831853;
    float root = (float(child)+noise1u(seed+3u))/float(pc.fibers);
    float loose = smoothstep(.69,.99,noise1u(seed+4u));
    float bulge = sin(t*3.14159265);
    float turn = phase + t*(4.0+noise1u(seed+5u)*9.0);
    // Repeat the same function at a shared endpoint. The random seed is
    // stable under movement and independent of camera distance.
    float offset = .5 + (root-.5)*(1.08+.48*t) +
        (.051+.21*loose)*sin(turn)*bulge;
    float rise = .00017 + (.00026 + .00118*id + .0036*loose)*bulge +
        .00043*sin(turn+1.4)*bulge;
    if (woven) {
        float wave = sin(phase + t * (29.0 + id * 38.0));
        float lift = bulge * (.5 + .5 * wave);
        // Span two arcs per pair. Let occasional flyaways leave the lobe
        // and tuck back under the next crossover instead of forming tubes.
        offset = 2.0*root - .5 + (.07 + .24*loose)*wave*bulge;
        rise = .000035 + (.00026 + .00038*id)*bulge +
               (.00043 + .0028*loose)*lift - .00025*abs(2.0*root-1.0);
    }
    if (pc.attached != 0u) {
        // Keep short hairs on the eyelid, brow, cheek or lip. Their base
        // follows the facial morph exactly, without spring or wind motion.
        offset = root + (.05+.16*loose)*bulge*sin(phase + 3.6*t);
        rise = pc.radius * (.20 + (1.3 + 6.0*id + 5.0*loose)*bulge);
    }
    vec3 local = mix(left,right,offset)+up*rise;
    vec2 coord = mix(second?prevUv:currentUv,second?currentUv:nextUv,clamp(root,.08,.92));
    uv = vec2(coord.x,1.0-coord.y);
    EditorInstanceData actor=instances[pc.source];
    mat3 basis=transpose(mat3(actor.modelRow0.xyz,actor.modelRow1.xyz,actor.modelRow2.xyz));
    world=basis*local+vec3(actor.modelRow0.w,actor.modelRow1.w,actor.modelRow2.w);
    normal=safeUnit(basis*up,vec3(0,1,0));
    tangent=safeUnit(basis*axis,vec3(0,-1,0));
    bitangent=safeUnit(cross(normal,tangent),vec3(1,0,0));
    float tip = woven ? smoothstep(.965,1.,t) : smoothstep(.58,1.,t);
    float width=pc.radius*length(basis*up)*(.8+.48*id)*(1.0-.75*tip);
    gl_Position = tressfxExpand(world,tangent,frame.camera.xyz,width,edge,
                               frame.vp,vec4(0,0,pc.window),edges);
#ifdef NANE_TEMPORAL
    currentClip=frame.currentVp*vec4(world,1);
    vec4 old=vec4(local,1);
    previousClip=frame.previousVp*vec4(dot(actor.previousRow0,old),dot(actor.previousRow1,old),
                                       dot(actor.previousRow2,old),1);
#endif
    base=vec4(actor.baseColor.rgb*(.73+.74*id),actor.baseColor.a*pc.opacity*
              (1.0-smoothstep(woven ? .967 : .73+.19*noise1u(seed+6u),1.,t)));
    // W > 1 selects projected coverage on the transparent hair pass.
    material=vec4(1.,.94,1.,2.+id);
    model=4u;
    dielectric=.046;
    instanceId=uint(actor.materialParameters.w);
    lod=pc.source;
    profile=0u;
    scattering=0.0;
}
