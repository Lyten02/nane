#version 450
#extension GL_GOOGLE_include_directive : require
#include "fog_density.glsl"
#include "weather_visibility.glsl"
#define NANE_SNOWFALL
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"

layout(set = 0, binding = 4) uniform sampler2DShadow sunAtlas;

layout(location = 0) out vec4 outColor;
#ifdef NANE_FOG_TRACE
layout(location = 0) in vec2 screenUv;
#endif
#ifdef NANE_FOG_RESOLVE
#include "weather_reconstruction.glsl"
layout(set = 0, binding = 5) uniform sampler2D fogVisibility;
#endif
layout(set = 0, binding = 18) uniform sampler2D sceneDepth;
layout(set = 0, binding = 13, std140) uniform FogFrameUniforms
{
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
} frame;

layout(push_constant) uniform FogPushConstants
{
    vec4 colorDensity;       // linear RGB, extinction per scene unit.
    vec4 heightDistance;     // base height, falloff, start distance, maximum distance.
    vec4 viewportOpacity;   // inverse render extent XY, maximum opacity, sun scattering.
    vec4 sunPhase;          // 1 - g^2, 1 + g^2, 2g, depth-aware filtering.
} fog;

#ifndef NANE_FOG_TRACE
#define CLOUD_NOISE_BINDING 20
#define CLOUD_SHADOW_BINDING 21
#include "cloud_density.glsl"

// The directional shadow march ends at the last geometry cascade. Clouds
// attenuate the entire column, including the sky beyond that split. Integrate
// in optical depth so a tall sky ray samples the dense air near the camera.
float fogCloudVisibility(vec3 direction, float start, float distance, float opticalDepth)
{
    if (lighting.cloudLayer.z <= 0.0 || lighting.cloudWindShadow.z <= 0.0) return 1.0;
    vec3 sun = lighting.sunDirectionIntensity.xyz;
    float span = distance - start;
    float slope = direction.y * fog.heightDistance.y;
    float aboveBase = frame.cameraPosition.y + start * direction.y - fog.heightDistance.x;
    float uniformSpan = direction.y > 0.0 ? clamp(-aboveBase / direction.y, 0.0, span) : 0.0;
    float depth = min(opticalDepth, 12.0);
    float weightedSpan = span / (1.0 + 0.5 * depth);
    if (slope > 0.00001)
        weightedSpan = min(weightedSpan, uniformSpan + 2.0 / slope);
    vec3 p = frame.cameraPosition.xyz + direction * start;
    vec3 delta = direction * weightedSpan;
    float minY = min(p.y, p.y + delta.y);
    float maxY = max(p.y, p.y + delta.y);
    if (cloudDeckBlocksReceiver(maxY, sun) && cloudDeckBlocksReceiver(minY, sun))
        return 1.0 - lighting.cloudWindShadow.z;
    float center = cloudSunVisibility(p + delta * 0.5, sun);
    // Nearly parallel view and light rays project onto the same shadow texel.
    if (weightedSpan < 16.0 || dot(direction, sun) > 0.9998) return center;
    float nearLight = cloudSunVisibility(p + delta * (1.0 / 6.0), sun);
    float farLight = cloudSunVisibility(p + delta * (5.0 / 6.0), sun);
    return (nearLight + center + farLight) * (1.0 / 3.0);
}
#endif

