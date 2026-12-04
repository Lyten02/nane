#version 450
#extension GL_GOOGLE_include_directive : require
#define NANE_WATER_FRAME_BINDING 13
#include "water_frame.glsl"
#include "ocean_surface.glsl"

layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 5) uniform sampler2D hdrCopy;
layout(set = 0, binding = 18) uniform sampler2D sceneDepth;
layout(push_constant) uniform Lens {
    vec4 extentNearFar;
    vec4 focusRadiusBloomWater;
    vec4 waterTintLevel;
    vec4 time;
} lens;

vec2 sampleUv(vec2 pixel) {
    // FSR can render into a subrectangle of a larger allocation.
    return clamp(pixel, vec2(0.5), lens.extentNearFar.xy - 0.5) / vec2(textureSize(hdrCopy, 0));
}

float viewDepth(vec2 uv) {
    float n = lens.extentNearFar.z, f = lens.extentNearFar.w;
    return n * f / (n + textureLod(sceneDepth, uv, 0).r * (f - n));
}

vec3 shorelineReflection(vec2 pixel, vec3 color) {
    vec2 ndc = pixel / lens.extentNearFar.xy * 2.0 - 1.0;
    float depth = texelFetch(sceneDepth, ivec2(pixel), 0).r;
    vec4 h = frame.inverseViewProjection * vec4(ndc, depth, 1.0);
    vec3 world = h.xyz / max(h.w, 1e-7);
    vec3 incident = normalize(world - frame.cameraPosition.xyz);
    float level = frame.oceanParameters.x;
    // Match the footprint used to intersect the displaced surface, including at grazing angles.
    vec2 plane = frame.cameraPosition.xz + incident.xz *
        ((level - frame.cameraPosition.y) / min(incident.y, -0.00001));
    float footprint = max(length(dFdx(plane)), length(dFdy(plane)));
    float eyeHeight = frame.cameraPosition.y-level;
    float wavelength = 18.0*frame.oceanParameters.w;
    float bound = 0.5*frame.oceanParameters.z;
    float distanceToWater = length(world-frame.cameraPosition.xyz);
    float rayPixel = max(length(dFdx(incident)),length(dFdy(incident)));
    bool nearBreaker = eyeHeight > 0.0 && eyeHeight < bound && abs(incident.y) < 0.22 &&
        bound/wavelength > 0.035 && distanceToWater <= 1.8*wavelength;
    if (depth == 0.0 || (incident.y >= 0.0 && !nearBreaker) || abs(world.y-level) > bound+0.005) return color;
    vec3 wave = oceanSurface(world.xz, footprint, smoothstep(0.0, 0.10, -incident.y), 0);
    if (nearBreaker && (incident.y >= 0.0 || abs(world.y-level-wave.x) > 0.004)) {
        footprint = rayPixel * distanceToWater;
        wave = oceanSurface(world.xz,footprint,1.0,0);
    }
    if (abs(world.y - level - wave.x) > 0.004) return color;
    vec2 slope = oceanShadingSlope(wave.yz, world.xz, footprint);
    vec3 normal = normalize(vec3(-slope.x, 1.0, -slope.y));
    vec3 reflected = reflect(incident, normal);
    if (reflected.y <= 0.01) return color;
    float stepLength = 0.16;
    vec3 start = world + normal * 0.06;
    vec4 previousClip = frame.viewProjection * vec4(start, 1.0);
    vec4 clipStep = frame.viewProjection * vec4(reflected, 0.0);
    for (int i = 0; i < 34; ++i) {
        vec4 clip = previousClip + clipStep * stepLength;
        if (clip.w <= 0.0) break;
        vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
        if (any(lessThanEqual(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) break;
        float sceneZ = viewDepth(sampleUv(uv * lens.extentNearFar.xy));
        if (clip.w >= sceneZ && previousClip.w <= sceneZ + max(0.12, 0.014 * sceneZ)) {
            // Refine against reprojected depth to avoid pasting foreground silhouettes onto the sea.
            vec4 lo = previousClip, hi = clip;
            for (int j = 0; j < 4; ++j) {
                vec4 mid = (lo + hi) * 0.5;
                vec2 q = (mid.xy / mid.w * 0.5 + 0.5) * lens.extentNearFar.xy;
                if (mid.w > viewDepth(sampleUv(q))) hi = mid; else lo = mid;
            }
            uv = hi.xy / hi.w * 0.5 + 0.5;
            vec2 hit = sampleUv(uv * lens.extentNearFar.xy);
            if (abs(hi.w - viewDepth(hit)) > max(0.15, 0.018 * hi.w)) return color;
            vec2 edge = min(uv, 1.0 - uv);
            float fade = smoothstep(0.0, 0.05, min(edge.x, edge.y));
            float fresnel = 0.0204 + 0.9796 * pow(1.0 - max(dot(-incident, normal), 0.0), 5.0);
            return mix(color, textureLod(hdrCopy, hit, 0).rgb, lens.time.y * fade * fresnel);
        }
        previousClip = clip;
        stepLength *= 1.17;
    }
    return color;
}

void main() {
    vec2 pixel = gl_FragCoord.xy;
    vec2 uv = sampleUv(pixel);
    vec4 center = textureLod(hdrCopy, uv, 0);
    float z = viewDepth(uv);
    vec3 transmission = vec3(1);
    if (lens.focusRadiusBloomWater.w > 0.0) {
        vec2 ndc = pixel / lens.extentNearFar.xy * 2.0 - 1.0;
        vec4 world = frame.inverseViewProjection * vec4(ndc, textureLod(sceneDepth, uv, 0).r, 1);
        vec3 ray = world.xyz / world.w - frame.cameraPosition.xyz;
        float waterDistance = length(ray);
        if (ray.y > 0.0)
            waterDistance *= clamp((lens.waterTintLevel.w - frame.cameraPosition.y) / ray.y, 0.0, 1.0);
        vec2 wave = sin(ndc.yx * vec2(12, 9) + lens.time.x * vec2(0.9, 0.7));
        pixel += wave * min(2.8, waterDistance * 0.45);
        transmission = exp(-min(waterDistance, 150.0) * vec3(0.15, 0.055, 0.032));
    }
    vec3 color = textureLod(hdrCopy, sampleUv(pixel), 0).rgb;
    if (lens.time.y > 0.0) color = shorelineReflection(pixel, color);
    float radius = clamp(lens.focusRadiusBloomWater.y *
        abs(1.0 - lens.focusRadiusBloomWater.x / z), 0.0, 12.0);
    if (radius >= 0.5) {
        float weight = 1.0;
        for (int i = 0; i < 16; ++i) {
            float angle = float(i) * 2.399963;
            vec2 tap = sampleUv(pixel + vec2(cos(angle), sin(angle)) *
                (radius * sqrt((float(i) + 0.5) / 16.0)));
            float w = smoothstep(0.75 * z, z, viewDepth(tap));
            color += w * textureLod(hdrCopy, tap, 0).rgb;
            weight += w;
        }
        color /= weight;
    }
    if (lens.focusRadiusBloomWater.z > 0.0) {
        vec3 glow = vec3(0);
        for (int y = -2; y <= 2; ++y) {
            for (int x = -2; x <= 2; ++x) {
                vec2 offset = vec2(x, y);
                vec3 hdr = textureLod(hdrCopy, sampleUv(pixel + offset * 2.0), 0).rgb;
                float brightness = max(max(hdr.r, hdr.g), hdr.b);
                glow += hdr * (max(brightness - 1.0, 0.0) / max(brightness, 0.001)) *
                    exp(-0.5 * dot(offset, offset));
            }
        }
        color += glow * 0.035;
    }
    outColor = vec4(mix(lens.waterTintLevel.rgb, color, transmission), center.a);
}
