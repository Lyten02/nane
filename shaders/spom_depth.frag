#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_SPOM 1
#include "graphics_push.glsl"
#include "lod_fade.glsl"
#include "material_coverage.glsl"
layout(set = 1, binding = 0) uniform sampler2D materialBaseColorTexture;
layout(set = 0, binding = 0, std140) uniform Frame {
    mat4 viewProjection;
    layout(offset = 144) vec4 cameraPosition;
    vec4 sunDirectionIntensity;
    layout(offset = 492) float foliageAlphaDistanceSquared;
} frame;
layout(location = 0) in vec3 inWorldNormal;
layout(location = 1) in vec4 inBaseColor;
layout(location = 4) in vec3 inWorldPosition;
layout(location = 6) in vec2 inUv;
layout(location = 13) flat in uint inLodToken;
#ifdef NANE_SPOM_POINT
layout(location = 17) flat in vec3 inPointLight;
#endif
#include "spom_trace.glsl"
#ifdef NANE_SPOM_VISIBILITY
// Reverse Z. The traced ray only moves away from the camera. The
// visibility resolve consumes this exact depth, including the clamp below.
layout(depth_less) out float gl_FragDepth;
layout(location = 0) out uvec4 outVisibility;
#endif
#ifdef NANE_SELECTION
#include "selection_fragment.glsl"
#endif
void main()
{
#ifdef NANE_SPOM_POINT
    vec3 view = inPointLight - inWorldPosition;
    mat4 projection = pushConstants.lightViewProjection;
#elif defined(NANE_SPOM_SHADOW)
    vec3 view = frame.sunDirectionIntensity.xyz;
    mat4 projection = pushConstants.lightViewProjection;
#else
    vec3 view = frame.cameraPosition.xyz - inWorldPosition;
    mat4 projection = frame.viewProjection;
#endif
    SpomHit hit = traceSpom(inWorldPosition, inWorldNormal, inUv, view, dFdx(inUv), dFdy(inUv));
    if (!hit.visible || !lodKeep(inLodToken, uvec2(gl_FragCoord.xy))) discard;
#ifdef NANE_SPOM_POINT
    float bias = gl_FragCoord.z - spomDeviceDepth(projection, inWorldPosition);
    gl_FragDepth = clamp(spomDeviceDepth(projection, hit.world) + bias, 0.0, 1.0);
#elif defined(NANE_SPOM_SHADOW)
    // Both sun shadow projections are orthographic. Keep the rasterizer's
    // slope and constant bias on the shell and add only the ray's depth change.
    vec3 offset = hit.world - inWorldPosition;
    float depthOffset = (projection * vec4(offset, 0.0)).z;
    gl_FragDepth = clamp(gl_FragCoord.z + depthOffset, 0.0, 1.0);
#else
    gl_FragDepth = spomDeviceDepth(projection, hit.world);
#ifdef NANE_SPOM_VISIBILITY
    // Do not let interpolation or reprojection roundoff break depth_less.
    gl_FragDepth = min(gl_FragDepth, gl_FragCoord.z);
    // Keep the two identities separate: one mesh instance can overlap itself.
    // The attachment is depth tested, so only the winning sample survives.
    outVisibility = uvec4(inLodToken, uint(gl_PrimitiveID), floatBitsToUint(hit.depth),
                          floatBitsToUint(gl_FragDepth));
#endif
#endif
#ifdef NANE_SELECTION
    selected = selectionTag;
#endif
}
