#version 460

layout(location = 0) in vec2 inUv;
layout(set = 0, binding = 0) uniform sampler2DArray staticDepth;
layout(push_constant) uniform SpotDepthRestore { uint layer; };

void main() {
    gl_FragDepth = texelFetch(staticDepth, ivec3(ivec2(gl_FragCoord.xy), int(layer)), 0).r;
}
