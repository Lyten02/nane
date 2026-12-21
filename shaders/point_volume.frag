#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#define NANE_SNOWFALL 1
#include "lighting_common.glsl"
#include "rain_common.glsl"
layout(set=0,binding=20) uniform sampler3D cloudNoise;
layout(set=0,binding=13,std140) uniform VolumeCamera {
    mat4 vp;
    mat4 inverseVP;
    vec4 rotation;
    vec4 eye;
} frame;
struct Emitter { vec4 sphere; vec4 direction; vec4 energy; vec4 parameters; };
layout(set=0,binding=6,std430) readonly buffer Emitters { Emitter lights[]; };
#define POINT_SHADOW_BINDING 7
#include "point_visibility.glsl"
layout(set=0,binding=18) uniform sampler2D sceneDepth;
layout(location=0) flat in uint lightIndex;
layout(location=0) out vec4 outColor;
void main() {
    Emitter light = lights[lightIndex];
    float depth = texelFetch(sceneDepth,ivec2(gl_FragCoord.xy),0).r;
    vec4 endpoint = frame.inverseVP * vec4(gl_FragCoord.xy * lighting.clusterViewport.zw * 2.0 - 1.0, depth, 1);
    vec3 ray = endpoint.xyz - frame.eye.xyz * endpoint.w;
    float len = max(length(ray), 1e-6);
    ray /= len;
    vec3 toLight = light.sphere.xyz - frame.eye.xyz;
    bool authored = light.parameters.w==0.;
    bool spot = light.direction.w>.5;
    float r = light.sphere.w*(authored && !spot ? .46 : 1.);
    float center = dot(toLight,ray);
    vec3 lateral = ray * center - toLight;
    float d2 = dot(lateral,lateral);
    if (d2 >= r*r) discard;
    float span = sqrt(r*r - d2);
    float start = max(-center,-span);
    float end = min(len / max(endpoint.w,1e-7) - center,span);
    if (start >= end) discard;
    // Distribute samples by the inverse-square light integral. Source radius
    // regularizes the core. Both solid surfaces and fog use the same depth cube.
    float radius = authored ? .16 : light.parameters.x;
    float h = sqrt(d2 + radius*radius);
    float a = atan(start/h);
    const int samples = 12;
    float b = atan(end/h);
    float angularWeight=1.;
    if (spot) {
        // In the plane containing ray and source, directions to the ray
        // sweep an arc. Intersect it with the cone before integrating so
        // a view across the beam and a view along it see the same edges.
        vec3 axis=light.direction.xyz;
        float axial=dot(axis,ray);
        float radial=dot(axis,lateral)*inversesqrt(max(d2,1e-8));
        float projection=length(vec2(radial,axial));
        float outer=-light.parameters.y/max(light.parameters.x,.001);
        if (projection<=outer) discard;
        float peak=atan(axial,radial);
        float arc=acos(clamp(outer/projection,0.,1.));
        a=max(a,peak-arc);
        b=min(b,peak+arc);
        if (a>=b) discard;
        float best=projection*cos(clamp(peak,a,b)-peak);
        angularWeight=smoothstep(0.,1.,best*light.parameters.x+light.parameters.y);
    }
    float stepAngle = (b-a) / float(samples);
    float probeT = spot ? clamp(h*tan(.5*(a+b)),start,end) : clamp(0.,start,end);
    float medium = authored ? 0. : light.parameters.y;
    if (lighting.snowfall.x>0.) {
        vec3 p = frame.eye.xyz+ray*(center+probeT);
        if (rainExposed(p)) {
            vec3 moving = p-vec3(lighting.snowMotion.x,0.,lighting.snowMotion.z);
            moving.y+=sin(lighting.snowMotion.w)*.33;
            float cloud = textureLod(cloudNoise,moving*.0625,0.).r;
            float density = lighting.snowfall.x*(.48+1.25*cloud)*(1.+.6*lighting.snowfall.y);
            medium += density*(authored ? (spot ? .0034 : .0055) : medium*1.35);
        }
    }
    if (medium<=0.) discard;
    if (authored) {
        // Scene lights have no shadow cube. Integrate the clipped chord once.
        float fade=max(0.,1.-(d2+probeT*probeT)/(r*r));
        float integral=(b-a)/h;
        outColor=vec4(light.energy.rgb*(light.energy.w*medium*integral*fade*fade*angularWeight),0.);
        return;
    }
    float scatter = 0.0;
    for (int i=0; i<samples; ++i) {
        float t = tan(a + (float(i)+0.5)*stepAngle) * h;
        float fade = max(0.0,1.0 - (d2+t*t)/(r*r));
        scatter += fade*fade*pointVisibility(lateral+ray*t,radius,r,light.parameters.w);
    }
    outColor = vec4(light.energy.rgb * (light.energy.w * medium * scatter * stepAngle / h),0.0);
}
