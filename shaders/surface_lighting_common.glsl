#ifndef NANE_SURFACE_LIGHTING_COMMON_GLSL
#define NANE_SURFACE_LIGHTING_COMMON_GLSL

#include "pbr_lighting.glsl"
#include "voxel_sampling.glsl"
#include "sky_specular_visibility.glsl"
#include "punctual_lighting.glsl"
#include "cloud_density.glsl"
#include "rain_common.glsl"
#include "subsurface_output.glsl"

layout(set = 0, binding = 0, std140) uniform FrameUniforms
{
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
    vec4 sunDirectionIntensity;
    vec4 sunColorSkyYaw;
    vec4 skyAmbient;
    mat4 lightViewProjection;
    // XY: inverse shadow-map extent. Z: slope-scaled bias. W: minimum bias.
    vec4 shadowMapParameters;
#if defined(NANE_SPOM) && defined(NANE_SSS_TEMPORAL)
    mat4 unjitteredViewProjection;
#endif
#ifdef NANE_TIDAL_SURFACES
    layout(offset=416) vec4 oceanParameters; // level, simulation seconds, wave height, wavelength scale
    layout(offset=464) float surfaceSeconds;
#endif
#ifdef NANE_FOLIAGE_ALPHA_DISTANCE
    layout(offset=492) float foliageAlphaDistanceSquared;
#endif
} frame;

layout(set = 0, binding = 2, std430) readonly buffer WorkloadBuffer
{
    vec4 values[];
} workload;

layout(set = 0, binding = 3) uniform sampler2D skyTexture;
layout(set = 0, binding = 4) uniform sampler2DShadow shadowMap;

#include "graphics_push.glsl"

uint mixBits(uint value)
{
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    value ^= value >> 16u;
    return value;
}

// Both bits together: keep constant_id 10 aligned with fast_outdoor_lighting_mask in VulkanRenderer.
layout(constant_id = 10) const uint lightingFeatureMask = 0xFFFFFFFFu;
const uint kLightFeatureDynamic = 1u;
const uint kLightFeatureLegacyEnv = 2u;
const uint kLightFeaturePunctual = 4u;
const uint kLightFeatureRain = 8u;
const uint kLightFeatureBakedProbes = 16u;
const uint kLightFeatureWorkload = 32u;
const uint kLightFeatureCloudShadow = 64u;

float sunVisibilityAt(vec3 worldPos, vec3 normal, vec3 lightDirection)
{
    if ((lightingFeatureMask & kLightFeatureLegacyEnv) == 0u || lighting.options.x > 0.5) {
        return cascadedVisibility(shadowMap, worldPos, normal, lightDirection);
    }
    const vec4 shadowClip = frame.lightViewProjection * vec4(worldPos, 1.0);
    const vec3 projected = shadowClip.xyz / shadowClip.w;
    const vec2 shadowUv = projected.xy * 0.5 + 0.5;
    if (projected.z <= 0.0 || projected.z >= 1.0
        || any(lessThan(shadowUv, vec2(0.0)))
        || any(greaterThan(shadowUv, vec2(1.0))))
    {
        return 1.0;
    }

    const float normalOffset =
        frame.shadowMapParameters.z
        * (1.0 - max(dot(normal, lightDirection), 0.0));
    const float receiverDepth =
        projected.z - max(frame.shadowMapParameters.w, normalOffset);
#ifdef NANE_SURFACE_SHADOW_EXPLICIT_LOD
    return textureLod(shadowMap, vec3(shadowUv, receiverDepth), 0.0);
#else
    // A linear comparison sampler performs hardware-filtered 2x2 PCF in one
    // lookup. The host falls back to a nearest comparison sampler when linear
    // filtering is not exposed for the selected depth format.
    return texture(shadowMap, vec3(shadowUv, receiverDepth));
#endif
}

