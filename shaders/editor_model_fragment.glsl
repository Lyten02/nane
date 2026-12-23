#ifndef NANE_EDITOR_MODEL_FRAGMENT_GLSL
#define NANE_EDITOR_MODEL_FRAGMENT_GLSL

#ifndef NANE_SURFACE_SHADOW_EXPLICIT_LOD
#define NANE_SURFACE_SHADOW_EXPLICIT_LOD 1
#endif
#define NANE_TIDAL_SURFACES 1
#define NANE_FOLIAGE_ALPHA_DISTANCE 1
#if !defined(NANE_OPAQUE_EARLY_Z) && !defined(NANE_TRANSPARENT_PASS)
#define NANE_COVERAGE_CLASS
#endif
#ifdef NANE_PROJECT_SURFACE
#define NANE_SNOWFALL 1
#endif
#include "surface_lighting_common.glsl"
#ifdef NANE_PROJECT_SURFACE
#include "project_surface.glsl"
#endif
#include "tidal_surface.glsl"
#if defined(NANE_TRANSPARENT_PASS)
#include "lod_fade.glsl"
#include "material_coverage.glsl"
#ifndef NANE_SPOM
layout(early_fragment_tests) in;
#endif
#elif !defined(NANE_OPAQUE_EARLY_Z)
#include "lod_fade.glsl"
#include "material_coverage.glsl"
#ifdef NANE_EQUAL_EARLY_Z
layout(early_fragment_tests) in;
#endif
#else
#include "material_coverage.glsl"
layout(early_fragment_tests) in;
#endif

layout(constant_id = 8) const bool useAlphaToCoverage = false;

#include "model_instance_data.glsl"
#ifdef NANE_MESH_FRAGMENT
#include "model_mesh_surface.glsl"
vec4 inBaseColor;
#else
// Locations 0..5 (non-temporal) and 0..7 (temporal) intentionally match
// scene.frag / scene_aa.frag's vertex interface.
layout(location = 0) in vec3 inWorldNormal;
layout(location = 1) in vec4 vertexColor;
vec4 inBaseColor;
layout(location = 2) flat in uint vertexInstance;
#define inWorldTangent tangentSign.xyz
#ifdef NANE_SSS_TEMPORAL
layout(location = 4) in vec4 inCurrentClip;
layout(location = 5) in vec4 inPreviousClip;
layout(location = 6) in vec3 inWorldPosition;
layout(location = 7) in vec4 vertexMaterial;
layout(location = 8) in vec2 inUv;
layout(location = 9) in vec4 tangentSign;
#else
layout(location = 4) in vec3 inWorldPosition;
layout(location = 5) in vec4 vertexMaterial;
layout(location = 6) in vec2 inUv;
layout(location = 7) in vec4 tangentSign;
#endif

layout(location = 11) flat in float inDielectricF0;
layout(location = 12) flat in uint inMaterialModel;
layout(location = 13) flat in uint inLodToken;
layout(location = 14) flat in uint inSubsurfaceProfile;
layout(location = 15) flat in float inSubsurfaceStrength;
#endif

#ifdef NANE_STATIC_BATCH
layout(location=3) flat in uint materialSlot;
#endif
#if defined(NANE_STATIC_BATCH) && !defined(NANE_SHARED_MAPS)
layout(set=3,binding=0) uniform sampler2D baseMaps[256];
layout(set=3,binding=1) uniform sampler2D normalMaps[256];
layout(set=3,binding=2) uniform sampler2D surfaceMaps[256];
layout(set=3,binding=4) uniform sampler2D emissionMaps[256];
#define materialBaseColorTexture baseMaps[nonuniformEXT(materialSlot & 255u)]
#define materialNormalTexture normalMaps[nonuniformEXT(materialSlot & 255u)]
#define materialMetallicRoughnessTexture surfaceMaps[nonuniformEXT(materialSlot & 255u)]
#define materialEmissiveTexture emissionMaps[nonuniformEXT(materialSlot & 255u)]
#else
layout(set = 1, binding = 0) uniform sampler2D materialBaseColorTexture;
#endif
#ifdef NANE_SPOM
#ifdef NANE_SPOM_RESOLVE
// Same invariant shell as the reverse-Z visibility pass. Covered fragments
// can be rejected before normal mapping even though we export the hit depth.
layout(depth_less) out float gl_FragDepth;
layout(set = 0, binding = 6) uniform usampler2D spomVisibility;
#endif
#include "spom_trace.glsl"
vec2 materialSampleUv;
#ifdef NANE_SSS_TEMPORAL
layout(location = 17) in vec4 inPreviousLayerClip;
#endif
#else
#define materialSampleUv inUv
#endif

