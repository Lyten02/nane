// Blend in a bounded radiance domain and return a scene-linear result.
// A shared RGB weight preserves hue. The ratio form avoids an inverse
// tone-map singularity for very bright FP16 highlights.
vec3 smaaHdrMix(vec3 a, vec3 b, float fraction)
{
    if (postProcess.displayMappingEnabled == 0u) return mix(a, b, fraction);
    float exposure = postProcess.exposureMode == 1u ? exposureState.exposure : postProcess.fixedExposure;
    if (!(exposure > 0.0) || isinf(exposure)) exposure = 1.0;
    float wa = (1.0 - fraction) / (1.0 + exposure * max(0.0, max(a.x, max(a.y, a.z))));
    float wb = fraction / (1.0 + exposure * max(0.0, max(b.x, max(b.y, b.z))));
    return mix(a, b, wb / (wa + wb));
}
