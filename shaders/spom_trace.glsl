#ifndef NANE_SPOM_TRACE_GLSL
#define NANE_SPOM_TRACE_GLSL
layout(set = 1, binding = 3) uniform sampler2D heightMap;
layout(location = 16) in vec4 inLayer;

struct SpomHit {
    vec2 uv;
    vec3 world;
    vec2 pixelOffset;
    float depth;
    bool visible;
#ifdef NANE_SPOM_RESOLVE
    vec2 uvPerDepth;
#endif
};

float surfaceDepthFast(vec2 uv, float mip, float side, bool hasBorderFade,
                       vec2 uvMin, vec2 uvMax, vec2 invUvSize, float topAnchor)
{
    float height = textureLod(heightMap, uv, mip).r;
    if (hasBorderFade) {
        vec2 border = min(uv - uvMin, uvMax - uv) * invUvSize;
        height = mix(topAnchor, height, smoothstep(0.0, pushConstants.filtering.z, min(border.x, border.y)));
    }
    return side > 0.0 ? 1.0 - height : height;
}

float surfaceDepth(vec2 uv, float mip, float side)
{
    const vec2 uvMin = pushConstants.uvBounds.xy;
    const vec2 uvMax = pushConstants.uvBounds.zw;
    const vec2 invUvSize = 1.0 / max(uvMax - uvMin, vec2(1e-6));
    return surfaceDepthFast(uv, mip, side, pushConstants.filtering.z > 0.0,
                            uvMin, uvMax, invUvSize, pushConstants.relief.y);
}

// Coverage belongs to the displaced surface. Use the same explicit footprint
// for all candidates, including in non-uniform loops and at chart boundaries.
bool spomCovered(bool masked, vec2 uv, vec2 dx, vec2 dy)
{
    if (!masked) return true;
    float alpha = textureGrad(materialBaseColorTexture, uv, dx, dy).a * inBaseColor.a;
    return materialKeepsAlpha(pushConstants.padding, alpha);
}

