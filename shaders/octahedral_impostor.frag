#version 460
#extension GL_GOOGLE_include_directive : require
#define OCT_SAMPLE 1
#include "octahedral_impostor.glsl"
#include "lod_fade.glsl"
#ifndef OCT_DEPTH
#define NANE_SURFACE_SHADOW_EXPLICIT_LOD 1
#include "surface_lighting_common.glsl"
layout(location=7) flat in mat3 normalMatrix;
layout(location=10) flat in vec4 tint;
layout(location=11) flat in vec2 material;
layout(constant_id=8) const bool useAlphaToCoverage=false;
#ifdef NANE_SSS_TEMPORAL
layout(location=12) in vec4 currentClip;
layout(location=13) in vec4 previousClip;
layout(location=14) flat in vec4 currentRay;
layout(location=15) flat in vec4 previousRay;
#endif
#else
#include "graphics_push.glsl"
#endif

#ifdef NANE_SELECTION
#include "selection_fragment.glsl"
#endif
void main() {
    vec2 quality = cardQuality((pushConstants.padding>>19u)&3u);
    CardSample sampleData = sampleCard(quality);
    uint mode = (pushConstants.padding>>16u)&7u;
    float coverage=cardCoverage(sampleData.color.a,mode);
    float z=mode==1u ? 0.0 : sampleData.normalDepth.w;
    gl_FragDepth=cardDepth(z);
#ifndef OCT_DEPTH
    float alpha = useAlphaToCoverage
        ? clamp(.5+(coverage-.5)/max(fwidth(coverage),1.0/255.0),0.0,1.0) : coverage;
#endif
    if (coverage<.5 || !lodKeep(cardToken,uvec2(gl_FragCoord.xy))) discard;
#ifndef OCT_DEPTH
    vec3 n=normalMatrix*sampleData.normalDepth.xyz;
    n=dot(n,n)>1e-12 ? normalize(n) : vec3(0,1,0);
    if (mode!=0u) {
        vec3 color=mode==1u ? vec3(1.0,.23,.025) : mode==2u ? sampleData.weights :
                   mode==3u ? vec3(z*.5+.5) : n*.5+.5;
        if (mode==5u) color=mix(mix(vec3(0,.75,1),vec3(.15,1,.12),quality.x),vec3(1,.22,.04),quality.y);
        writeOpaqueSurface(color,1.0);
    } else {
        vec3 pbr=sampleData.surface.bgr;
        float variance=clamp(1.0-dot(sampleData.normalDepth.xyz,sampleData.normalDepth.xyz),0.0,.25);
        float roughness=clamp(pbr.y,pbrMinimumRoughness,1.0);
        float a=roughness*roughness;
        pbr.y=sqrt(sqrt(clamp(a*a+.35*variance,0.0,1.0)));
        vec3 world=cardWorld+depthRay.xyz*z;
        float strength=sampleData.surface.a*material.y;
        PbrLightingComponents light=evaluateLitSurfaceComponents(
            clamp(sampleData.color.rgb*tint.rgb,0.0,1.0),pbr,n,n,world,material.x,2u,4u,strength);
        writeLitSurface(light.diffuse,light.specular,light.diffuse+light.specular,
                        (pushConstants.padding&64u)!=0u ? -1.0 : alpha,2u,4u,strength);
    }
#ifdef NANE_SSS_TEMPORAL
    writeTemporalSurfaceOutputs(currentClip+currentRay*z,previousClip+previousRay*z);
#endif
#if defined(NANE_SSS_TEMPORAL) || defined(NANE_SSS_OUTPUT)
    outDepth=gl_FragDepth;
#endif
#endif
#ifdef NANE_SELECTION
    selected = selectionTag;
#endif
}
