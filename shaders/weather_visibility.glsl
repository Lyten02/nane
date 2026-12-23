// Scalar implementation shared by CPU visibility, GPU visibility and fog resolve.
#include "snow_distance.glsl"

float snowTransmissionBound(float extinction, float distanceToEye, float slope, float shelterWidth) {
    float vertical = 1.0f - 0.23f * weatherRamp(0.15f, 0.8f, slope);
    float sheltered = max(0.0f, shelterWidth) / sqrt(max(1.e-8f, 1.0f - slope * slope));
    float exposed = max(0.0f, min(distanceToEye, 180.0f) - sheltered);
    return 1.0f - vertical * (1.0f - exp(-exposed * extinction));
}

// Clip the last fraction of a percent of contrast smoothly. Both a hidden
// surface and the sky behind it resolve to the same medium before rejection.
float weatherSurfaceWeight(float distanceToEye, float transmission) {
    return 1.0f - weatherRamp(150.0f, 180.0f, distanceToEye) *
                  (1.0f - weatherRamp(0.0055f, 0.012f, transmission));
}

// A negative result means the entire box is behind the opaque region.
// The shortest distance and highest possible ray slope need not occur on
// the same ray. Combining them underestimates extinction everywhere.
float weatherLodScale(float nearest, float top, float flatSquared, float cameraY,
                      float density, float base, float falloff, float start,
                      float maxRange, float minTransmission, float snow, float shelterWidth) {
    if (nearest <= 80.0f || (density <= 0.0f && snow <= 0.0f)) return 1.0f;
    if (shelterWidth >= 0.0f && distantSnowHidden(nearest, top, flatSquared, snow)) return -1.0f;
    float slope = top / sqrt(max(0.000001f, flatSquared + top * top));
    float end = min(nearest, maxRange);
    float transmission = snowTransmissionBound(snow, nearest, slope, shelterWidth);
    if (density > 0.0f && end > start) {
        float mean = fogMeanDensity(cameraY + slope * start, cameraY + slope * end, base, falloff);
        transmission *= max(minTransmission, exp(-density * (end - start) * mean));
    }
    // Return to the draw list before the resolve can reveal any surface.
    if (shelterWidth >= 0.0f && nearest > 181.0f && transmission < 0.0045f) return -1.0f;
    return 1.0f + 2.0f * weatherRamp(80.0f, 200.0f, nearest) *
                         (1.0f - weatherRamp(0.02f, 0.25f, transmission));
}
