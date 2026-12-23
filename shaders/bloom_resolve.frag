#version 450
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 5) uniform sampler2D highlights;
layout(push_constant) uniform Bloom { vec2 extent; float fixedExposure; float gain; } bloom;

void main() {
    vec2 size=ceil(bloom.extent/4.0);
    vec2 p=clamp(gl_FragCoord.xy/4.0,vec2(0.5),size-0.5);
    // A one-pixel axis may not have room for a second rectangle.
    if (bloom.extent.x>1 && bloom.extent.y>1) p.x+=size.x;
    vec3 glow=textureLod(highlights,p/vec2(textureSize(highlights,0)),0).rgb;
    outColor=vec4(glow*bloom.gain,0);
}
