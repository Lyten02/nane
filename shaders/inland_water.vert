#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_INLAND_WATER 1
#include "water_frame.glsl"
#include "inland_surface.glsl"

layout(location=0) out vec3 world;
layout(location=1) out vec2 metres;
layout(location=2) out vec2 bankUv;
layout(location=3) flat out int bodyIndex;
layout(location=4) out vec3 alongTangent;
#ifdef NANE_SSS_TEMPORAL
layout(location=5) out float previousHeight;
#endif

void main() {
    const ivec2 corners[6] = ivec2[6](ivec2(0,0),ivec2(1,0),ivec2(0,1),
                                      ivec2(0,1),ivec2(1,0),ivec2(1,1));
    int cell = gl_VertexIndex / 6;
    bankUv = vec2(ivec2(cell % 16, cell / 16) + corners[gl_VertexIndex % 6]) / vec2(8,32) - 1.0;
    bodyIndex = gl_InstanceIndex;
    WaterBody body = frame.bodies[bodyIndex];
    float v = bankUv.y;
    vec2 profile = channelProfile(v, body);
    float across = profile.x + bankUv.x * profile.y;
    world = body.originFlow.xyz + across*body.acrossKind.xyz + v*body.alongBend.xyz;
    vec2 derivative = (channelProfile(v + 0.002, body) - channelProfile(v - 0.002, body)) * 250.0;
    alongTangent = body.alongBend.xyz + body.acrossKind.xyz * (derivative.x + bankUv.x * derivative.y);
    metres = vec2(bankUv.x * profile.y * length(body.acrossKind.xyz), v * length(body.alongBend.xyz));
    float edge = clamp((1.0-bankUv.x*bankUv.x) * (body.acrossKind.w == 1.0 ? 1.0-v*v : 1.0), 0.0, 1.0);
#ifdef NANE_SSS_TEMPORAL
    previousHeight = world.y + inlandSurface(body, metres, frame.surfaceTimes.w, edge, 0.0).x;
#endif
    world.y += inlandSurface(body, metres, frame.surfaceTimes.z, edge, 0.0).x;
    gl_Position = frame.viewProjection * vec4(world, 1.0);
}
