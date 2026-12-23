#ifndef NANE_PUNCTUAL_LIGHTING_GLSL
#define NANE_PUNCTUAL_LIGHTING_GLSL

#include "point_visibility.glsl"
#include "spot_depth.glsl"

struct GpuPunctualLight
{
    vec4 positionRange;
    vec4 directionType;
    vec4 colorIntensity;
    vec4 spotScaleOffset;
};

layout(set = LIGHTING_SET, binding = 7, std430) readonly buffer LocalLightBuffer
{
    GpuPunctualLight localLights[];
};

layout(set = LIGHTING_SET, binding = 8, std430) readonly buffer LocalLightClusterBuffer
{
    uint clusterData[];
};

#ifdef NANE_SPOM
// Per-fragment correction from the relief hit to the reference mesh rendered
// into the point shadow atlas. Directional shadows trace their own relief.
vec3 pointReceiverOffset = vec3(0.0);
#endif

// Only an active downlight carries a packed projection in W < -1.
// Both paths produce reverse-Z at the size of the currently bound image.
layout(set = LIGHTING_SET, binding = 9) uniform sampler2DArray spotDepth;
// Keep the nine values in registers. Dynamic indexing of a matrix by
// nested tap loops forces scratch traffic on some fragment compilers.
void spotRow(vec3 depths, vec3 dx, float dy, vec3 wx, float depth, float texel,
             inout float sum, inout float weights) {
    vec3 w = wx * max(1.5-dy, 0.0);
    vec3 hit = spotNear / max(depths,vec3(1e-10));
    vec3 limit = depth - (0.012 + texel * (0.45 + 0.72*(dx+dy)));
    vec3 samples = w * smoothstep(limit-0.025, limit, hit);
    sum += samples.x; sum += samples.y; sum += samples.z;
    weights += w.x; weights += w.y; weights += w.z;
}
float spotVisibility(vec3 toLight, float slope, int layer) {
    int edge = textureSize(spotDepth, 0).x;
    float depth = toLight.y;
    if (depth <= spotNear) return 1.0;
    vec2 pos = (0.5 - 0.5 * toLight.xz / (depth*slope)) * float(edge) - 0.5;
    ivec2 centre = clamp(ivec2(round(pos)),ivec2(1),ivec2(edge-2));
    // A tent filter avoids pixel-sized steps. Increase the bias for outer
    // taps, where oblique receivers sit farther from the centre ray.
    float texel = (2.0/float(edge)) * slope * depth;
    // Four gathers preserve the nine individual receiver biases and
    // smooth depth transitions that hardware binary PCF would quantize.
    vec2 uv = vec2(centre) / float(edge);
    vec4 a = textureGather(spotDepth, vec3(uv, layer));
    vec4 b = textureGatherOffset(spotDepth, vec3(uv, layer), ivec2(1,0));
    vec4 c = textureGatherOffset(spotDepth, vec3(uv, layer), ivec2(0,1));
    vec4 d = textureGatherOffset(spotDepth, vec3(uv, layer), ivec2(1,1));
    // Every contributing bias is at least 0.012 + 0.45 texels. If
    // the closest of all nine depths is behind that plane the weights
    // cancel exactly. Stay inside nonzero tent support, with slack for
    // roundoff on both the radial comparison and the filter boundary.
    vec4 nearest = max(max(a,b),max(c,d));
    float zMax = max(max(nearest.x,nearest.y),max(nearest.z,nearest.w));
    if (zMax*(depth - 0.011 - texel*0.45) < spotNear &&
        all(lessThan(abs(vec2(centre)-pos),vec2(2.0)))) return 1.0;
    vec3 offsets = vec3(-1.0,0.0,1.0);
    vec3 dx = abs(float(centre.x)+offsets-pos.x);
    vec3 dy = abs(float(centre.y)+offsets-pos.y);
    vec3 wx = max(vec3(1.5)-dx,vec3(0.0));
    float sum = 0.0, weights = 0.0;
    spotRow(vec3(a.w,a.z,b.z), dx,dy.x,wx,depth,texel,sum,weights);
    spotRow(vec3(a.x,a.y,b.y), dx,dy.y,wx,depth,texel,sum,weights);
    spotRow(vec3(c.x,c.y,d.y), dx,dy.z,wx,depth,texel,sum,weights);
    return sum/max(weights,0.0001);
}

