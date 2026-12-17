#version 450

layout(location=0) in vec2 uv;
layout(location=0) out vec4 color;
layout(set=0, binding=8) uniform usampler2D mask;
// FSR uses only the top left render-sized region of the display-sized mask.
layout(push_constant) uniform Selection { vec2 extent; vec2 jitter; } frame;

uint tag(ivec2 p) {
    return texelFetch(mask, clamp(p, ivec2(0), ivec2(frame.extent) - 1), 0).r;
}

void main() {
    ivec2 p = ivec2(floor(uv * frame.extent + frame.jitter));
    uint center = tag(p);
    const ivec2 axes[4] = ivec2[4](ivec2(1,0), ivec2(0,1), ivec2(-1,0), ivec2(0,-1));
    // The active node sets the high bit. Distinct IDs retain a seam where
    // two selected objects touch. Submeshes of a single node share an ID.
    uint nearTag = center;
    float rim = 0.0;
    float halo = 0.0;
    for (int i = 0; i < 4; ++i) {
        ivec2 d = axes[i], diagonal = d + axes[(i+1)%4];
        uint a = tag(p + d);
        uint b = tag(p + 2*d);
        uint c = tag(p + diagonal);
        nearTag = max(nearTag, max(a, c));
        rim += float(a != center) + 0.5 * float(c != center);
        halo += float(b != center);
    }
    if (nearTag == 0u && halo == 0.0) discard;
    bool activeNode = (nearTag & 0x80000000u) != 0u;
    // Display-linear Nane mint and a cooler secondary accent. Keep the
    // silhouette readable against both sunlit skies and shadowed materials.
    vec3 accent = activeNode ? vec3(0.16, 0.81, 0.54) : vec3(0.035, 0.50, 1.0);
    float edge = smoothstep(0.0, 2.0, rim);
    if (center != 0u) {
        float fill = (activeNode ? 0.085 : 0.060) + 0.16 * min(halo, 1.0);
        color = vec4(mix(accent, vec3(0.84, 1.0, 0.96), edge * (activeNode ? 0.75 : 0.41)),
                     mix(fill, 0.99, edge));
    } else {
        color = vec4(mix(vec3(0.003, 0.026, 0.036), accent, edge),
                     mix(0.78 * min(halo, 1.0), 1.0, edge));
    }
}
