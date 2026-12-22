#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_SPOM 1
#define NANE_SPOM_VERTEX 1
#include "graphics_push.glsl"
#include "visibility_layout.glsl"
#include "lod_fade.glsl"
#include "model_instance_data.glsl"
#include "pbr_material.glsl"

layout(set = 0, binding = 0, std140) uniform Frame {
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
} frame;
layout(set = 0, binding = 5, std430) readonly buffer VisibilityBuffer {
    uint counters[kVisibilityCounters];
    uint visibleIndices[];
};
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 1) out vec4 outBaseColor;
#ifndef NANE_SPOM_DEPTH
layout(location = 3) in vec4 inTangent;
layout(location = 2) flat out uint outInstanceIndex;
layout(location = 3) out vec4 outShadowPosition;
layout(location = 11) flat out float outDielectricF0;
layout(location = 12) flat out uint outMaterialModel;
layout(location = 14) flat out uint outSubsurfaceProfile;
layout(location = 15) flat out float outSubsurfaceStrength;
#endif
layout(location = 0) out vec3 outWorldNormal;
layout(location = 13) flat out uint outLodToken;
layout(location = 16) out vec4 outLayer;
#ifdef NANE_SPOM_POINT
layout(location = 17) flat out vec3 outPointLight;
#endif
#ifdef NANE_SSS_TEMPORAL
layout(location = 4) in vec3 inPreviousPosition;
layout(location = 4) out vec4 outCurrentClip;
layout(location = 5) out vec4 outPreviousClip;
layout(location = 6) out vec3 outWorldPosition;
layout(location = 7) out vec4 outMaterialParameters;
layout(location = 8) out vec2 outUv;
layout(location = 9) out vec3 outWorldTangent;
layout(location = 10) out vec3 outWorldBitangent;
layout(location = 17) out vec4 outPreviousLayerClip;
#else
layout(location = 4) out vec3 outWorldPosition;
layout(location = 6) out vec2 outUv;
#ifndef NANE_SPOM_DEPTH
layout(location = 5) out vec4 outMaterialParameters;
layout(location = 7) out vec3 outWorldTangent;
layout(location = 8) out vec3 outWorldBitangent;
#endif
#endif
invariant gl_Position;
#ifdef NANE_SELECTION
#include "selection_vertex.glsl"
#endif

void main()
{
#ifdef NANE_SPOM_POINT
    const uint source = uint(gl_InstanceIndex);
#elif defined(NANE_SPOM_SHADOW)
    const uint token = frame.globalRotation.y > 0.5 ? visibleIndices[gl_InstanceIndex] : uint(gl_InstanceIndex);
    const uint source = token;
#else
    const uint token = frame.globalRotation.x > 0.5 ? visibleIndices[gl_InstanceIndex] : uint(gl_InstanceIndex);
    const uint source = lodSource(token);
#endif
#ifdef NANE_SELECTION
    if (!selectedInstance(source)) return;
#endif
    EditorInstanceData instance = instances[source];
    mat3 linear = transpose(mat3(instance.modelRow0.xyz, instance.modelRow1.xyz, instance.modelRow2.xyz));
    vec3 origin = vec3(instance.modelRow0.w, instance.modelRow1.w, instance.modelRow2.w);
    vec3 base = linear * inPosition + origin;
    vec3 cofactor = mat3(cross(linear[1], linear[2]), cross(linear[2], linear[0]),
                         cross(linear[0], linear[1])) * inNormal;
    float orientation = determinant(linear) < 0.0 ? -1.0 : 1.0;
    vec3 normal = dot(cofactor, cofactor) > 1e-16 ? normalize(cofactor) * orientation : vec3(0, 1, 0);
    outWorldNormal = normal;
    float faceWeight = pushConstants.filtering.x > 0.5
        ? smoothstep(0.0, max(min(0.2, 1.0 - pushConstants.filtering.y), 0.001),
                     normal.y - pushConstants.filtering.y) : 1.0;
#ifdef NANE_SPOM_POINT
    // The point atlas projection has three orthogonal rows (X, Y, W).
    // Recover its eye without an extra buffer or per-fragment matrix inverse.
    mat4 rows = transpose(pushConstants.lightViewProjection);
    outPointLight = -rows[0].xyz * (rows[0].w / dot(rows[0].xyz, rows[0].xyz))
                    -rows[1].xyz * (rows[1].w / dot(rows[1].xyz, rows[1].xyz))
                    -rows[3].xyz * (rows[3].w / dot(rows[3].xyz, rows[3].xyz));
    vec3 towardEye = outPointLight - base;
#elif defined(NANE_SPOM_SHADOW)
    vec3 towardEye = frame.sunDirectionIntensity.xyz;
#else
    vec3 towardEye = frame.cameraPosition.xyz - base;
#endif
    float side = pushConstants.relief.w > 0.5 && dot(towardEye, normal) < 0.0 ? -1.0 : 1.0;
    float entry = side > 0.0 ? 1.0 : 0.0;
    vec3 localLayer = inNormal * (pushConstants.relief.x * faceWeight);
    vec3 layer = linear * localLayer;
    outLayer = vec4(layer * side, side);
    outWorldPosition = base + layer * (entry - pushConstants.relief.y);
    outUv = vec2(inUv.x, 1.0 - inUv.y);
#if defined(NANE_SPOM_SHADOW) || defined(NANE_SPOM_POINT)
    gl_Position = pushConstants.lightViewProjection * vec4(outWorldPosition, 1.0);
    outLodToken = 0u;
#else
    gl_Position = frame.viewProjection * vec4(outWorldPosition, 1.0);
    outLodToken = token;
#endif
    outBaseColor = instance.baseColor;
#ifndef NANE_SPOM_DEPTH
    outInstanceIndex = uint(instance.materialParameters.w);
    outShadowPosition = frame.lightViewProjection * vec4(outWorldPosition, 1.0);
    outMaterialParameters = instance.materialParameters;
    outMaterialModel = instance.shadingModel;
    outSubsurfaceProfile = instance.subsurfaceProfile;
    outSubsurfaceStrength = instance.subsurfaceStrength;
    outDielectricF0 = materialDielectricF0(instance.indexOfRefraction);
    vec3 tangent = linear * inTangent.xyz;
    outWorldTangent = tangent - normal * dot(tangent, normal);
    outWorldBitangent = cross(normal, outWorldTangent) * inTangent.w * orientation;
#endif
#ifdef NANE_SSS_TEMPORAL
    mat3 previousLinear = transpose(mat3(instance.previousRow0.xyz, instance.previousRow1.xyz, instance.previousRow2.xyz));
    vec3 previousOrigin = vec3(instance.previousRow0.w, instance.previousRow1.w, instance.previousRow2.w);
    vec3 previousLayer = previousLinear * localLayer;
    vec3 previousShell = previousLinear * inPreviousPosition + previousOrigin + previousLayer * (entry - pushConstants.relief.y);
    outCurrentClip = frame.unjitteredViewProjection * vec4(outWorldPosition, 1.0);
    outPreviousClip = frame.previousUnjitteredViewProjection * vec4(previousShell, 1.0);
    outPreviousLayerClip = frame.previousUnjitteredViewProjection * vec4(previousLayer * side, 0.0);
#endif
}
