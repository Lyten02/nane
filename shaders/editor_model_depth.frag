#version 450
#extension GL_GOOGLE_include_directive : require
#include "lod_fade.glsl"
#include "material_coverage.glsl"
layout(location = 1) in vec4 inBaseColor;
#ifdef NANE_TEMPORAL_COVERAGE
layout(location = 6) in vec3 inWorldPosition;
layout(location = 8) in vec2 inUv;
#else
layout(location = 4) in vec3 inWorldPosition;
layout(location = 6) in vec2 inUv;
#endif
layout(location = 13) flat in uint inLodToken;
layout(set = 0, binding = 0, std140) uniform CoverageFrame {
    layout(offset = 144) vec3 cameraPosition;
    layout(offset = 492) float foliageAlphaDistanceSquared;
} frame;
layout(set = 1, binding = 0) uniform sampler2D materialBaseColorTexture;
layout(push_constant) uniform MaterialCoveragePush { layout(offset = 12) uint coverage; } material;
#ifdef NANE_SELECTION
#include "selection_fragment.glsl"
#endif
void main()
{
    const vec2 uvDx = dFdx(inUv), uvDy = dFdy(inUv);
    // Opaque materials do not need a texture read in the depth/shadow pass.
    if (materialUsesAlpha(material.coverage, inWorldPosition, frame.cameraPosition, frame.foliageAlphaDistanceSquared)) {
        const float alpha = textureGrad(materialBaseColorTexture, inUv, uvDx, uvDy).a * inBaseColor.a;
        if (!materialKeepsAlpha(material.coverage, alpha)) discard;
    }
#ifdef NANE_SELECTION
    if (materialIsTransparent(material.coverage) && !materialIsExplicitGlass(material.coverage) &&
        textureGrad(materialBaseColorTexture, inUv, uvDx, uvDy).a * inBaseColor.a < 0.01) discard;
#endif
    if (!lodKeep(inLodToken, uvec2(gl_FragCoord.xy))) discard;
#ifdef NANE_SELECTION
    selected = selectionTag;
#endif
}
