#version 460
#extension GL_GOOGLE_include_directive : require
#include "spot_depth.glsl"

layout(location = 0) in vec3 position;
layout(location = 1) in vec4 row0;
layout(location = 2) in vec4 row1;
layout(location = 3) in vec4 row2;
layout(push_constant) uniform SpotCaster { vec4 lampInvSlope; };

void main() {
    vec4 p = vec4(position, 1.0);
    vec3 d = vec3(dot(row0, p), dot(row1, p), dot(row2, p)) - lampInvSlope.xyz;
    // Positive viewport height maps world XZ to the same texels as the rays.
    gl_Position = vec4(d.xz * lampInvSlope.w, spotNear, -d.y);
}
