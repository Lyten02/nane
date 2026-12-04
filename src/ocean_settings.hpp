#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>

namespace nane {

struct WaterSoundMix {
    float wash = 0, breakers = 0, current = 0, brook = 0;
    friend bool operator==(const WaterSoundMix&, const WaterSoundMix&) = default;
};

enum class WaterKind : std::uint8_t { ocean, lake, river, stream };
inline constexpr float default_sea_state = 0.35F;

// World-space distances; wave height is the maximum crest-to-trough range.
// Direction is measured in the XZ plane: 0 degrees = +X, 90 degrees = +Z.
struct OceanSettings {
    std::array<float, 3> color{0.012F, 0.085F, 0.115F};
    float wave_height = 0.8F;
    float wave_speed = 1.0F;
    float wave_length = 18.0F;
    float wave_direction_degrees = 20.0F;
    float depth = 25.0F;
    float transparency = 0.0F;
    float shore_reflections = 0.0F;

    float foam = 0.55F;
    float sound_volume = 0.75F;
    float sound_wash = 1.0F;
    float sound_breakers = 1.0F;
    // Local footprint in metres; channels flow towards local +Z.
    float width = 1.0F;
    float length = 1.0F;
    float flow_speed = 0.0F;
    float bend = 0.0F;
    float wave_variation = 0.75F;
    bool auto_wave_variation = true;

    friend bool operator==(const OceanSettings&, const OceanSettings&) = default;
};

[[nodiscard]] constexpr OceanSettings water_preset(WaterKind kind) noexcept {
    switch (kind) {
    case WaterKind::lake:
        return {.color = {0.033F, 0.14F, 0.115F}, .wave_height = 0.14F, .wave_speed = 0.8F,
                .wave_length = 5.0F, .depth = 6.0F, .transparency = 0.55F, .foam = 0.12F,
                .sound_volume = 0.55F, .width = 48.0F, .length = 64.0F};
    case WaterKind::river:
        return {.color = {0.042F, 0.145F, 0.116F}, .wave_height = 0.22F, .wave_length = 4.5F,
                .wave_direction_degrees = 77.0F, .depth = 2.4F, .transparency = 0.6F, .foam = 0.52F,
                .width = 10.0F, .length = 65.0F, .flow_speed = 1.7F, .bend = 0.65F};
    case WaterKind::stream:
        return {.color = {0.075F, 0.19F, 0.16F}, .wave_height = 0.08F, .wave_length = 1.2F,
                .wave_direction_degrees = 77.0F, .depth = 0.45F, .transparency = 0.84F, .foam = 0.68F, .sound_volume = 0.65F,
                .width = 2.4F, .length = 32.0F, .flow_speed = 0.9F, .bend = 0.9F};
    default: return {};
    }
}

// The middle setting reproduces the authored swell. Only the ocean follows sea state.
[[nodiscard]] inline OceanSettings ocean_at_sea_state(OceanSettings ocean, float state) noexcept {
    const float swell = std::clamp((state - default_sea_state) / (1.0F - default_sea_state), 0.0F, 1.0F);
    ocean.wave_height = std::min(16.0F, ocean.wave_height * (state <= default_sea_state ?
        state / default_sea_state : std::lerp(1.0F, 8.0F, swell)));
    ocean.wave_length *= std::lerp(1.0F, 2.6F, swell);
    if (ocean.auto_wave_variation) {
        const float steepness = ocean.wave_height / ocean.wave_length;
        const float amount = std::max(swell, std::clamp((steepness - 0.045F) / 0.09F, 0.0F, 1.0F));
        ocean.wave_variation = amount * amount * (3.0F - 2.0F * amount);
    }
    return ocean;
}

[[nodiscard]] inline bool valid_ocean_settings(const OceanSettings& settings) noexcept {
    for (const float channel : settings.color) {
        if (!std::isfinite(channel) || channel < 0.0F || channel > 1.0F) return false;
    }
    return std::isfinite(settings.wave_height) &&
        settings.wave_height >= 0.0F && settings.wave_height <= 10.0F &&
        std::isfinite(settings.wave_speed) &&
        settings.wave_speed >= 0.0F && settings.wave_speed <= 10.0F &&
        std::isfinite(settings.wave_length) &&
        settings.wave_length >= 1.0F && settings.wave_length <= 200.0F &&
        std::isfinite(settings.wave_direction_degrees) &&
        settings.wave_direction_degrees >= 0.0F && settings.wave_direction_degrees <= 360.0F &&
        std::isfinite(settings.depth) && settings.depth >= 0.0F && settings.depth <= 1000.0F &&
        std::isfinite(settings.transparency) &&
        settings.transparency >= 0.0F && settings.transparency <= 1.0F &&
        std::isfinite(settings.shore_reflections) && settings.shore_reflections >= 0.0F &&
        settings.shore_reflections <= 1.0F &&
        settings.foam >= 0 && settings.foam <= 1 && settings.sound_volume >= 0 && settings.sound_volume <= 1 &&
        settings.sound_wash >= 0 && settings.sound_wash <= 2 && settings.sound_breakers >= 0 && settings.sound_breakers <= 2 &&
        settings.width >= 0.1F && settings.width <= 10000 && settings.length >= 0.1F && settings.length <= 10000 &&
        settings.flow_speed >= 0 && settings.flow_speed <= 12 && settings.bend >= -3 && settings.bend <= 3 &&
        settings.wave_variation >= 0 && settings.wave_variation <= 1;
}

} // namespace nane
