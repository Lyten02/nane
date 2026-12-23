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
    layout(offset=15376) vec4 visibility; // detail, cone, halo metres and halo gain
    uvec4 enabled[32];
} frame;
struct Emitter { vec4 sphere; vec4 direction; vec4 energy; vec4 parameters; };
layout(set=0,binding=6,std430) readonly buffer Emitters { Emitter lights[]; };
layout(location=0) flat out uint lightIndex;
// Detail weight, projected beam weight, halo gain and emitter footprint.
layout(location=1) flat out vec4 profile;

float fadeTo(float metres, float distanceM) {
    return metres > 0. ? 1.-smoothstep(.7, 1., distanceM/metres) : 0.;
}

void main() {
    lightIndex = lighting.localLightCounts.x - 1u - uint(gl_InstanceIndex);
    Emitter light = lights[lightIndex];
    vec3 c = light.sphere.xyz;
    float r = light.sphere.w;
    gl_Position = vec4(2,2,0,1);
    profile = vec4(1,0,0,0);
    if (light.energy.w <= 0. || r <= 0.) return;
    bool authored = light.parameters.w == 0. || light.parameters.w < -1.;
    bool custom = authored && light.direction.w>.5 &&
        (frame.enabled[lightIndex >> 7u][(lightIndex >> 5u)&3u] & (1u << (lightIndex&31u))) != 0u;
    vec4 clip = frame.vp * vec4(c, 1.0);
    if (custom) {
        float dist = distance(c,frame.eye.xyz);
        float detail = lighting.snowfall.x>0. ? fadeTo(frame.visibility.x,dist) : 0.;
        float cone = lighting.snowfall.x>0. ? fadeTo(frame.visibility.y,dist)*(1.-detail) : 0.;
        float halo = fadeTo(frame.visibility.z,dist)*frame.visibility.w;
        if (detail+cone+halo <= 0.) return;
        // Keep a luminous core when the glass itself becomes subpixel.
        float pixel = 2.*dist*lighting.clusterViewport.w/max(.1,abs(lighting.clusterProjection.y));
        float core = max(.006*r,1.3*pixel);
        profile = vec4(detail,cone,halo,core);
        float glowBounds = halo>0. ? max(.12*r,4.*core) : 0.;
        if (detail <= 0.) {
            // The proxy occupies only the first part of the cone. Beyond
            // its fade, rasterize just the small screen area of the glow.
            float shift = cone>0. ? .31*r : 0.;
            c += light.direction.xyz*shift;
            r = max(shift+glowBounds,1.85*shift);
            clip = frame.vp * vec4(c,1.);
        } else r = max(r,glowBounds);
    } else if (authored) {
        if (light.direction.w>.5) {
            // Bound narrow spot sectors by a smaller sphere on their axis.
            float outer=-light.parameters.y/max(light.parameters.x,.001);
            float shift=min(.707,.5/max(outer,.001));
            if (outer>.707) { c+=light.direction.xyz*(shift*r); r*=shift; }
        } else r*=.46;
    }
    if (clip.w <= -r) return;
    if (!custom && (authored ? (lighting.snowfall.x<=0. || light.energy.w<.8 || clip.w-r>45.) : light.parameters.y<=0.))
        return;
    // A sphere crossing the camera plane can still lie completely outside
    // the horizontal or vertical field of view. Bound its positive-Z part.
    vec2 scale = vec2(length(vec3(frame.vp[0].x,frame.vp[1].x,frame.vp[2].x)),
                      length(vec3(frame.vp[0].y,frame.vp[1].y,frame.vp[2].y)));
    vec2 a = clip.xy - scale*r, b = clip.xy + scale*r;
    float front = max(clip.w-r, 1e-5), back = max(clip.w+r, 1e-5);
    vec2 lo = clamp(min(a/front, a/back), -1.0, 1.0);
    vec2 hi = clamp(max(b/front, b/back), -1.0, 1.0);
    if (any(lessThanEqual(hi,lo))) return;
    if (authored && profile.x+profile.y>0. && !rainExposed(light.sphere.xyz)) {
        if (profile.z<=0.) return;
        profile.xy=vec2(0.);
    }
    const vec2 corners[6] = vec2[6](vec2(0,0),vec2(1,0),vec2(1,1),vec2(0,0),vec2(1,1),vec2(0,1));
    gl_Position = vec4(mix(lo,hi,corners[gl_VertexIndex]),0,1);
}
