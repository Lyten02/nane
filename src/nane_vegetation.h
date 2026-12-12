#pragma once
#include "nane_services.h"

typedef struct NaneWind {
    float wave[4];     // XZ wave vector, angular frequency, enabled
    float response[4]; // displacement, sheen and XZ direction
} NaneWind;
typedef struct NaneVegetationV1 {
    float (*phase)(double elapsed, int frozen);
    NaneWind (*wind)(float heading, float wavelength, float speed, float bend, float sheen);
} NaneVegetationV1;

// Views are borrowed for one call. The host validates dimensions, bounds
// and storage once per layer, before enumerating its candidates.
typedef struct NaneMask { uint32_t width, height; const uint8_t* pixels; } NaneMask;
typedef struct NaneTerrain { uint32_t width, height; const int16_t* samples_cm; } NaneTerrain;
typedef struct NaneLayer {
    uint32_t seed;
    float width, depth, minimum_scale, maximum_scale;
    NaneMask mask;
    const NaneTerrain* heightfield;
    float tile_pitch, height_variation, yaw_range_degrees, maximum_lean_degrees;
} NaneLayer;
typedef struct NaneScatterV1 {
    int (*place)(const NaneLayer*, uint32_t candidate, uint32_t seed_offset,
                 float offset_x, float offset_z, float column_major[16]);
} NaneScatterV1;
