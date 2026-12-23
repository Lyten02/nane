#version 450
#extension GL_GOOGLE_include_directive:require
#include "lighting_common.glsl"
#include "cloud_density.glsl"
#include "rain_common.glsl"
#include "subsurface_output.glsl"

layout(location = 0) in vec2 inNdc;
#define NANE_OCEAN_BATHYMETRY 1
#include "water_frame.glsl"
#include "water_material.glsl"

#include "ocean_surface.glsl"

float bedElevation(ivec2 grid)
{
    int x = grid.x;
    uint pair = frame.bedSamples[8*grid.y + (x >> 3)][(x >> 1) & 3];
    return float(bitfieldExtract(int(pair), (x & 1)*16, 16)) * 0.01;
}

// Return the water column above the bed, including the current wave displacement.
// The outer grid cell joins the authored offshore depth continuously.
bool coastalDepth(vec3 surface, inout float column, out vec2 bedSlope)
{
    vec2 uv = (surface.xz - frame.bedRect.xy) / frame.bedRect.zw;
    if (any(lessThanEqual(uv, vec2(0))) || any(greaterThanEqual(uv, vec2(1)))) return false;
    vec2 grid = 63.0 * uv;
    ivec2 i = min(ivec2(grid), ivec2(62));
    vec2 f = grid - vec2(i);
    vec2 lower = vec2(bedElevation(i), bedElevation(i+ivec2(1,0)));
    vec2 upper = vec2(bedElevation(i+ivec2(0,1)), bedElevation(i+ivec2(1)));
    vec2 row = mix(lower,upper,f.y);
    float bed = mix(row.x,row.y,f.x);
    vec2 dz = upper-lower;
    bedSlope = vec2(row.y-row.x, mix(dz.x,dz.y,f.x)) * (63.0 / frame.bedRect.zw);
    vec2 edge = min(grid, 63.0-grid);
    column = mix(column, max(0.0, surface.y - frame.bedDatum.x - bed), min(min(edge.x,edge.y),1.0));
    return true;
}

