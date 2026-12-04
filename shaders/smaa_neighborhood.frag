#version 450
#extension GL_GOOGLE_include_directive : require

#include "display_mapping.glsl"
#define SMAA_GLSL_4 1
#define SMAA_PRESET_HIGH 1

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
layout(location = 0) out vec4 outColor;

#if NANE_SMAA_BLURRED_SOURCE
layout(set = 0, binding = 5) uniform sampler2D sceneColor;
#else
layout(set = 0, binding = 0) uniform sampler2D sceneColor;
#endif
layout(set = 0, binding = 2) uniform sampler2D blendTexture;

vec3 displaySample(vec2 uv)
{
    vec3 color = textureLod(sceneColor, uv, 0.0).rgb;
    if (postProcess.displayMappingEnabled == 0u) return color;
    return displayMapping(color, postProcess.displayMappingEnabled, postProcess.exposureMode,
                          postProcess.fixedExposure, postProcess.grading, postProcess.lutSize);
}

void main()
{
    vec2 texcoord = inUv;
    vec4 ignoredPosition;
    vec4 offsets[2];
    SMAANeighborhoodBlendingVS(
        vec4(inUv * 2.0 - 1.0, 0.0, 1.0),
        ignoredPosition,
        texcoord,
        offsets);
    // Use SMAA's dominant crossing. A hardware bilinear fetch here would mix
    // unbounded HDR before tone mapping, changing brightness at leaf/sky edges.
    vec4 weights = textureLod(blendTexture, texcoord, 0.0);
    weights.g = textureLod(blendTexture, offsets[1].zw, 0.0).g;
    weights.a = textureLod(blendTexture, offsets[1].xy, 0.0).a;
    vec2 offset = vec2(weights.a > weights.b ? weights.a : -weights.b,
                       weights.g > weights.r ? weights.g : -weights.r);
    if (abs(offset.x) > abs(offset.y)) offset.y = 0.0;
    else offset.x = 0.0;
    float weight = max(abs(offset.x), abs(offset.y));
    vec3 color = displaySample(texcoord);
    if (weight > 0.0)
        color = mix(color, displaySample(texcoord + sign(offset) * postProcess.inverseResolution), weight);
    outColor = vec4(color, 1.0);
}
