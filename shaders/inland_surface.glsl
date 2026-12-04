// v is signed longitudinal distance in half-lengths. The finite banks and
// centerline have matching tangents at the ends of adjacent equal reaches.
vec2 channelProfile(float v, WaterBody body) {
    if (body.acrossKind.w == 1.0) {
        float radius = sqrt(max(0.0, 1.0 - v*v));
        return vec2(0.14 * (1.0-v*v) * sin(3.9*v),
                    radius * (0.95 + 0.05 * cos(7.1*v + 0.8)));
    }
    return vec2(body.alongBend.w * (sin(3.141593*v) + 0.23*sin(6.283185*v)),
                0.91 + 0.09*cos(6.283185*v + 0.65));
}

// X is displacement, YZ are the analytic slopes in metres along the cross
// section and downstream. Gravity waves disperse in finite depth; a current
// advects their phase and generates short transverse standing ripples.
vec3 inlandSurface(WaterBody body, vec2 metres, float time, float edge, float footprint) {
    vec2 dir = body.optics.zw;
    vec2 second = vec2(0.87*dir.x - 0.49*dir.y, 0.49*dir.x + 0.87*dir.y);
    vec2 p = metres - vec2(0.0, body.originFlow.w * time);
    float k = 6.283185 / body.waves.y;
    float depth = max(0.03, body.colorDepth.a * edge);
    vec2 ks = k * vec2(1.0, 2.75);
    // A fixed reference depth keeps adjacent crests coherent as the clock advances.
    vec2 omega = sqrt(9.81 * ks * tanh(ks * max(body.colorDepth.a, 0.03)));
    vec2 phase = vec2(dot(p, dir), dot(p, second)) * ks - omega * (body.waves.z * time);
    // Bend each front across the channel so current does not form a row of straight bars.
    vec2 warpDir = k * vec2(0.64, 0.21);
    float crossPhase = dot(p,warpDir);
    vec2 warp = vec2(0.86,1.65) * sin(crossPhase);
    phase += warp;
    vec2 amp = body.waves.x * vec2(0.34, 0.16) * min(1.0, 0.72*depth / max(body.waves.x, 0.001));
    amp *= 1.0 - smoothstep(vec2(0.5), vec2(2.5), footprint*ks);
    vec2 slopes = amp * cos(phase) * ks;
    vec2 gradient = slopes.x*dir + slopes.y*second +
        dot(amp*cos(phase),vec2(0.86,1.65))*cos(crossPhase)*warpDir;
    return vec3(dot(amp, sin(phase)), gradient);
}