float coastalFoam(vec3 surface, vec2 position, float column, float footprint, float wavelength)
{
    float height = frame.oceanParameters.z;
    float amount = frame.surfaceTimes.y;
    if (height < 0.005 || amount <= 0.0) return 0.0;
    float meanDepth = column - surface.x;
    float surf = 1.0 - smoothstep(0.55, 2.6, meanDepth / height);
    if (surf <= 0.0) return 0.0;
    // The exposed front and aerated back of the moving swell break as H/d rises.
    vec2 wind = frame.spectrum[0].warp.zw;
    float crest = surface.x / height;
    float face = dot(surface.yz, wind) * wavelength / height;
    float roller = smoothstep(-0.015, 0.24, crest + clamp(0.070*face, -0.09, 0.14));
    float wash = 1.0 - smoothstep(0.014, 0.26, column / height);
    if (roller + wash <= 0.0) return 0.0;
    vec2 metres = vec2(dot(position, wind), dot(position, vec2(-wind.y,wind.x)));
    metres.x -= frame.oceanPhase.x * (0.15 * sqrt(9.81 * wavelength / (2.0*pi)));
    float patches = foamNoise(metres*vec2(0.54,0.30));
    vec2 drift = metres*vec2(3.1,4.5) + vec2(2.1*patches,1.6*patches);
    float cells = foamNoise(drift);
    float flecks = foamNoise(drift*2.65 + 1.8*cells);
    cells += (flecks-0.5)*0.46*(1.0-smoothstep(0.025,0.16,footprint));
    float detail = 1.0 - smoothstep(0.05,0.38,footprint);
    float lace = mix(0.46, 1.0 - smoothstep(0.035,0.19,abs(cells-0.5)), detail);
    // Open bubbles perforate the sheet. Jitter their size and centre below the
    // cell radius so a hole never ends at a cell boundary.
    vec2 bubbles = drift*2.7 + vec2(1.8*cells,2.2*flecks);
    float seed = foamHash(floor(bubbles));
    vec2 bubble = fract(bubbles)-0.5 - 0.24*(vec2(seed,fract(19.17*seed))-0.5);
    float radius = 0.09 + 0.24*seed;
    float holes = mix(0.18,1.0-smoothstep(radius-0.055,radius+0.035,length(bubble)),
                      1.0-smoothstep(0.02,0.10,footprint));
    float sheet = smoothstep(0.29,0.72,0.42*patches + 0.58*cells);
    return amount * surf * (1.0-0.81*holes) * clamp(roller*(0.06+0.68*sheet+0.33*lace) +
                                 wash*(0.13+0.74*lace)*(0.37+0.63*patches),0.0,1.0);
}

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
    float onset = mix(0.49, 0.28, breaking);
    if (crest + lee <= onset) return 0.0;

    vec2 metres = vec2(dot(position, wind), dot(position, vec2(-wind.y, wind.x)));
    // Drift at a fraction of the phase velocity. The group mask spans whole
    // breakers; the finer field draws torn streaks and holes within each one.
    metres.x -= 0.21 * frame.oceanPhase.x * sqrt(9.81 * wavelength / (2.0*pi));
    vec2 groupUV = metres / (1.7*wavelength);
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
    float groupCoverage = mix(smoothstep(0.30,0.72,groupNoise),0.5,smoothstep(0.12,0.48,footprint/wavelength));
    return amount * breaking * groupCoverage *
                               mix(clamp(cover, 0.0, 1.0), 0.48*fresh + 0.10*wake,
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
        // Below a fraction of a projected pixel further root refinement is invisible.
        float tolerance = frame.oceanDirectionTransparency.w > 0.0 ? 0.001 :
                          clamp(0.20 * distanceToWater * rayPixel, 0.001, 0.065);
        // The converged evaluation already has the shading normal. Preserve
        // the final refinement when the tolerance is not reached in six steps.
        for (int iteration = 0; iteration <= 6; ++iteration) {
            surface = oceanSurface(position.xz, footprint, horizonFade, 0);
            float error = position.y - level - surface.x;
            if (abs(error) < tolerance || iteration == 6) break;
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

    // Intersection amplitude tends to zero at the horizon for root stability.
    // Resolved shading bands retain their slope, with the existing footprint filter.
    vec3 resolvedSurface = surface / max(horizonFade,0.12);
    vec2 slope = oceanShadingSlope(resolvedSurface.yz, position.xz, footprint);
    vec3 normal = normalize(vec3(-slope.x, 1.0, -slope.y));
    float steepness = frame.oceanParameters.z / (18.0 * frame.oceanParameters.w);
    vec4 tintDepth = frame.oceanColorDepth;
    float shoreCoverage = 1.0;
    float transparency = frame.oceanDirectionTransparency.z;
    float column = tintDepth.a;
    float foam = 0.0;
    float openCaps = 1.0;
    vec2 bedSlope;
    if (frame.spectrum[0].groups.w > 0.5 && coastalDepth(position, column, bedSlope)) {
        // Dry land has no water colour or depth to contribute.
        if (column <= 0.0) discard;
        float shoal = exp(-0.38 * column);
        float crestLight = smoothstep(-0.18,0.39,surface.x/max(frame.oceanParameters.z,0.001));
        tintDepth.rgb *= (vec3(1) + vec3(0.38,3.05,1.48)*shoal) * (0.84+0.52*crestLight*shoal);
        tintDepth.a = column;
        shoreCoverage = smoothstep(0.0,0.085,column);
        // Blend in the bed only where the view ray closes on its tangent plane.
        // Looking down a steep shelf can otherwise transmit sky through the surf.
        float closing = dot(bedSlope,ray.xz) - ray.y;
        float bedDistance = column / max(0.001,closing);
        transparency *= smoothstep(0.015,0.14,closing) * (1.0-smoothstep(2.0,7.0,bedDistance));
        foam = coastalFoam(surface, position.xz, column, footprint, wavelength);
        openCaps = smoothstep(0.55,1.4,(column - surface.x)/max(frame.oceanParameters.z,0.001));
    }
    if (openCaps > 0.0) foam = max(foam,openCaps*oceanWhitecaps(resolvedSurface, position.xz, footprint, wavelength));
    float roughness = mix(0.085, 0.27, smoothstep(0.0, 0.11, steepness));
    vec4 shaded = shadeWater(position, ray, distanceToWater, normal, tintDepth,
        transparency, frame.oceanDirectionTransparency.w, roughness, foam);
    vec3 color = shaded.rgb;
    float opacity = shaded.a * (frame.oceanDirectionTransparency.z > 0.0 ? shoreCoverage : 1.0);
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
}