// Integrate the directional source over the same bounded column as the analytic extinction.
// Smaller intervals near the eye resolve individual gaps in a nearby canopy.
float fogShadowLoss(vec3 direction, float viewCos, float start, float marchEnd, ivec2 pixel)
{
    const float jitter = fract(52.982919 * fract(dot(vec2(pixel), vec2(0.06711056, 0.00583715))));
    const vec2 shadowInset = 0.5 / vec2(textureSize(sunAtlas, 0));
    const float baseDensity = fog.colorDensity.a;
    const float baseHeight = fog.heightDistance.x;
    const float heightFalloff = fog.heightDistance.y;
    const float span = marchEnd - start;
    float transmittance = 1.0;
    float shadowed = 0.0;
    float previous = start;
    int prevCascade = -1;
    vec4 shadowOrigin = vec4(0.0);
    vec4 shadowStep = vec4(0.0);
    vec2 tile = vec2(0.0);
    float cascadeBias = 0.0;
    for (int i = 1; i <= 20 && previous < marchEnd; ++i) {
        const float u = float(i) * (1.0 / 20.0);
        const float next = start + span * (u * u);
        const float t = mix(previous, next, jitter);
        const float y = frame.cameraPosition.y + direction.y * t;
        const float density = baseDensity * exp(-max(y - baseHeight, 0.0) * heightFalloff);
        const float transmission = exp(-density * (next - previous));
        const float viewDepth = t * viewCos;
        const int cascade = viewDepth < lighting.shadowSplits.x ? 0
                          : viewDepth < lighting.shadowSplits.y ? 1
                          : viewDepth < lighting.shadowSplits.z ? 2 : 3;
        if (cascade != prevCascade) {
            shadowOrigin = lighting.shadowMatrices[cascade] * vec4(frame.cameraPosition.xyz, 1.0);
            shadowStep = lighting.shadowMatrices[cascade] * vec4(direction, 0.0);
            tile = vec2(cascade & 1, cascade >> 1) * 0.5;
            cascadeBias = 0.15 * lighting.shadowTexelDepth[cascade];
            prevCascade = cascade;
        }
        const vec4 clip = shadowOrigin + shadowStep * t;
        const vec3 p = clip.xyz / clip.w;
        float lit = 1.0;
        if (p.z > 0.0 && p.z < 1.0 && all(lessThanEqual(abs(p.xy), vec2(1.0)))) {
            const vec2 shadowUv = clamp(tile + (p.xy + 1.0) * 0.25, tile + shadowInset, tile + 0.5 - shadowInset);
            lit = textureLod(sunAtlas, vec3(shadowUv, p.z - cascadeBias), 0.0);
        }
        shadowed += transmittance * (1.0 - transmission) * (1.0 - lit);
        transmittance *= transmission;
        previous = next;
    }
    return shadowed;
}

#ifndef NANE_FOG_TRACE
float fogSunVisibility(vec2 uv, vec3 direction, float viewCos, float start, float marchEnd,
                       float opacity, ivec2 pixel)
{
    if (marchEnd <= start) return 1.0;
#ifdef NANE_FOG_RESOLVE
    vec2 weight;
    vec2 lookup = weatherGatherUv(uv, textureSize(fogVisibility, 0), 0.25, weight);
    // Clouds occupy the left half of this scratch target. The fog trace
    // occupies the rightmost quarter, even with a reduced render extent.
    float width = float(textureSize(fogVisibility,0).x);
    lookup.x += (width - ceil(lighting.clusterViewport.x * 0.25)) / width;
    vec4 ranges = textureGather(fogVisibility, lookup, 1);
    float endRange = marchEnd / fog.heightDistance.w;
    float tolerance = 0.015 * endRange + 0.0001;
    // A positive range is a wholly sunlit column. A nearer surface along
    // four such columns needs neither the loss gather nor another shadow march.
    if (all(greaterThanEqual(ranges, vec4(max(0.5 * endRange, endRange - tolerance))))) return 1.0;
    vec4 losses = textureGather(fogVisibility, lookup, 0);
    if (fog.sunPhase.w > 0.5) {
        // Neighboring traces carry independent jitter. Blend those hitting
        // the same surface even when a shaft crosses the footprint. Reject
        // depth discontinuities and trace an isolated silhouette directly.
        float span = (marchEnd - start) / fog.heightDistance.w;
        vec4 delta = abs(ranges) - endRange;
        float radius = max(0.06 * span, 0.001 * endRange);
        vec4 accepted = 1.0 - smoothstep(vec4(0.25 * radius), vec4(radius), abs(delta));
        float support = weatherBilinear(accepted, weight);
        if (support > 0.125) {
            // Convert integrated loss to this pixel's column length. Limit
            // the correction for rays grazing the clear start plane.
            vec4 corrected = losses * (span / max(vec4(0.9 * span), span + delta));
            float loss = weatherBilinear(corrected * accepted, weight) / support;
            return clamp(1.0 - loss / opacity, 0.0, 1.0);
        }
        return clamp(1.0 - fogShadowLoss(direction, viewCos, start, marchEnd, pixel) / opacity, 0.0, 1.0);
    }
    float variation = max(max(losses.x, losses.y), max(losses.z, losses.w))
                    - min(min(losses.x, losses.y), min(losses.z, losses.w));
    // Geometry beyond the last cascade can change extinction but casts no further
    // shadows on this ray. Normalize the reconstructed shadow loss with this pixel's opacity.
    if (variation < 0.025 * opacity && all(lessThan(abs(abs(ranges) - endRange), vec4(tolerance))))
        return clamp(1.0 - weatherBilinear(losses, weight) / opacity, 0.0, 1.0);
#endif
    return clamp(1.0 - fogShadowLoss(direction, viewCos, start, marchEnd, pixel) / opacity, 0.0, 1.0);
}
#endif

