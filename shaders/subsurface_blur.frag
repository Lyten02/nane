#version 450

layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D subsurfaceDiffuse;
#ifdef NANE_SSS_VERTICAL
layout(early_fragment_tests) in;
#endif
layout(set = 0, binding = 2) uniform sampler2D sceneDepth;

layout(push_constant) uniform SubsurfacePushConstants
{
    vec4 depthParameters; // near, far, projection scale in pixels, rejection factor.
    uvec2 renderExtent;
    uvec2 padding;
} pushConstants;

const int maximumKernelRadius = 24;

uint decodeProfile(float control)
{
    if (isnan(control) || isinf(control) || control < 256.0) return 0u;
    return min(uint(round(control)) / 256u, 5u);
}

vec3 profileSigma(uint profile)
{
    if (profile == 1u) return vec3(0.02, 0.009, 0.004);
    if (profile == 2u) return vec3(0.06, 0.028, 0.012);
    if (profile == 3u) return vec3(0.15, 0.075, 0.032);
    if (profile == 4u) return vec3(0.035, 0.060, 0.014);
    if (profile == 5u) return vec3(0.0028, 0.0011, 0.00055);
    return vec3(0.0);
}

float linearViewDistance(float reverseDepth)
{
    const float nearPlane = pushConstants.depthParameters.x;
    const float farPlane = pushConstants.depthParameters.y;
    return nearPlane * farPlane /
        max(nearPlane + reverseDepth * (farPlane - nearPlane), 1.0e-6);
}

void main()
{
    const ivec2 extent = ivec2(pushConstants.renderExtent);
    const ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), extent - 1);
    const vec4 centerOriginal = texelFetch(subsurfaceDiffuse, pixel, 0);
    const uint profile = decodeProfile(centerOriginal.a);
    if (profile == 0u)
    {
#ifndef NANE_SSS_VERTICAL
        // Water may clear the profile but transmit a nonzero diffuse term.
        if (all(equal(centerOriginal.rgb, vec3(0)))) discard;
#endif
        outColor = centerOriginal;
        return;
    }
    const float centerDistance = linearViewDistance(texelFetch(sceneDepth, pixel, 0).r);
#ifdef NANE_SSS_VERTICAL
    const ivec2 axis = ivec2(0, 1);
#else
    const ivec2 axis = ivec2(1, 0);
#endif
    const float worldPerPixel = max(
        centerDistance / pushConstants.depthParameters.z, 1.0e-6);
    const vec3 sigma = profileSigma(profile);
    const float maximumSigma = max(sigma.x, max(sigma.y, sigma.z));
    const float depthThreshold = max(
        pushConstants.depthParameters.w * maximumSigma, 2.0 * worldPerPixel);

    const bool skin = profile == 5u;
    const float support = min((skin ? 2.6 : 3.0) * maximumSigma / worldPerPixel,
                              skin ? 7.5 : float(maximumKernelRadius));
    // Subpixel lobes have negligible weight at the first neighbour.
    if (support < 0.5) {
        outColor = centerOriginal;
        return;
    }
    // Interpolate fractional offsets only after rejecting foreign profiles
    // and depth discontinuities. Hardware bilinear filtering would mix IDs.
    const int pairs = 5;
    const float stride = max(1.0, support / float(pairs));
    const vec3 stepSigma = vec3(worldPerPixel) / sigma;
    vec3 weighted = centerOriginal.rgb;
    vec3 weightSum = vec3(1.0);
    for (int tap = 1; tap <= pairs; ++tap)
    {
        const float position = float(tap) * stride;
        if (position >= support + 1.0) break;
        const vec3 d = position * stepSigma;
        const vec3 kernel = exp(-0.5 * d * d) * clamp(support + 1.0 - position, 0.0, 1.0);
        const float fraction = fract(position);
        for (int neighbour = 0; neighbour < (fraction > 0.0 ? 2 : 1); ++neighbour)
        {
            const int offset = int(position) + neighbour;
            const vec3 weight = kernel * (neighbour == 0 ? 1.0 - fraction : fraction);
            for (int side = -1; side <= 1; side += 2)
            {
                const ivec2 samplePixel = pixel + axis * (side * offset);
                if (any(lessThan(samplePixel, ivec2(0))) || any(greaterThanEqual(samplePixel, extent))) continue;
                const vec4 sampleValue = texelFetch(subsurfaceDiffuse, samplePixel, 0);
                if (decodeProfile(sampleValue.a) != profile) continue;
                const float distance = linearViewDistance(texelFetch(sceneDepth, samplePixel, 0).r);
                if (abs(distance - centerDistance) > depthThreshold) continue;
                weighted += sampleValue.rgb * weight;
                weightSum += weight;
            }
        }
    }
    const vec3 filtered = weighted / weightSum;
    outColor = vec4(min(filtered, vec3(65504.0)), centerOriginal.a);
}
