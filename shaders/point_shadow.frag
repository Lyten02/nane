#version 450
layout(location=0) in vec2 uv;
layout(set=1,binding=0) uniform sampler2D baseColor;
layout(push_constant) uniform Coverage { layout(offset=12) uint flags; } pc;
void main() {
    if ((pc.flags & 1u) != 0u && texture(baseColor,uv).a < float(pc.flags >> 16u) / 65535.0) discard;
}
