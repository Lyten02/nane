#version 450
#extension GL_GOOGLE_include_directive:require
#include "lighting_common.glsl"
#include "cloud_density.glsl"
#include "rain_common.glsl"
#include "subsurface_output.glsl"

layout(location = 0) in vec2 inNdc;
#include "water_frame.glsl"
#include "water_material.glsl"

#include "ocean_surface.glsl"

float oceanWhitecaps(vec3 surface, vec2 position, float footprint, float wavelength)
{
    float amount = frame.surfaceTimes.y;
    float height = frame.oceanParameters.z;
    float breaking = smoothstep(mix(0.085, 0.018, amount), 0.13, height / wavelength);
    if (amount * breaking == 0.0) return 0.0;
    vec2 wind = frame.spectrum[0].warp.zw;
    float crest = surface.x / max(0.5 * height, 0.001);
    // The rising spatial slope is the back of a crest travelling downwind.
    float lee = clamp(dot(surface.yz, wind) * wavelength / max(height, 0.001) * 0.13, 0.0, 0.32);
    float onset = mix(0.49, 0.12, breaking);
    if (crest + lee <= onset) return 0.0;

    vec2 metres = vec2(dot(position, wind), dot(position, vec2(-wind.y, wind.x)));
    // Drift at a fraction of the phase velocity. The group mask spans whole
    // breakers; the finer field draws torn streaks and holes within each one.
    metres.x -= 0.21 * frame.oceanPhase.x * sqrt(9.81 * wavelength / (2.0*pi));
    vec2 groupUV = metres / wavelength;
    float groupNoise = foamNoise(vec2(groupUV.x + 0.36*groupUV.y, 2.13*groupUV.y) + vec2(7.3, -4.8));
    float threshold = onset + 0.24 * (1.0 - groupNoise);
    float fresh = smoothstep(threshold, threshold + 0.19, crest);
    float wake = smoothstep(threshold + 0.035, threshold + 0.24, crest + lee);
    if (fresh + wake <= 0.0) return 0.0;

    vec2 uv = metres / clamp(0.12 * wavelength, 0.85, 3.8);
    float eddy = foamNoise(vec2(0.72*uv.x + 0.28*uv.y, 1.14*uv.y));
    vec2 streakUV = vec2(0.85*uv.x - 0.31*uv.y, 1.8*uv.y) + vec2(2.1*eddy, 3.7*groupNoise);
    float streak = foamNoise(streakUV * 2.17);
    // The sheet stretches with the swell, while its holes retain metre-scale
    // sizes. Filter pores separately so broad tears survive farther away.
    vec2 poresUV = vec2(1.47*metres.x + 0.43*metres.y, 1.85*metres.y - 0.31*metres.x);
    poresUV += vec2(3.1*eddy, 2.7*streak);
    float pores = foamNoise(poresUV);
    float grain = foamNoise(poresUV.yx * 3.47 + vec2(-1.8*pores, 2.3*eddy));
    pores += 0.23 * (grain - 0.5) * (1.0 - smoothstep(0.035, 0.16, footprint));
    float poreFade = smoothstep(0.12, 0.55, footprint);
    float film = mix(smoothstep(0.30, 0.55, pores), 0.63, poreFade);
    float rim = mix(1.0 - smoothstep(0.023, 0.12, abs(pores - 0.48)), 0.27, poreFade);
    float sheet = smoothstep(0.27, 0.67, 0.55*eddy + 0.45*streak);
    float cover = fresh * sheet * (0.20 + 0.80*film) + wake*rim*(0.14 + 0.55*sheet);
    return amount * breaking * mix(clamp(cover, 0.0, 1.0), 0.48*fresh + 0.10*wake,
                                    smoothstep(0.08, 0.28, footprint / wavelength));
}