float pointAttenuation(GpuPunctualLight light, vec3 toLight) {
    if (light.spotScaleOffset.w < -1.0)
        return spotVisibility(toLight, -1.0-light.spotScaleOffset.w, int(light.spotScaleOffset.z)-2);
    if (light.spotScaleOffset.w <= 0.0) return 1.0;
    vec3 receiver = -toLight;
#ifdef NANE_SPOM
    receiver += pointReceiverOffset;
#endif
    return pointVisibility(receiver, light.spotScaleOffset.x, light.positionRange.w, light.spotScaleOffset.w);
}

float punctualDistanceAttenuation(float distanceSquared, float range)
{
    const float rangeSquared = range * range;
    if (distanceSquared >= rangeSquared || rangeSquared <= 0.0) return 0.0;
    const float ratioSquared = max(distanceSquared, 0.0) / rangeSquared;
    const float cutoff = max(1.0 - ratioSquared * ratioSquared, 0.0);
    // A 10 cm source radius keeps the point-light singularity finite.
    return cutoff / max(distanceSquared, 0.01);
}

PbrLightingComponents evaluatePunctualLightComponents(
    uint index,
    vec3 baseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 viewDirection,
    vec3 worldPosition,
    float dielectricF0)
{
        PbrLightingComponents empty;
        empty.diffuse = vec3(0.0);
        empty.specular = vec3(0.0);
        const GpuPunctualLight light = localLights[index];
        if (light.colorIntensity.w <= 0.0) return empty;
        const vec3 toLight = light.positionRange.xyz - worldPosition;
        const float distanceSquared = dot(toLight, toLight);
        const float attenuation = punctualDistanceAttenuation(
            distanceSquared, light.positionRange.w);
        if (attenuation <= 0.0) {
            return empty;
        }

        // Direction at the exact source centre is undefined; choosing the
        // surface normal is finite and deterministic for the regularized source.
        const vec3 lightDirection = distanceSquared > 1.0e-12
            ? toLight * inversesqrt(distanceSquared)
            : normal;
        if (dot(normal, lightDirection) <= 0.0) return empty;
        float angular = 1.0;
        if (light.directionType.w > 0.5)
        {
            const float cosine = dot(light.directionType.xyz, -lightDirection);
            const float cone = clamp(
                cosine * light.spotScaleOffset.x + light.spotScaleOffset.y,
                0.0,
                1.0);
            if (cone <= 0.0) return empty;
            angular = cone * cone;
        }
        const vec3 radiance =
            light.colorIntensity.rgb * light.colorIntensity.w
            * attenuation * angular * pointAttenuation(light, toLight);
        return evaluatePbrDirectComponents(
            baseColor,
            materialParameters,
            normal,
            viewDirection,
            lightDirection,
            radiance,
            1.0,
            dielectricF0);
}

vec3 evaluatePunctualLight(
    uint index,
    vec3 baseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 viewDirection,
    vec3 worldPosition,
    float dielectricF0)
{
    const PbrLightingComponents result = evaluatePunctualLightComponents(
        index, baseColor, materialParameters, normal, viewDirection,
        worldPosition, dielectricF0);
    return result.diffuse + result.specular;
}

uint punctualDepthSlice(float depth)
{
    const float nearPlane = lighting.clusterProjection.z;
    const float slice = log2(max(depth, nearPlane)) * lighting.clusterLog.x + lighting.clusterLog.y;
    return min(uint(max(floor(slice), 0.0)),
               lighting.clusterDimensions.z - 1u);
}

