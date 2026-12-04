#include "particle_common.glsl"
layout(set = 0, binding = 13, std140) uniform ParticleFrame {
    mat4 viewProjection;
} frame;
layout(location = 0) out vec2 uv;
layout(location = 1) flat out vec2 life; // normalized age, per-particle variation

layout(location = 2) flat out vec3 worldCenter;

const vec2 corners[6] = vec2[6](vec2(-1,-1), vec2(1,-1), vec2(1,1),
                                vec2(-1,-1), vec2(1,1), vec2(-1,1));
float randomUnit(uint n) {
    n ^= n >> 16;
    n *= 0x7feb352du;
    n ^= n >> 15;
    return float((n * 0x846ca68bu) >> 8) / 16777216.0;
}

void drawSprite(vec3 local, float phase, float variation) {
    uv = corners[gl_VertexIndex];
    life = vec2(phase, variation);
    vec4 p = vec4(local, 1);
    worldCenter = vec3(dot(fx.worldX, p), dot(fx.worldY, p), dot(fx.worldZ, p));
    vec4 center = frame.viewProjection * vec4(worldCenter, 1);
    vec2 aspect = particleShape() == FLAME ? vec2(0.86, 1.65) : vec2(1);
    center.xy += uv * fx.projection.xy * aspect * fx.animation.z * mix(0.55, fx.motion.z, phase);
    gl_Position = center;
}
