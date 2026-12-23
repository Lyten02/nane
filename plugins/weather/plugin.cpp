#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"
#include <string_view>

namespace nane {
void WeatherFrame::reset(const WeatherSettings& settings) noexcept {
    if (!valid_weather(settings)) return;
    target_ = settings;
    start_sea_state_ = sea_state_ = settings.sea_state;
    water_clock_ = 0;
    current_ = start_ = settings.clouds;
    storm_ = start_storm_ = settings.storm;
    rain_ = start_rain_ = settings.rain;
    snow_ = start_snow_ = settings.snow;
    moon_ = start_moon_ = settings.moon;
    snow_offset_ = {};
    snow_phase_ = 0;
    wetness_ = rain_.enabled ? rain_.intensity : 0.0F;
    rain_x_ = rain_z_ = rain_fall_ = rain_clock_ = 0;
    remaining_ = travel_x_ = travel_z_ = offset_x_ = offset_z_ = 0;
}

void WeatherFrame::set(const WeatherSettings& settings) noexcept {
    if (settings == target_ || !valid_weather(settings)) return;
    // This switch applies immediately without restarting an unrelated transition.
    if (settings.starlight != target_.starlight) {
        target_.starlight = settings.starlight;
        if (settings == target_) return;
    }
    start_ = current_;
    start_sea_state_ = sea_state_;
    start_storm_ = storm_;
    start_rain_ = rain_;
    start_snow_ = snow_;
    start_moon_ = moon_;
    storm_.enabled = settings.storm.enabled;
    target_ = settings;
    // An edit to a paused preview is visible immediately at the frozen wind offset.
    remaining_ = paused_ ? 0.0 : settings.transition_seconds;
    if (remaining_ == 0) {
        sea_state_ = settings.sea_state;
        current_ = settings.clouds;
        storm_ = settings.storm;
        rain_ = settings.rain;
        snow_ = settings.snow;
        moon_ = settings.moon;
    }
}

void WeatherFrame::advance(double dt, const WeatherChannels& channels) noexcept {
    if (paused_ || !(dt > 0) || !std::isfinite(dt)) return;
    water_clock_ += dt;
    if (remaining_ > 0) {
        remaining_ = std::max(0.0, remaining_ - dt);
        const auto& end = target_.clouds;
        const float t = 1.0F - static_cast<float>(remaining_ / target_.transition_seconds);
        const float u = t * t * (3.0F - 2.0F * t);
        sea_state_ = std::lerp(start_sea_state_, target_.sea_state, u);
        current_ = end;
        const auto& s = target_.storm;
        storm_ = s;
        rain_ = target_.rain;
        snow_ = target_.snow;
        moon_ = target_.moon;
        if (remaining_ > 0) {
            const auto& m = target_.moon;
            // Fade the disc without sweeping through hidden phase edits.
            if (start_moon_.enabled != m.enabled) {
                if (!m.enabled) moon_ = start_moon_;
                moon_.intensity *= m.enabled ? u : 1.0F-u;
            } else if (m.enabled && m != start_moon_) {
                moon_.intensity = std::lerp(start_moon_.intensity, m.intensity, u);
                moon_.phase = std::fmod(start_moon_.phase + 1.0F +
                    std::remainder(m.phase - start_moon_.phase, 1.0F) * u, 1.0F);
                moon_.diameter_degrees = std::lerp(start_moon_.diameter_degrees, m.diameter_degrees, u);
                for (std::size_t i = 0; i < m.color.size(); ++i)
                    moon_.color[i] = std::lerp(start_moon_.color[i], m.color[i], u);
            }
            if (channels.clouds) channels.clouds->blend(*this, u);
            if (channels.rain) channels.rain->blend(*this, u);
            if (channels.snow) channels.snow->blend(*this, u);
        }
    }
    if (channels.clouds) channels.clouds->move(*this, dt);
    if (channels.rain) channels.rain->move(*this, dt);
    if (channels.snow) channels.snow->move(*this, dt);
}
} // namespace nane

namespace {
using namespace nane;

// Called once, after every dependency and extension has started.
bool compose(NaneServices services, WeatherChannels& channels) noexcept {
    const auto channel = [services](const char* name) {
        const auto* ext = nane_service<WeatherChannelV1>(services, name);
        return ext && ext->move && ext->blend ? ext : nullptr;
    };
    channels.clouds = channel("nane.weather.clouds");
    channels.rain = channel("nane.weather.rain");
    channels.snow = channel("nane.weather.snow");
    for (uint32_t i = 0; services.at; ++i) {
        const auto* s = services.at(services.context, i);
        if (!s) break;
        if (!std::string_view(s->name).starts_with("nane.weather.modifier.") || s->version != 1) continue;
        if (s->bytes < sizeof(WeatherModifierV1) || channels.count >= channels.modifiers.size()) return false;
        const auto* modifier = static_cast<const WeatherModifierV1*>(s->table);
        if (!modifier->apply) return false;
        channels.modifiers[channels.count++] = modifier;
    }
    return true;
}

void prepare(const WeatherChannels& channels, WeatherSettings& s) noexcept {
    for (uint32_t i = 0; i < channels.count; ++i) channels.modifiers[i]->apply(s);
    if (!channels.clouds) {
        // Precipitation can still use authored wind without a cloud layer.
        s.clouds.enabled = false;
        s.storm = {};
    }
    if (!channels.rain) s.rain = {.snow_fall_speed_percent = s.rain.snow_fall_speed_percent};
    if (!channels.snow) s.snow = {};
}

const WeatherV1 implementation{
    compose, prepare,
    [](WeatherFrame& f, const WeatherSettings& s) noexcept { f.reset(s); },
    [](WeatherFrame& f, const WeatherSettings& s) noexcept { f.set(s); },
    [](WeatherFrame& f, double dt, const WeatherChannels& channels) noexcept { f.advance(dt, channels); },
    [](double hour, double dt, double day) noexcept { return std::fmod(hour + dt * 24.0 / day, 24.0); }
};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.weather", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "weather", PLUGIN_VERSION, 1, &service};
    return &plugin;
}
