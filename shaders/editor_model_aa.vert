#version 450
#extension GL_GOOGLE_include_directive : require
#ifdef NANE_MESH_STAGE
#extension GL_EXT_mesh_shader : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_ARB_shader_draw_parameters : require
#include "model_meshlet_layout.glsl"
#define MODEL_VARYING(index)
#define MODEL_FLAT_VARYING(index)
#define MODEL_CLIP clipPosition
#define MODEL_INSTANCE instanceIndex
#else
#define MODEL_VARYING(index) layout(location = index) out
#define MODEL_FLAT_VARYING(index) layout(location = index) flat out
#define MODEL_CLIP gl_Position
#define MODEL_INSTANCE gl_InstanceIndex
#endif
#ifdef NANE_STATIC_BATCH
layout(set=3,binding=6,std430) readonly buffer StaticLookup {
    uvec4 entries[256], batches[128];
    uint materials[];
};
layout(location=3) flat out uint materialSlot;
#endif
#include "visibility_layout.glsl"
#include "pbr_material.glsl"
#include "lod_fade.glsl"
#include "grass_vertex.glsl"
#include "spherical_impostor.glsl"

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
    vec4 shadowMapParameters;
    mat4 unjitteredViewProjection;
    mat4 previousUnjitteredViewProjection;
    NANE_WIND_FRAME
} frame;

#include "model_instance_data.glsl"

layout(set = 0, binding = 5, std430) readonly buffer VisibilityBuffer
{
    uint visibilityCounters[kVisibilityCounters];
    uint visibleIndices[];
};

#ifndef NANE_MESH_STAGE
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in vec3 inPreviousPosition;
#endif

// Locations 0..7 intentionally match editor_scene_aa.vert.
MODEL_VARYING(0) vec3 outWorldNormal;
MODEL_VARYING(1) vec4 outBaseColor;
MODEL_FLAT_VARYING(2) uint outInstanceIndex;
#ifdef NANE_MESH_STAGE
vec4 outShadowPosition;
#endif
MODEL_VARYING(4) vec4 outCurrentClip;
MODEL_VARYING(5) vec4 outPreviousClip;
MODEL_VARYING(6) vec3 outWorldPosition;
MODEL_VARYING(7) vec4 outMaterialParameters;
MODEL_VARYING(8) vec2 outUv;
#ifdef NANE_MESH_STAGE
vec3 outWorldTangent, outWorldBitangent;
#else
MODEL_VARYING(9) vec4 outTangentSign;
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

MODEL_FLAT_VARYING(11) float outDielectricF0;
MODEL_FLAT_VARYING(12) uint outMaterialModel;
MODEL_FLAT_VARYING(13) uint outLodToken;
MODEL_FLAT_VARYING(14) uint outSubsurfaceProfile;
MODEL_FLAT_VARYING(15) float outSubsurfaceStrength;

