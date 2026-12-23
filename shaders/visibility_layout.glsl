#ifndef NANE_VISIBILITY_LAYOUT_GLSL
#define NANE_VISIBILITY_LAYOUT_GLSL
// Matches model_lod_limits.hpp and the std430 storage layout in gpu_visibility.hpp.
const uint kModelLods = 6u;
const uint kVisibilityCounters = 7u + kModelLods;
// Matches VisibilitySource. Policy bits do not participate in draw batching.
struct Source { vec3 center; uint groupLod; vec4 extent; };
uint sourceGroup(Source s) { return s.groupLod & 0x7ffffu; }
float sourceDetail(Source s) { return float((s.groupLod >> 19u) & 1023u) * (1.0 / 128.0); }
uint sourceLastLod(Source s) { return s.groupLod >> 29u; }
struct Group {
    uvec4 range;
    uint counts[kModelLods];
    uint firsts[kModelLods];
    float errors[kModelLods];
#ifdef NANE_CAMERA_WEATHER
    uvec2 weatherCells; // 8x8 occupied XZ cells, zero disables weather rejection.
#endif
    vec4 lodSphere, impostorSphere;
};
#endif