void main()
{
#ifdef NANE_FOG_TRACE
    const ivec2 pixel = ivec2(screenUv * lighting.clusterViewport.xy);
    outColor = vec4(0.0);
#else
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    outColor = vec4(fog.colorDensity.rgb, 0.0);
#endif
    const vec2 uv = (vec2(pixel) + 0.5) * fog.viewportOpacity.xy;
    const float depth = texelFetch(sceneDepth, pixel, 0).r;
    // Reverse-Z sky depth is zero. Its far-plane position supplies a direction;
    // use the same bounded distance as distant geometry for a continuous horizon.
    const vec4 worldH = frame.inverseViewProjection * vec4(uv * 2.0 - 1.0, depth, 1.0);
    if (abs(worldH.w) < 1.0e-8) return;
    const vec3 ray = worldH.xyz / worldH.w - frame.cameraPosition.xyz;
    const float rayLength = length(ray);
    if (isnan(rayLength) || isinf(rayLength) || rayLength <= 1.0e-6) return;
    const float distance = min(rayLength, fog.heightDistance.w);
    const float start = fog.heightDistance.z;
    if (distance <= start) return;
    const vec3 direction = ray / rayLength;
#ifdef NANE_FOG_TRACE
    const float viewCos = -(lighting.cameraView * vec4(direction, 0.0)).z;
    const float marchEnd = min(distance, lighting.shadowSplits.w / max(0.001, viewCos));
    outColor.r = fogShadowLoss(direction, viewCos, start, marchEnd, pixel);
    outColor.g = (outColor.r > 0.0 ? -marchEnd : marchEnd) / fog.heightDistance.w;
#else
    const float verticalDirection = direction.y;
    const float startHeight = frame.cameraPosition.y + verticalDirection * start;
    const float endHeight = frame.cameraPosition.y + verticalDirection * distance;
    const float opticalDepth = fog.colorDensity.a * (distance - start) *
        fogMeanDensity(startHeight, endHeight, fog.heightDistance.x, fog.heightDistance.y);
    float opacity = 1.0 - exp(-opticalDepth);
    outColor.a = min(opacity, fog.viewportOpacity.z);
    // Depth-dependent shafts and rain must keep their original scene depth.
    if (fog.viewportOpacity.w == 0.0 && lighting.rain.x == 0.0 && rayLength > 150.0) {
        float snow = snowMinimumExtinction(lighting.snowfall.x, lighting.snowfall.y);
        float residual = 1.0 - outColor.a;
        float transmission = residual * snowTransmissionBound(snow, rayLength, direction.y, lighting.rainVelocity.w);
        outColor.a = 1.0 - residual * weatherSurfaceWeight(rayLength, transmission);
    }
    if (fog.viewportOpacity.w > 0.0 && lighting.sunDirectionIntensity.w > 0.0 && opacity > 0.0001) {
        float cloudLit = fogCloudVisibility(direction, start, distance, opticalDepth);
        if (cloudLit > 0.0) {
            // Henyey-Greenstein, normalized to unit mean. The CPU limits g to
            // 0.90 so the denominator is positive even looking into the sun.
            float cosTheta = clamp(dot(direction, lighting.sunDirectionIntensity.xyz), -1.0, 1.0);
            float inv = inversesqrt(fog.sunPhase.y - fog.sunPhase.z * cosTheta);
            float phase = fog.sunPhase.x * inv * inv * inv;
            const float viewCos = -(lighting.cameraView * vec4(direction, 0.0)).z;
            const float marchEnd = min(distance, lighting.shadowSplits.w / max(0.001, viewCos));
            float lit = fogSunVisibility(uv, direction, viewCos, start, marchEnd, opacity, pixel) * cloudLit;
            outColor.rgb += lighting.sunColor.rgb * lighting.sunDirectionIntensity.w *
                (fog.viewportOpacity.w * 0.15 * phase * lit);
        }
    }
#endif
}
