// Conventional depth, +X/-X, +Y/-Y, +Z/-Z faces, mirrored on negative axes.
// The guard band matches the CPU projection and keeps the comparison kernel
// inside its tile even for directions on a cube edge.
#ifndef POINT_SHADOW_BINDING
#define POINT_SHADOW_BINDING 19
#endif
layout(set=LIGHTING_SET, binding=POINT_SHADOW_BINDING) uniform sampler2DShadow pointShadowAtlas;

float pointVisibility(vec3 offset, float radius, float range, float slot) {
    if (slot <= 0.0) return 1.0;
    vec3 a = abs(offset);
    int axis = (a.x >= a.y && a.x >= a.z) ? 0 : (a.y >= a.z ? 1 : 2);
    float z = a[axis];
    if (z <= radius) return 1.0;
    int face = (int(slot) - 1) * 6 + axis * 2 + int(offset[axis] < 0.0);
    vec2 tile = vec2(face % 24, face / 24);
    vec2 xy = vec2(offset[(axis+1)%3], offset[(axis+2)%3]) / z;
    vec2 uv = (tile + 0.5 + 0.48 * xy) / 24.0;
    float depth = (1.0 - radius / (z * 0.995)) * range / (range - radius);
    return textureLod(pointShadowAtlas, vec3(uv, depth), 0.0);
}
