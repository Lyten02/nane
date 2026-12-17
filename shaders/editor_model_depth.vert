#version 450
#extension GL_GOOGLE_include_directive : require
#include "visibility_layout.glsl"
#include "lod_fade.glsl"
#include "grass_vertex.glsl"
#include "spherical_impostor.glsl"

layout(set = 0, binding = 0, std140) uniform FrameUniforms
{
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
    NANE_WIND_FRAME
} frame;
struct EditorInstanceData
{
    vec4 modelRow0; vec4 modelRow1; vec4 modelRow2;
    vec4 baseColor; vec4 materialParameters;
    float indexOfRefraction; uint shadingModel; uint subsurfaceProfile; float subsurfaceStrength;
    vec4 previousRow0; vec4 previousRow1; vec4 previousRow2;
};
layout(set = 0, binding = 1, std430) readonly buffer InstanceBuffer
{
    EditorInstanceData instances[];
};
layout(set = 0, binding = 5, std430) readonly buffer VisibilityBuffer
{
    uint visibilityCounters[kVisibilityCounters];
    uint visibleIndices[];
};
layout(location = 0) in vec3 inPosition;
layout(location = 2) in vec2 inUv;
#ifdef NANE_DEPTH_MATERIAL_COVERAGE
layout(location = 1) out vec4 outBaseColor;
layout(location = 4) out vec3 outWorldPosition;
layout(location = 6) out vec2 outUv;
#endif
layout(location = 13) flat out uint outLodToken;
invariant gl_Position;
#ifdef NANE_SELECTION
#include "selection_vertex.glsl"
#endif

void main()
{
    const uint token = frame.globalRotation.x > 0.5
        ? visibleIndices[gl_InstanceIndex] : uint(gl_InstanceIndex);
#ifdef NANE_SELECTION
    if (!selectedInstance(lodSource(token))) return;
#endif
    const EditorInstanceData instance = instances[lodSource(token)];
    vec3 sourcePosition = inPosition;
    vec2 surfaceUv = vec2(inUv.x, 1.0 - inUv.y);
    vec4 impostorDepthRay;
    if (grassWind.impostorCenter.w != 0.0)
        surfaceUv = sphericalImpostorUv(inPosition, frame.cameraPosition.xyz, instance.modelRow0, instance.modelRow1, instance.modelRow2, impostorDepthRay);
    GrassWaveSample wave = grassWave(inPosition, frame.globalRotation.z, instance.modelRow0,
        instance.modelRow1, instance.modelRow2, frame.windForcing, frame.windPixelPlane);
    if (NANE_ENABLE_GPU_GRASS)
    {
        const GrassVertexResult grass = evaluateProceduralGrassVertex(
            inUv,
            frame.globalRotation.z, wave.legacy, frame.windForcing.xy,
            instance.modelRow0,
            instance.modelRow2, inPosition, vec3(0), vec3(0));
        sourcePosition = frame.globalRotation.z <= 0.0 ? inPosition : grass.localPosition;
        surfaceUv = grass.surfaceUv;
    }
    sourcePosition.xz += wave.offsetXZ;
    const vec4 localPosition = vec4(sourcePosition, 1.0);
    const vec3 worldPosition = vec3(
        dot(instance.modelRow0, localPosition),
        dot(instance.modelRow1, localPosition),
        dot(instance.modelRow2, localPosition));
#ifdef NANE_DEPTH_MATERIAL_COVERAGE
    outWorldPosition = worldPosition;
    outBaseColor = instance.baseColor;
    outUv = surfaceUv;
#endif
    outLodToken = modelCoverageToken(token, instance.materialParameters.w);
    gl_Position = frame.viewProjection * vec4(worldPosition, 1.0);
}
