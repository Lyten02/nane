#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#define NANE_SNOWFALL 1
#define NANE_SNOW_PARTICLES 1
#define NANE_SKY 1
#include "lighting_common.glsl"
#include "rain_common.glsl"
#include "snowfall_shelter.glsl"
#define POINT_SHADOW_BINDING 7
#include "point_visibility.glsl"
layout(set=0,binding=13,std140) uniform Frame {
    mat4 vp; mat4 inverseVP; vec4 rotation; vec4 camera;
} frame;
layout(set=0,binding=4) uniform sampler2DShadow sunAtlas;
layout(set=0,binding=20) uniform sampler3D cloudNoise;
struct Emitter { vec4 sphere; vec4 direction; vec4 energy; vec4 parameters; };
layout(set=0,binding=6,std430) readonly buffer Emitters { Emitter lights[]; };
layout(set=0,binding=22,std430) readonly buffer Clusters { uint cells[]; };
layout(location=0) out vec2 uv;
layout(location=1) flat out float opacity;
layout(location=2) flat out int layer;
layout(location=3) flat out vec3 radiance;
layout(location=4) flat out float shapeSeed;

// Henyey-Greenstein relative to isotropic scattering.
float phaseHG(float cosine) {
    const float g = .48;
    float d = 1.0+g*g-2.0*g*clamp(cosine,-1.,1.);
    return (1.0-g*g)*inversesqrt(d)/d;
}

vec3 incident(vec3 p, vec3 ray, vec4 clip, float day, float facet) {
    // The renderer already routes moonlight through the shadowed directional
    // source at night. The moon disc radiance is not ambient illumination.
    vec3 light = dynamicSkyHemisphereAmbient(vec3(0,1,0));
    if (lighting.sunDirectionIntensity.w > 0.) {
        vec3 sun = lighting.sunDirectionIntensity.xyz;
        float deckVis = cloudDeckBlocksReceiver(p.y, sun) ? (1.0 - lighting.cloudWindShadow.z) : 1.0;
        if (deckVis > 0.0) {
            float visible = lighting.options.y > .5 ? cascadedVisibility(sunAtlas,p,sun,sun) : 1.;
            light += lighting.sunColor.rgb * (lighting.sunDirectionIntensity.w*visible*deckVis*(.23+.13*phaseHG(dot(ray,sun))));
        }
    }
    // Airborne crystals also scatter light from the horizon. Distribute
    // projected facet areas per flake so some read against bright haze and
    // others catch the sky in front of a facade. Exclude local lights.
    light += lighting.skyHorizon.rgb * lighting.skyZenith.w * (.66*day);
    light *= mix(1.,mix(.52,1.86,facet),day);
    uint first = 0u, count = lighting.localLightCounts.x;
    if (count == 0u) return light;
    if (lighting.localLightCounts.y == 2u) {
        uvec4 grid = lighting.clusterDimensions;
        vec2 coord = clamp(.5+.5*clip.xy/clip.w,0.,1.);
        uvec2 tile = min(uvec2(coord*vec2(grid.xy)), grid.xy-1u);
        vec2 limits = lighting.clusterProjection.zw;
        float t = log2(max(clip.w,limits.x)/limits.x)/log2(limits.y/limits.x);
        uint slice = min(uint(t*float(grid.z)),grid.z-1u);
        uint id = tile.x+grid.x*(tile.y+grid.y*slice);
        first = 2u*grid.x*grid.y*grid.z+id*grid.w;
        count = min(cells[2u*id],grid.w);
    }
    // Only the dominant shadow-casting point needs an atlas fetch.
    vec3 strongest = vec3(0), receiver = vec3(0), shadow = vec3(0);
    float peak = 0.;
    for (uint i=0u;i<min(count,32u);++i) {
        Emitter e = lights[first==0u ? i : cells[first+i]];
        vec3 delta = e.sphere.xyz-p;
        float d2 = dot(delta,delta), range2 = e.sphere.w*e.sphere.w;
        if (d2 >= range2 || e.energy.w <= 0.) continue;
        vec3 l = delta*inversesqrt(max(d2,1e-6));
        float cone = e.direction.w>.5 ? clamp(dot(-l,e.direction.xyz)*e.parameters.x+e.parameters.y,0.,1.) : 1.;
        float falloff = 1.-d2/range2;
        float intensity = e.energy.w*falloff*falloff*cone*cone*(.64+.55*phaseHG(dot(ray,l)))/(.18+d2);
        // Keep the lamp's core bright, with a rapidly weakening halo
        // towards the bottom and edge of a directed beam.
        if(e.direction.w>.5) intensity*=.32+1.1*(1.-smoothstep(.08,.38,d2/range2));
        vec3 contribution = e.energy.rgb*intensity;
        light += contribution;
        if (e.parameters.w>0. && intensity>peak) {
            peak=intensity;
            strongest=contribution;
            receiver=-delta;
            shadow=vec3(e.parameters.x,e.sphere.w,e.parameters.w);
        }
    }
    if (peak>0.) light -= strongest*(1.-pointVisibility(receiver,shadow.x,shadow.y,shadow.z));
    return min(light,vec3(12.));
}

