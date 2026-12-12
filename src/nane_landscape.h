#pragma once
#include "nane_services.h"

// Pure callbacks. The editor may call these on its import worker and joins it
// before unloading providers. Normalized positions and elevations are in [0,1].
typedef struct NaneLandscapeV1 {
    float (*height)(float u, float v, uint32_t seed);
    void (*overview)(float height, float normal_y, float x_m, float z_m, float relief_m, float rgb[3]);
    float (*grain)(uint32_t x, uint32_t z);
} NaneLandscapeV1;
