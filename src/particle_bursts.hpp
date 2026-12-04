#pragma once

#include "particle_effect.hpp"
#include <glm/mat4x4.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace nane {

// Render-thread owned. Inputs are copied so a game callback can pass temporary layers.
class ParticleBursts final {
public:
    struct Entry {
        ParticleLayer layer;
        glm::mat4 transform;
        double age;
    };
    static constexpr std::size_t capacity = 64;

    [[nodiscard]] bool emit(const ParticleLayer& layer, const glm::mat4& world) noexcept {
        if (count_ == capacity || layer.settings.cpu_simulation || !valid_particle_emitter(layer.settings))
            return false;
        for (int i = 0; i < 4; ++i) {
            if (!(layer.color[i] >= 0 && layer.color[i] <= 1)) return false;
            for (int j = 0; j < 4; ++j)
                if (!std::isfinite(world[i][j])) return false;
        }
        entries_.at(count_) = {layer, world, -1.0};
        ++count_;
        peak_ = std::max(peak_, count_);
        return true;
    }

    void advance(double seconds) noexcept {
        auto live = std::span(entries_).first(count_);
        // A newly triggered effect starts at this frame, even after a loading stall.
        for (auto& entry : live) entry.age = entry.age < 0 ? 0 : entry.age + seconds;
        const auto expired = std::ranges::remove_if(live, [](const Entry& entry) {
            return entry.age >= entry.layer.settings.lifetime;
        });
        count_ -= static_cast<std::size_t>(expired.size());
    }

    void clear() noexcept { count_ = peak_ = 0; }
    [[nodiscard]] std::size_t peak() const noexcept { return peak_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] std::span<const Entry> active() const noexcept { return {entries_.data(), count_}; }

private:
    std::array<Entry, capacity> entries_{};
    std::size_t count_ = 0, peak_ = 0;
};

} // namespace nane