struct PunctualSurfacePrecomputed
{
    float normalDotView;
    float alphaSquared;
    float oneMinusAlphaSquared;
    float smithViewRoot;
    vec3 reflectanceAtNormal;
    vec3 diffuseBrdf;
};

PunctualSurfacePrecomputed makePunctualSurface(
    vec3 baseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 viewDirection,
    float dielectricF0)
{
    const float metallic = clamp(materialParameters.x, 0.0, 1.0);
    const float roughness = clamp(materialParameters.y, pbrMinimumRoughness, 1.0);
    const float alpha = roughness * roughness;
    const float alphaSquared = alpha * alpha;
    const float oneMinusAlphaSquared = 1.0 - alphaSquared;
    const float normalDotView = max(dot(normal, viewDirection), 1.0e-4);
    PunctualSurfacePrecomputed surface;
    surface.normalDotView = normalDotView;
    surface.alphaSquared = alphaSquared;
    surface.oneMinusAlphaSquared = oneMinusAlphaSquared;
    surface.smithViewRoot = sqrt(
        normalDotView * normalDotView * oneMinusAlphaSquared + alphaSquared);
    surface.reflectanceAtNormal = mix(vec3(dielectricF0), baseColor, metallic);
    surface.diffuseBrdf = baseColor * (1.0 - metallic) * pbrInversePi;
    return surface;
}

PbrLightingComponents evaluatePunctualLightFast(
    uint index,
    PunctualSurfacePrecomputed surface,
    vec3 normal,
    vec3 viewDirection,
    vec3 worldPosition)
{
    PbrLightingComponents direct;
    direct.diffuse = vec3(0.0);
    direct.specular = vec3(0.0);
    const GpuPunctualLight light = localLights[index];
    if (light.colorIntensity.w <= 0.0) return direct;
    const vec3 toLight = light.positionRange.xyz - worldPosition;
    const float distanceSquared = dot(toLight, toLight);
    const float attenuation = punctualDistanceAttenuation(
        distanceSquared, light.positionRange.w);
    if (attenuation <= 0.0) return direct;

    const vec3 lightDirection = distanceSquared > 1.0e-12
        ? toLight * inversesqrt(distanceSquared)
        : normal;
    const float normalDotLight = dot(normal, lightDirection);
    if (normalDotLight <= 0.0) return direct;

    float angular = 1.0;
    if (light.directionType.w > 0.5)
    {
        const float cosine = dot(light.directionType.xyz, -lightDirection);
        const float cone = clamp(
            cosine * light.spotScaleOffset.x + light.spotScaleOffset.y,
            0.0,
            1.0);
        if (cone <= 0.0) return direct;
        angular = cone * cone;
    }

    const vec3 halfVectorUnnormalized = viewDirection + lightDirection;
    const float halfVectorLengthSquared =
        dot(halfVectorUnnormalized, halfVectorUnnormalized);
    if (halfVectorLengthSquared > 1.0e-8)
    {
        const vec3 halfVector =
            halfVectorUnnormalized * inversesqrt(halfVectorLengthSquared);
        const float normalDotHalf = max(dot(normal, halfVector), 0.0);
        const float viewDotHalf = max(dot(viewDirection, halfVector), 0.0);
        const vec3 fresnel =
            fresnelSchlick(viewDotHalf, surface.reflectanceAtNormal);
        const float denom =
            normalDotHalf * normalDotHalf * (-surface.oneMinusAlphaSquared) + 1.0;
        const float distribution =
            surface.alphaSquared / max(pbrPi * denom * denom, 1.0e-7);
        const float viewTerm = normalDotLight * surface.smithViewRoot;
        const float lightTerm = surface.normalDotView * sqrt(
            normalDotLight * normalDotLight * surface.oneMinusAlphaSquared
            + surface.alphaSquared);
        const float visibility = 0.5 / max(viewTerm + lightTerm, 1.0e-6);
        const vec3 incident =
            light.colorIntensity.rgb * (light.colorIntensity.w * attenuation * angular * pointAttenuation(light, toLight) * normalDotLight);
        direct.diffuse = (vec3(1.0) - fresnel) * surface.diffuseBrdf * incident;
        direct.specular = (distribution * visibility) * fresnel * incident;
    }
    return direct;
}

