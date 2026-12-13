#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_SPOM 1
#include "graphics_push.glsl"
#include "lod_fade.glsl"
#include "spom_trace.glsl"
layout(set = 0, binding = 0, std140) uniform Frame {
    mat4 viewProjection;
    layout(offset = 144) vec4 cameraPosition;
    vec4 sunDirectionIntensity;
} frame;
layout(location = 0) in vec3 inWorldNormal;
layout(location = 4) in vec3 inWorldPosition;
layout(location = 6) in vec2 inUv;
layout(location = 13) flat in uint inLodToken;
void main()
{
#ifdef NANE_SPOM_SHADOW
    vec3 view = frame.sunDirectionIntensity.xyz;
    mat4 projection = pushConstants.lightViewProjection;
#else
    vec3 view = frame.cameraPosition.xyz - inWorldPosition;
    mat4 projection = frame.viewProjection;
#endif
    SpomHit hit = traceSpom(inWorldPosition, inWorldNormal, inUv, view, dFdx(inUv), dFdy(inUv));
    if (!hit.visible || !lodKeep(inLodToken, uvec2(gl_FragCoord.xy))) discard;
#ifdef NANE_SPOM_SHADOW
    // Both sun shadow projections are orthographic. Keep the rasterizer's
    // slope and constant bias on the shell and add only the ray's depth change.
    vec3 offset = hit.world - inWorldPosition;
    float depthOffset = (projection * vec4(offset, 0.0)).z;
    gl_FragDepth = clamp(gl_FragCoord.z + depthOffset, 0.0, 1.0);
#else
    gl_FragDepth = spomDeviceDepth(projection, hit.world);
#endif
}
