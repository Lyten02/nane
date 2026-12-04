#version 450
#extension GL_GOOGLE_include_directive : require
#include "particle_vertex.glsl"
layout(location = 0) in vec4 particle;
void main() {
    uint seed = (uint(gl_InstanceIndex) + emitterSeed() * 4096u) * 5u + 1u;
    drawSprite(particle.xyz, particle.w, randomUnit(seed));
}
