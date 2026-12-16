#ifndef NANE_VOXEL_SAMPLING
#define NANE_VOXEL_SAMPLING
#include "lighting_common.glsl"
layout(constant_id=0) const bool voxelGiCompiled = true;
layout(set=2, binding=16) uniform sampler3D voxelProbes;

vec4 sampleProbeGrid(vec3 uv, vec3 normal, int cascade, bool leafBack) {
    // Stay within the half-texel inset of this lobe when filtering.
    float halfTexel = 0.5 / float(textureSize(voxelProbes, 0).y);
    uv = clamp(uv + normal * ((leafBack ? 2.0 : 1.0) / 64.0), halfTexel, 1.0 - halfTexel);
    // Seven lobes along X and independent cascade slabs along Z.
    uv.x /= 7.0;
    uv.z = (uv.z + float(cascade)) / float(lighting.giGrids.length());
    vec4 result;
    if (leafBack) {
        result = textureLod(voxelProbes, uv + vec3(6.0/7.0, 0, 0), 0);
        result.a = 1.0 - result.a;
        result.rgb *= 0.44;
    } else {
        vec3 lanes = mix(vec3(0, 2, 4), vec3(1, 3, 5), lessThan(normal, vec3(0))) / 7.0;
        vec3 weights = normal * normal;
        result = weights.x * textureLod(voxelProbes, uv + vec3(lanes.x, 0, 0), 0)
               + weights.y * textureLod(voxelProbes, uv + vec3(lanes.y, 0, 0), 0)
               + weights.z * textureLod(voxelProbes, uv + vec3(lanes.z, 0, 0), 0);
    }
    return result;
}

vec4 sampleVoxelCascades(vec3 position, vec3 normal, bool leafBack) {
    const vec4 openSky = vec4(0, 0, 0, 1);
    float distanceToEye = length(position - lighting.volumeParameters.xyz);
    float cutoff = lighting.volumeParameters.w;
    if (distanceToEye >= cutoff) return openSky;
    vec3 delta = abs(position - lighting.giFocus.xyz);
    float radius = max(delta.x, max(delta.y, delta.z));
    float remaining = 1.0;
    vec4 sum = vec4(0);
    // Fade in world space so a snapped scroll does not move the transition.
    // Normally only one level is fetched, or two inside an overlap.
    for (int i = 0; i < int(lighting.giFocus.w); ++i) {
        vec4 grid = lighting.giGrids[i];
        if (grid.w <= 0.0 || radius >= 24.0 * grid.w) continue;
        vec3 uv = (position - grid.xyz) / (64.0 * grid.w);
        vec3 edge = min(uv, 1.0 - uv);
        float inset = min(edge.x, min(edge.y, edge.z));
        if (inset <= 0.0) continue;
        float weight = (1.0 - smoothstep(16.0, 24.0, radius / grid.w))
                     * smoothstep(0.0, 2.0 / 64.0, inset);
        sum += (remaining * weight) * sampleProbeGrid(uv, normal, i, leafBack);
        remaining *= 1.0 - weight;
        if (remaining <= 0.0) break;
    }
    return mix(sum + remaining * openSky, openSky, smoothstep(0.8 * cutoff, cutoff, distanceToEye));
}

vec4 voxelIrradiance(vec3 position, vec3 normal, bool leafBack) {
    vec4 probe = sampleVoxelCascades(position, normal, leafBack);
    // Both terms are cosine-weighted mean radiance (E / pi).
    vec3 irradiance = dynamicSkyHemisphereAmbient(normal) * probe.a + probe.rgb;
    return vec4(irradiance * lighting.options.z, probe.a);
}
vec4 voxelDiffuse(vec3 position, vec3 normal) {
    return voxelIrradiance(position, normal, false);
}
vec3 voxelBackTranslucency(vec3 position, vec3 backNormal) {
    return voxelIrradiance(position, backNormal, true).rgb;
}
#endif
