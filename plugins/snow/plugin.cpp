#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"

namespace nane {
void WeatherFrame::blend_snow(float u) noexcept {
    snow_.enabled = start_snow_.enabled || target_.snow.enabled;
    snow_.intensity = std::lerp(start_snow_.enabled ? start_snow_.intensity : 0.0F,
        target_.snow.enabled ? target_.snow.intensity : 0.0F, u);
    snow_.blizzard = std::lerp(start_snow_.blizzard, target_.snow.blizzard, u);
}

void WeatherFrame::move_snow(double dt) noexcept {
    const double angle = current_.wind_direction * (std::numbers::pi / 180.0);
    if (snowfall() > 0.0F) {
        // Match the shader volume periods. Integrating wind keeps flakes continuous through preset changes.
        const double gust = snow_.blizzard;
        const double speed = std::min(3.0, current_.wind_speed * 0.1) + gust * (8.0 + 2.0 * std::sin(snow_phase_));
        snow_offset_[0] = std::remainder(snow_offset_[0] + dt * speed * std::cos(angle), 32.0);
        snow_offset_[1] = std::remainder(snow_offset_[1] - dt * (1.1 + gust * 1.4), 16.0);
        snow_offset_[2] = std::remainder(snow_offset_[2] + dt * speed * std::sin(angle), 32.0);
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