vec3 evaluatePunctualLighting(
    vec3 baseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 viewDirection,
    vec3 worldPosition,
    float dielectricF0)
{
    vec3 result = vec3(0.0);
    const uint lightCount = min(lighting.localLightCounts.x, 4096u);
    if (lightCount == 0u) return result;
    const PunctualSurfacePrecomputed surface = makePunctualSurface(
        baseColor, materialParameters, normal, viewDirection, dielectricF0);
    if (lighting.localLightCounts.y == 2u)
    {
        const uvec2 dimensions = lighting.clusterDimensions.xy;
        const vec2 uv = gl_FragCoord.xy * lighting.clusterViewport.zw;
        const uvec2 tile = min(uvec2(uv * vec2(dimensions)), dimensions - 1u);
        const float depth = cameraDepth(worldPosition);
        const uint slice = punctualDepthSlice(depth);
        const uint cluster = tile.x + dimensions.x * (tile.y + dimensions.y * slice);
        const uint header = cluster * 2u;
        const uint count = clusterData[header];
        if (clusterData[header + 1u] == 0u)
        {
            const uint clusterCount = dimensions.x * dimensions.y
                * lighting.clusterDimensions.z;
            const uint first = clusterCount * 2u
                + cluster * lighting.clusterDimensions.w;
            for (uint entry = 0u;
                 entry < min(count, lighting.clusterDimensions.w);
                 ++entry)
            {
                const PbrLightingComponents light = evaluatePunctualLightFast(
                    clusterData[first + entry], surface, normal, viewDirection,
                    worldPosition);
                result += light.diffuse + light.specular;
            }
            return max(result, vec3(0.0));
        }
        // Overflow is lossless: this cluster falls back to the bounded
        // full-light reference for the current frame.
    }
    for (uint index = 0u; index < lightCount; ++index)
    {
        const PbrLightingComponents light = evaluatePunctualLightFast(
            index, surface, normal, viewDirection, worldPosition);
        result += light.diffuse + light.specular;
    }
    return max(result, vec3(0.0));
}

struct PunctualSubsurfacePrecomputed
{
    bool enabled;
    bool thinFoliage;
    vec3 baseColor;
    vec3 sssTint;
    vec3 sssDiffuseWeight;
    float strength;
    float wrap;
    float invWrapNorm;
};

PunctualSubsurfacePrecomputed makePunctualSubsurface(
    PunctualSurfacePrecomputed surface,
    vec3 baseColor,
    vec3 materialParameters,
    uint materialModel,
    uint subsurfaceProfile,
    float subsurfaceStrength)
{
    PunctualSubsurfacePrecomputed sss;
    const float strength = clamp(subsurfaceStrength, 0.0, 1.0);
    sss.enabled =
        materialModel == 2u && subsurfaceProfile != 0u &&
        subsurfaceProfile < 5u && strength > 0.0;
    sss.thinFoliage = sss.enabled && subsurfaceProfile == 4u;
    sss.baseColor = baseColor;
    sss.strength = strength;
    sss.wrap = 0.0;
    sss.invWrapNorm = 1.0;
    sss.sssTint = vec3(0.0);
    sss.sssDiffuseWeight = vec3(0.0);
    if (sss.enabled)
    {
        const float metallic = clamp(materialParameters.x, 0.0, 1.0);
        const vec3 fresnelView =
            fresnelSchlick(surface.normalDotView, surface.reflectanceAtNormal);
        sss.sssDiffuseWeight =
            (vec3(1.0) - fresnelView) * (1.0 - metallic) * pbrInversePi;
        sss.sssTint = evaluateSubsurfaceTint(baseColor, subsurfaceProfile);
        const float baseWrap = sss.thinFoliage ? 0.45 : (0.18 + 0.10 * float(subsurfaceProfile));
        sss.wrap = baseWrap * strength;
        sss.invWrapNorm = 1.0 / ((1.0 + sss.wrap) * (1.0 + sss.wrap));
    }
    return sss;
}