float sunSubsurfaceTransmittanceAt(
    vec3 worldPos,
    vec3 geomNormal,
    vec3 shadingNormal,
    vec3 lightDirection,
    float directVis,
    uint materialModel,
    uint subsurfaceProfile,
    float subsurfaceStrength)
{
    if (materialModel != 2u || subsurfaceProfile == 0u ||
        subsurfaceProfile > 5u || subsurfaceStrength <= 0.0)
    {
        return directVis;
    }
    if (subsurfaceProfile == 5u) return directVis;
    const vec3 sunFacingNormal =
        dot(geomNormal, lightDirection) >= 0.0 ? geomNormal : -geomNormal;
    if (subsurfaceProfile == 4u)
    {
        if (directVis >= 0.999)
        {
            return 1.0;
        }
        // Beyond the nearest cascade, a 4 cm leaf thickness offset is smaller
        // than a single shadow texel; avoid a redundant second PCF tap there.
        const float viewDepth = -(lighting.cameraView * vec4(worldPos, 1.0)).z;
        const float rawTrans = (lighting.options.x <= 0.5 || viewDepth < lighting.shadowSplits.x)
            ? sunVisibilityAt(worldPos + lightDirection * 0.04, sunFacingNormal, lightDirection)
            : directVis;
        return pow(max(rawTrans, 0.0), 0.70);
    }
    if (dot(geomNormal, lightDirection) < 0.0 && dot(shadingNormal, lightDirection) > -0.55)
    {
        return sunVisibilityAt(
            worldPos + lightDirection * 0.015, sunFacingNormal, lightDirection);
    }
    return directVis;
}

vec3 sampleEnvironment(
    vec3 normal,
    vec3 viewDirection,
    float roughness)
{
    const vec3 reflectionDirection =
        reflect(-viewDirection, normal);
    // The solar disk is represented by the shadowed direct BRDF, not unoccluded IBL.
    if ((lightingFeatureMask & kLightFeatureLegacyEnv) == 0u ||
        lighting.options.x > 0.5 || lighting.cloudWindShadow.w > 0.5) {
        return mix(
            dynamicSkyBackground(reflectionDirection),
            lighting.skyZenith.rgb * 0.5 + lighting.skyHorizon.rgb * 0.5,
            roughness * roughness) * lighting.skyZenith.w;
    }
    const int levelCount = textureQueryLevels(skyTexture);
    const float maximumLod =
        float(max(levelCount - 1, 0));
    const float lod =
        clamp(roughness, pbrMinimumRoughness, 1.0)
        * maximumLod;
    return textureLod(
        skyTexture,
        directionToEquirectangularUv(
            reflectionDirection,
            frame.sunColorSkyYaw.w),
        lod).rgb;
}

// The dynamic sky is a linear blend toward its mean radiance at roughness^2.
// Both skin lobes see the same reflection direction and the same sky.
vec3 skinEnvironmentSpecular(vec3 reflectionDirection, vec2 roughness, vec3 e0, vec3 e1)
{
    if ((lightingFeatureMask & kLightFeatureLegacyEnv) == 0u ||
        lighting.options.x > 0.5 || lighting.cloudWindShadow.w > 0.5) {
        const vec3 sky = dynamicSkyBackground(reflectionDirection);
        const vec3 averageSky = 0.5 * (lighting.skyZenith.rgb + lighting.skyHorizon.rgb);
        const vec2 weights = roughness * roughness;
        const vec3 skyWeight = (1.0 - weights.x) * e0 + (1.0 - weights.y) * e1;
        const vec3 averageWeight = weights.x * e0 + weights.y * e1;
        return (sky * skyWeight + averageSky * averageWeight) * lighting.skyZenith.w;
    }
    const vec2 uv = directionToEquirectangularUv(reflectionDirection, frame.sunColorSkyYaw.w);
    const float maxLod = float(max(textureQueryLevels(skyTexture) - 1, 0));
    const vec2 lod = clamp(roughness, pbrMinimumRoughness, 1.0) * maxLod;
    return textureLod(skyTexture, uv, lod.x).rgb * e0 + textureLod(skyTexture, uv, lod.y).rgb * e1;
}

layout(set=2, binding=18, std140) uniform BakedProbes {
    mat4 worldToLocal;
    mat4 normalToLocal;
    vec4 minimum;
    vec4 inverseExtent;
    uvec4 dimensions;
    vec4 coefficients[256 * 3];
} baked;

bool bakedDiffuse(vec3 position, vec3 normal, out vec3 irradiance)
{
    if ((lightingFeatureMask & kLightFeatureBakedProbes) == 0u || baked.dimensions.x == 0u) return false;
    vec3 local = (baked.worldToLocal * vec4(position, 1)).xyz;
    vec3 uv = (local - baked.minimum.xyz) * baked.inverseExtent.xyz;
    if (any(lessThan(uv, vec3(0))) || any(greaterThan(uv, vec3(1)))) return false;
    // Cell-centred probes clamp at this room's boundary, including on moving decks.
    ivec3 size = ivec3(baked.dimensions.xyz);
    vec3 cell = clamp(uv * vec3(size) - 0.5, vec3(0), vec3(size - 1));
    ivec3 base = ivec3(cell);
    vec3 f = fract(cell);
    vec4 basis = vec4(1, normalize(mat3(baked.normalToLocal) * normal));
    irradiance = vec3(0);
    for (int i = 0; i < 8; ++i) {
        ivec3 corner = ivec3(i & 1, (i >> 1) & 1, i >> 2);
        ivec3 p = min(base + corner, size - 1);
        int offset = 3 * (p.x + size.x * (p.y + size.y * p.z));
        vec3 w = mix(1.0 - f, f, vec3(corner));
        irradiance += w.x * w.y * w.z * vec3(dot(basis, baked.coefficients[offset]),
            dot(basis, baked.coefficients[offset+1]), dot(basis, baked.coefficients[offset+2]));
    }
    irradiance = max(irradiance, vec3(0));
    return true;
}

