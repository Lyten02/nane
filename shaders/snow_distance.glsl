// Shared between the fullscreen snow veil and both visibility backends.
float weatherRamp(float lo, float hi, float value) {
    float t = min(1.0f, max(0.0f, (value - lo) / (hi - lo)));
    return t * t * (3.0f - 2.0f * t);
}

float snowMinimumExtinction(float snowfall, float blizzard) {
    return snowfall * (0.0018f + 0.023f * blizzard);
}

// The first 180 m use the local wind, streaks, noise and shelter intersections.
// Beyond that volume a smooth regional layer closes the remaining contrast.
// Light snowfall and rays looking above the storm keep the original sky.
float distantSnowOpacity(float range, float slope, float extinction) {
    float depth = max(0.0f, range - 180.0f) * extinction;
    return weatherRamp(0.004f, 0.009f, extinction) *
           (1.0f - weatherRamp(0.60f, 0.82f, slope)) * weatherRamp(3.0f, 5.4f, depth);
}

// Stay inside the fully opaque part of all three ramps. For a fixed viewing
// direction every point behind the rejected box resolves to the same color.
bool snowCanHideDistance(float extinction) {
    return extinction >= 0.0091f;
}

bool distantSnowHidden(float nearest, float top, float flatSquared, float extinction) {
    return snowCanHideDistance(extinction) && (nearest - 180.0f) * extinction >= 6.0f &&
           top * top <= 0.34f * (top * top + flatSquared);
}
