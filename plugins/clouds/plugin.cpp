#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"

namespace nane {
void WeatherFrame::blend_clouds(float u) noexcept {
    const auto& end = target_.clouds;
    const auto& s = target_.storm;
    storm_.rain_buildup = std::lerp(start_storm_.rain_buildup, s.rain_buildup, u);
    storm_.flash_strength = std::lerp(start_storm_.flash_strength, s.flash_strength, u);
    storm_.interval_seconds = std::lerp(start_storm_.interval_seconds, s.interval_seconds, u);
    storm_.thunder_volume = std::lerp(start_storm_.thunder_volume, s.thunder_volume, u);
    storm_.thunder_duration = std::lerp(start_storm_.thunder_duration, s.thunder_duration, u);
    current_.enabled = start_.enabled || end.enabled;
    current_.coverage = std::lerp(start_.enabled ? start_.coverage : 0.0F,
                                  end.enabled ? end.coverage : 0.0F, u);
    current_.density = std::lerp(start_.density, end.density, u);
    current_.base_height = std::lerp(start_.base_height, end.base_height, u);
    current_.thickness = std::lerp(start_.thickness, end.thickness, u);
    current_.wind_direction = std::fmod(start_.wind_direction + 360.0F +
        std::remainder(end.wind_direction - start_.wind_direction, 360.0F) * u, 360.0F);
    current_.wind_speed = std::lerp(start_.wind_speed, end.wind_speed, u);
    current_.shadow_strength = std::lerp(start_.shadow_strength, end.shadow_strength, u);
    current_.variation_chance = std::lerp(start_.variation_chance, end.variation_chance, u);
    current_.variation_amount = std::lerp(start_.variation_amount, end.variation_amount, u);
    current_.gradient_strength = std::lerp(start_.gradient_strength, end.gradient_strength, u);
    current_.gradient_heading = std::fmod(start_.gradient_heading + 360.0F +
        std::remainder(end.gradient_heading - start_.gradient_heading, 360.0F) * u, 360.0F);
    current_.gradient_offset = std::lerp(start_.gradient_offset, end.gradient_offset, u);
    current_.gradient_width = std::lerp(start_.gradient_width, end.gradient_width, u);
    current_.gradient_blend = std::lerp(start_.gradient_blend, end.gradient_blend, u);
}

void WeatherFrame::move_clouds(double dt) noexcept {
    const double angle = current_.wind_direction * (std::numbers::pi / 180.0);
    if (!current_.enabled || current_.wind_speed == 0) return;
    const double distance = current_.wind_speed * dt;
    // 1024 weather cells of 1024 m. Both the regional warp and the cell hash
    // repeat at this displacement, so wind can wrap without changing the sky.
    constexpr double weather_period = 1048576.0;
    travel_x_ += std::cos(angle) * distance;
    travel_z_ += std::sin(angle) * distance;
    offset_x_ = std::remainder(travel_x_, weather_period);
    offset_z_ = std::remainder(travel_z_, weather_period);
}
} // namespace nane

namespace {
using namespace nane;
int start(const NanePluginHostV2* host) noexcept {
    return nane_service<WeatherV1>(host->services, "nane.weather") != nullptr;
}

const WeatherChannelV1 implementation{
    [](WeatherFrame& f, float t) noexcept { f.blend_clouds(t); },
    [](WeatherFrame& f, double dt) noexcept { f.move_clouds(dt); }
};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.weather.clouds", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "clouds", PLUGIN_VERSION, 1, &service, start};
    return &plugin;
}