vec3 surfaceDiffuseAmbient(vec3 worldPosition, vec3 normal, out float skyVisibility)
{
    skyVisibility = 1.0;
    if (voxelGiCompiled && lighting.options.y > 0.5) {
        const vec4 indirect = voxelDiffuse(worldPosition, normal);
        skyVisibility = indirect.a;
        return indirect.rgb;
    }
    vec3 irradiance;
    if (bakedDiffuse(worldPosition, normal, irradiance)) return irradiance;
    if ((lightingFeatureMask & kLightFeatureLegacyEnv) == 0u || lighting.options.x > 0.5) return dynamicSkyHemisphereAmbient(normal);
    return frame.skyAmbient.rgb * frame.skyAmbient.a;
}

// The universal path also serves masked materials and dithered LOD transitions.
#if defined(NANE_OPAQUE_EARLY_Z) || defined(NANE_COVERAGE_CLASS)
layout(constant_id = 9) const uint opaqueSkinClass = 0u;
#else
const uint opaqueSkinClass = 0u;
#endif
const uint regularOpaqueClass = 1u;
const uint skinOpaqueClass = 2u;

bool usesSkinLighting(uint model, uint profile, float strength)
{
    return opaqueSkinClass == skinOpaqueClass ||
        (opaqueSkinClass != regularOpaqueClass && model == 2u && profile == 5u && strength > 0.0);
}

// Use the same broad sky lobe in shade for dry skin, hair and ordinary
// dielectrics. Direct, punctual and wet highlights are separate terms.
float drySkyExposure(float skyAccess, float visibility, float nDotL)
{
    const float sunAccess = frame.sunDirectionIntensity.w > 0.0
        ? visibility * smoothstep(-0.02, 0.16, nDotL) : 1.0;
    const float openLobe = skyAccess * skyAccess;
    return mix(0.06 + 0.14 * openLobe, 1.0, sunAccess);
}

