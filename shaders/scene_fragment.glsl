#ifndef NANE_SCENE_FRAGMENT_GLSL
#define NANE_SCENE_FRAGMENT_GLSL

#include "surface_lighting_common.glsl"

layout(early_fragment_tests) in;

layout(location = 0) in vec3 inWorldNormal;
layout(location = 1) in vec4 inBaseColor;
layout(location = 2) flat in uint inInstanceIndex;
layout(location = 3) in vec4 inShadowPosition;
#ifdef NANE_SSS_TEMPORAL
layout(location = 4) in vec4 inCurrentClip;
layout(location = 5) in vec4 inPreviousClip;
layout(location = 6) in vec3 inWorldPosition;
layout(location = 7) in vec4 inMaterialParameters;
#else
layout(location = 4) in vec3 inWorldPosition;
layout(location = 5) in vec4 inMaterialParameters;
#endif

layout(location = 11) flat in float inDielectricF0;
layout(location = 12) flat in uint inMaterialModel;
layout(location = 14) flat in uint inSubsurfaceProfile;
layout(location = 15) flat in float inSubsurfaceStrength;

// Widths and coordinates are in cells. Fade each axis independently at grazing angles.
float gridLine(vec2 cells, vec2 footprint, float halfWidth)
{
    vec2 distanceToLine = abs(fract(cells + 0.5) - 0.5);
    vec2 aa = max(footprint, vec2(0.0001));
    vec2 width = max(vec2(halfWidth), aa * 0.5);
    vec2 coverage = (1.0 - smoothstep(width - 0.5 * aa, width + 0.5 * aa, distanceToLine))
                  * (halfWidth / width) * (1.0 - smoothstep(0.25, 0.75, aa));
    return max(coverage.x, coverage.y);
}

vec3 prototypeGrid(vec3 base, vec3 position, vec3 normal)
{
    // An orthonormal plane keeps a metre square on vertical walls and inclined ramps.
    vec3 reference = abs(normal.y) < 0.95 ? vec3(0, 1, 0) : vec3(0, 0, 1);
    vec3 u = normalize(cross(reference, normal));
    vec2 metres = vec2(dot(position, u), dot(position, cross(normal, u)));
    vec2 footprint = fwidth(metres);
    float minor = gridLine(metres * 4.0, footprint * 4.0, 0.023);
    float major = gridLine(metres, footprint, 0.015);
    vec3 paper = base * (1.0 - 0.26 * minor);
    return mix(paper, base * vec3(0.35, 0.49, 0.54), major);
}

#ifdef NANE_SNOW_SURFACE
#include "snow_surface_fragment.glsl"
#endif

void main()
{
    vec3 clampedBaseColor = clamp(inBaseColor.rgb, vec3(0.0), vec3(1.0));
    const float normalLenSq = dot(inWorldNormal, inWorldNormal);
    const vec3 normal = normalLenSq > 1.0e-12
        ? inWorldNormal * inversesqrt(normalLenSq)
        : vec3(0.0, 1.0, 0.0);
    const vec3 dNdx = dFdx(normal);
    const vec3 dNdy = dFdy(normal);
    if (inMaterialModel == 5u)
        clampedBaseColor = prototypeGrid(clampedBaseColor, inWorldPosition, normal);
    const float normVar = min(dot(dNdx, dNdx) + dot(dNdy, dNdy), 0.25);
    vec3 shadedColor = clampedBaseColor;
    PbrLightingComponents lightingComponents;
    lightingComponents.diffuse = vec3(0.0);
    lightingComponents.specular = vec3(0.0);
    if (inMaterialModel != 1u) {
        vec3 surfaceMaterialParameters = inMaterialParameters.xyz;
        if (inMaterialModel != 4u) {
            const float r = clamp(surfaceMaterialParameters.y, pbrMinimumRoughness, 1.0);
            const float alpha = r * r;
            const float alphaAA = clamp(alpha * alpha + 0.35 * normVar, 0.0, 1.0);
            surfaceMaterialParameters.y = clamp(sqrt(sqrt(alphaAA)), pbrMinimumRoughness, 1.0);
        }
#ifdef NANE_SNOW_SURFACE
        float crystals;
#ifdef NANE_PROJECT_SURFACE
        vec3 snowNormal = snowShadingNormal(normal, clampedBaseColor, surfaceMaterialParameters.y, crystals);
#else
        vec3 snowNormal = snowShadingNormal(normal, clampedBaseColor, crystals);
#endif
#endif
        lightingComponents = evaluateLitSurfaceComponents(
            clampedBaseColor,
            surfaceMaterialParameters,
#ifdef NANE_SNOW_SURFACE
            snowNormal,
#else
            normal,
#endif
            normal,
            inWorldPosition,
            inDielectricF0,
            inMaterialModel,
            inSubsurfaceProfile,
            inSubsurfaceStrength);
#ifdef NANE_SNOW_SURFACE
        lightingComponents.specular += crystals * lightingComponents.diffuse;
#endif
        shadedColor = lightingComponents.diffuse + lightingComponents.specular;
    }

    applySurfaceWorkloadModulation(
        inInstanceIndex, shadedColor, lightingComponents);

    writeLitSurface(
        lightingComponents.diffuse, lightingComponents.specular, shadedColor,
        inBaseColor.a, inMaterialModel, inSubsurfaceProfile,
        inSubsurfaceStrength);
#ifdef NANE_SSS_TEMPORAL
    writeTemporalSurfaceOutputs(inCurrentClip, inPreviousClip);
#else
    writeNonTemporalSurfaceOutputs();
#endif
}

#endif