void main()
{
    vec4 farPoint = frame.inverseViewProjection * vec4(inNdc, 0.0, 1.0);
    vec3 ray = normalize(farPoint.xyz / farPoint.w - frame.cameraPosition.xyz);
    float level = frame.oceanParameters.x;
    float eyeHeight = frame.cameraPosition.y - level;
    float heightBound = 0.5 * frame.oceanParameters.z;
    float wavelength = 18.0 * frame.oceanParameters.w;
    float rayPixel = max(length(dFdx(ray)), length(dFdy(ray)));
    float planeDistance = eyeHeight / max(-ray.y, 0.00001);
    vec3 plane = frame.cameraPosition.xyz + ray * planeDistance;
    float footprint = max(length(dFdx(plane.xz)), length(dFdy(plane.xz)));
    float horizonFade = smoothstep(0.0, 0.10, -ray.y);
    float distanceToWater = planeDistance;
    float amplitudeBound = heightBound * horizonFade;
    float nearDistance = max(0.0, (eyeHeight-amplitudeBound)/max(-ray.y, 0.00001));
    float farDistance = (eyeHeight+amplitudeBound)/max(-ray.y, 0.00001);
    bool bracketed = false;
    if (eyeHeight <= 0.0) discard;
    if (eyeHeight < heightBound && abs(ray.y) < 0.22 && heightBound/wavelength > 0.035) {
        // At eye level, even an upward ray can strike a nearby breaker. Search
        // from the eye to avoid converging to a later wave behind the first.
        float stepSize = wavelength * 0.075;
        float prev = 0.0;
        for (int i = 1; i <= 24; ++i) {
            float t = float(i)*stepSize;
            vec3 samplePos = frame.cameraPosition.xyz + t*ray;
            if (ray.y > 0.0 && samplePos.y-level > heightBound) break;
            float h = oceanSurface(samplePos.xz, rayPixel*t, 1.0, 0).x;
            if (samplePos.y <= level+h) {
                nearDistance = prev; farDistance = t; distanceToWater = 0.5*(prev+t);
                footprint = rayPixel*distanceToWater;
                horizonFade = 1.0; amplitudeBound = heightBound; bracketed = true; break;
            }
            prev = t;
        }
    }
    if (!bracketed && ray.y >= -0.00001) discard;
    vec3 position = frame.cameraPosition.xyz + ray * distanceToWater;
    vec3 surface = vec3(0.0);
    if (amplitudeBound > 0.0) {
        // The converged evaluation already has the shading normal. Preserve
        // the final refinement when the tolerance is not reached in six steps.
        for (int iteration = 0; iteration <= 6; ++iteration) {
            surface = oceanSurface(position.xz, footprint, horizonFade, 0);
            float error = position.y - level - surface.x;
            if (abs(error) < 0.001 || iteration == 6) break;
            if (error > 0.0) nearDistance = distanceToWater;
            else farDistance = distanceToWater;
            float derivative = ray.y - dot(surface.yz, ray.xz);
            float candidate = distanceToWater - error / min(derivative, -0.0001);
            distanceToWater = candidate > nearDistance && candidate < farDistance
                ? candidate : 0.5 * (nearDistance + farDistance);
            position = frame.cameraPosition.xyz + ray * distanceToWater;
        }
    }
    vec4 clip = frame.viewProjection * vec4(position, 1.0);
    // The background ocean extends past the finite geometry far plane. Keep
    // those pixels just in front of sky (reverse-Z zero), behind all geometry.
    float depth = max(clip.z / clip.w, 0.0000001);
    if (depth > 1.0)
        discard;
    gl_FragDepth = depth;

    vec2 slope = oceanShadingSlope(surface.yz, position.xz, footprint);
    vec3 normal = normalize(vec3(-slope.x, 1.0, -slope.y));
    float steepness = frame.oceanParameters.z / (18.0 * frame.oceanParameters.w);
    float foam = oceanWhitecaps(surface, position.xz, footprint, wavelength);
    float roughness = mix(0.085, 0.27, smoothstep(0.0, 0.11, steepness));
    vec4 shaded = shadeWater(position, ray, distanceToWater, normal, frame.oceanColorDepth,
        frame.oceanDirectionTransparency.z, frame.oceanDirectionTransparency.w, roughness, foam);
    vec3 color = shaded.rgb;
    float opacity = shaded.a;
    // A soft aerial haze joins the sea and sky without exposing a mesh edge.
    float haze = 1.0 - exp(-distanceToWater * 0.00012);
    vec3 horizon = reflectedSky(normalize(vec3(ray.x, 0.01, ray.z)));
    color = mix(color, horizon, haze * 0.85);
    writeOpaqueSurface(color, opacity);
#ifdef NANE_SSS_OUTPUT
    // Attenuate the existing diffuse layer and clear its encoded SSS profile.
    outColor = vec4(0.0, 0.0, 0.0, opacity);
#endif
#ifdef NANE_SSS_TEMPORAL
    // Reproject the surface position rather than the infinite sky background.
    vec4 currentClip = frame.unjitteredViewProjection * vec4(position, 1.0);
    float previousHeight = oceanSurface(position.xz, footprint, horizonFade, 1).x;
    vec4 previousClip = frame.previousUnjitteredViewProjection * vec4(position.x,level+previousHeight,position.z,1.0);
    outMotionVector = previousClip.xy / previousClip.w - currentClip.xy / currentClip.w;
#endif
#if defined(NANE_SSS_TEMPORAL) || defined(NANE_SSS_OUTPUT)
    outDepth = depth;
#endif
}