PbrLightingComponents evaluateLitSurfaceWithCurvature(
    vec3 clampedBaseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 geomNormal,
    vec3 worldPosition,
    float dielectricF0,
    uint materialModel,
    uint subsurfaceProfile,
    float subsurfaceStrength,
    float curvature)
{
    const vec3 viewDirection =
        normalize(frame.cameraPosition.xyz - worldPosition);
    float splash = 0.0;
    float wet = 0.0;
    if ((lightingFeatureMask & kLightFeatureRain) != 0u &&
        (lighting.rain.y > 0.0 || lighting.rain.x > 0.0) && rainExposed(worldPosition)) {
        float facing = smoothstep(-.15,.75,geomNormal.y);
        wet = lighting.rain.y * facing;
        clampedBaseColor *= 1.0-.27*wet*(1.0-materialParameters.x);
        materialParameters.y = mix(materialParameters.y,min(materialParameters.y,.19),wet*.82);
        float nearby = 1.0-smoothstep(5.0,16.0,length(frame.cameraPosition.xyz-worldPosition));
        if (nearby * facing * lighting.rain.x * lighting.rain.z > .001) {
            splash = rainImpact(worldPosition.xz, nearby*facing*lighting.rain.z, normal);
        }
    }
    const vec3 lightDirection =
        normalize(frame.sunDirectionIntensity.xyz);
    const float rawVisibility = frame.sunDirectionIntensity.w > 0.0
        ? sunVisibilityAt(worldPosition, geomNormal, lightDirection) : 0.0;
    const float cloudVis = (lightingFeatureMask & kLightFeatureCloudShadow) != 0u
        ? cloudSunVisibility(worldPosition, lightDirection) : 1.0;
    const vec3 directRadiance =
        frame.sunColorSkyYaw.rgb
        * frame.sunDirectionIntensity.w * cloudVis;
    if (usesSkinLighting(materialModel, subsurfaceProfile, subsurfaceStrength)) {
        const float nDotV = max(dot(normal, viewDirection), 0.0);
        const SkinSurface skin = makeSkinSurface(
            clampedBaseColor, materialParameters, dielectricF0, subsurfaceStrength, curvature, nDotV);
        const vec3 irradianceNormal = normalize(mix(normal, geomNormal, skin.diffuseNormalWeight.g));
        float skyVisibility;
        const vec3 diffuseAmbient = surfaceDiffuseAmbient(worldPosition, irradianceNormal, skyVisibility);
        PbrLightingComponents lit = evaluateSkinDirect(
            skin, normal, geomNormal, viewDirection, lightDirection, directRadiance * rawVisibility);
        const vec3 e0 = skinEnvironmentReflectance(skin.f0, nDotV, skin.roughness.x);
        const vec3 e1 = skinEnvironmentReflectance(skin.f0, nDotV, skin.roughness.y);
        const vec3 reflection = reflect(-viewDirection, normal);
        const float horizon = smoothstep(-0.12, 0.22, dot(reflection, geomNormal));
        const float ao = clamp(materialParameters.z, 0.0, 1.0);
        const float specularVisibility = skySpecularVisibility(worldPosition, reflection,
            0.5 * (skin.roughness.x + skin.roughness.y));
        const float exposure = drySkyExposure(skyVisibility, rawVisibility, dot(geomNormal, lightDirection));
        lit.specular += skinEnvironmentSpecular(reflection, skin.roughness, e0, e1)
            * (0.5 * horizon * ao * frame.skyAmbient.a * specularVisibility * mix(exposure, 1.0, wet));
        lit.diffuse += (1.0 - 0.5 * (e0 + e1)) * skin.albedo * diffuseAmbient * ao;
        if ((lightingFeatureMask & kLightFeaturePunctual) != 0u) {
            const PbrLightingComponents local = evaluatePunctualSkin(
                skin, normal, geomNormal, viewDirection, worldPosition);
            lit.diffuse += local.diffuse;
            lit.specular += local.specular;
        }
        if ((lightingFeatureMask & kLightFeatureRain) != 0u) {
            lit.specular += splash * (diffuseAmbient * .36 + directRadiance * .055);
        }
        return lit;
    }

    const float transmissionVisibility = frame.sunDirectionIntensity.w > 0.0
        ? sunSubsurfaceTransmittanceAt(worldPosition, geomNormal, normal, lightDirection, rawVisibility,
                                      materialModel, subsurfaceProfile, subsurfaceStrength) : 0.0;
    float skyVisibility;
    const vec3 diffuseAmbient = surfaceDiffuseAmbient(worldPosition, normal, skyVisibility);
    vec3 backDiffuseAmbient = diffuseAmbient;
    if (materialModel == 2u && subsurfaceProfile == 4u && subsurfaceStrength > 0.0) {
        if (voxelGiCompiled && lighting.options.y > 0.5) {
            backDiffuseAmbient = voxelBackTranslucency(worldPosition, -normal);
        } else {
            float backSkyVisibility;
            backDiffuseAmbient = surfaceDiffuseAmbient(worldPosition, -normal, backSkyVisibility);
        }
    }
    const float roughness = clamp(materialParameters.y, pbrMinimumRoughness, 1.0);
    // A normal map can tilt the reflection below the geometric surface.
    // Suppress sky leakage there, especially on dry, rough dielectrics.
    const vec3 reflected = reflect(-viewDirection, normal);
    const float horizon = smoothstep(-0.12, 0.22, dot(geomNormal, reflected));
    const float dryDielectric = (1.0 - clamp(materialParameters.x, 0.0, 1.0))
        * smoothstep(0.22, 0.52, roughness) * (1.0 - wet);
    const float skyAccess = clamp(skyVisibility, 0.0, 1.0);
    const float cavity = clamp(materialParameters.z, 0.0, 1.0);
    // A perturbed normal can face the sun when the underlying wall faces
    // away, or face away from the eye at grazing angles. In the latter case
    // the BRDF clamps N.V to epsilon and would produce a bright Fresnel rim.
    const float geometricLight = dot(geomNormal, lightDirection);
    const float sunMask = smoothstep(0.0, 0.08, geometricLight);
    const float eyeMask = smoothstep(0.0, 0.12, dot(normal, viewDirection));
    const float exposure = drySkyExposure(skyAccess, rawVisibility, geometricLight);
    const float dryHorizon = smoothstep(0.0, 0.22, dot(geomNormal, reflected));
    const float specularAccess = skyAccess * mix(mix(0.28, 1.0, horizon),
        exposure * cavity * dryHorizon * eyeMask, dryDielectric);
    const vec3 environmentRadiance =
        sampleEnvironment(normal, viewDirection, roughness)
        * (frame.skyAmbient.a * specularAccess);
    PbrLightingComponents lightingComponents = evaluatePbrLightingSubsurfaceComponents(
        clampedBaseColor,
        materialParameters,
        normal,
        viewDirection,
        lightDirection,
        directRadiance,
        diffuseAmbient,
        backDiffuseAmbient,
        environmentRadiance,
        rawVisibility,
        mix(1.0, sunMask * eyeMask, materialModel == 0u ? dryDielectric : 0.0),
        transmissionVisibility,
        dielectricF0,
        materialModel,
        subsurfaceProfile,
        subsurfaceStrength);
    if ((lightingFeatureMask & kLightFeaturePunctual) != 0u) {
        const PbrLightingComponents punctual = evaluatePunctualLightingSubsurfaceComponents(
            clampedBaseColor,
            materialParameters,
            normal,
            viewDirection,
            worldPosition,
            dielectricF0,
            materialModel,
            subsurfaceProfile,
            subsurfaceStrength);
        lightingComponents.diffuse += punctual.diffuse;
        lightingComponents.specular += punctual.specular;
    }
    if ((lightingFeatureMask & kLightFeatureRain) != 0u) {
        lightingComponents.specular += splash * (diffuseAmbient*.36 + directRadiance*.055);
    }
    return lightingComponents;
}

