#version 450
#ifdef NANE_QUAD
#extension GL_KHR_shader_subgroup_quad : require
#endif
#extension GL_GOOGLE_include_directive:require
#include "display_mapping.glsl"
layout(location=0) in vec2 inUv;
layout(location=0) out vec4 outColor;
layout(set=0,binding=0) uniform sampler2D sceneColor;
layout(push_constant) uniform PostProcessPushConstants {vec2 inverseResolution; uint method; uint displayMappingEnabled; uint exposureMode; float fixedExposure; uint grading; uint lutSize;} postProcess;
vec3 displayColor(vec3 color) {
    if (postProcess.displayMappingEnabled == 0u) return color;
    return displayMapping(color, postProcess.displayMappingEnabled, postProcess.exposureMode,
                          postProcess.fixedExposure, postProcess.grading, postProcess.lutSize);
}
// Exchange display-linear energy across detail edges. Applying the tone curve
// after this exchange spreads an HDR sky highlight into a dark leaf.
vec3 resolveDetail(vec4 center, vec3 mappedCenter) {
#ifdef NANE_QUAD
    // All invocations participate before any edge or contrast test diverges.
    vec3 across = subgroupQuadSwapHorizontal(mappedCenter);
    vec3 down = subgroupQuadSwapVertical(mappedCenter);
    ivec2 pixel = ivec2(gl_FragCoord.xy);
#endif
    const vec2 stepUv = postProcess.inverseResolution;
    if (center.a >= 0.0) {
        const vec4 a = textureGather(sceneColor, inUv - 0.5 * stepUv, 3);
        const vec4 b = textureGather(sceneColor, inUv + 0.5 * stepUv, 3);
        if (all(greaterThanEqual(min(a, b), vec4(0)))) return mappedCenter;
    }
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    const float y = dot(center.rgb, luma);
    vec3 color = mappedCenter;
    const vec2 offsets[4] = vec2[4](vec2(-1,0), vec2(1,0), vec2(0,-1), vec2(0,1));
    for (int i = 0; i < 4; ++i) {
        const vec4 neighbor = textureLod(sceneColor, inUv + offsets[i] * stepUv, 0.0);
        if (min(center.a, neighbor.a) < 0.0) {
            const float ny = dot(neighbor.rgb, luma);
            const float contrast = abs(y - ny) / max(max(y, ny), 0.015);
            if (contrast > 0.08) {
#ifdef NANE_QUAD
                bool pair = ((pixel[i >> 1] ^ i) & 1) != 0;
                vec3 mapped = pair ? (i < 2 ? across : down) : displayColor(neighbor.rgb);
#else
                vec3 mapped = displayColor(neighbor.rgb);
#endif
                color += (mapped - mappedCenter) * (0.155 * smoothstep(0.08, 0.45, contrast));
            }
        }
    }
    return color;
}
void main() {
    const vec4 raw = texture(sceneColor, inUv);
    vec3 color = displayColor(raw.rgb);
    if ((postProcess.method & 8u) != 0u) color = resolveDetail(raw, color);
    outColor = vec4(color, 1.0);
}
