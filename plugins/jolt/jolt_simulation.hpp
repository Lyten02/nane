#pragma once
#include "nane_physics.h"

#include <glm/gtc/quaternion.hpp>
#include <glm/vec3.hpp>
#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace nane {

// Single-owner simulation, independent of the rendering backend. Body handles
// are local to this world and remain valid until the world is destroyed.
class JoltSimulation final {
public:
    using Body = std::uint32_t;
    static constexpr Body invalid = UINT32_MAX;
    JoltSimulation();
    ~JoltSimulation();
    JoltSimulation(const JoltSimulation&) = delete;
    JoltSimulation& operator=(const JoltSimulation&) = delete;
    Body add_static_box(glm::vec3 center, glm::vec3 half_extent);
    Body add_ball(glm::vec3 center, float radius, glm::vec3 velocity);
    // Rows extend down from top_left, columns extend along +X. Top row is pinned.
    Body add_curtain(glm::vec3 top_left, unsigned columns, unsigned rows, float spacing);
    bool launch(Body body, glm::vec3 position, glm::vec3 velocity);
    bool advance(float seconds);
    bool position(Body body, glm::vec3& result) const noexcept;
    bool cloth_vertices(Body body, std::span<NaneVector3> world_positions) const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Short card-based grooms: Jolt Hair simulates three guides in head space.
// The game applies their tip offsets through its existing skinning palette.
struct HairGuide { glm::vec3 root{}, tip{}; };
class JoltCardHair final {
public:
    explicit JoltCardHair(const std::array<HairGuide, 3>& guides);
    ~JoltCardHair();
    JoltCardHair(const JoltCardHair&) = delete;
    JoltCardHair& operator=(const JoltCardHair&) = delete;
    void reset() noexcept;
    std::array<glm::vec3, 3> update(glm::vec3 head_world, glm::quat rotation, float seconds);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nane
