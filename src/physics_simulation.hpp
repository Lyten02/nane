#pragma once
#include "nane_physics.h"

#include <array>
#include <memory>
#include <span>

namespace nane {
// Construct during configure_module or later, release before the game unloads.
class PhysicsSimulation final {
public:
    using Body = uint32_t;
    static constexpr Body invalid = UINT32_MAX;
    explicit PhysicsSimulation(NaneServices services) noexcept
        : api_(nane_service<NanePhysicsV1>(services, NANE_PHYSICS_SERVICE)),
          world_(api_ && api_->create && api_->destroy && api_->add_static_box && api_->add_ball &&
                 api_->launch && api_->advance && api_->position ? api_->create() : nullptr,
                 api_ ? api_->destroy : nullptr) {}
    explicit operator bool() const noexcept { return !!world_; }
    Body add_static_box(NaneVector3 p, NaneVector3 half) noexcept {
        return world_ ? api_->add_static_box(world_.get(), p, half) : invalid;
    }
    Body add_ball(NaneVector3 p, float radius, NaneVector3 velocity) noexcept {
        return world_ ? api_->add_ball(world_.get(), p, radius, velocity) : invalid;
    }
    Body add_curtain(NaneVector3 p, unsigned cols, unsigned rows, float pitch) noexcept {
        return world_ && api_->add_curtain && api_->cloth_vertices ?
            api_->add_curtain(world_.get(), p, cols, rows, pitch) : invalid;
    }
    bool launch(Body id, NaneVector3 p, NaneVector3 velocity) noexcept {
        return world_ && api_->launch(world_.get(), id, p, velocity);
    }
    bool advance(float seconds) noexcept { return world_ && api_->advance(world_.get(), seconds); }
    bool position(Body id, NaneVector3& p) const noexcept {
        return world_ && api_->position(world_.get(), id, &p);
    }
    bool cloth_vertices(Body id, std::span<NaneVector3> points) const noexcept {
        return world_ && api_->cloth_vertices && !points.empty() && points.size() <= UINT32_MAX &&
            api_->cloth_vertices(world_.get(), id, points.data(), static_cast<uint32_t>(points.size()));
    }
private:
    const NanePhysicsV1* api_; // observer, project host outlives game module
    std::unique_ptr<void, void(*)(void*)> world_;
};

class CardHair final {
public:
    explicit CardHair(NaneServices services, const std::array<NaneGuide, 3>& guides) noexcept
        : api_(nane_service<NaneHairV1>(services, NANE_HAIR_SERVICE)),
          groom_(api_ && api_->create && api_->destroy && api_->reset && api_->update ?
                     api_->create(guides.data()) : nullptr, api_ ? api_->destroy : nullptr) {}
    explicit operator bool() const noexcept { return !!groom_; }
    void reset() noexcept { if (groom_) api_->reset(groom_.get()); }
    std::array<NaneVector3, 3> update(NaneVector3 head, std::array<float, 4> xyzw, float seconds) noexcept {
        std::array<NaneVector3, 3> result{};
        if (groom_ && api_->update(groom_.get(), head, xyzw.data(), seconds, result.data())) return result;
        return {};
    }
private:
    const NaneHairV1* api_; // observer
    std::unique_ptr<void, void(*)(void*)> groom_;
};
} // namespace nane
