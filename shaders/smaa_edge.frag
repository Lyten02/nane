#version 450
#extension GL_GOOGLE_include_directive : require
#include "display_mapping.glsl"

#define SMAA_GLSL_4 1
#if !defined(SMAA_PRESET_LOW) && !defined(SMAA_PRESET_MEDIUM) && \
    !defined(SMAA_PRESET_HIGH) && !defined(SMAA_PRESET_ULTRA)
#define SMAA_PRESET_HIGH 1
#endif

layout(push_constant) uniform PostProcessPushConstants
{
    vec2 inverseResolution;
    uint method;
    uint displayMappingEnabled;
    uint exposureMode;
    float fixedExposure;
    uint grading;
    uint lutSize;
    uint motionBlurFlags;
} postProcess;

#define SMAA_PIXEL_SIZE postProcess.inverseResolution
#include "SMAA.h"

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outEdges;

#if NANE_SMAA_BLURRED_SOURCE
layout(set = 0, binding = 5) uniform sampler2D sceneColor;
#else
layout(set = 0, binding = 0) uniform sampler2D sceneColor;
#endif

// SMAA thresholds assume perceptual display contrast. This bounded exposure
// curve avoids running the final grading LUT for every edge-detection tap.
vec3 edgeColor(vec2 uv, float exposure)
{
    vec3 color = max(textureLod(sceneColor, uv, 0.0).rgb, vec3(0.0));
    if (postProcess.displayMappingEnabled != 0u) {
        color *= exposure;
        color /= vec3(1.0) + color;
    }
    return sqrt(clamp(color, vec3(0.0), vec3(1.0)));
}

float edgeDelta(vec3 center, vec2 uv, float exposure)
{
    vec3 delta = abs(center - edgeColor(uv, exposure));
    return max(delta.r, max(delta.g, delta.b));
}

void main()
{
    vec2 texcoord = inUv;
    vec4 ignoredPosition;
    vec4 offsets[3];
    SMAAEdgeDetectionVS(
        vec4(inUv * 2.0 - 1.0, 0.0, 1.0),
        ignoredPosition,
        texcoord,
        offsets);
    float exposure = postProcess.exposureMode == 1u ? exposureState.exposure : postProcess.fixedExposure;
    vec3 center = edgeColor(texcoord, exposure);
    vec2 delta = vec2(edgeDelta(center, offsets[0].xy, exposure), edgeDelta(center, offsets[0].zw, exposure));
    vec2 edges = step(vec2(SMAA_THRESHOLD), delta);
    if (edges.x + edges.y == 0.0) discard;
    vec2 opposite = vec2(edgeDelta(center, offsets[1].xy, exposure), edgeDelta(center, offsets[1].zw, exposure));
    vec2 distant = vec2(edgeDelta(center, offsets[2].xy, exposure), edgeDelta(center, offsets[2].zw, exposure));
    vec2 largest = max(delta, max(opposite, distant));
    outEdges = vec4(edges * step(vec2(0.5 * max(largest.x, largest.y)), delta), 0.0, 0.0);
}
