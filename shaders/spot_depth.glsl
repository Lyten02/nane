#ifndef NANE_SPOT_DEPTH_GLSL
#define NANE_SPOT_DEPTH_GLSL

// One reverse-Z representation for raster depth, ray queries and PCF.
// Distance is measured down the lamp axis. Zero denotes an empty texel.
const float spotNear = 0.04;
float spotDistance(float z) { return spotNear / max(z, 1e-10); }

#endif
