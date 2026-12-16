#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"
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
    float r = light.sphere.w;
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
    float radius = light.parameters.x;
    float h = sqrt(d2 + radius*radius);
    float a = atan(start/h);
    float stepAngle = (atan(end/h)-a) / 12.0;
    float scatter = 0.0;
    for (int i=0; i<12; ++i) {
        float t = tan(a + (float(i)+0.5)*stepAngle) * h;
        float fade = max(0.0,1.0 - (d2+t*t)/(r*r));
        scatter += fade*fade * pointVisibility(lateral+ray*t,radius,r,light.parameters.w);
    }
    outColor = vec4(light.energy.rgb * (light.energy.w * light.parameters.y * scatter * stepAngle / h),0.0);
}
