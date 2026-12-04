#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_INLAND_WATER 1
#include "lighting_common.glsl"
#include "cloud_density.glsl"
#include "rain_common.glsl"
#include "subsurface_output.glsl"
#include "water_frame.glsl"
#include "water_material.glsl"
#include "inland_surface.glsl"

layout(location=0) in vec3 world;
layout(location=1) in vec2 metres;
layout(location=2) in vec2 bankUv;
layout(location=3) flat in int bodyIndex;
layout(location=4) in vec3 alongTangent;
#ifdef NANE_SSS_TEMPORAL
layout(location=5) in float previousHeight;
#endif

void main() {
    WaterBody body = frame.bodies[bodyIndex];
    float edge = clamp((1.0-bankUv.x*bankUv.x) * (body.acrossKind.w == 1.0 ? 1.0-bankUv.y*bankUv.y : 1.0), 0.0, 1.0);
    float footprint = max(length(dFdx(metres)), length(dFdy(metres)));
    float time = frame.surfaceTimes.z;
    vec3 wave = inlandSurface(body, metres, time, edge, footprint);
    vec3 across = normalize(body.acrossKind.xyz);
    vec3 along = normalize(alongTangent);
    vec3 normal = normalize(cross(along + vec3(0,wave.z,0), across + vec3(0,wave.y,0)));
    if (normal.y < 0.0) normal = -normal;
    vec3 eyeRay = world - frame.cameraPosition.xyz;
    if (dot(normal, eyeRay) > 0.0) normal = -normal;
    float speed = body.originFlow.w;
    float foam = 0.0;
    if (body.waves.w > 0.0) {
        float crest = wave.x / max(0.5*body.waves.x, 0.001);
        float shallows = (1.0-smoothstep(0.12, 0.8, edge)) * smoothstep(0.0, 2.0, speed);
        shallows *= 0.82 * smoothstep(0.22,0.82,foamNoise(vec2(0.23*metres.y, 2.6*bankUv.x)));
        float breaking = smoothstep(0.43, 0.85, crest) * clamp(body.waves.x/body.waves.y*9.0,0.0,1.0);
        foam = body.waves.w * max(shallows, breaking) *
            foamPattern(metres * vec2(2.1, 0.65) - vec2(0.0,time*speed*0.65), footprint);
    }
    vec4 optical = vec4(body.colorDepth.rgb, body.colorDepth.a * edge);
    vec4 shaded = shadeWater(world, normalize(eyeRay), length(eyeRay), normal,
        optical, body.optics.x, 1.0, mix(0.12,0.24,clamp(speed/3.0,0.0,1.0)), foam);
    writeOpaqueSurface(shaded.rgb, shaded.a);
#ifdef NANE_SSS_OUTPUT
    outColor = vec4(0,0,0,shaded.a);
#endif
#ifdef NANE_SSS_TEMPORAL
    vec4 curr = frame.unjitteredViewProjection * vec4(world,1);
    vec4 prev = frame.previousUnjitteredViewProjection * vec4(world.x,previousHeight,world.z,1);
    outMotionVector = prev.xy/prev.w - curr.xy/curr.w;
#endif
#if defined(NANE_SSS_TEMPORAL) || defined(NANE_SSS_OUTPUT)
    outDepth = gl_FragCoord.z;
#endif
}
