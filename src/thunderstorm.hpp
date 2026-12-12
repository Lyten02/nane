#pragma once

#include "weather.hpp"
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <array>
#include <cstdint>
#include <optional>

namespace nane {

struct ThunderEvent {
    glm::vec3 position{};
    float volume = 0.0F;
    float duration = 0.0F;
    std::uint32_t seed = 0;
};

// Owned by the weather update thread. Only due sound events cross into the mixer.
class Thunderstorm {
public:
    explicit Thunderstorm(NaneServices services = {}) noexcept
        : api_(nane_service<StormV1>(services, "nane.weather.storm")) {}
    [[nodiscard]] bool available() const noexcept { return api_ && api_->advance; }
    void set_override(std::optional<bool> enabled) noexcept {
        if (override_ != enabled) { stop(); override_ = enabled; }
    }
    void reset() noexcept {
        stop();
        override_.reset();
        pulse_ = {};
    }
    [[nodiscard]] bool requested(const StormSettings& s) const noexcept { return available() && override_.value_or(s.enabled); }
    [[nodiscard]] bool running() const noexcept { return pulse_.running; }
    [[nodiscard]] std::uint32_t sequence() const noexcept { return pulse_.sequence; }
    [[nodiscard]] glm::vec3 center() const noexcept { return {pulse_.center[0],pulse_.center[1],pulse_.center[2]}; }
    [[nodiscard]] float light() const noexcept { return pulse_.light; }

    void stop() noexcept {
        cancel_audio_ |= pulse_.running;
        pulse_.running = false;
        pulse_.light = 0;
        count_ = 0;
        pulse_.clock = 0;
    }
    bool take_cancel() noexcept { const bool result = cancel_audio_; cancel_audio_ = false; return result; }

    std::optional<ThunderEvent> take_sound() noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            if (queue_[i].arrival > pulse_.clock) continue;
            const auto sound = queue_[i].event;
            queue_[i] = queue_[--count_];
            return sound;
        }
        return std::nullopt;
    }

    void advance(double dt, const StormSettings& s, glm::vec3 camera, glm::vec3 forward,
                 float base, float thickness) noexcept {
        if (!available()) return;
        const auto delay = api_->advance(pulse_, dt, s, {camera.x,camera.y,camera.z},
                                         {forward.x,forward.y,forward.z}, base, thickness);
        if (delay >= 0 && std::isfinite(delay) && count_ < queue_.size())
            queue_[count_++] = {pulse_.clock + delay, {center(), s.thunder_volume, s.thunder_duration, pulse_.random}};
    }

private:
    struct Pending { double arrival{}; ThunderEvent event{}; };
    const StormV1* api_{}; // observer, project host
    StormPulse pulse_{};
    std::optional<bool> override_{};
    std::array<Pending, 24> queue_{};
    std::size_t count_ = 0;
    bool cancel_audio_ = false;
};
} // namespace nane
