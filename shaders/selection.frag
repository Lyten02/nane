#version 450
#extension GL_GOOGLE_include_directive : require
#include "selection_fragment.glsl"
void main() {
    selected = selectionTag;
}
