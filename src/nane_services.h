#pragma once
#include <stdint.h>

typedef struct NaneService {
    const char* name;
    uint32_t version;
    uint32_t bytes;
    const void* table;
} NaneService;

// Borrowed on the host thread until stop. Declare a manifest dependency
// for any other plugin whose tables you retain.
typedef struct NaneServices {
    const void* context;
    const void* (*find)(const void*, const char* name, uint32_t version, uint32_t min_bytes);
    // Enumerate in dependency order, null after the last published table.
    const NaneService* (*at)(const void*, uint32_t index);
} NaneServices;

typedef struct NanePluginHostV2 {
    uint32_t bytes;
    const char* engine_version;
    int editor;
    void (*log)(const char*);
    NaneServices services;
} NanePluginHostV2;

// Static tables become visible together after successful start. Callbacks must not throw.
typedef struct NanePluginV2 {
    uint32_t bytes;
    const char* id;
    const char* version;
    uint32_t service_count;
    const NaneService* services;
    int (*start)(const NanePluginHostV2*);
    void (*before_update)(float seconds);
    void (*after_render)(int editor_preview, int submitted);
    void (*stop)(void);
} NanePluginV2;

#ifdef __cplusplus
template<class T>
const T* nane_service(NaneServices s, const char* name, uint32_t version = 1) noexcept {
    return s.find ? static_cast<const T*>(s.find(s.context, name, version, sizeof(T))) : nullptr;
}
extern "C" {
#endif
#if defined(_WIN32) && defined(NANE_PLUGIN_IMPLEMENTATION)
__declspec(dllexport)
#endif
const NanePluginV2* nane_plugin_v2(void);
#ifdef __cplusplus
}
#endif
