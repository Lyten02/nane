#include "pbr_lighting.glsl"
#include "punctual_lighting.glsl"

layout(set = 0, binding = 3) uniform sampler2D skyTexture;
layout(set = 0, binding = 4) uniform sampler2DShadow sunAtlas;

const float pi = 3.141592653589793;

vec3 reflectedSky(vec3 direction)
{
    if (lighting.options.x > 0.5)
        return dynamicSkyBackground(direction) * lighting.skyZenith.w;
    vec2 uv = vec2(atan(direction.x, -direction.z) / (2.0 * pi)
                  + 0.5 + frame.sunColorSkyYaw.w,
                  acos(clamp(direction.y, -1.0, 1.0)) / pi);
#ifdef NANE_OCEAN_BATHYMETRY
    // A steeper wave field reflects a wider cone of the sky panorama.
    float mip = 2.0 + 24.0 * min(0.20, frame.oceanParameters.z / (18.0 * frame.oceanParameters.w));
    return textureLod(skyTexture, vec2(fract(uv.x), uv.y), mip).rgb;
#else
    return textureLod(skyTexture, vec2(fract(uv.x), uv.y), 2.0).rgb;
#endif
}

// Intermittent, advected patches interrupt the breaking crest. At a distance
// the unresolved cells converge to their mean coverage.
float foamHash(vec2 cell) {
    vec3 h = fract(vec3(cell.xyx) * vec3(0.1031, 0.11369, 0.13787));
    h += dot(h, h.yzx + 19.19);
    return fract((h.x + h.y)*h.z);
}

float foamNoise(vec2 p) {
    vec2 cell = floor(p), f = fract(p);
    f = f*f*(3.0-2.0*f);
    return mix(mix(foamHash(cell), foamHash(cell+vec2(1,0)),f.x),
               mix(foamHash(cell+vec2(0,1)), foamHash(cell+1.0),f.x), f.y);
}

float foamPattern(vec2 p, float footprint) {
    float patches = foamNoise(p*0.62);
    float cells = foamNoise(p*2.6 + 2.7*patches);
    float lace = 1.0 - smoothstep(0.02, 0.17, abs(cells-0.52));
    float grain = mix(foamNoise(p*9.0), 0.5, smoothstep(0.04,0.15,footprint));
    float cover = smoothstep(0.36,0.68,0.55*patches + 0.24*cells + 0.21*grain);
    return mix(clamp(cover + lace*0.34,0.0,1.0),0.5,smoothstep(0.18,1.0,footprint));
}

vec4 shadeWater(vec3 position, vec3 ray, float distanceToWater, vec3 normal,
                vec4 tintDepth, float transparency, float shoreShadow, float roughness, float foam) {
    if (lighting.rain.x * lighting.rain.z > 0.0 && distanceToWater < 20.0 && rainExposed(position)) {
        float nearby = 1.0 - smoothstep(6.0,20.0,distanceToWater);
        rainImpact(position.xz, nearby*lighting.rain.z, normal);
    }
    vec3 view = -ray;
    float nDotV = max(dot(normal, view), 0.001);
    float fresnel = 0.0204 + 0.9796 * pow(1.0 - nDotV, 5.0);
#ifdef NANE_OCEAN_BATHYMETRY
    // An unresolved rough ocean still has tilted visible facets at grazing angles.
    float slopeSpread = min(0.32, 2.65 * frame.oceanParameters.z / (18.0 * frame.oceanParameters.w));
    float visibleCosine = sqrt(nDotV*nDotV + slopeSpread*slopeSpread*(1.0-nDotV*nDotV));
    fresnel = 0.0204 + 0.9796 * pow(1.0 - visibleCosine, 5.0);
#endif
    vec3 reflection = reflect(ray, normal);
#ifdef NANE_OCEAN_BATHYMETRY
    // Facets that reflect below the sea horizon see other wave faces.
    float skyVisibility = smoothstep(-0.12, 0.085, reflection.y);
#endif
    reflection.y = max(reflection.y, 0.015);
    reflection = normalize(reflection);

    vec3 light = normalize(frame.sunDirectionIntensity.xyz);
    float nDotL = max(dot(normal, light), 0.0);
    vec3 halfSum = light + view;
    vec3 halfVector = halfSum * inversesqrt(max(dot(halfSum, halfSum), 1.0e-8));
    float nDotH = max(dot(normal, halfVector), 0.0);
    float vDotH = max(dot(view, halfVector), 0.0);
    float alpha = roughness * roughness;
    float alphaSquared = alpha * alpha;
    float denominator = nDotH * nDotH * (alphaSquared - 1.0) + 1.0;
    float distribution = alphaSquared / (pi * denominator * denominator);
    float k = (roughness + 1.0) * (roughness + 1.0) * 0.125;
    float visibility = (nDotV / (nDotV * (1.0 - k) + k))
        * (nDotL / (nDotL * (1.0 - k) + k));
    float sunFresnel = 0.0204 + 0.9796 * pow(1.0 - vDotH, 5.0);
    float cloudVis = frame.sunDirectionIntensity.w > 0.0 ? cloudSunVisibility(position, light) : 0.0;
    vec3 sun = frame.sunColorSkyYaw.rgb * (frame.sunDirectionIntensity.w * cloudVis);
    if (shoreShadow > 0.0 && lighting.options.x > 0.5 && cloudVis > 0.0)
        sun *= cascadedVisibility(sunAtlas, position, normal, light);
    vec3 glint = sun * distribution * visibility * sunFresnel
        / max(4.0 * nDotV, 0.001);
    // Black albedo isolates the interface reflection. Use the same light
    // lists, cone falloff and shadow lookups as the opaque surface path.
    glint += evaluatePunctualLighting(vec3(0.0), vec3(0.0, roughness, 1.0),
                                     normal, view, position, 0.0204);
    vec3 ambient = lighting.options.x > 0.5
        ? lighting.skyHorizon.rgb * lighting.skyZenith.w : frame.skyAmbient.rgb;
    float opticalDepth = tintDepth.a / max(abs(ray.y), 0.15);
    float transmission = transparency * exp(-opticalDepth * 0.04);
    vec3 waterTint = tintDepth.rgb
        * mix(vec3(2.0, 1.6, 1.25), vec3(1.0), 1.0 - exp(-opticalDepth * 0.12));
    vec3 deepWater = waterTint
        * (ambient * 0.7 + sun * (0.12 + 0.25 * nDotL));
    float opacity = 1.0 - transmission * (1.0 - fresnel);
    // Unpremultiply for SRC_ALPHA blending: reflections remain visible on clear water.
#ifdef NANE_OCEAN_BATHYMETRY
    vec3 reflected = mix(deepWater, mix(reflectedSky(reflection), ambient, 0.65*slopeSpread), skyVisibility);
    vec3 radiance = deepWater * ((1.0 - fresnel) * (1.0 - transmission))
        + reflected * fresnel + glint;
#else
    vec3 radiance = deepWater * ((1.0 - fresnel) * (1.0 - transmission))
        + reflectedSky(reflection) * fresnel + glint;
#endif
    vec3 whitewater = vec3(0.80, 0.88, 0.89) * (ambient * 0.78 + sun * (0.18 + 0.52*nDotL));
    float finalAlpha = mix(opacity, 1.0, foam);
    return vec4(mix(radiance, whitewater, foam) / max(finalAlpha, 0.0001), finalAlpha);
}
