#ifdef NANE_PROJECT_SURFACE
#include "project_snow_fragment.glsl"
#else
// Filter the crust and crystal response by the projected grain size.
vec3 snowShadingNormal(vec3 normal, inout vec3 baseColor, out float crystals) {
    vec2 grains = inWorldPosition.xz * 180.0;
    float footprint = max(fwidth(grains.x), fwidth(grains.y));
    float resolved = 1.0 - smoothstep(0.35,1.4,footprint);
    vec2 facet = fract(sin(vec2(dot(floor(grains),vec2(41.3,17.7)),
                                dot(floor(grains),vec2(11.1,53.9))))*4375.5) - 0.5;
    // Shallow wind crust runs across the prevailing drift. Integrate away subpixel crests.
    vec2 p = inWorldPosition.xz;
    float crest = dot(p,vec2(8.2,21.0)) + 2.8*sin(p.x*1.7+p.y*0.65) + 1.3*sin(p.y*2.9-p.x);
    float band = (0.5+0.5*cos(crest))*(1.0-smoothstep(0.6,2.6,fwidth(crest)));
    float loose = smoothstep(0.43,0.82,inMaterialParameters.y);
    vec3 shadingNormal = normalize(normal + vec3(facet.x,0,facet.y)*0.13*resolved
        + vec3(0.027,0,0.062) * (band*band - 0.35)*loose);
    baseColor *= 1.0 + loose*0.028*(band-0.5);
    vec3 v = normalize(frame.cameraPosition.xyz - inWorldPosition);
    vec3 h = normalize(v + frame.sunDirectionIntensity.xyz);
    crystals = resolved * smoothstep(0.27,0.47,facet.x) * pow(max(dot(shadingNormal,h),0.0),96.0);
    return shadingNormal;
}
#endif
