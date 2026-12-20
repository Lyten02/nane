// Only the far-plane sky pass runs this shader. Authored objects retain their
// depth, lighting, picking IDs and shadows. The ruler is anchored to world Y=0.
layout(push_constant) uniform StudioBackdrop {
    layout(offset = 8) float contactRadius;
    float majorMetres;
} studio;

float rulerLine(vec2 uv, vec2 footprint, float width) {
    vec2 distancePx = abs(fract(uv + .5) - .5) / footprint;
    vec2 coverage = (1. - smoothstep(vec2(.04), vec2(width), distancePx))
                  * (1. - smoothstep(vec2(.12), vec2(.48), footprint));
    return max(coverage.x, coverage.y);
}

vec3 studioBackground(vec3 eye, vec3 ray, out vec3 position, out float planeWeight) {
    float side = eye.y < 0. ? -1. : 1.;
    float incidence = -ray.y * side;
    float distance = abs(eye.y) / max(.0001, incidence);
    position = eye + ray * distance;
    float base = mix(.047, .116, 1. - smoothstep(.0, .33, ray.y * side));
    float stepM = max(.01, abs(studio.majorMetres));
    vec2 uv = position.xz / stepM;
    vec2 pixel = max(fwidth(uv), vec2(.000001));
    float minor = rulerLine(uv * 10., pixel * 10., .92);
    float major = rulerLine(uv, pixel, 1.06);
    float axes = 1. - smoothstep(.1, 1.35, min(abs(uv.x) / pixel.x, abs(uv.y) / pixel.y));
    float lines = max(max(.028 * minor, .060 * major), .098 * axes);
    planeWeight = smoothstep(.012, .34, incidence) * smoothstep(0., .015, abs(eye.y) / stepM);
    float plane = .17 + (studio.majorMetres > 0. ? lines : 0.);
    if (studio.contactRadius > 0.) {
        vec2 q = position.xz / studio.contactRadius;
        plane -= .095 / pow(1. + dot(q, q), 2.);
    }
    return vec3(1., 1.015, 1.04) * mix(base, plane, planeWeight);
}
