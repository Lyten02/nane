#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#define NANE_SNOWFALL 1
#include "lighting_common.glsl"
#include "rain_common.glsl"
layout(set=0,binding=13,std140) uniform VolumeCamera {
    mat4 vp;
    mat4 inverseVP;
    vec4 rotation;
    vec4 eye;
} frame;
struct Emitter { vec4 sphere; vec4 direction; vec4 energy; vec4 parameters; };
layout(set=0,binding=6,std430) readonly buffer Emitters { Emitter lights[]; };
layout(location=0) flat out uint lightIndex;
void main() {
    lightIndex = lighting.localLightCounts.x - 1u - uint(gl_InstanceIndex);
    Emitter light = lights[lightIndex];
    vec3 c = light.sphere.xyz;
    float r = light.sphere.w;
    // Project the eight corners of the light's view-aligned bounds.
    vec4 clip = frame.vp * vec4(c, 1.0);
    bool authored = light.parameters.w == 0.;
    if (authored) {
        if (light.direction.w>.5) {
            // Bound narrow spot sectors by a smaller sphere on their axis.
            float outer=-light.parameters.y/max(light.parameters.x,.001);
            float shift=min(.707,.5/max(outer,.001));
            if (outer>.707) { c+=light.direction.xyz*(shift*r); r*=shift; }
        } else r*=.46;
    }
    if (clip.w <= -r || light.energy.w <= 0. ||
        (authored ? (lighting.snowfall.x<=0. || light.energy.w<.8 || clip.w-r>45. || !rainExposed(c)) : light.parameters.y<=0.)) {
        gl_Position = vec4(2,2,0,1);
        return;
    }
    // A sphere crossing the camera plane can still lie completely outside
    // the horizontal or vertical field of view. Bound its positive-Z part.
    vec2 scale = vec2(length(vec3(frame.vp[0].x,frame.vp[1].x,frame.vp[2].x)),
                      length(vec3(frame.vp[0].y,frame.vp[1].y,frame.vp[2].y)));
    vec2 a = clip.xy - scale*r, b = clip.xy + scale*r;
    float front = max(clip.w-r, 1e-5), back = max(clip.w+r, 1e-5);
    vec2 lo = clamp(min(a/front, a/back), -1.0, 1.0);
    vec2 hi = clamp(max(b/front, b/back), -1.0, 1.0);
    const vec2 corners[6] = vec2[6](vec2(0,0),vec2(1,0),vec2(1,1),vec2(0,0),vec2(1,1),vec2(0,1));
    gl_Position = vec4(mix(lo,hi,corners[gl_VertexIndex]),0,1);
}
