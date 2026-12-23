#version 450
#extension GL_GOOGLE_include_directive : require
#include "particle_common.glsl"
layout(set = 0, binding = 18) uniform sampler2D sceneDepth;
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"
layout(set=0,binding=4) uniform sampler2DShadow sunAtlas;
#include "medium_shadow.glsl"
layout(location = 2) flat in vec3 worldCenter;
layout(location = 0) in vec2 uv;
layout(location = 1) flat in vec2 life;
layout(location = 0) out vec4 color;
void main() {
    float surface = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
    if (gl_FragCoord.z < surface) discard;
    float t = life.x;
    vec4 tint = fx.startColor * mix(vec4(1), fx.endTint, t);
    float coverage;
    uint shape = particleShape();
    if (shape == RIBBON) {
        float core = exp2(-16.0 * uv.x * uv.x);
        coverage = (1.0 - uv.x * uv.x) * (0.35 + 0.65 * core);
        tint.rgb = mix(tint.rgb, vec3(max(tint.r, max(tint.g, tint.b))), core * 0.8);
        coverage *= (0.35 + 0.65 * (1.0 - t)) * (0.8 + 0.2 * cos(t * 24.0));
        if (singleShot()) coverage *= 1.0 - smoothstep(0.65, 1.0, t);
    } else {
        vec2 p = uv;
        float angle = life.y * 6.283185 + t * 2.0;
        if (shape == FLAME) {
            // Screen Y increases downwards. Taper and bend the tongue towards its tip.
            p.x = (p.x + sin(p.y * 3.0 + angle) * 0.15) * (1.0 - 0.4 * p.y);
        }
        float falloff = max(0.0, 1.0 - dot(p, p));
        coverage = falloff * falloff;
        bool powder=fx.projection.w>1.5;
        bool mist=powder && life.y<.22;
        if (shape == CLOUD || mist) {
            vec2 q = mat2(cos(angle), sin(angle), -sin(angle), cos(angle)) * p;
            float lobes = sin(q.x * 7.0 + sin(q.y * 5.0)) * sin(q.y * 6.0 + angle);
            coverage = smoothstep(0.0, 0.65, falloff + 0.17 * lobes) * falloff;
            tint.rgb *= 0.85 + 0.15 * lobes;
        }
        if(mist) tint.a*=.24;
        else if(powder) coverage=smoothstep(.08,.8,falloff+.14*sin(p.x*6.+angle)*sin(p.y*7.));
        coverage *= smoothstep(0.0, 0.1, t) * (1.0 - smoothstep(0.35, 1.0, t));
    }
    if (fx.projection.w > .5) {
        vec3 eyePoint = (lighting.cameraView * vec4(worldCenter,1)).xyz;
        vec3 light = mat3(lighting.cameraView) * lighting.sunDirectionIntensity.xyz;
        float forward = max(dot(eyePoint,light) / max(length(eyePoint),.001),0.0);
        float deckVis = cloudDeckBlocksReceiver(worldCenter.y, lighting.sunDirectionIntensity.xyz)
            ? (1.0 - lighting.cloudWindShadow.z) : 1.0;
        float visibility = (deckVis > 0.0 && -eyePoint.z < lighting.shadowSplits.w)
            ? sunlightInMedium(worldCenter,-eyePoint.z) * deckVis : deckVis;
        if(fx.projection.w>1.5) {
            vec3 sky=dynamicSkyHemisphereAmbient(vec3(0,1,0));
            vec3 direct=lighting.sunColor.rgb*max(0.,lighting.sunDirectionIntensity.w)*visibility;
            tint.rgb*=sky+direct*(.21+.1*forward*forward*forward);
        } else {
            float sun = clamp(lighting.sunDirectionIntensity.w,0.0,2.0);
            tint.rgb *= .075 + sun * visibility * (.35 + .92 * forward*forward*forward);
        }
    }
    float alpha = tint.a * coverage;
    color = vec4(tint.rgb * alpha, additive() ? 0.0 : alpha);
}
