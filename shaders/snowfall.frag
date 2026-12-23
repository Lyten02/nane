#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#define NANE_SNOWFALL 1
#include "lighting_common.glsl"
#include "snowfall_shelter.glsl"
#include "snow_distance.glsl"
layout(set=0,binding=13,std140) uniform Frame {
    mat4 vp; mat4 inverseVP; vec4 rotation; vec4 camera;
} frame;
layout(set=0,binding=18) uniform sampler2D sceneDepth;
layout(location=0) in vec2 uv;
layout(location=1) flat in float opacity;
layout(location=2) flat in int layer;
layout(location=3) flat in vec3 radiance;
layout(location=4) flat in float shapeSeed;
layout(set=0,binding=20) uniform sampler3D cloudNoise;
layout(location=0) out vec4 outColor;
void main() {
    float r2 = dot(uv,uv);
    if (layer!=0 && r2>=1.) discard;
    float depth = texelFetch(sceneDepth,ivec2(gl_FragCoord.xy),0).r;
    vec2 ndc = gl_FragCoord.xy*lighting.clusterViewport.zw*2.0-1.0;
    vec4 w = frame.inverseVP*vec4(ndc,depth,1);
    vec3 sky = lighting.skyHorizon.rgb;
    vec3 sun = lighting.sunColor.rgb * lighting.sunDirectionIntensity.w;
    if (layer != 0) {
        // Reverse Z. Fade the flake over the last few centimetres of air
        // in front of the surface, independent of the camera near plane.
        if (depth >= gl_FragCoord.z) discard;
        float gap = 1.0/max(w.w,1e-8) - 1.0/gl_FragCoord.w;
        float lobes=uv.x*uv.y*(uv.x-uv.y)*shapeSeed;
        float shape=layer==1 ? (1.-r2)*(1.-r2) :
                    layer==2 ? 1.-smoothstep(.11,.94,r2+.53*lobes) : (1.-r2)*.76;
        if (layer==4 && lighting.snowfall.y>.0) {
            // A shallow, wind-stretched population just above the depth
            // surface. Vertical separation works on slopes and bridge decks.
            float down=frame.camera.y*w.w-w.y;
            float height=gap*down;
            float nearGround=smoothstep(.0,.12,down)*(1.-smoothstep(.14,.6,height));
            shape*=mix(1.,.22+2.5*nearGround,lighting.snowfall.y);
        }
        outColor = vec4(radiance, min(.96,opacity*shape)*smoothstep(0.0,0.13,gap));
        return;
    }
    vec3 ray = w.xyz - frame.camera.xyz*w.w;
    float rayLength = depth <= 0.0 ? 1.e8 : length(ray)/max(w.w,1e-8);
    float dist = min(180.0, rayLength);
    vec3 dir = normalize(ray);
    float storm = lighting.snowfall.y;
    vec3 probe = frame.camera.xyz + dir*min(12.0,dist);
    float band = 0.;
    if (storm>.001) {
        vec3 wind = vec3(lighting.snowMotion.x,0,lighting.snowMotion.z);
        band = textureLod(cloudNoise,(probe-wind*.5)*.03125,0.).r;
        // Ground-hugging sheets follow the visible surface, including hills.
        vec3 hit = frame.camera.xyz+dir*dist;
        vec3 n = cross(dFdx(hit),dFdy(hit));
        float ground = smoothstep(.62,.95,abs(n.y)*inversesqrt(max(dot(n,n),1e-14)));
        if (dist<24. && ground>0.) {
            vec2 along=lighting.snowfall.zw;
            vec2 q=(hit.xz-wind.xz)*.125;
            float streak=.5*(textureLod(cloudNoise,vec3(q,.37),0.).r+
                             textureLod(cloudNoise,vec3(q+along*.06,.37),0.).r);
            band+=ground*(1.-smoothstep(12.,24.,dist))*smoothstep(.38,.72,streak);
        }
    }
    float minimumExtinction = snowMinimumExtinction(lighting.snowfall.x, storm);
    float extinction = minimumExtinction + lighting.snowfall.x*storm*0.034*band;
    float openDistance = dist * snowExposure(frame.camera.xyz, dir*dist);
    float haze = (1.0-exp(-openDistance*extinction))*(1.0-0.23*smoothstep(0.15,0.8,dir.y));
    // The distant layer receives less light from the overcast sky than
    // the nearby flakes. Compose it behind the local veil to retain the
    // sky gradient and the variation in the wind-blown snow, even at alpha 1.
    vec3 scatter = sky*0.83 + sun*0.15;
    float regional = distantSnowOpacity(rayLength, abs(dir.y), minimumExtinction);
    float alpha = mix(haze, 1.0, regional);
    vec3 underside = sky*0.30 + sun*0.07;
    float fill = smoothstep(-0.25, 0.59, dir.y) * lighting.cloudLayer.z;
    float weight = (1.0-haze) * regional / max(alpha, 1.e-6);
    outColor = vec4(mix(scatter, underside, fill * weight), alpha);
}
