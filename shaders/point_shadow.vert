#version 450
layout(location=0) in vec3 inPosition;
layout(location=2) in vec2 inUv;
layout(location=0) out vec2 uv;
layout(push_constant) uniform Projection { layout(offset=16) mat4 mvp; } pc;
void main() {
    gl_Position = pc.mvp * vec4(inPosition,1);
    uv = vec2(inUv.x, 1.0 - inUv.y);
}
