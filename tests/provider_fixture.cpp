#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_physics.h"
#include <memory>
#include <cmath>

namespace {
using V = NaneVector3;
struct Point { V p{}, v{}; };
int launch(void* w, uint32_t id, V p, V v) noexcept {
    if (id != 0) return 0;
    *static_cast<Point*>(w) = {p, v};
    return 1;
}
// Free-flight reference implementation. No collision or cloth support.
const NanePhysicsV1 physics{
    []() noexcept -> void* {
        try { return std::make_unique<Point>().release(); } catch (...) { return nullptr; }
    },
    [](void* w) noexcept { std::unique_ptr<Point> owned(static_cast<Point*>(w)); },
    [](void*, V, V) noexcept { return UINT32_MAX; },
    [](void* w, V p, float, V v) noexcept -> uint32_t { launch(w, 0, p, v); return 0; },
    launch,
    [](void* w, float dt) noexcept -> int {
        if (!std::isfinite(dt) || dt < 0) return 0;
        auto& b = *static_cast<Point*>(w);
        b.p.x += b.v.x * dt;
        b.p.y += b.v.y * dt;
        b.p.z += b.v.z * dt;
        return 1;
    },
    [](const void* w, uint32_t id, V* out) noexcept -> int {
        if (!out || id) return 0;
        *out = static_cast<const Point*>(w)->p;
        return 1;
    },
    nullptr, nullptr
};
}
extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService table{NANE_PHYSICS_SERVICE, 1, sizeof(physics), &physics};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "probe", "1.0.0", 1, &table};
    return &plugin;
}
