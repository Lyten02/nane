#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"

namespace nane {
void WeatherFrame::blend_snow(float u) noexcept {
    snow_.enabled = start_snow_.enabled || target_.snow.enabled;
    snow_.intensity = std::lerp(start_snow_.enabled ? start_snow_.intensity : 0.0F,
        target_.snow.enabled ? target_.snow.intensity : 0.0F, u);
    snow_.blizzard = std::lerp(start_snow_.blizzard, target_.snow.blizzard, u);
    rain_.snow_fall_speed_percent = static_cast<std::uint8_t>(std::lround(std::lerp(
        float(start_rain_.snow_fall_speed_percent), float(target_.rain.snow_fall_speed_percent), u)));
    for (const auto& f : snow_flake_fields) {
        const float start = start_snow_.*f.member, end = target_.snow.*f.member;
        snow_.*f.member = static_cast<std::uint8_t>(std::lround(std::lerp(start, end, u)));
    }
}

void WeatherFrame::move_snow(double dt) noexcept {
    const double angle = current_.wind_direction * (std::numbers::pi / 180.0);
    if (snowfall() > 0.0F) {
        // All three toruses divide 64 m. Vertical speed classes use eighths of
        // the fall offset, so a wrap still spans whole cells of the largest layer.
        const double gust = snow_.blizzard;
        const double speed = std::min(3.0, current_.wind_speed * 0.1) + gust * (8.0 + 2.0 * std::sin(snow_phase_));
        snow_offset_[0] = std::remainder(snow_offset_[0] + dt * speed * std::cos(angle), 64.0);
        snow_offset_[1] = std::remainder(snow_offset_[1] - dt * (1.1 + gust * 1.4) * (rain_.snow_fall_speed_percent * 0.01), 256.0);
        snow_offset_[2] = std::remainder(snow_offset_[2] + dt * speed * std::sin(angle), 64.0);
        snow_phase_ = std::fmod(snow_phase_ + dt * 0.85, 2.0 * std::numbers::pi);
    }
}
} // namespace nane

namespace {
using namespace nane;
int start(const NanePluginHostV2* host) noexcept {
    return nane_service<WeatherV1>(host->services, "nane.weather") != nullptr;
}

const WeatherChannelV1 implementation{
    [](WeatherFrame& f, float t) noexcept { f.blend_snow(t); },
    [](WeatherFrame& f, double dt) noexcept { f.move_snow(dt); }
};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.weather.snow", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "snow", PLUGIN_VERSION, 1, &service, start};
    return &plugin;
}