float skinMeshCurvature(vec3 geomNormal, vec3 positionDx, vec3 positionDy)
{
    const vec3 normalDx = dFdx(geomNormal), normalDy = dFdy(geomNormal);
    return sqrt((dot(normalDx, normalDx) + dot(normalDy, normalDy))
        / max(dot(positionDx, positionDx) + dot(positionDy, positionDy), 1.0e-12));
}

PbrLightingComponents evaluateLitSurfaceComponents(
    vec3 clampedBaseColor,
    vec3 materialParameters,
    vec3 normal,
    vec3 geomNormal,
    vec3 worldPosition,
    float dielectricF0,
    uint materialModel,
    uint subsurfaceProfile,
    float subsurfaceStrength)
{
    float curvature = 0.0;
    if (materialModel == 2u && subsurfaceProfile == 5u) {
        curvature = skinMeshCurvature(geomNormal, dFdx(worldPosition), dFdy(worldPosition));
    }
    return evaluateLitSurfaceWithCurvature(clampedBaseColor, materialParameters, normal, geomNormal,
        worldPosition, dielectricF0, materialModel, subsurfaceProfile, subsurfaceStrength, curvature);
}

#include "hair_lighting.glsl"

void applySurfaceWorkloadModulation(
    uint instanceIndex,
    inout vec3 shadedColor,
    inout PbrLightingComponents lightingComponents)
{
    if ((lightingFeatureMask & kLightFeatureWorkload) != 0u &&
        pushConstants.workloadElementCount != 0u
        && pushConstants.workloadMix > 0.0)
    {
        const uvec2 pixel = uvec2(gl_FragCoord.xy);
        uint sampleKey = pixel.x;
        sampleKey ^= pixel.y * 0x9e3779b9u;
        sampleKey ^= instanceIndex * 0x85ebca6bu;
        sampleKey ^= pushConstants.frameIndex * 0xc2b2ae35u;

        const uint sampleIndex =
            mixBits(sampleKey) % pushConstants.workloadElementCount;
        const vec3 workloadModulation =
            vec3(0.75) + 0.5 * workload.values[sampleIndex].rgb;
        shadedColor *= mix(
            vec3(1.0),
            workloadModulation,
            clamp(pushConstants.workloadMix, 0.0, 1.0));
        lightingComponents.diffuse *= mix(
            vec3(1.0), workloadModulation,
            clamp(pushConstants.workloadMix, 0.0, 1.0));
        lightingComponents.specular *= mix(
            vec3(1.0), workloadModulation,
            clamp(pushConstants.workloadMix, 0.0, 1.0));
    }
}

#ifdef NANE_SSS_TEMPORAL
void writeTemporalSurfaceOutputs(vec4 currentClip, vec4 previousClip)
{
    outMotionVector =
        previousClip.xy / previousClip.w
        - currentClip.xy / currentClip.w;
    outDepth = gl_FragCoord.z;
}
#else
void writeNonTemporalSurfaceOutputs()
{
#ifdef NANE_SSS_OUTPUT
    outDepth = gl_FragCoord.z;
#endif
}
#endif

#endif