// Identical clip depth across the depth-only and EQUAL color pipelines.
#ifdef NANE_MESH_STAGE
#define NANE_MESH_TEMPORAL 1
#include "model_mesh_surface.glsl"
void shadeMeshVertex(uint lane, uint instanceIndex, vec3 inPosition, vec3 inNormal, vec2 inUv, vec4 inTangent)
{
    vec4 clipPosition;
    vec3 inPreviousPosition = inPosition;
#else
invariant gl_Position;
void main()
{
#endif
    const uint token = frame.globalRotation.x > 0.5
        ? visibleIndices[MODEL_INSTANCE] : MODEL_INSTANCE;
    const uint sourceIndex = lodSource(token);
#ifdef NANE_STATIC_BATCH
    materialSlot = materials[sourceIndex];
#endif
    const EditorInstanceData instance = instances[sourceIndex];
    outLodToken = modelCoverageToken(token, instance.materialParameters.w);
    const bool isGpuGrass = NANE_ENABLE_GPU_GRASS;
    vec3 sourcePosition = inPosition;
    vec3 previousSourcePosition = inPreviousPosition;
    vec3 sourceNormal = inNormal;
    vec4 sourceTangent = inTangent;
    vec2 surfaceUv = vec2(inUv.x, 1.0 - inUv.y);
    vec4 impostorDepthRay;
    if (grassWind.impostorCenter.w != 0.0)
        surfaceUv = sphericalImpostorUv(inPosition, frame.cameraPosition.xyz, instance.modelRow0, instance.modelRow1, instance.modelRow2, impostorDepthRay);
    vec4 materialParameters = instance.materialParameters;
    uint shadingModel = instance.shadingModel;
    uint subsurfaceProfile = instance.subsurfaceProfile;
    float subsurfaceStrength = instance.subsurfaceStrength;
    GrassWaveSample wave = grassWave(inPosition, frame.globalRotation.z, instance.modelRow0,
        instance.modelRow1, instance.modelRow2, frame.windForcing, frame.windPixelPlane);
    GrassWaveSample previousWave = grassWave(inPreviousPosition, frame.globalRotation.w, instance.previousRow0,
        instance.previousRow1, instance.previousRow2, frame.previousWindForcing, frame.previousWindPixelPlane);
    if (isGpuGrass)
    {
        const GrassVertexResult grass = evaluateProceduralGrassVertex(
            inUv,
            frame.globalRotation.z, wave.legacy, frame.windForcing.xy,
            instance.modelRow0,
            instance.modelRow2, inPosition, inNormal, inTangent.xyz);
        const GrassVertexResult previousGrass = evaluateProceduralGrassVertex(
            inUv,
            frame.globalRotation.w, previousWave.legacy, frame.previousWindForcing.xy,
            instance.previousRow0,
            instance.previousRow2, inPreviousPosition, inNormal, inTangent.xyz);
        sourcePosition = frame.globalRotation.z <= 0.0 ? inPosition : grass.localPosition;
        previousSourcePosition = frame.globalRotation.w <= 0.0 ? inPreviousPosition : previousGrass.localPosition;
        sourceNormal = grass.localNormal;
        sourceTangent = vec4(grass.localTangent, 1.0);
        surfaceUv = grass.surfaceUv;
        materialParameters.z *= grass.ambientOcclusionScale;
        shadingModel = NANE_MATERIAL_MODEL_SUBSURFACE;
        subsurfaceProfile = NANE_SUBSURFACE_PROFILE_FOLIAGE;
        subsurfaceStrength = subsurfaceStrength > 0.0
            ? subsurfaceStrength
            : NANE_GRASS_DEFAULT_SSS_STRENGTH;
    }
    sourcePosition.xz += wave.offsetXZ;
    previousSourcePosition.xz += previousWave.offsetXZ;
    sourceNormal.y -= dot(sourceNormal.xz, wave.slopeXZ);
    sourceTangent.xz += wave.slopeXZ * sourceTangent.y;
    materialParameters.y *= 1.0 - NANE_GRASS_CREST_ROUGHNESS_REDUCTION * wave.sheen;
    const vec4 localPosition = vec4(sourcePosition, 1.0);
    const vec4 previousLocalPosition = vec4(previousSourcePosition, 1.0);
    const vec3 worldPosition = vec3(
        dot(instance.modelRow0, localPosition),
        dot(instance.modelRow1, localPosition),
        dot(instance.modelRow2, localPosition));
    const vec4 world = vec4(worldPosition, 1.0);

    const vec3 column0 = vec3(
        instance.modelRow0.x,
        instance.modelRow1.x,
        instance.modelRow2.x);
    const vec3 column1 = vec3(
        instance.modelRow0.y,
        instance.modelRow1.y,
        instance.modelRow2.y);
    const vec3 column2 = vec3(
        instance.modelRow0.z,
        instance.modelRow1.z,
        instance.modelRow2.z);

    const vec3 cofactorNormal =
        cross(column1, column2) * sourceNormal.x
        + cross(column2, column0) * sourceNormal.y
        + cross(column0, column1) * sourceNormal.z;
    const float determinantValue =
        dot(column0, cross(column1, column2));
    const float orientation =
        determinantValue < 0.0 ? -1.0 : 1.0;
    const vec3 transformedNormal =
        cofactorNormal * orientation;
    const vec3 linearNormal =
        column0 * sourceNormal.x
        + column1 * sourceNormal.y
        + column2 * sourceNormal.z;
    const vec3 worldNormal =
        safeNormalize(
            transformedNormal,
            safeNormalize(linearNormal, vec3(0.0, 1.0, 0.0)));

    vec3 worldTangent =
        column0 * sourceTangent.x
        + column1 * sourceTangent.y
        + column2 * sourceTangent.z;
    worldTangent -=
        worldNormal * dot(worldNormal, worldTangent);
    const vec3 tangentFallbackAxis =
        abs(worldNormal.z) < 0.999
        ? vec3(0.0, 0.0, 1.0)
        : vec3(0.0, 1.0, 0.0);
    worldTangent = safeNormalize(
        worldTangent,
        safeNormalize(
            cross(tangentFallbackAxis, worldNormal),
            vec3(1.0, 0.0, 0.0)));
    const float tangentHandedness =
        (sourceTangent.w < 0.0 ? -1.0 : 1.0) * orientation;
    vec4 vertexBaseColor = instance.baseColor;
    vec4 vertexMaterialParameters = materialParameters;
    MODEL_CLIP = frame.viewProjection * world;
    if (shadingModel == 4u)
    {
        if (inUv.x >= 1.0)
        {
            const float clumpId = floor(inUv.x) - 1.0;
            const float halfWidthModel = fract(inUv.x) * 0.004;
            surfaceUv = vec2((clumpId + 0.5) / 512.0, 1.0 - inUv.y);
            const vec3 projRow0 = vec3(
                frame.viewProjection[0][0],
                frame.viewProjection[1][0],
                frame.viewProjection[2][0]);
            const vec3 projRow1 = vec3(
                frame.viewProjection[0][1],
                frame.viewProjection[1][1],
                frame.viewProjection[2][1]);
            const vec3 projRow3 = vec3(
                frame.viewProjection[0][3],
                frame.viewProjection[1][3],
                frame.viewProjection[2][3]);
            const vec3 dir3 = safeNormalize(projRow3, vec3(0.0, 0.0, 1.0));
            const float p00 = length(projRow0 - dir3 * dot(projRow0, dir3));
            const float p11 = length(projRow1 - dir3 * dot(projRow1, dir3));
            const float viewportHeight =
                frame.cameraPosition.w > 1.0 ? frame.cameraPosition.w : 720.0;
            const float viewportWidth =
                max(viewportHeight * (p11 / max(p00, 1.0e-6)), 1.0);

            const vec3 localSide = safeNormalize(
                cross(sourceNormal, sourceTangent.xyz),
                vec3(1.0, 0.0, 0.0));
            const vec3 transformedSide =
                column0 * localSide.x
                + column1 * localSide.y
                + column2 * localSide.z;
            const float transformedSideLenSq = dot(transformedSide, transformedSide);
            const float modelScale = transformedSideLenSq > 1.0e-12
                ? sqrt(transformedSideLenSq)
                : 1.0;
            const vec3 sideWorld = transformedSideLenSq > 1.0e-12
                ? (transformedSide * inversesqrt(transformedSideLenSq))
                : safeNormalize(
                    cross(worldNormal, worldTangent) * orientation,
                    vec3(1.0, 0.0, 0.0));

            const vec4 clipSide4 = frame.viewProjection * vec4(sideWorld, 0.0);
            const vec2 ndcPos = MODEL_CLIP.xy / max(abs(MODEL_CLIP.w), 1.0e-4);
            const vec2 sidePxVec =
                ((clipSide4.xy - ndcPos * clipSide4.w) / max(abs(MODEL_CLIP.w), 1.0e-4))
                * vec2(viewportWidth, viewportHeight) * 0.5;
            const float sidePxPerMeter = length(sidePxVec);
            const float trueHalfWidthPx = halfWidthModel * modelScale * sidePxPerMeter;
            const float minHalfWidthPx = 0.72;
            const float sideSign = (sourceTangent.w < 0.0 ? -1.0 : 1.0);
            if (trueHalfWidthPx < minHalfWidthPx && MODEL_CLIP.w > 1.0e-4)
            {
                vec2 expandDirPx = vec2(0.0);
                if (sidePxPerMeter > 1.0e-4)
                {
                    expandDirPx = sidePxVec / sidePxPerMeter;
                }
                else
                {
                    const vec4 clipTang4 = frame.viewProjection * vec4(worldTangent, 0.0);
                    const vec2 tangPxVec =
                        ((clipTang4.xy - ndcPos * clipTang4.w) / MODEL_CLIP.w)
                        * vec2(viewportWidth, viewportHeight) * 0.5;
                    const float tangPxLen = length(tangPxVec);
                    if (tangPxLen > 1.0e-5)
                    {
                        expandDirPx = vec2(-tangPxVec.y, tangPxVec.x) / tangPxLen;
                    }
                }
                MODEL_CLIP.xy += expandDirPx
                    * (sideSign * (minHalfWidthPx - trueHalfWidthPx) * 2.0
                       / vec2(viewportWidth, viewportHeight) * MODEL_CLIP.w);
            }
            vertexBaseColor = vec4(
                instance.baseColor.rgb,
                instance.baseColor.a
                    * clamp(trueHalfWidthPx / max(trueHalfWidthPx, minHalfWidthPx), 0.04, 1.0));
            vertexMaterialParameters = vec4(materialParameters.xyz, sideSign);
        }
        else
        {
            vertexMaterialParameters = vec4(materialParameters.xyz, 0.0);
        }
    }

    outWorldNormal = worldNormal;
    outBaseColor = vertexBaseColor;
    outInstanceIndex = uint(instance.materialParameters.w);
    outCurrentClip = frame.unjitteredViewProjection * world;
    outPreviousClip =
        frame.previousUnjitteredViewProjection * vec4(
            dot(instance.previousRow0, previousLocalPosition),
            dot(instance.previousRow1, previousLocalPosition),
            dot(instance.previousRow2, previousLocalPosition), 1.0);
    outWorldPosition = worldPosition;
    outMaterialParameters = vertexMaterialParameters;
    float f0 = materialDielectricF0(instance.indexOfRefraction);
    outDielectricF0 = mix(f0, max(f0, NANE_GRASS_CREST_DIELECTRIC_F0), wave.sheen);
    outMaterialModel = shadingModel;
    outSubsurfaceProfile = subsurfaceProfile;
    outSubsurfaceStrength = subsurfaceStrength;
    // Match the direct editor path: cooked FBX/OBJ UVs are authoring-space
    // bottom-left coordinates, while decoded texture rows are top-to-bottom.
    // Do not alter the tangent basis; OpenGL-style normal maps remain authored
    // against the original model UV directions.
    outUv = surfaceUv;
#ifdef NANE_MESH_STAGE
    outWorldTangent = worldTangent;
    outWorldBitangent = safeNormalize(cross(worldNormal, worldTangent),vec3(0,0,1))*tangentHandedness;
#else
    outTangentSign = vec4(worldTangent, tangentHandedness);
#endif
    if (grassWind.impostorRadii.w != 0.0) {
        // Object-space normals use the inverse transpose even with non-uniform
        // or reflected instances. Its common scale cancels on normalization.
#ifdef NANE_MESH_STAGE
        outWorldTangent = cross(column1, column2) * orientation;
        outWorldBitangent = cross(column2, column0) * orientation;
        outWorldNormal = cross(column0, column1) * orientation;
        outShadowPosition = impostorDepthRay;
#else
        // Shell materials are instance-constant. Repurpose their varyings
        // for the full depth ray and inverse-transpose basis, including shear.
        outBaseColor.rgb = impostorDepthRay.xyz;
        outInstanceIndex = sourceIndex;
        outTangentSign = vec4(cross(column1, column2) * orientation, 1);
        outMaterialParameters = vec4(cross(column2,column0)*orientation,impostorDepthRay.w);
        outWorldNormal = cross(column0, column1) * orientation;
#endif
    }
#ifdef NANE_MESH_STAGE
    gl_MeshVerticesEXT[lane].gl_Position = clipPosition;
    writeMeshSurface(lane, sourceIndex);
#endif
}
#ifdef NANE_MESH_STAGE
#include "model_meshlet_main.glsl"
#endif
