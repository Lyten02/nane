#include "lod_scale.glsl"

vec4 decodeModelDirection(uint value)
{
    ivec4 v = ivec4(bitfieldExtract(int(value), 0, 10), bitfieldExtract(int(value), 10, 10),
                    bitfieldExtract(int(value), 20, 10), bitfieldExtract(int(value), 30, 2));
    return max(vec4(v) / vec4(511.0, 511.0, 511.0, 1.0), vec4(-1.0));
}

void main()
{
    uint lane = gl_LocalInvocationIndex;
#ifdef NANE_TASK_PAYLOAD
    uint instanceIndex = batch.instanceIndex;
    uint h = batch.headers[gl_WorkGroupID.x];
#else
    uint lod = meshDraw.firstLod + gl_DrawIDARB;
    uint instanceIndex = meshDraw.firstInstance + lod * meshDraw.instanceStride + gl_WorkGroupID.y;
    uint h = meshDraw.firstMeshletWords[lod] + gl_WorkGroupID.x * 8u;
#endif
    uint vertexOffset = meshDraw.topology.data[h];
    uint triangleOffset = meshDraw.topology.data[h + 1u];
    uint vertexCount = meshDraw.topology.data[h + 2u];
    uint triangleCount = meshDraw.topology.data[h + 3u];
    bool outside = false;
#ifndef NANE_TASK_PAYLOAD
    if (any(notEqual(meshDraw.frustumAddress, uvec2(0)))) {
        const EditorInstanceData instance = instances[lodSource(visibleIndices[instanceIndex])];
        if (instance.shadingModel != 4u) {
            vec4 localCenter = vec4(uintBitsToFloat(uvec3(meshDraw.topology.data[h+4], meshDraw.topology.data[h+5],
                                                       meshDraw.topology.data[h+6])), 1.0);
            vec4 world = vec4(dot(instance.modelRow0, localCenter), dot(instance.modelRow1, localCenter),
                              dot(instance.modelRow2, localCenter), 1.0);
            float bend = grassWind.wave.w == 2.0 ? grassWind.wave.z : 0.0;
            float radius = (uintBitsToFloat(meshDraw.topology.data[h+7]) + bend) *
                           lodTransformScale(instance.modelRow0.xyz, instance.modelRow1.xyz, instance.modelRow2.xyz);
            MeshFrustum frustum = MeshFrustum(meshDraw.frustumAddress);
            for (int i = 0; i < 6; ++i) {
                vec4 plane = frustum.planes[i];
                outside = outside || dot(plane, world) < -radius * length(plane.xyz) - 0.0001;
            }
        }
    }
#endif
    SetMeshOutputsEXT(outside ? 0u : vertexCount, outside ? 0u : triangleCount);
    if (outside) return;
    if (lane < vertexCount) {
        uint v = meshDraw.topology.data[vertexOffset + lane] * meshDraw.vertexStrideWords;
        vec3 pos = uintBitsToFloat(uvec3(meshDraw.vertices.data[v], meshDraw.vertices.data[v+1], meshDraw.vertices.data[v+2]));
        vec3 normal;
        vec2 uv;
        vec4 tangent;
        if (meshDraw.vertexStrideWords == 7u) {
            normal = decodeModelDirection(meshDraw.vertices.data[v+3]).xyz;
            uv = uintBitsToFloat(uvec2(meshDraw.vertices.data[v+4], meshDraw.vertices.data[v+5]));
            tangent = decodeModelDirection(meshDraw.vertices.data[v+6]);
        } else {
            normal = uintBitsToFloat(uvec3(meshDraw.vertices.data[v+3], meshDraw.vertices.data[v+4], meshDraw.vertices.data[v+5]));
            uv = uintBitsToFloat(uvec2(meshDraw.vertices.data[v+6], meshDraw.vertices.data[v+7]));
            tangent = uintBitsToFloat(uvec4(meshDraw.vertices.data[v+8], meshDraw.vertices.data[v+9], meshDraw.vertices.data[v+10], meshDraw.vertices.data[v+11]));
        }
        shadeMeshVertex(lane, instanceIndex, pos, normal, uv, tangent);
    }
    for (uint t = lane; t < triangleCount; t += gl_WorkGroupSize.x) {
        uint tri = meshDraw.topology.data[triangleOffset + t];
        gl_PrimitiveTriangleIndicesEXT[t] = uvec3(tri, tri >> 8, tri >> 16) & 255u;
    }
}