SpomHit traceSpom(vec3 shell, vec3 normal, vec2 uv, vec3 toEye, vec2 dx, vec2 dy
#ifdef NANE_SPOM_RESOLVE
                  , float resolvedDepth
#endif
                  )
{
    SpomHit hit;
    hit.uv = uv;
    hit.world = shell;
    hit.pixelOffset = vec2(0);
    hit.depth = 0.0;
    hit.visible = true;
#ifdef NANE_SPOM_RESOLVE
    hit.uvPerDepth = vec2(0);
    // The visibility pass has already chosen the first covered intersection.
    const bool masked = false;
#else
    bool masked = materialUsesAlpha(pushConstants.padding, shell, frame.cameraPosition.xyz,
                                    frame.foliageAlphaDistanceSquared);
#endif
    vec3 px = dFdx(shell), py = dFdy(shell);
    vec3 nx = dFdx(normal), ny = dFdy(normal);
    vec3 area = cross(px, py);
    float area2 = dot(area, area);
    if (area2 < 1e-24 || dot(inLayer.xyz, inLayer.xyz) < 1e-16) {
        hit.visible = spomCovered(masked, uv, dx, dy);
        return hit;
    }
    // Solve the view ray in the actual surface parameterization. The Jacobian
    // preserves mirrored/tiled UVs and nonuniform instance scaling.
    vec3 face = area * inversesqrt(area2);
    if (dot(face, inLayer.xyz) < 0.0) face = -face;
    vec3 view = normalize(toEye);
    float thickness = dot(face, inLayer.xyz);
    float cosine = dot(face, view);
    // A top-anchored height field is entirely inside the authored surface.
    // Its perimeter must cover the same samples as the undisplaced mesh even
    // where a bevel has a separate normal or a separate UV island.
    bool inset = pushConstants.relief.y == 1.0 && inLayer.w > 0.0;
    if (cosine <= 0.0 || thickness < 1e-8) {
        hit.visible = inset && spomCovered(masked, uv, dx, dy);
        return hit;
    }
    vec3 ray = -view * (thickness / max(cosine, 1e-5));
    vec3 travel = ray + inLayer.xyz;
    vec2 pixels = vec2(dot(cross(travel, py), area), dot(cross(px, travel), area)) / area2;
    vec2 uvTravel = dx * pixels.x + dy * pixels.y;
#ifdef NANE_SPOM_RESOLVE
    // Reconstruct the hit in the original UV parameterization. Only this
    // fragment's projected ray is needed. No height texture reads here.
    hit.uvPerDepth = uvTravel;
    hit.depth = resolvedDepth;
    hit.uv += uvTravel * hit.depth;
    hit.world += ray * hit.depth;
    hit.pixelOffset = pixels * hit.depth;
    return hit;
#else
    vec2 span = pushConstants.uvBounds.zw - pushConstants.uvBounds.xy;
    // Stop at the edge of the entire UV domain. Texture repeats inside it are continuous.
    vec2 extent = max(max(pushConstants.uvBounds.zw - uv, uv - pushConstants.uvBounds.xy), vec2(1e-5));
    vec2 edge = mix(uv - pushConstants.uvBounds.xy, pushConstants.uvBounds.zw - uv, greaterThan(uvTravel, vec2(0)));
    vec2 exitDepth = (max(edge, vec2(0)) + extent * 1e-6) / max(abs(uvTravel), vec2(1e-12));
    exitDepth = mix(exitDepth, vec2(1e10), lessThanEqual(span, vec2(1e-7)));
    // Convex interpolated normals bend the local shell away from a grazing ray.
    // A ray that clears this horizon sees the background.
    float curvature = max(0.0, 0.5 * inLayer.w * dot(nx * pixels.x + ny * pixels.y, travel) / thickness);
    float bottomOrHorizon = curvature > 0.25 ? 0.5 / curvature
        : 2.0 / (1.0 + sqrt(max(0.0, 1.0 - 4.0 * curvature)));
    float boundary = min(exitDepth.x, exitDepth.y);
    // At grazing incidence the first hit may leave its own UV chart. Reduce
    // the relief continuously as the ray approaches this limit. Store the
    // effective depth so visibility reuse, reprojection and shadows agree.
    float support = inset ? min(1.0, boundary) * smoothstep(0.015, 0.23, cosine) : 1.0;
    if (support <= 1e-6) {
        hit.visible = spomCovered(masked, uv, dx, dy);
        return hit;
    }
    if (inset) curvature = 0.0;
    float end = inset ? support : min(bottomOrHorizon, boundary);
    vec2 texels = vec2(textureSize(heightMap, 0));
    float footprint = max(1.0, max(length(dx * texels), length(dy * texels)));
    float pathTexels = length(uvTravel * texels) * end;
    // Filter frequencies that even the maximum march budget cannot resolve.
    // An oblique pixel can be long across the ray and very narrow along it.
    // March against the footprint projected onto the ray, so that a steep
    // mortar lip is not skipped merely because the other axis is minified.
    vec2 direction = uvTravel * texels * end / max(pathTexels, 1e-6);
    float alongRay = max(1.0, max(abs(dot(dx * texels, direction)),
                                  abs(dot(dy * texels, direction))));
    float width = max(0.67 * footprint, alongRay);
    float mip = log2(max(width, pathTexels / pushConstants.relief.z));
    int steps = int(clamp(ceil(pathTexels / width), 1.0, pushConstants.relief.z));
    // The projected sweep fits inside a filtered sample. Keep silhouette and
    // curved rays on the full path when they might leave the height field.
#ifdef NANE_SPOM_SHADOW
    const float subpixel = 0.5;
#else
    const float subpixel = 0.25;
#endif
    const bool hasBorderFade = pushConstants.filtering.z > 0.0;
    const vec2 uvMin = pushConstants.uvBounds.xy;
    const vec2 uvMax = pushConstants.uvBounds.zw;
    const vec2 invUvSize = 1.0 / max(uvMax - uvMin, vec2(1e-6));
    const float topAnchor = pushConstants.relief.y;
    if (steps == 1 && dot(pixels, pixels) < subpixel * subpixel &&
        end >= 1.0 && curvature < 1e-4) {
        hit.depth = surfaceDepthFast(uv + uvTravel * 0.5, mip, inLayer.w,
                                     hasBorderFade, uvMin, uvMax, invUvSize, topAnchor);
        hit.uv += uvTravel * hit.depth;
        hit.world += ray * hit.depth;
        hit.pixelOffset = pixels * hit.depth;
        hit.visible = spomCovered(masked, hit.uv, dx, dy);
        return hit;
    }
    float previous = 0.0;
    float previousGap = -support * surfaceDepthFast(uv, mip, inLayer.w,
                                                    hasBorderFade, uvMin, uvMax, invUvSize, topAnchor);
    bool throughHole = previousGap >= 0.0;
    if (throughHole && spomCovered(masked, uv, dx, dy)) return hit;
    const float depthStep = end / float(steps);
    for (int i = 1; i <= steps; ++i) {
        // A zero-height texel at the bottom of a joint needs the exact endpoint.
        // Repeatedly adding a rounded step can undershoot it and miss the hit.
        float depth = i == steps ? end : float(i) * depthStep;
        float gap = depth * (1.0 - curvature * depth) - support * surfaceDepthFast(
            uv + uvTravel * depth, mip, inLayer.w, hasBorderFade, uvMin, uvMax, invUvSize, topAnchor);
        if (gap >= 0.0 && previousGap < 0.0) {
            // Refine an entry only. A rejected crossing may reveal a second
            // ridge, but texels inside the first ridge are not new surfaces.
            float entryGap = gap;
            float lo = previous, hi = depth;
            for (int j = 0; j < 3 && steps > 1; ++j) {
                float mid = (lo + hi) * 0.5;
                float g = mid * (1.0 - curvature * mid) - support * surfaceDepthFast(
                    uv + uvTravel * mid, mip, inLayer.w, hasBorderFade, uvMin, uvMax, invUvSize, topAnchor);
                if (g >= 0.0) { hi = mid; entryGap = g; } else { lo = mid; previousGap = g; }
            }
            float candidate = mix(lo, hi, clamp(-previousGap / max(entryGap - previousGap, 1e-8), 0.0, 1.0));
            vec2 sampleUv = uv + uvTravel * candidate;
            if (spomCovered(masked, sampleUv, dx, dy)) {
                hit.depth = candidate;
                hit.uv = sampleUv;
                hit.world += ray * hit.depth;
                hit.pixelOffset = pixels * hit.depth;
                return hit;
            }
            throughHole = true;
        }
        previous = depth;
        previousGap = gap;
    }
    hit.visible = inset && !throughHole && spomCovered(masked, uv, dx, dy);
    return hit;
#endif
}

float spomDeviceDepth(mat4 projection, vec3 world)
{
    precise vec4 clip = projection * vec4(world, 1);
    return clamp(clip.z / clip.w, 0.0, 1.0);
}
#endif
