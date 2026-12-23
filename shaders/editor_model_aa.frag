#version 460
#ifdef NANE_STATIC_BATCH
#extension GL_EXT_nonuniform_qualifier : require
#endif
#extension GL_GOOGLE_include_directive : require

#ifndef NANE_SSS_TEMPORAL
#define NANE_SSS_TEMPORAL 1
#endif
#include "editor_model_fragment.glsl"
