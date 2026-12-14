#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"

namespace nane {
void WeatherFrame::blend_rain(float u) noexcept {
    rain_.enabled = start_rain_.enabled || target_.rain.enabled;
    rain_.intensity = std::lerp(start_rain_.enabled ? start_rain_.intensity : 0.0F,
        target_.rain.enabled ? target_.rain.intensity : 0.0F, u);
    rain_.volume = std::lerp(start_rain_.volume, target_.rain.volume, u);
    rain_.fall_speed = std::lerp(start_rain_.fall_speed, target_.rain.fall_speed, u);
    rain_.splashes = std::lerp(start_rain_.splashes, target_.rain.splashes, u);
}

void WeatherFrame::move_rain(double dt) noexcept {
    const double angle = current_.wind_direction * (std::numbers::pi / 180.0);
    const float strength = rainfall();
    if (strength > 0 || wetness_ > 0) {
        const double tau = strength > wetness_ ? 5.0 : 28.0;
        wetness_ = std::lerp(wetness_, strength, static_cast<float>(-std::expm1(-dt / tau)));
        if (strength == 0 && wetness_ < 0.001F) wetness_ = 0;
    }
    if (strength > 0) {
        const double drift = std::min(16.0, current_.wind_speed * 0.32) * dt;
        rain_x_ = std::remainder(rain_x_ + std::cos(angle) * drift, 48.0);
        rain_z_ = std::remainder(rain_z_ + std::sin(angle) * drift, 48.0);
        rain_fall_ = std::remainder(rain_fall_ - rain_.fall_speed * dt, 24.0);
        rain_clock_ = std::fmod(rain_clock_ + dt, 4096.0);
    }
}
} // namespace nane

namespace {
using namespace nane;
int start(const NanePluginHostV2* host) noexcept {
    return nane_service<WeatherV1>(host->services, "nane.weather") != nullptr;
}

const WeatherChannelV1 implementation{
    [](WeatherFrame& f, float t) noexcept { f.blend_rain(t); },
    [](WeatherFrame& f, double dt) noexcept { f.move_rain(dt); }
};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.weather.rain", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "rain", PLUGIN_VERSION, 1, &service, start};
    return &plugin;
}
