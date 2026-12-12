#pragma once
#include "nane_services.h"
#define NANE_PHYSICS_SERVICE "nane.physics"
#define NANE_HAIR_SERVICE "nane.hair"
typedef struct NaneVector3 { float x, y, z; } NaneVector3;
typedef struct NaneGuide { NaneVector3 root, tip; } NaneGuide;

// UINT32_MAX denotes an invalid body. Only the creating DLL may release a handle.
typedef struct NanePhysicsV1 {
    void* (*create)(void);
    void (*destroy)(void*);
    uint32_t (*add_static_box)(void*, NaneVector3 center, NaneVector3 half_extent);
    uint32_t (*add_ball)(void*, NaneVector3 center, float radius, NaneVector3 velocity);
    int (*launch)(void*, uint32_t body, NaneVector3 position, NaneVector3 velocity);
    int (*advance)(void*, float seconds);
    int (*position)(const void*, uint32_t body, NaneVector3* result);
    // Optional pair. Rows extend down from top_left. Pin the top row.
    uint32_t (*add_curtain)(void*, NaneVector3 top_left, uint32_t columns, uint32_t rows, float spacing);
    int (*cloth_vertices)(const void*, uint32_t body, NaneVector3* xyz, uint32_t count);
} NanePhysicsV1;

typedef struct NaneHairV1 {
    void* (*create)(const NaneGuide guides[3]);
    void (*destroy)(void*);
    void (*reset)(void*);
    int (*update)(void*, NaneVector3 head, const float rotation_xyzw[4], float seconds, NaneVector3 offsets[3]);
} NaneHairV1;
