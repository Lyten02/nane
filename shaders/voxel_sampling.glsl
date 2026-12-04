#ifndef NANE_VOXEL_SAMPLING
#define NANE_VOXEL_SAMPLING
#include "lighting_common.glsl"
layout(constant_id=0) const bool voxelGiCompiled = true;
layout(set=2, binding=16) uniform sampler3D voxelProbes;

vec4 sampleProbeGrid(vec3 position, vec3 normal, vec4 grid, bool leafBack) {
    // Receiver coverage follows the eye continuously, including during a multi-frame prefetch.
    vec3 fromFocus = abs(position - lighting.giFocus.xyz) / grid.w;
    float weight = 1.0 - smoothstep(16.0, 24.0, max(fromFocus.x, max(fromFocus.y, fromFocus.z)));
    vec3 uv = (position - grid.xyz) / (64.0 * grid.w);
    vec3 edge = min(uv, 1.0 - uv);
    float distanceToEdge = min(edge.x, min(edge.y, edge.z));
    const vec4 openSky = vec4(0, 0, 0, 1);
    if (weight == 0.0 || distanceToEdge <= 0.0) return openSky;

    // Stay within the half-texel inset of this lobe when filtering.
    float halfTexel = 0.5 / float(textureSize(voxelProbes, 0).y);
    uv = clamp(uv + normal * ((leafBack ? 2.0 : 1.0) / 64.0), halfTexel, 1.0 - halfTexel);
    uv.x /= 7.0;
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
    return mix(openSky, result, weight * smoothstep(0.0, 2.0/64.0, distanceToEdge));
}

vec4 voxelIrradiance(vec3 position, vec3 normal, bool leafBack) {
    vec4 probe = sampleProbeGrid(position, normal, lighting.volumeOriginCell, leafBack);
    vec3 irradiance = dynamicSkyHemisphereAmbient(normal) * probe.a + 3.14159265 * probe.rgb;
    return vec4(irradiance * lighting.options.z, probe.a);
}
vec4 voxelDiffuse(vec3 position, vec3 normal) {
    return voxelIrradiance(position, normal, false);
}
vec3 voxelBackTranslucency(vec3 position, vec3 backNormal) {
    return voxelIrradiance(position, backNormal, true).rgb;
}
#endif