void main() {
    uv=vec2(0);
    opacity=0.;
    layer=0;
    radiance=vec3(0);
    shapeSeed=0.;
    int v=gl_VertexIndex;
    vec2 corner=vec2((v<<1)&2,v&2)*2.-1.;
    if (gl_InstanceIndex == 0) {
        gl_Position=vec4(corner,0,1);
        return;
    }
    gl_Position=vec4(2,2,2,1);
    // Interleave populations so lowering intensity thins all shells equally.
    int bucket=gl_InstanceIndex%128;
    layer=bucket<2 ? 1 : bucket<84 ? 2 : 3;
    vec3 size=layer==1 ? vec3(8) : layer==2 ? vec3(32,16,32) : vec3(64,32,64);
    vec3 seed=rainHash(vec2(gl_InstanceIndex%251,gl_InstanceIndex/251));
    vec3 variation=rainHash(seed.zy*319.+17.);
    float mass=variation.x;
    vec3 drift=lighting.snowMotion.xyz;
    // Low-mass crystals travel further with the wind. Integer wraps
    // keep their trajectory continuous when the weather clock wraps.
    bool powder=bucket>=72 && bucket<84;
    if (powder) {
        drift.xz*=2.;
        drift.y*=floor(3.+mass*3.)*.125;
    } else drift.y*=floor(5.+mass*7.)*.125;
    // A small fraction of the existing middle layer samples the lit air
    // under visible downlights more densely. A group shares one emitter
    // read. The same world-space wind field drives both populations.
    vec3 origin=frame.camera.xyz;
    bool beam=false;
    uint authored=lighting.localLightCounts.x-lighting.localLightCounts.z;
    if (authored>0u && layer==2) {
        // The two contiguous groups of 41 in each 128-instance block
        // visit every emitter, even when the light count is a power of two.
        uint packet=2u*(uint(gl_InstanceIndex)/128u)+uint(bucket>=43);
        if (packet<authored*6u) {
            Emitter e=lights[packet%authored];
            if (e.direction.y<-.8 && e.direction.w>.5 && e.energy.w>0.) {
                vec3 target=e.sphere.xyz+e.direction.xyz*3.35;
                vec3 d=target-origin;
                if(dot(d,d)<32.*32.) {
                    origin=target;
                    size=vec3(4,8,4);
                    beam=true;
                }
            }
        }
    }
    vec3 cell=mod(seed*size+drift-origin+.5*size,size)-.5*size;
    vec3 offset=cell+(origin-frame.camera.xyz);
    float storm=lighting.snowfall.y;
    float phase=lighting.snowMotion.w;
    // Sample a stationary vector potential in world space. A loop in noise
    // space keeps the gust continuous at phase wrap and while the camera pans.
    vec3 world=frame.camera.xyz+offset;
    // Conservative bound on the two displacements below. Reject off-screen
    // seeds before the noise lookups, with a margin for stretched billboards.
    vec4 center=frame.vp*vec4(world,1);
    float turbulence=lighting.snowFlakes.z;
    float bound=1.6*turbulence+.025;
    vec2 margin=bound*(abs(lighting.clusterProjection.xy)+1.);
    if (center.w < -bound || any(greaterThan(abs(center.xy),center.ww*1.06+margin))) return;
    vec3 swirl=vec3(0.);
    if (turbulence>0.) {
        vec3 flow=world*.0625+vec3(cos(phase),sin(phase),sin(2.*phase))*.051;
        vec3 eddy=textureLod(cloudNoise,flow,0.).gba-.5;
        swirl=turbulence*cross(eddy,vec3(.71,1.,-.57));
        offset+=swirl*mix(1.04,.39,mass)*(.62+storm*.56);
        if (layer!=3) offset+=.09*turbulence*(textureLod(cloudNoise,flow*2.7+seed.z,0.).gba-.5);
    }
    float dist=length(offset);
    vec3 edge=abs(cell)*2./size;
    float rim=max(edge.y,max(edge.x,edge.z));
    if (rim>=1. || dist<.5 || dist>36. || (layer==2 && !beam && (dist<2. || dist>16.)) ||
        (layer==3 && dist<14.) || (layer==1 && dist>4.)) return;
    vec3 p=frame.camera.xyz+offset;
    vec4 clip=frame.vp*vec4(p,1);
    if (clip.w<=0. || any(greaterThan(abs(clip.xy),clip.ww*1.04))) return;
    vec4 particleClip=clip;
    vec3 ray=offset/dist;
    vec3 velocity=vec3(lighting.snowfall.z*storm*3.5,-1.,lighting.snowfall.w*storm*3.5)+swirl*.55;
    if (powder) velocity.y*=1.-.8*storm;
    vec2 dir=(frame.vp*vec4(velocity,0)).xy*lighting.clusterViewport.xy;
    dir=dot(dir,dir)>1e-6 ? normalize(dir) : vec2(0,1);
    float pixel=clip.w*2.*lighting.clusterViewport.w/max(.1,abs(lighting.clusterProjection.y));
    // E[mass^2] = 1/3. Vary spread about this mean, independently of
    // diameter. The original distribution is recovered at both scales 1.
    float scale=lighting.snowFlakes.x, spread=lighting.snowFlakes.y;
    const float mean=.0015+.004/3.;
    float physical=mean+.004*spread*(mass*mass-1./3.);
    float radius=physical*scale/pixel;
    float focus=layer==1 ? 1.-smoothstep(.5,4.,dist) : 0.;
    float footprint=sqrt(scale*mix(1.,physical/mean,max(spread-1.,0.)));
    // Solar altitude stays valid when the moon owns the shadow cascades.
    float day=smoothstep(0.,.145,lighting.moonRadianceSunHeight.w);
    float minimum=(beam ? 1.43 : layer==3 ? 1.12 : .98)*footprint;
    float spreadBias=min(spread,1.)*(mass-.5);
    minimum+=day*footprint*(layer==3 ? .15 : .6+.54*spreadBias);
    float pixels=clamp(radius+focus*4.5*sqrt(scale),max(.68,minimum),7.5);
    float stretch=1.+storm*(.28+.75*variation.y)+.16*variation.z;
    if (powder) stretch+=1.65*storm;
    vec2 xy=vec2(dir.y,-dir.x)*corner.x+dir*corner.y*stretch;
    clip.xy+=xy*pixels*2.*lighting.clusterViewport.zw*clip.w;
    gl_Position=clip;
    uv=corner;
    // One triangle per flake. Only vertex zero provokes flat attributes.
    if (v!=0) return;
    // Follow the last stretch of windborne travel back towards open air.
    // Light flakes can curl under eaves. Keep their eddy direction stable
    // as the camera crosses the opening, even when the wind is blowing out.
    float angle=6.2831853*variation.z;
    float carry=(1.-mass)*(1.-mass)*min(1.,turbulence)*(2.35+1.85*storm);
    vec2 source=vec2(cos(angle),sin(angle))*carry-lighting.snowfall.zw*storm*(.42+.86*(1.-mass));
    float air=snowExposure(p,vec3(source.x,.72+.54*mass,source.y));
    if (air<=.001) return;
    float fade=air*(1.-smoothstep(.80,1.,rim))*smoothstep(.5,1.,dist);
    if (layer==1) fade*=1.-smoothstep(2.6,4.,dist);
    if (beam) fade*=1.-smoothstep(16.,27.,dist);
    else if (layer==2) fade*=smoothstep(2.,3.5,dist)*(1.-smoothstep(13.,16.,dist));
    if (layer==3) fade*=smoothstep(14.,17.,dist)*(1.-smoothstep(28.,36.,dist));
    float coverage=layer==3 ? mix(.14,.31,day) : mix(.28,.68,day);
    opacity=fade*mix(.48,.92,variation.y)*clamp(radius/pixels,coverage,1.);
    if (layer==1) opacity*=mix(.58,.79,day);
    if (beam) opacity*=1.25;
    // Match the mean extinction of the daylight storm veil without
    // another volume lookup. Keep the night beam exposure unchanged.
    opacity*=exp(-day*dist*lighting.snowfall.x*(.0018+.040*storm));
    shapeSeed=variation.z;
    if (powder && !beam) layer=4;
    radiance=incident(p,ray,particleClip,day,variation.z);
    // A subpixel flake in shade should neither glow nor punch a black
    // pinhole in a bright background. Preserve contrast in direct light.
    float energy=dot(radiance,vec3(.2126,.7152,.0722));
    opacity*=mix(.12,1.,smoothstep(.002,.085,energy));
}