bool skinLightIncident(uint index, vec3 worldPosition, vec3 normal,
                      out vec3 lightDirection, out vec3 radiance)
{
    const GpuPunctualLight light = localLights[index];
    if (light.colorIntensity.w <= 0.0) return false;
    const vec3 toLight = light.positionRange.xyz - worldPosition;
    const float distanceSquared = dot(toLight, toLight);
    const float attenuation = punctualDistanceAttenuation(
        distanceSquared, light.positionRange.w);
    if (attenuation <= 0.0) return false;

    lightDirection = distanceSquared > 1.0e-12
        ? toLight * inversesqrt(distanceSquared)
        : normal;

    float angular = 1.0;
    if (light.directionType.w > 0.5)
    {
        const float cosine = dot(light.directionType.xyz, -lightDirection);
        const float cone = clamp(
            cosine * light.spotScaleOffset.x + light.spotScaleOffset.y,
            0.0,
            1.0);
        if (cone <= 0.0) return false;
        angular = cone * cone;
    }

    radiance =
        light.colorIntensity.rgb * (light.colorIntensity.w * attenuation * angular * pointAttenuation(light, toLight));
    return true;
}

PbrLightingComponents evaluatePunctualLightUnified(
    uint index,
    PunctualSurfacePrecomputed surface,
    PunctualSubsurfacePrecomputed sss,
    vec3 normal,
    vec3 viewDirection,
    vec3 worldPosition)
{
    PbrLightingComponents direct;
    direct.diffuse = vec3(0.0);
    direct.specular = vec3(0.0);
    const GpuPunctualLight light = localLights[index];
    if (light.colorIntensity.w <= 0.0) return direct;
    const vec3 toLight = light.positionRange.xyz - worldPosition;
    const float distanceSquared = dot(toLight, toLight);
    const float attenuation = punctualDistanceAttenuation(
        distanceSquared, light.positionRange.w);
    if (attenuation <= 0.0) return direct;

    const vec3 lightDirection = distanceSquared > 1.0e-12
        ? toLight * inversesqrt(distanceSquared)
        : normal;
    const float normalDotLight = dot(normal, lightDirection);
    if (normalDotLight <= 0.0 && !sss.enabled) return direct;

    float angular = 1.0;
    if (light.directionType.w > 0.5)
    {
        const float cosine = dot(light.directionType.xyz, -lightDirection);
        const float cone = clamp(
            cosine * light.spotScaleOffset.x + light.spotScaleOffset.y,
            0.0,
            1.0);
        if (cone <= 0.0) return direct;
        angular = cone * cone;
    }

    const vec3 radiance =
        light.colorIntensity.rgb * (light.colorIntensity.w * attenuation * angular * pointAttenuation(light, toLight));
    const float clampedNdotL = max(normalDotLight, 0.0);
    if (clampedNdotL > 0.0)
    {
        const vec3 halfVectorUnnormalized = viewDirection + lightDirection;
        const float halfVectorLengthSquared =
            dot(halfVectorUnnormalized, halfVectorUnnormalized);
        if (halfVectorLengthSquared > 1.0e-8)
        {
            const vec3 halfVector =
                halfVectorUnnormalized * inversesqrt(halfVectorLengthSquared);
            const float normalDotHalf = max(dot(normal, halfVector), 0.0);
            const float viewDotHalf = max(dot(viewDirection, halfVector), 0.0);
            const vec3 fresnel =
                fresnelSchlick(viewDotHalf, surface.reflectanceAtNormal);
            const float denom =
                normalDotHalf * normalDotHalf * (-surface.oneMinusAlphaSquared) + 1.0;
            const float distribution =
                surface.alphaSquared / max(pbrPi * denom * denom, 1.0e-7);
            const float viewTerm = clampedNdotL * surface.smithViewRoot;
            const float lightTerm = surface.normalDotView * sqrt(
                clampedNdotL * clampedNdotL * surface.oneMinusAlphaSquared
                + surface.alphaSquared);
            const float visibility = 0.5 / max(viewTerm + lightTerm, 1.0e-6);
            const vec3 incident = radiance * clampedNdotL;
            direct.diffuse = (vec3(1.0) - fresnel) * surface.diffuseBrdf * incident;
            direct.specular = (distribution * visibility) * fresnel * incident;
        }
    }

    if (sss.enabled)
    {
        const float wrappedNdotL =
            clamp((normalDotLight + sss.wrap) * sss.invWrapNorm, 0.0, 1.0);
        const float terminatorMask = 1.0 - smoothstep(0.0, 0.45, clampedNdotL);
        const vec3 wrappedAlbedo =
            mix(sss.baseColor, sss.sssTint, terminatorMask * 0.65 * sss.strength);
        const vec3 wrappedDiffuse =
            sss.sssDiffuseWeight * wrappedAlbedo * radiance * wrappedNdotL;
        direct.diffuse = mix(direct.diffuse, wrappedDiffuse, sss.strength * 0.85);

        if (sss.thinFoliage)
        {
            const float backRaw = -normalDotLight;
            const float backDiffuse = clamp((backRaw + 0.25) * 0.8, 0.0, 1.0) * 0.48;
            const vec3 backHalf = normalize(lightDirection + normal * 0.35);
            const float backGate = smoothstep(-0.18, 0.35, backRaw);
            const float forwardBroad =
                pow(clamp(dot(viewDirection, -backHalf), 0.0, 1.0), 3.5) * 0.88;
            const float forwardPeak =
                pow(clamp(dot(viewDirection, -lightDirection), 0.0, 1.0), 10.0) * 0.36;
            const float transmissionFactor =
                backDiffuse + (forwardBroad + forwardPeak) * backGate;
            direct.diffuse +=
                sss.sssDiffuseWeight * sss.sssTint * radiance * (transmissionFactor * sss.strength);
        }
        direct.diffuse = max(direct.diffuse, vec3(0.0));
    }
    return direct;
}

