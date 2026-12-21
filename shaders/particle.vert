#version 450
#extension GL_GOOGLE_include_directive : require
#include "particle_vertex.glsl"

vec2 jitter(uint point, uint salt) {
    uint key = emitterSeed() * 101u + point * 17u + salt;
    return vec2(randomUnit(key), randomUnit(key + 1u)) * 2.0 - 1.0;
}

vec3 trunk(uint i, uint segments) {
    float t = float(i) / float(segments);
    vec2 offset = (i == 0u || i == segments) ? vec2(0) : jitter(i, 3u) * fx.motion.x;
    return vec3(offset.x, t * fx.animation.y, offset.y);
}

vec3 boltPoint(uint i, uint branch, uint segments) {
    if (branch == 0u) return trunk(i, segments);
    uint anchor = uint(float(segments) * (0.18 + 0.55 * randomUnit(emitterSeed() + branch)));
    float t = float(i) / float(segments);
    vec2 side = jitter(branch, 317u);
    vec2 offset = i == 0u ? vec2(0) : jitter(i, branch * 41u) * fx.motion.x * 0.45;
    return trunk(anchor, segments) + t * vec3(side.x, 0.65, side.y) * fx.animation.y * 0.48
         + vec3(offset.x, 0, offset.y);
}

void drawRibbon() {
    uint segments = uint(fx.motion.z);
    uint branch = uint(gl_InstanceIndex) / segments;
    uv = corners[gl_VertexIndex];
    uint i = uint(gl_InstanceIndex) % segments + (uv.y > 0.0 ? 1u : 0u);
    vec3 p = boltPoint(i, branch, segments);
    // Both segments sharing a point use the same tangent and width at their joint.
    vec3 tangent = boltPoint(min(i + 1u, segments), branch, segments) - boltPoint(max(i, 1u) - 1u, branch, segments);
    mat4 vp = frame.viewProjection;
    vec4 local = vec4(p, 1);
    vec4 clip = vp * vec4(dot(fx.worldX, local), dot(fx.worldY, local), dot(fx.worldZ, local), 1);
    vec4 delta = vp * vec4(dot(fx.worldX.xyz, tangent), dot(fx.worldY.xyz, tangent), dot(fx.worldZ.xyz, tangent), 0);
    vec2 focal = fx.projection.xy;
    vec2 direction = (delta.xy * clip.w - clip.xy * delta.w) / focal;
    vec2 side = vec2(-direction.y, direction.x) * inversesqrt(max(dot(direction, direction), 1e-12));
    float width = branch == 0u ? 1.0 : mix(0.55, 0.04, float(i) / float(segments));
    clip.xy += side * focal * uv.x * fx.animation.z * width;
    worldCenter = vec3(dot(fx.worldX, local), dot(fx.worldY, local), dot(fx.worldZ, local));
    gl_Position = clip;
    life = vec2(fx.animation.w / fx.animation.x, 0);
}

void main() {
    if (particleShape() == RIBBON) {
        drawRibbon();
        return;
    }
    uint seed = (uint(gl_InstanceIndex) + emitterSeed() * 4096u) * 5u + 1u;
    float variation = randomUnit(seed);
    float normalizedTime = fx.animation.w / fx.animation.x;
    float phase = singleShot() ? normalizedTime : fract(normalizedTime + variation);
    float angle = randomUnit(seed + 1u) * 6.283185;
    if(fx.projection.w>1.5) {
        // Coarse droplets follow gravity. The fine fraction rapidly loses
        // momentum to drag and expands as its carrier cloud disperses.
        bool mist=variation<.22;
        float age=phase*fx.animation.x;
        float flight=mist?(1.-exp(-4.*age))*.25:age;
        float travel=flight*fx.animation.y*(.48+.82*randomUnit(seed+3u));
        float width=sqrt(randomUnit(seed+2u))*(fx.projection.z+travel*fx.motion.x);
        vec3 p=vec3(cos(angle)*width,travel,sin(angle)*width);
        p+=fx.worldY.xyz*(mist?age*fx.motion.y:-4.905*age*age);
        drawSprite(p,phase,variation);
        vec2 size=fx.projection.xy*fx.animation.z*mix(.55,fx.motion.z,phase);
        float scale=mist?mix(6.,21.,phase):mix(.21,.84,variation);
        gl_Position.xy+=uv*size*(scale-1.);
        return;
    }
    float travel = phase * fx.animation.x * fx.animation.y;
    float source = fx.projection.z * (particleShape() == FLAME ? 1.0 - phase : 1.0);
    float spread = sqrt(randomUnit(seed + 2u)) * (source + travel * fx.motion.x);
    vec3 position = vec3(cos(angle) * spread, (0.5 + randomUnit(seed + 3u)) * travel, sin(angle) * spread);
    if (fx.motion.y > 0.0) {
        float turn = 6.283185 * (variation + phase);
        position.xz += vec2(sin(turn), cos(turn)) * (phase * fx.motion.y);
    }
    drawSprite(position, phase, variation);
}
