#version 450
#extension GL_GOOGLE_include_directive : require
#include "fog_density.glsl"
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"

layout(set = 0, binding = 4) uniform sampler2DShadow sunAtlas;

layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 18) uniform sampler2D sceneDepth;
layout(set = 0, binding = 13, std140) uniform FogFrameUniforms
{
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
} frame;

layout(push_constant) uniform FogPushConstants
{
    vec4 colorDensity;       // linear RGB, extinction per scene unit.
    vec4 heightDistance;     // base height, falloff, start distance, maximum distance.
    vec4 viewportOpacity;   // inverse render extent XY, maximum opacity, sun scattering.
} fog;

#include "medium_shadow.glsl"

// Integrate the directional source over the same bounded column as the analytic extinction.
// Smaller intervals near the eye resolve individual gaps in a nearby canopy.
float litFraction(vec3 direction, float start, float end, float opacity)
{
    float viewCos = -(lighting.cameraView * vec4(direction, 0.0)).z;
    float marchEnd = min(end, lighting.shadowSplits.w / max(0.001, viewCos));
    float jitter = fract(52.982919 * fract(dot(floor(gl_FragCoord.xy), vec2(0.06711056, 0.00583715))));
    float transmittance = 1.0;
    float shadowed = 0.0;
    float previous = start;
    for (int i = 1; i <= 20 && previous < marchEnd; ++i) {
        float u = float(i) / 20.0;
        float next = mix(start, marchEnd, u * u);
        float t = mix(previous, next, jitter);
        vec3 p = frame.cameraPosition.xyz + direction * t;
        float density = fog.colorDensity.a * exp(-max(p.y - fog.heightDistance.x, 0.0) * fog.heightDistance.y);
        float transmission = exp(-density * (next - previous));
        shadowed += transmittance * (1.0 - transmission) * (1.0 - sunlightInMedium(p, t * viewCos));
        transmittance *= transmission;
        previous = next;
    }
    return clamp(1.0 - shadowed / max(opacity, 1e-5), 0.0, 1.0);
}

void main()
{
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const vec2 uv = gl_FragCoord.xy * fog.viewportOpacity.xy;
    const float depth = texelFetch(sceneDepth, pixel, 0).r;
    // Reverse-Z sky depth is zero. Its far-plane position supplies a direction;
    // use the same bounded distance as distant geometry for a continuous horizon.
    const vec4 worldH = frame.inverseViewProjection * vec4(uv * 2.0 - 1.0, depth, 1.0);
    outColor = vec4(fog.colorDensity.rgb, 0.0);
    if (abs(worldH.w) < 1.0e-8) return;
    const vec3 ray = worldH.xyz / worldH.w - frame.cameraPosition.xyz;
    const float rayLength = length(ray);
    if (isnan(rayLength) || isinf(rayLength) || rayLength <= 1.0e-6) return;
    const float distance = min(rayLength, fog.heightDistance.w);
    const float start = fog.heightDistance.z;
    if (distance <= start) return;
    const float verticalDirection = ray.y / rayLength;
    const float startHeight = frame.cameraPosition.y + verticalDirection * start;
    const float endHeight = frame.cameraPosition.y + verticalDirection * distance;
    const float opticalDepth = fog.colorDensity.a * (distance - start) *
        fogMeanDensity(startHeight, endHeight, fog.heightDistance.x, fog.heightDistance.y);
    float opacity = 1.0 - exp(-opticalDepth);
    outColor.a = min(opacity, fog.viewportOpacity.z);
    if (fog.viewportOpacity.w > 0.0 && lighting.sunDirectionIntensity.w > 0.0 && opacity > 0.0001) {
        vec3 direction = ray / rayLength;
        const float g = 0.62;
        float cosTheta = dot(direction, lighting.sunDirectionIntensity.xyz);
        float phase = (1.0 - g * g) / pow(1.0 + g * g - 2.0 * g * cosTheta, 1.5);
        float lit = litFraction(direction, start, distance, opacity);
        outColor.rgb += lighting.sunColor.rgb * lighting.sunDirectionIntensity.w *
            (fog.viewportOpacity.w * 0.15 * phase * lit);
    }
}
