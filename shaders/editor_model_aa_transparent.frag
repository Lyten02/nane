#version 460
#extension GL_GOOGLE_include_directive : require

#define NANE_TRANSPARENT_PASS 1
#ifndef NANE_SSS_TEMPORAL
#define NANE_SSS_TEMPORAL 1
#endif
#include "editor_model_fragment.glsl"
