#version 450
#extension GL_GOOGLE_include_directive : require
#include "model_instance_data.glsl"
layout(location=0) in vec3 inPosition;
layout(location=2) in vec2 inUv;
layout(location=0) out vec2 uv;
layout(push_constant) uniform Projection { layout(offset=16) mat4 mvp; } pc;
void main() {
    EditorInstanceData obj = instances[gl_InstanceIndex];
    vec4 p = vec4(inPosition,1);
    gl_Position = pc.mvp * vec4(dot(obj.modelRow0,p),dot(obj.modelRow1,p),dot(obj.modelRow2,p),1);
    uv = vec2(inUv.x, 1.0 - inUv.y);
}
