#define NANE_PLUGIN_IMPLEMENTATION
#include "jolt_simulation.hpp"

namespace {
using World = nane::JoltSimulation;
using Hair = nane::JoltCardHair;
using V = NaneVector3;
glm::vec3 vec(V v) noexcept { return {v.x, v.y, v.z}; }
V pack(glm::vec3 v) noexcept { return {v.x, v.y, v.z}; }

// The C boundary transfers an opaque handle to an SDK unique_ptr.
// All allocation and destruction stays inside this DLL.
template<class T> void destroy(void* p) noexcept {
    std::unique_ptr<T> owned(static_cast<T*>(p));
}

const NanePhysicsV1 physics{
    []() noexcept -> void* {
        try { return std::make_unique<World>().release(); } catch (...) { return nullptr; }
    }, destroy<World>,
    [](void* w, V p, V half) noexcept {
        try { return static_cast<World*>(w)->add_static_box(vec(p), vec(half)); } catch (...) { return World::invalid; }
    },
    [](void* w, V p, float radius, V velocity) noexcept {
        try { return static_cast<World*>(w)->add_ball(vec(p), radius, vec(velocity)); } catch (...) { return World::invalid; }
    },
    [](void* w, uint32_t id, V p, V v) noexcept -> int {
        try { return static_cast<World*>(w)->launch(id, vec(p), vec(v)); } catch (...) { return 0; }
    },
    [](void* w, float dt) noexcept -> int {
        try { return static_cast<World*>(w)->advance(dt); } catch (...) { return 0; }
    },
    [](const void* w, uint32_t id, V* out) noexcept -> int {
        glm::vec3 p{};
        if (!out || !static_cast<const World*>(w)->position(id, p)) return 0;
        *out = pack(p);
        return 1;
    },
    [](void* w, V p, uint32_t x, uint32_t y, float pitch) noexcept {
        try { return static_cast<World*>(w)->add_curtain(vec(p), x, y, pitch); } catch (...) { return World::invalid; }
    },
    [](const void* w, uint32_t id, V* points, uint32_t count) noexcept -> int {
        return points && count <= 4096 && static_cast<const World*>(w)->cloth_vertices(id, {points, count});
    }
};
const NaneHairV1 hair{
    [](const NaneGuide* g) noexcept -> void* {
        if (!g) return nullptr;
        try {
            std::array<nane::HairGuide, 3> guides{};
            for (unsigned i = 0; i < guides.size(); ++i) guides[i] = {vec(g[i].root), vec(g[i].tip)};
            return std::make_unique<Hair>(guides).release();
        } catch (...) { return nullptr; }
    }, destroy<Hair>,
    [](void* h) noexcept { static_cast<Hair*>(h)->reset(); },
    [](void* h, V head, const float* q, float dt, V* out) noexcept -> int {
        if (!q || !out) return 0;
        try {
            const auto offsets = static_cast<Hair*>(h)->update(vec(head), {q[3],q[0],q[1],q[2]}, dt);
            for (unsigned i = 0; i < offsets.size(); ++i) out[i] = pack(offsets[i]);
            return 1;
        } catch (...) { return 0; }
    }
};
const NaneService services[]{
    {NANE_PHYSICS_SERVICE, 1, sizeof(physics), &physics},
    {NANE_HAIR_SERVICE, 1, sizeof(hair), &hair}
};
}
extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "jolt", PLUGIN_VERSION, 2, services};
    return &plugin;
}
