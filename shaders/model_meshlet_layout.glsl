#ifndef NANE_TASK_STAGE
layout(local_size_x = 64) in;
layout(triangles, max_vertices = 64, max_primitives = 96) out;
out gl_MeshPerVertexEXT { invariant vec4 gl_Position; } gl_MeshVerticesEXT[];

#endif
#ifdef NANE_TASK_PAYLOAD
struct MeshBatch { uint instanceIndex; uint headers[32]; };
taskPayloadSharedEXT MeshBatch batch;
#endif
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer MeshWords { uint data[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer MeshFrustum {
    mat4 vp, hizVp;
    vec4 planes[6], cameraPixels, guardError, hizParams;
    uvec4 flags;
};
layout(push_constant) uniform MeshDraw {
    layout(offset = 16) MeshWords vertices;
    MeshWords topology;
    uint firstMeshletWords[6];
    uint firstInstance;
    uint instanceStride;
    uint vertexStrideWords;
    uint firstLod;
    uvec2 frustumAddress;
#ifdef NANE_TASK_PAYLOAD
    uint counts[6];
    uint singleSided;
#endif
} meshDraw;
