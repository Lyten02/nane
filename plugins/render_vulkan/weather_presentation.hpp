#pragma once
#include "fog.hpp"
#include <algorithm>
#include <cmath>

namespace nane {
// Limit abrupt preset changes at the renderer boundary. Gameplay, snowfall
// accumulation and the simulation clock still receive the authored value.
struct WeatherPresentation {
    FogSettings fog{};
    float snowfall{}, blizzard{};

    void advance(const FogSettings& target, float snow, float storm, float seconds) noexcept {
        if (!initialized_) {
            fog = requested_ = target;
            snowfall = last_snow_ = snow;
            blizzard = last_storm_ = storm;
            initialized_ = true;
            return;
        }
        // A single stalled frame must not skip the whole reveal. Ordinary
        // authored weather ramps already have their own interpolation.
        const float step = std::clamp(seconds, 0.F, .05F);
        if (std::abs(last_snow_ - snow) > .1F || std::abs(last_storm_ - storm) > .1F)
            snow_time_ = duration;
        last_snow_ = snow;
        last_storm_ = storm;
        const float blend = fraction(snow_time_, step);
        snowfall = std::lerp(snowfall, snow, blend);
        blizzard = std::lerp(blizzard, storm, blend);

        if (target != requested_) {
            // Retarget from the displayed medium, including a reversal in
            // mid-fade. Keep the original height profile while switching off.
            requested_ = target;
            fog_time_ = duration;
            if (!fog.enabled && target.enabled) {
                fog = target;
                fog.maximum_opacity = 0.F;
            }
        }
        const float t = fraction(fog_time_, step);
        if (t == 1.F) {
            fog = target;
            return;
        }
        fog.maximum_opacity = std::lerp(fog.maximum_opacity, target.enabled ? target.maximum_opacity : 0.F, t);
        if (!target.enabled) return;
        fog.density = std::lerp(fog.density, target.density, t);
        fog.height_falloff = std::lerp(fog.height_falloff, target.height_falloff, t);
        fog.base_height = std::lerp(fog.base_height, target.base_height, t);
        fog.start_distance = std::lerp(fog.start_distance, target.start_distance, t);
        fog.maximum_distance = std::lerp(fog.maximum_distance, target.maximum_distance, t);
        fog.sun_scattering = std::lerp(fog.sun_scattering, target.sun_scattering, t);
        for (std::size_t i = 0; i < fog.color.size(); ++i)
            fog.color[i] = std::lerp(fog.color[i], target.color[i], t);
    }

  private:
    static constexpr float duration = .35F;
    static float fraction(float& remaining, float step) noexcept {
        const float blend = remaining <= step ? 1.F : step / remaining;
        remaining = std::max(0.F, remaining - step);
        return blend;
    }
    FogSettings requested_{};
    float last_snow_{}, last_storm_{}, snow_time_{}, fog_time_{};
    bool initialized_{};
};
} // namespace nane
