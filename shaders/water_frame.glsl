#ifdef NANE_INLAND_WATER
struct WaterBody {
    vec4 originFlow, acrossKind, alongBend, colorDepth, waves, optics;
};
#else
struct OceanSpectrum {
    vec4 bend, warp, shape, groups;
    vec4 bands[10];
};
#endif
#ifndef NANE_WATER_FRAME_BINDING
#define NANE_WATER_FRAME_BINDING 0
#endif
layout(set = 0, binding = NANE_WATER_FRAME_BINDING, std140) uniform FrameUniforms
{
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
    vec4 sunDirectionIntensity;
    vec4 sunColorSkyYaw;
    vec4 skyAmbient;
    mat4 lightViewProjection;
    vec4 shadowMapParameters;
    mat4 unjitteredViewProjection;
    mat4 previousUnjitteredViewProjection;
    vec4 oceanParameters;
    vec4 oceanColorDepth;
    vec4 oceanDirectionTransparency;
    vec4 surfaceTimes; // surface seconds, ocean foam, water seconds, previous water seconds
    vec4 oceanPhase;
#ifdef NANE_INLAND_WATER
    WaterBody bodies[64];
#else
    // Follows the reserved 64 local bodies. Both views keep the legacy prefix.
    layout(offset = 6640) OceanSpectrum spectrum[2];
#endif
} frame;