// Base color uses an sRGB image view so Vulkan performs the transfer-function
// decode. Normal maps use linear views, including signed BC5.
#if !defined(NANE_STATIC_BATCH) || defined(NANE_SHARED_MAPS)
layout(set = 1, binding = 1) uniform sampler2D materialNormalTexture;
// Linear glTF data: G roughness, B metallic; white preserves scalar factors.
layout(set = 1, binding = 2) uniform sampler2D materialMetallicRoughnessTexture;
layout(set = 1, binding = 4) uniform sampler2D materialEmissiveTexture;
#endif
#ifdef NANE_STATIC_BATCH
struct BatchMaterial {
    vec3 emissiveFactor;
    float normalXYEncoding;
    float runtimeEmission;
};
layout(set=3,binding=5,std430) readonly buffer MaterialRecords { vec4 records[]; };
BatchMaterial batchMaterial() {
    uint base = materialSlot >> 8u;
    return BatchMaterial(records[base].rgb,records[base].w,records[base+5u].x);
}
#define materialEmission batchMaterial()
#else
layout(set = 1, binding = 5, std140) uniform MaterialEmission
{
    vec3 emissiveFactor;
    float normalXYEncoding; // RGB = 0, unsigned XY = 1, signed XY = -1.
    layout(offset = 80) float runtimeEmission;
#ifdef NANE_PROJECT_SURFACE
    float surfaceLayer;
#endif
} materialEmission;
#endif

vec3 safeNormalize(vec3 value, vec3 fallback)
{
    const float lengthSquared = dot(value, value);
    if (lengthSquared <= 1.0e-12)
    {
        return fallback;
    }
    return value * inversesqrt(lengthSquared);
}

vec3 sampleWorldNormal(vec2 uvDx, vec2 uvDy, bool foliage, out float mapVariance)
{
    const vec3 geometricNormal =
        safeNormalize(inWorldNormal, vec3(0.0, 1.0, 0.0));
    vec3 tangent =
        inWorldTangent
        - geometricNormal
          * dot(geometricNormal, inWorldTangent);
    const float tangentLenSq = dot(tangent, tangent);
    if (tangentLenSq > 1.0e-12)
    {
        tangent *= inversesqrt(tangentLenSq);
    }
    else
    {
        const vec3 tangentFallbackAxis =
            abs(geometricNormal.z) < 0.999
            ? vec3(0.0, 0.0, 1.0)
            : vec3(0.0, 1.0, 0.0);
        tangent = safeNormalize(
            cross(tangentFallbackAxis, geometricNormal),
            vec3(1.0, 0.0, 0.0));
    }
    const vec3 unorientedBitangent = cross(geometricNormal, tangent);
    const vec3 bitangent =
#ifdef NANE_MESH_FRAGMENT
        dot(unorientedBitangent, inWorldBitangent) < 0.0
#else
        tangentSign.w < 0.0
#endif
        ? -unorientedBitangent
        : unorientedBitangent;
    const vec3 sampleValue = textureGrad(materialNormalTexture, materialSampleUv, uvDx, uvDy).xyz;
    vec3 filtered = sampleValue * 2.0 - 1.0;
    if (materialEmission.normalXYEncoding != 0.0) {
        const vec2 xy = materialEmission.normalXYEncoding > 0.0 ? filtered.xy : sampleValue.xy;
        filtered = vec3(xy, sqrt(max(0.0, 1.0 - dot(xy, xy))));
    }
    // A short mip-filtered vector represents many unresolved leaf normals.
    // Restore the lost angular variance to the lighting lobe instead of
    // amplifying a nearly cancelled direction into a full-strength highlight.
    mapVariance = foliage ? clamp(1.0 - dot(filtered, filtered), 0.0, 1.0) : 0.0;
    const vec3 tangentNormal = safeNormalize(mix(filtered, vec3(0, 0, 1), mapVariance),
                                             vec3(0.0, 0.0, 1.0));
    return materialFaceNormal(pushConstants.padding, safeNormalize(
        tangent * tangentNormal.x
        + bitangent * tangentNormal.y
        + geometricNormal * tangentNormal.z,
        geometricNormal));
}

#ifdef NANE_TRANSPARENT_PASS
#include "stream_surface.glsl"
#endif
#if defined(NANE_TRANSPARENT_PASS) && !defined(NANE_SPOM) && !defined(NANE_MESH_FRAGMENT)
#define NANE_FIBER_DETAIL
#include "third_party/tressfx/TressFXRendering.glsl"
#endif

