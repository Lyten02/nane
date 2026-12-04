#version 450
#extension GL_GOOGLE_include_directive : require
#include "visibility_layout.glsl"
#include "grass_vertex.glsl"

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
} frame;
struct Instance {
    vec4 row0; vec4 row1; vec4 row2;
    vec4 baseColor; vec4 materialParameters;
    float indexOfRefraction; uint shadingModel; uint subsurfaceProfile; float subsurfaceStrength;
    vec4 previousRow0; vec4 previousRow1; vec4 previousRow2;
};
layout(set = 0, binding = 1, std430) readonly buffer Instances { Instance instances[]; };
layout(set = 0, binding = 5, std430) readonly buffer VisibilityBuffer {
    uint visibilityCounters[kVisibilityCounters];
    uint visibleIndices[];
};
layout(location = 0) in vec3 inPosition;
layout(location = 2) in vec2 inUv;
layout(location = 1) out vec4 outBaseColor;
layout(location = 6) out vec2 outUv;
layout(location = 13) flat out uint outLodToken;
layout(push_constant) uniform ShadowPush { layout(offset = 16) mat4 light; } shadowPush;
void main()
{
    const uint sourceIndex = frame.globalRotation.y > 0.5
        ? visibleIndices[gl_InstanceIndex] : uint(gl_InstanceIndex);
    const Instance instance = instances[sourceIndex];
    vec3 localPosition = inPosition;
    vec2 surfaceUv = vec2(inUv.x, 1.0 - inUv.y);
    if (NANE_ENABLE_GPU_GRASS) {
        const GrassVertexResult grass = evaluateProceduralGrassVertex(
            inUv,
            frame.globalRotation.z,
            instance.row0,
            instance.row2, inPosition, vec3(0), vec3(0));
        localPosition = frame.globalRotation.z <= 0.0 ? inPosition : grass.localPosition;
        surfaceUv = grass.surfaceUv;
    }
    localPosition.xz += grassWave(inPosition, frame.globalRotation.z, instance.row0, instance.row2).offsetXZ;
    const vec4 p = vec4(localPosition, 1);
    gl_Position = shadowPush.light * vec4(dot(instance.row0, p), dot(instance.row1, p), dot(instance.row2, p), 1);
    outUv = surfaceUv;
    outBaseColor = instance.baseColor;
    outLodToken = 0u;
}