bool punctualClusterRange(vec3 worldPosition, out uint first, out uint listCount)
{
    if (lighting.localLightCounts.y == 2u)
    {
        const uvec2 dimensions = lighting.clusterDimensions.xy;
        const vec2 uv = gl_FragCoord.xy * lighting.clusterViewport.zw;
        const uvec2 tile = min(uvec2(uv * vec2(dimensions)), dimensions - 1u);
        const float depth = cameraDepth(worldPosition);
        const uint slice = punctualDepthSlice(depth);
        const uint cluster = tile.x + dimensions.x * (tile.y + dimensions.y * slice);
        const uint header = cluster * 2u;
        const uint count = clusterData[header];
        if (clusterData[header + 1u] == 0u)
        {
            const uint clusterCount = dimensions.x * dimensions.y
                * lighting.clusterDimensions.z;
            first = clusterCount * 2u
                + cluster * lighting.clusterDimensions.w;
            listCount = min(count, lighting.clusterDimensions.w);
            return true;
        }
    }
    // An overflowing cluster falls back to all lights for the current frame.
    first = 0u;
    listCount = 0u;
    return false;
}

PbrLightingComponents evaluatePunctualLightingSubsurfaceComponents(
    vec3 baseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 viewDirection,
    vec3 worldPosition,
    float dielectricF0,
    uint materialModel,
    uint subsurfaceProfile,
    float subsurfaceStrength)
{
    PbrLightingComponents result;
    result.diffuse = vec3(0.0);
    result.specular = vec3(0.0);
    const uint lightCount = min(lighting.localLightCounts.x, 4096u);
    if (lightCount == 0u) return result;
    const PunctualSurfacePrecomputed surface = makePunctualSurface(
        baseColor, materialParameters, normal, viewDirection, dielectricF0);
    const PunctualSubsurfacePrecomputed sss = makePunctualSubsurface(
        surface, baseColor, materialParameters, materialModel,
        subsurfaceProfile, subsurfaceStrength);
    if (lighting.localLightCounts.y == 2u)
    {
        const uvec2 dimensions = lighting.clusterDimensions.xy;
        const vec2 uv = gl_FragCoord.xy * lighting.clusterViewport.zw;
        const uvec2 tile = min(uvec2(uv * vec2(dimensions)), dimensions - 1u);
        const float depth = cameraDepth(worldPosition);
        const uint slice = punctualDepthSlice(depth);
        const uint cluster = tile.x + dimensions.x * (tile.y + dimensions.y * slice);
        const uint header = cluster * 2u;
        const uint count = clusterData[header];
        if (clusterData[header + 1u] == 0u)
        {
            const uint clusterCount = dimensions.x * dimensions.y
                * lighting.clusterDimensions.z;
            const uint first = clusterCount * 2u
                + cluster * lighting.clusterDimensions.w;
            const uint listCount = min(count, lighting.clusterDimensions.w);
            for (uint entry = 0u; entry < listCount; ++entry) {
                const PbrLightingComponents light = evaluatePunctualLightUnified(
                    clusterData[first + entry], surface, sss, normal,
                    viewDirection, worldPosition);
                result.diffuse += light.diffuse;
                result.specular += light.specular;
            }
            result.diffuse = max(result.diffuse, vec3(0.0));
            result.specular = max(result.specular, vec3(0.0));
            return result;
        }
    }
    for (uint index = 0u; index < lightCount; ++index) {
        const PbrLightingComponents light = evaluatePunctualLightUnified(
            index, surface, sss, normal, viewDirection, worldPosition);
        result.diffuse += light.diffuse;
        result.specular += light.specular;
    }
    result.diffuse = max(result.diffuse, vec3(0.0));
    result.specular = max(result.specular, vec3(0.0));
    return result;
}