void main()
{
#ifdef NANE_SPOM
    gl_FragDepth = gl_FragCoord.z;
#endif
#ifdef NANE_MESH_FRAGMENT
    const uint sourceIndex = meshMaterial.x & 0x3ffffu;
    const vec4 material = instances[sourceIndex].materialParameters;
    const vec4 color = instances[sourceIndex].baseColor;
    const bool shellDepth = (meshMaterial.x & (1u << 23u)) != 0u;
    const vec4 inMaterialParameters = shellDepth ? material : vec4(material.x, meshAux.yzw);
    inBaseColor = vec4(color.rgb, shellDepth ? color.a : meshAux.x);
    const uint inInstanceIndex = uint(material.w);
#else
    vec4 inMaterialParameters = vertexMaterial;
    inBaseColor = vertexColor;
    uint inInstanceIndex = vertexInstance;
    const vec3 inWorldBitangent = vertexMaterial.xyz;
    vec4 inShadowPosition = vec4(vertexColor.rgb,vertexMaterial.w);
#ifndef NANE_SPOM
    if (opaqueSkinClass == 0u && (pushConstants.padding & 16384u) != 0u) {
        inMaterialParameters = instances[vertexInstance].materialParameters;
        inBaseColor = instances[vertexInstance].baseColor;
        inInstanceIndex = uint(inMaterialParameters.w);
    }
#ifdef NANE_FIBER_DETAIL
    if (inMaterialModel == 4u && tangentSign.w > 1.5) {
        inShadowPosition = vertexMaterial;
        inMaterialParameters = vec4(1,.94,1,tangentSign.w);
    }
#endif
#endif
#endif
#ifdef NANE_COVERAGE_CLASS
    // Match VulkanRenderer::OpaqueSurface. The covered variants specialize
    // standard and foliage lighting, keeping skin in the generic path.
    const uint foliageClass = 3u;
    uint model = opaqueSkinClass == regularOpaqueClass ? 0u :
        (opaqueSkinClass == foliageClass ? 2u : inMaterialModel);
    uint profile = opaqueSkinClass == regularOpaqueClass ? 0u :
        (opaqueSkinClass == foliageClass ? 4u : inSubsurfaceProfile);
#else
    uint model = opaqueSkinClass == regularOpaqueClass ? 0u :
        (opaqueSkinClass == skinOpaqueClass ? 2u : inMaterialModel);
    uint profile = opaqueSkinClass == regularOpaqueClass ? 0u :
        (opaqueSkinClass == skinOpaqueClass ? 5u : inSubsurfaceProfile);
#endif
#ifdef NANE_TRANSPARENT_PASS
    if ((pushConstants.padding & (512u | 1024u)) != 0u) {
        vec4 water;
        if ((pushConstants.padding & 1024u) != 0u) {
            water = flowingStream(inWorldPosition, normalize(inWorldNormal), inWorldTangent, inUv) * inBaseColor.a;
        } else {
            float alpha = swashCoverage(inWorldPosition.xz, inUv.x - frame.oceanParameters.x,
                frame.oceanParameters.y, frame.oceanParameters.z) * inBaseColor.a;
            vec3 sun = normalize(frame.sunDirectionIntensity.xyz);
            float cloudVis = frame.sunDirectionIntensity.w > 0.0
                ? cloudSunVisibility(inWorldPosition, sun) : 0.0;
            float visible = cloudVis > 0.0
                ? sunVisibilityAt(inWorldPosition, vec3(0,1,0), sun) * cloudVis : 0.0;
            vec3 daylight = lighting.skyHorizon.rgb * lighting.skyZenith.w * .34
                + frame.sunColorSkyYaw.rgb * frame.sunDirectionIntensity.w * (.18 + .48 * max(0.0,sun.y)) * visible;
            water = vec4(inBaseColor.rgb * min(daylight, vec3(2.25)) * alpha, alpha);
        }
#ifdef NANE_SSS_OUTPUT
        outColor = vec4(0,0,0,water.a);
        outSubsurfaceBase = water;
#else
        outColor = water;
#endif
#ifdef NANE_SSS_TEMPORAL
        writeTemporalSurfaceOutputs(inCurrentClip, inPreviousClip);
#else
        writeNonTemporalSurfaceOutputs();
#endif
        return;
    }
#endif
#ifndef NANE_TRANSPARENT_PASS
    // The opaque landscape and emission paths are mutually exclusive. Binding 4
    // holds the detail tile. Binding 5 holds U repeats, fade start/end and V repeats.
    const uint landscapeDetailBit = 128u;
    if (opaqueSkinClass == 0u && (pushConstants.padding & landscapeDetailBit) != 0u) {
        vec2 dx = dFdx(inUv) * frame.materialGradientScale.x;
        vec2 dy = dFdy(inUv) * frame.materialGradientScale.y;
#ifndef NANE_OPAQUE_EARLY_Z
        if (!lodKeep(inLodToken, uvec2(gl_FragCoord.xy))) discard;
#endif
        vec3 albedo = textureGrad(materialBaseColorTexture, inUv, dx, dy).rgb * inBaseColor.rgb;
        vec3 settings = materialEmission.emissiveFactor;
        float range = distance(inWorldPosition, frame.cameraPosition.xyz);
        if (range < settings.z) {
            vec2 repeats = vec2(settings.x, materialEmission.normalXYEncoding);
            vec3 detail = textureGrad(materialEmissiveTexture, inUv * repeats,
                                      dx * repeats, dy * repeats).rgb;
            float weight = 1.0 - smoothstep(settings.y, settings.z, range);
            albedo *= mix(vec3(1.0), 2.0 * detail, weight);
        }
        vec3 normal = materialFaceNormal(pushConstants.padding, safeNormalize(inWorldNormal, vec3(0,1,0)));
        PbrLightingComponents light = evaluateLitSurfaceComponents(
            clamp(albedo, 0.0, 1.0), inMaterialParameters.xyz, normal, normal,
            inWorldPosition, inDielectricF0, 0u, 0u, 0.0);
        vec3 shaded = light.diffuse + light.specular;
        applySurfaceWorkloadModulation(inInstanceIndex, shaded, light);
        float alpha = (pushConstants.padding & kMaterialLocalResolveBit) != 0u ? -1.0 : 1.0;
        writeLitSurface(light.diffuse, light.specular, shaded, alpha, 0u, 0u, 0.0);
#ifdef NANE_SSS_TEMPORAL
        writeTemporalSurfaceOutputs(inCurrentClip, inPreviousClip);
#else
        writeNonTemporalSurfaceOutputs();
#endif
        return;
    }
#endif
    // Derivatives after nonuniform discard are undefined. All material maps
    // share authored UVs and surface/tangent variance gradients must execute
    // before any coverage discard so helper invocations remain valid.
    // Masked locks carry a two-dimensional fiber atlas. Encoded procedural
    // ribbons instead sample one column and resolve a subpixel cylinder.
#ifdef NANE_FIBER_DETAIL
    const bool childFiber = model == 4u && inMaterialParameters.w > 1.5;
#else
    const bool childFiber = false;
#endif
    const bool proceduralHair = model == 4u && !childFiber && (pushConstants.padding & kMaterialAlphaMaskBit) == 0u;
    float hairFootprint = 0.0;
    if (proceduralHair)
        hairFootprint = length(vec2(dFdx(inMaterialParameters.w), dFdy(inMaterialParameters.w)));
    const vec2 rawUvDx = dFdx(inUv);
    const vec2 rawUvDy = dFdy(inUv);
    const vec3 dWorldDx = dFdx(inWorldPosition);
    const vec3 dWorldDy = dFdy(inWorldPosition);
    const bool inUnitUv =
        inUv.x >= 0.0 && inUv.x <= 1.0 &&
        inUv.y >= 0.0 && inUv.y <= 1.0;
    // On a minified leaf card a large UV derivative is the real pixel footprint.
    // Use the same gradients as the cutout depth and shadow passes.
    const bool filteredDetail = (pushConstants.padding & kMaterialDetailAaBit) != 0u;
    const bool correctWrap = !filteredDetail && (pushConstants.padding & (kMaterialAlphaMaskBit | kFoliageCardBit)) == 0u;
    const bool wrapJumpX =
        correctWrap && inUnitUv && dot(dWorldDx, dWorldDx) < 0.01 &&
        (abs(rawUvDx.x) > 0.50 || abs(rawUvDx.y) > 0.50);
    const bool wrapJumpY =
        correctWrap && inUnitUv && dot(dWorldDy, dWorldDy) < 0.01 &&
        (abs(rawUvDy.x) > 0.50 || abs(rawUvDy.y) > 0.50);
    vec2 uvDx = wrapJumpX
        ? (wrapJumpY
            ? vec2(max(abs(rawUvDx.y), 0.004), rawUvDx.y)
            : vec2(-rawUvDy.y, rawUvDy.x))
        : rawUvDx;
    vec2 uvDy = wrapJumpY
        ? (wrapJumpX
            ? vec2(rawUvDy.y, max(abs(rawUvDy.y), 0.004))
            : vec2(rawUvDx.y, -rawUvDx.x))
        : rawUvDy;
    if (proceduralHair) {
        uvDx = vec2(0.0, clamp(rawUvDx.y, -0.015, 0.015));
        uvDy = vec2(0.0, clamp(rawUvDy.y, -0.015, 0.015));
    }

    const vec3 authoredNormal = safeNormalize(inWorldNormal, vec3(0.0, 1.0, 0.0));
    // Both sides of a groom ribbon carry the same outward normal of the hair volume.
    vec3 geomNormal = model == 4u ? authoredNormal
        : materialFaceNormal(pushConstants.padding, authoredNormal);
    // Geometric curvature must be evaluated while the fragment quad is intact.
    const bool skinProfile = model == 2u && profile == 5u;
    float skinCurvature = 0.0;
    if (usesSkinLighting(model, profile, inSubsurfaceStrength)) {
        skinCurvature = skinMeshCurvature(geomNormal, dWorldDx, dWorldDy);
    }
    const bool litImpostor = opaqueSkinClass == 0u && (pushConstants.padding & 16384u) != 0u;
    vec3 lightingPosition = inWorldPosition;
#ifdef NANE_SPOM
#ifdef NANE_SPOM_RESOLVE
    const uvec4 sampleId = texelFetch(spomVisibility, ivec2(gl_FragCoord.xy), 0);
    const bool winner = sampleId.x == inLodToken && sampleId.y == uint(gl_PrimitiveID);
    const float depth = winner ? uintBitsToFloat(sampleId.z) : 0.0;
    SpomHit hit = traceSpom(inWorldPosition, inWorldNormal, inUv,
        frame.cameraPosition.xyz - inWorldPosition, rawUvDx, rawUvDy, depth);
    // The visibility buffer contains a first-hit depth, independent of the
    // derivatives in traceSpom. Filter all material maps over that hit, not
    // the flat shell. A neighbour can belong to another block or to the sky.
    // Keep the shell footprint at primitive edges and at depth discontinuities.
    float covered = winner ? 1.0 : 0.0;
    vec2 validPair = abs(vec2(dFdxFine(covered), dFdyFine(covered)));
    vec2 slope = vec2(dFdxFine(depth), dFdyFine(depth));
    vec2 bendX = hit.uvPerDepth * slope.x;
    vec2 bendY = hit.uvPerDepth * slope.y;
    vec2 ratio = vec2(dot(bendX, bendX), dot(bendY, bendY))
               / max(vec2(dot(uvDx, uvDx), dot(uvDy, uvDy)), vec2(1e-16));
    vec2 trust = (1.0 - validPair) * (1.0 - smoothstep(vec2(1.0), vec2(9.0), ratio));
    uvDx += bendX * trust.x;
    uvDy += bendY * trust.y;
    hit.visible = winner;
    gl_FragDepth = min(gl_FragCoord.z, uintBitsToFloat(sampleId.w));
#else
    SpomHit hit = traceSpom(inWorldPosition, inWorldNormal, inUv,
        frame.cameraPosition.xyz - inWorldPosition, rawUvDx, rawUvDy);
    gl_FragDepth = spomDeviceDepth(frame.viewProjection, hit.world);
#endif
    materialSampleUv = hit.uv;
    lightingPosition = hit.world;
    // Cutout relief also traces the light ray. Other materials use their
    // undisplaced reference mesh in the point atlas.
    float baseDepth = inLayer.w > 0.0 ? 1.0 - pushConstants.relief.y : pushConstants.relief.y;
    if ((pushConstants.padding & kMaterialAlphaMaskBit) == 0u)
        pointReceiverOffset = inLayer.xyz * (hit.depth - baseDepth);
#ifdef NANE_SSS_TEMPORAL
    vec4 currentHitClip = inCurrentClip + frame.unjitteredViewProjection * vec4(hit.world - inWorldPosition, 0.0);
    vec4 previousHitClip = inPreviousClip + dFdx(inPreviousClip) * hit.pixelOffset.x
        + dFdy(inPreviousClip) * hit.pixelOffset.y - inPreviousLayerClip * hit.depth;
#endif
#endif
    // Reconstruct material detail at display resolution. Keep visibility,
    // relief tracing and masked atlas coverage at the raster footprint so
    // the equal-depth pass and shadow cutouts still agree.
    // Alpha cards skip UV wrap correction, so the raster derivatives
    // are exactly rawUvDx/Dy. Consume them before normal mapping.
    vec4 sampledBaseColor;
    {
        const bool adjust = model != 4u && !litImpostor &&
            any(notEqual(frame.materialGradientScale, vec2(1)));
        if (adjust) {
            uvDx *= frame.materialGradientScale.x;
            uvDy *= frame.materialGradientScale.y;
        }
        sampledBaseColor = textureGrad(materialBaseColorTexture, materialSampleUv, uvDx, uvDy);
        if (adjust && (pushConstants.padding & (kMaterialAlphaMaskBit | kFoliageCardBit)) != 0u)
            sampledBaseColor.a = textureGrad(materialBaseColorTexture, materialSampleUv, rawUvDx, rawUvDy).a;
    }
    float subsurfaceStrength = inSubsurfaceStrength;
    vec3 surfaceNormal = geomNormal;
    float normVar = 0.0;
    float hairTanVar = 0.0;
    if (model != 1u) {
        if (litImpostor) {
            const vec4 normalDepth = textureGrad(materialNormalTexture, materialSampleUv, uvDx, uvDy) * 2.0 - 1.0;
            const mat3 objectNormalToWorld = mat3(inWorldTangent, inWorldBitangent, inWorldNormal);
            surfaceNormal = safeNormalize(objectNormalToWorld * normalDepth.xyz,
                                          safeNormalize(objectNormalToWorld[1], vec3(0,1,0)));
            geomNormal = surfaceNormal;
            normVar = clamp(1.0 - dot(normalDepth.xyz,normalDepth.xyz), 0.0, 0.25);
            // Evaluate receiver shadows, GI and local lights at the leaf inside
            // the shell. Raster depth and the source tree's shadow caster stay independent.
            lightingPosition += inShadowPosition.xyz * (normalDepth.w - inShadowPosition.w);
        } else if (model == 4u) {
            const float tanLenSq = dot(inWorldTangent, inWorldTangent);
            const vec3 preFiberTangent = (tanLenSq > 1.0e-8)
                ? inWorldTangent * inversesqrt(tanLenSq)
                : normalize(abs(geomNormal.y) < 0.9
                    ? cross(geomNormal, vec3(0.0, 1.0, 0.0))
                    : cross(geomNormal, vec3(1.0, 0.0, 0.0)));
            const vec3 dTdx = dFdx(preFiberTangent);
            const vec3 dTdy = dFdy(preFiberTangent);
            hairTanVar = min(dot(dTdx, dTdx) + dot(dTdy, dTdy), 0.30);
        } else {
            float mapVariance;
            surfaceNormal = sampleWorldNormal(uvDx, uvDy, filteredDetail, mapVariance);
            const vec3 dNdx = dFdx(surfaceNormal);
            const vec3 dNdy = dFdy(surfaceNormal);
            normVar = min(dot(dNdx, dNdx) + dot(dNdy, dNdy) + mapVariance, 0.25);
        }
    }

#ifdef NANE_SPOM
    if (!hit.visible) discard;
#endif
    const vec4 baseColor = sampledBaseColor * inBaseColor;
    const bool useMask = materialUsesAlpha(pushConstants.padding, inWorldPosition, frame.cameraPosition.xyz, frame.foliageAlphaDistanceSquared);
    float cutoutCoverage = baseColor.a;
    if (useAlphaToCoverage && (pushConstants.padding & kMaterialAlphaMaskBit) != 0u) {
        // MSAA samples represent coverage of the authored isocontour. Raw
        // atlas opacity can be low across an entire opaque needle or leaf.
        const float cutoff = float(pushConstants.padding >> 16u) / 65535.0;
        cutoutCoverage = clamp(0.5 + (baseColor.a - cutoff) / max(fwidth(baseColor.a), 1.0 / 255.0), 0.0, 1.0);
    }
#if !defined(NANE_OPAQUE_EARLY_Z) && !defined(NANE_TRANSPARENT_PASS)
    if (!lodKeep(inLodToken, uvec2(gl_FragCoord.xy))) discard;
#ifndef NANE_SPOM
    if (useMask && model != 4u && !materialKeepsAlpha(pushConstants.padding, baseColor.a)) discard;
#endif
#endif

    const float kHairOpaqueCoreThreshold = 0.78;
    float strandCoverage = clamp(baseColor.a, 0.0, 1.0);
    if (proceduralHair) {
        const float edgeS = clamp(inMaterialParameters.w, -1.0, 1.0);
        const float cyl = sqrt(max(1.0 - edgeS * edgeS, 0.0));
        // Thin ribbons already spread their optical coverage over a minimum
        // raster width in the vertex shader. Taper that footprint to zero at
        // the edges to avoid a step when a sample enters or leaves the ribbon.
        // 1.30 * integral(1-s*s) matches the resolved cylinder profile area.
        const float filtered = 1.30 * (1.0 - edgeS * edgeS);
        const float fiberProfile = mix(mix(0.38, 1.0, cyl), filtered,
                                  filteredDetail ? smoothstep(0.5, 1.35, hairFootprint) : 0.0);
        strandCoverage = clamp(baseColor.a * fiberProfile, 0.0, 1.0);
    }
#if !defined(NANE_OPAQUE_EARLY_Z) && !defined(NANE_TRANSPARENT_PASS)
    if (model == 4u && strandCoverage < kHairOpaqueCoreThreshold) discard;
#endif
#ifdef NANE_TRANSPARENT_PASS
#ifdef NANE_FIBER_DETAIL
    // For generated children the two projected edges replace the shadow
    // coordinate. The shadow receiver uses the actual world position.
    if (childFiber) {
        strandCoverage = min(.77, inBaseColor.a*tressfxCoverage(inShadowPosition, gl_FragCoord.xy));
    }
#endif
    // A lock's feathered tips use the same depth-tested fringe pass as analytic fibers.
    if (model == 4u && (strandCoverage >= kHairOpaqueCoreThreshold || strandCoverage < 1.0/255.0)) discard;
#endif

    vec3 clampedBaseColor = clamp(baseColor.rgb, vec3(0.0), vec3(1.0));
    vec3 shadedColor = clampedBaseColor;
    vec3 surfaceMaterialParameters = inMaterialParameters.xyz;
#ifdef NANE_PROJECT_SURFACE
    float surfaceExposure = 1.0;
#endif
    PbrLightingComponents lightingComponents;
    lightingComponents.diffuse = vec3(0.0);
    lightingComponents.specular = vec3(0.0);
    if (model != 1u) {
        const vec4 sampledMetallicRoughness =
            textureGrad(materialMetallicRoughnessTexture, materialSampleUv, uvDx, uvDy);
        if (litImpostor) subsurfaceStrength *= sampledMetallicRoughness.a;
        surfaceMaterialParameters = vec3(
            inMaterialParameters.x * sampledMetallicRoughness.b,
            inMaterialParameters.y * sampledMetallicRoughness.g,
            inMaterialParameters.z * ((pushConstants.padding & 4u) != 0u
                ? sampledMetallicRoughness.r : 1.0));
#ifdef NANE_PROJECT_SURFACE
        if (materialEmission.surfaceLayer > 0.0) {
#ifdef NANE_PROJECT_MATERIAL_RESPONSE
            surfaceExposure = shadeProjectSurface(materialEmission.surfaceLayer, inWorldPosition.xz, inUv,
                dWorldDx.xz, dWorldDy.xz, rawUvDx, rawUvDy, geomNormal,
                clampedBaseColor, surfaceNormal, surfaceMaterialParameters.y, normVar,
                surfaceMaterialParameters.x, subsurfaceStrength, profile);
            if (model == 0u && profile != 0u && subsurfaceStrength > 0.) model = 2u;
#else
            surfaceExposure = shadeProjectSurface(materialEmission.surfaceLayer, inWorldPosition.xz, inUv,
                dWorldDx.xz, dWorldDy.xz, rawUvDx, rawUvDy, geomNormal,
                clampedBaseColor, surfaceNormal, surfaceMaterialParameters.y, normVar);
#endif
        }
#endif
        if (opaqueSkinClass == 0u && (pushConstants.padding & 256u) != 0u) {
            float wet = wetSand(inWorldPosition, frame.oceanParameters.x);
            clampedBaseColor *= mix(vec3(1),vec3(.32,.39,.43),wet);
            surfaceMaterialParameters.y = mix(surfaceMaterialParameters.y,.15,wet);
            surfaceNormal = normalize(mix(surfaceNormal,geomNormal,wet*.68));
            normVar *= 1.0-wet*.85;
        }
        if (model == 4u) {
            vec3 strandNormal = geomNormal;
            vec3 strandTangent = inWorldTangent;
            float shaftId = -1.0;
            if (childFiber) {
                shaftId = inMaterialParameters.w - 2.0;
            } else if (!proceduralHair) {
                // The card atlas resolves the fiber ridges across a lock. Tilt
                // the fiber frame together so highlights still follow the flow.
                vec2 tilt = textureGrad(materialNormalTexture, materialSampleUv, uvDx, uvDy).rg;
                if (materialEmission.normalXYEncoding >= 0.0) tilt = tilt * 2.0 - 1.0;
                vec3 along = safeNormalize(inWorldTangent, vec3(0.0, -1.0, 0.0));
                vec3 across = safeNormalize(cross(geomNormal, along), vec3(1.0, 0.0, 0.0));
                // Groom atlases opt in with metallic=1 on a keratin material.
                // The blue channel encodes transverse flow and alpha the shaft
                // ID. Neither is needed for metalness on dielectric fibers.
                if (inMaterialParameters.x > .99 && sampledMetallicRoughness.b > .01) {
                    along = safeNormalize(along + across * ((sampledMetallicRoughness.b-.5)*1.3), along);
                    across = safeNormalize(cross(geomNormal,along),across);
                    shaftId = sampledMetallicRoughness.a;
                }
                strandNormal = safeNormalize(geomNormal + across * tilt.y + along * tilt.x, geomNormal);
                strandTangent = along - strandNormal * dot(strandNormal, along);
            }
            lightingComponents = evaluateHairSurfaceComponents(
                clampedBaseColor,
                surfaceMaterialParameters,
                strandNormal,
                strandTangent,
                lightingPosition,
                hairTanVar, shaftId);
        } else {
            const float r = clamp(surfaceMaterialParameters.y, pbrMinimumRoughness, 1.0);
            const float alpha = r * r;
            const float alphaAA = clamp(alpha * alpha + 0.35 * normVar, 0.0, 1.0);
            surfaceMaterialParameters.y = clamp(sqrt(sqrt(alphaAA)), pbrMinimumRoughness, 1.0);
            const float dielectricF0 = skinProfile && (pushConstants.padding & kMaterialSkinSpecularBit) != 0u
                ? inDielectricF0 * sampledMetallicRoughness.a : inDielectricF0;
            lightingComponents = evaluateLitSurfaceWithCurvature(
                clampedBaseColor,
                surfaceMaterialParameters,
                surfaceNormal,
                geomNormal,
                lightingPosition,
                dielectricF0,
                model,
                profile,
                subsurfaceStrength,
                skinCurvature);
        }
        shadedColor = lightingComponents.diffuse + lightingComponents.specular;
    }

    applySurfaceWorkloadModulation(
        inInstanceIndex, shadedColor, lightingComponents);

    vec3 emittedRadiance = vec3(0.0);
    if (any(greaterThan(materialEmission.emissiveFactor.rgb, vec3(0.0)))) {
        emittedRadiance = textureGrad(materialEmissiveTexture, materialSampleUv, uvDx, uvDy).rgb
            * materialEmission.emissiveFactor.rgb;
#ifdef NANE_PROJECT_SURFACE
        emittedRadiance *= surfaceExposure;
#endif
        if (materialEmission.runtimeEmission > 0.5)
            emittedRadiance *= uintBitsToFloat(lighting.localLightCounts.w);
    }

#ifdef NANE_TRANSPARENT_PASS
    const float lodPresence = lodKeep(inLodToken, uvec2(gl_FragCoord.xy)) ? 1.0 : 0.0;
    const float rawOpacity = clamp(baseColor.a, 0.0, 1.0);
    const bool backFaceTwoSided =
        (pushConstants.padding & kMaterialTwoSidedBit) != 0u && !gl_FrontFacing;
    float effectiveAlpha = 0.0;
    vec3 premulRgb = vec3(0.0);
    if (model == 1u) {
        effectiveAlpha = rawOpacity * (backFaceTwoSided ? 0.5 : 1.0) * lodPresence;
        premulRgb = min((clampedBaseColor + emittedRadiance) * effectiveAlpha, vec3(65504.0));
    } else if (model == 4u) {
        effectiveAlpha = strandCoverage * lodPresence;
        premulRgb = min(
            (lightingComponents.diffuse + lightingComponents.specular + emittedRadiance)
                * effectiveAlpha,
            vec3(65504.0));
    } else {
        const vec3 viewDir = safeNormalize(
            frame.cameraPosition.xyz - inWorldPosition,
            vec3(0.0, 0.0, 1.0));
        const float nDotV = max(dot(surfaceNormal, viewDir), 1.0e-4);
        const float metallic = clamp(surfaceMaterialParameters.x, 0.0, 1.0);
        const float roughness = clamp(surfaceMaterialParameters.y, pbrMinimumRoughness, 1.0);
        const vec3 reflectanceAtNormal = mix(vec3(inDielectricF0), clampedBaseColor, metallic);
        const vec3 fresnel = fresnelSchlickRoughness(nDotV, reflectanceAtNormal, roughness);
        const float fresnelStrength = clamp(max(fresnel.r, max(fresnel.g, fresnel.b)), 0.0, 1.0);
        const float specWeight = backFaceTwoSided ? 0.35 : 1.0;
        const float bodyOpacity = rawOpacity * (backFaceTwoSided ? 0.45 : 1.0);
        const float dielectricGlassFactor =
            (materialIsExplicitGlass(pushConstants.padding) || (metallic < 0.25 && roughness < 0.25))
                ? fresnelStrength
                : 0.0;
        effectiveAlpha = clamp(
            bodyOpacity + (1.0 - bodyOpacity) * max(fresnelStrength, dielectricGlassFactor) * specWeight,
            0.0, 1.0) * lodPresence;
        premulRgb = min(
            (lightingComponents.diffuse * bodyOpacity + lightingComponents.specular * specWeight
                + emittedRadiance * bodyOpacity)
                * lodPresence,
            vec3(65504.0));
    }
#ifdef NANE_PROJECT_SURFACE
    float surfaceOpacity = projectSurfaceOpacity(materialEmission.surfaceLayer, surfaceExposure);
    premulRgb *= surfaceOpacity;
    effectiveAlpha *= surfaceOpacity;
#endif
#ifdef NANE_SSS_OUTPUT
    outColor = vec4(0.0, 0.0, 0.0, effectiveAlpha);
    outSubsurfaceBase = vec4(premulRgb, effectiveAlpha);
#else
    outColor = vec4(premulRgb, effectiveAlpha);
#endif
#else
    // Negative HDR alpha is reserved for selected visible surfaces on the 1x
    // spatial path. MSAA alpha-to-coverage and temporal inputs keep normal alpha.
    const float opaqueOutputAlpha = (pushConstants.padding & kMaterialLocalResolveBit) != 0u ? -1.0 :
        useMask
            ? cutoutCoverage
            : 1.0;
    writeLitSurface(
        lightingComponents.diffuse, lightingComponents.specular + emittedRadiance,
        shadedColor + emittedRadiance,
        opaqueOutputAlpha, model, profile,
        subsurfaceStrength);
#endif
#ifdef NANE_SSS_TEMPORAL
#ifdef NANE_SPOM
    writeTemporalSurfaceOutputs(currentHitClip, previousHitClip);
#else
    writeTemporalSurfaceOutputs(inCurrentClip, inPreviousClip);
#endif
#else
    writeNonTemporalSurfaceOutputs();
#endif
}

#endif
