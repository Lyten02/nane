// Each band contributes displacement, its analytic XZ slope and filtered variance.
vec4 oceanBandGroup(vec2 p, float pixel2, int history, int first, int end)
{
    vec4 sum = vec4(0.0);
    for (int i = first; i < end; ++i) {
        vec4 wave = frame.spectrum[history].bands[i];
        float ratio2 = dot(wave.xy, wave.xy) * pixel2;
        if (ratio2 >= 0.4225) break;
        float weight = wave.z * (1.0 - smoothstep(0.0225, 0.4225, ratio2));
        float phase = dot(wave.xy, p) + wave.w;
        sum += vec4(sin(phase), wave.xy * cos(phase), 0.5*weight) * weight;
    }
    return sum;
}

void addOceanDetail(inout vec4 swell, vec2 p, float pixel2, int history, int first, int end,
                    vec2 drift, float shelter, float strength)
{
    vec4 group = oceanBandGroup(p + drift*swell.x, pixel2, history, first, end);
    float exposure = clamp(0.52 + 1.25*swell.x, 0.0, 1.0);
    float envelope = strength * (1.0 - shelter*(1.0-exposure));
    float envelopeSlope = exposure > 0.0 && exposure < 1.0 ? 1.25*shelter*strength : 0.0;
    float chain = envelope * dot(drift,group.yz) + envelopeSlope * group.x;
    swell.yz = swell.yz * (1.0 + chain) + envelope * group.yz;
    swell.x += envelope * group.x;
    swell.w += group.w;
}

// Each shorter group rides the longer waves, changing the ripple spacing
// across a face. The regular swell needs just its single spectral sum.
vec3 oceanSurface(vec2 position, float footprint, float horizonFade, int history)
{
    vec4 shape = frame.spectrum[history].shape;
    if (shape.x <= 0.0) return vec3(0.0);
    vec4 bend = frame.spectrum[history].bend;
    vec4 warp = frame.spectrum[history].warp;
    float bendPhase = dot(bend.xy, position) + bend.z;
    vec2 p = position + warp.xy * sin(bendPhase);
    float pixel2 = footprint * footprint / (6.28318530718 * 6.28318530718);
    vec4 swell;
    if (shape.w == 0.0) {
        swell = oceanBandGroup(p, pixel2, history, 0, int(bend.w));
    } else {
        vec4 groups = frame.spectrum[history].groups;
        vec2 side = vec2(-warp.w, warp.z);
        float drift = groups.z * shape.w;
        swell = oceanBandGroup(p, pixel2, history, 0, int(groups.x));
        // Group limits correspond to the longest reference wavelength in each band.
        if (footprint < groups.z * (0.65 * 6.32/18.0))
            addOceanDetail(swell, p, pixel2, history, int(groups.x), int(groups.y),
                           drift*(0.16*side + 0.075*warp.zw), 0.32*shape.w, 1.0);
        if (footprint < groups.z * (0.65 * 0.81/18.0))
            addOceanDetail(swell, p, pixel2, history, int(groups.y), int(bend.w),
                           drift*(-0.095*side + 0.13*warp.zw), 0.70*shape.w, 1.0 - 0.70*shape.w);
    }
    vec2 gradient = swell.yz + bend.xy * (cos(bendPhase) * dot(warp.xy, swell.yz));
    // The monotone boost restores group height while fixing both endpoints
    // of the authored range. Opposing waves cancel before crest sharpening.
    float boost = 0.48 * shape.w;
    gradient *= 1.0 + boost * (1.0 - 3.0*swell.x*swell.x);
    float height = swell.x * (1.0 + boost * (1.0 - swell.x*swell.x));
    float scale = shape.x * horizonFade;
    return vec3((height + shape.y * (height*height - swell.w)) * scale,
                gradient * ((1.0 + 2.0*shape.y*height) * scale));
}

// Analytic slopes of a smooth random height field. Rotated, stretched cells
// make short ripples with different lengths that travel with the surface wind.
vec2 oceanRippleSlope(vec2 p)
{
    vec2 cell = floor(p), f = fract(p);
    vec4 xs = cell.x + vec4(0, 1, 0, 1);
    vec4 ys = cell.y + vec4(0, 0, 1, 1);
    // Four integer lattice hashes in parallel; adjacent cells share corners.
    uvec4 h = uvec4(ivec4(xs)) * 0x9E3779B1u + uvec4(ivec4(ys)) * 0x85EBCA77u;
    h ^= h >> 16u;
    h *= 0x7FEB352Du;
    h ^= h >> 15u;
    vec4 v = vec4(h >> 8u) * (1.0 / 16777216.0);
    vec2 t = f*f*f*(f*(6.0*f-15.0)+10.0);
    vec2 dt = 30.0*f*f*(f-1.0)*(f-1.0);
    return dt * vec2(mix(v.y-v.x, v.w-v.z, t.y), mix(v.z-v.x, v.w-v.y, t.x));
}

vec2 oceanShadingSlope(vec2 slope, vec2 position, float footprint)
{
    vec4 shape = frame.spectrum[0].shape;
    float size = clamp(frame.oceanParameters.w * 0.37, 0.18, 1.35);
    float detail = shape.w * (1.0 - smoothstep(0.24, 0.75, footprint / size));
    if (detail <= 0.0 || shape.x == 0.0) return slope;
    vec2 wind = frame.spectrum[0].warp.zw, side = vec2(-wind.y, wind.x);
    vec2 p = vec2(dot(position, wind), dot(position, side)) / size;
    float clock = frame.oceanPhase.x / sqrt(frame.oceanParameters.w);
    mat2 a = mat2(1.31, -0.21, 0.46, 0.53);
    mat2 b = mat2(1.68, 0.59, -1.36, 0.81);
    vec2 g = transpose(a) * oceanRippleSlope(a*p - vec2(0.79, 0.17)*clock);
    g += 0.47 * transpose(b) * oceanRippleSlope(b*p - vec2(1.23,-0.33)*clock + vec2(17.1,-8.2));
    float steepness = frame.oceanParameters.z / (18.0 * frame.oceanParameters.w);
    return slope + (wind*g.x + side*g.y) * (detail * min(0.072, 0.51 * steepness));
}