void accumulateSkinLight(uint index, SkinSurface skin, vec3 normal, vec3 meshNormal,
                         vec3 viewDirection, vec3 worldPosition, inout PbrLightingComponents result)
{
    vec3 lightDirection, radiance;
    if (!skinLightIncident(index, worldPosition, normal, lightDirection, radiance)) return;
    const PbrLightingComponents light = evaluateSkinDirect(skin, normal, meshNormal, viewDirection,
                                                         lightDirection, radiance);
    result.diffuse += light.diffuse;
    result.specular += light.specular;
}

PbrLightingComponents evaluatePunctualSkin(SkinSurface skin, vec3 normal, vec3 meshNormal,
                                          vec3 viewDirection, vec3 worldPosition)
{
    PbrLightingComponents result = PbrLightingComponents(vec3(0.0), vec3(0.0));
    const uint lightCount = min(lighting.localLightCounts.x, 4096u);
    if (lightCount == 0u) return result;
    uint first, listCount;
    if (punctualClusterRange(worldPosition, first, listCount)) {
        for (uint entry = 0u; entry < listCount; ++entry)
            accumulateSkinLight(clusterData[first + entry], skin, normal, meshNormal, viewDirection, worldPosition, result);
    } else {
        // The Forward loop reads the same light index for the whole wave.
        for (uint index = 0u; index < lightCount; ++index)
            accumulateSkinLight(index, skin, normal, meshNormal, viewDirection, worldPosition, result);
    }
    return result;
}

#endif
