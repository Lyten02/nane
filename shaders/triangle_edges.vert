#version 450
#extension GL_GOOGLE_include_directive : require
#include "visibility_layout.glsl"

layout(set=0, binding=0, std140) uniform Frame {
    mat4 viewProjection, inverseViewProjection;
    vec4 globalRotation;
} frame;
layout(location=0) in vec3 inPosition;
invariant gl_Position;
#ifdef NANE_SELECTION
#include "selection_vertex.glsl"
#endif

#ifndef NANE_EDGE_TERRAIN
// RuntimeGpuInstance has three affine rows followed by material and previous transform.
struct Instance { vec4 row0, row1, row2, other[6]; };
layout(set=0, binding=1, std430) readonly buffer Instances { Instance instances[]; };
layout(set=0, binding=5, std430) readonly buffer Visible {
    uint counters[kVisibilityCounters];
    uint indices[];
};
#endif

void main() {
    vec4 world = vec4(inPosition, 1.0);
#if defined(NANE_EDGE_TERRAIN) && defined(NANE_SELECTION)
    if (!selectedInstance(0u)) return;
#endif
#ifndef NANE_EDGE_TERRAIN
    uint source = frame.globalRotation.x > 0.5 ? indices[gl_InstanceIndex] : gl_InstanceIndex;
#ifdef NANE_SELECTION
    if (!selectedInstance(source)) return;
#endif
    Instance instance = instances[source];
    world = vec4(dot(instance.row0, world), dot(instance.row1, world), dot(instance.row2, world), 1.0);
#endif
    gl_Position = frame.viewProjection * world;
}
