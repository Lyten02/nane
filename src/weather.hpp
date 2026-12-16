#pragma once
#include "nane_weather.hpp"

namespace nane {
class WeatherSystem final : public WeatherFrame {
public:
    explicit WeatherSystem(NaneServices services = {}) noexcept {
        const auto* api = nane_service<WeatherV1>(services, "nane.weather");
        if (!api || !api->reset || !api->set || !api->advance || !api->advance_hour) return;
        if (api->compose && api->prepare && api->compose(services, channels_)) api_ = api;
        else channels_ = {};
    }
    [[nodiscard]] bool available() const noexcept { return api_ != nullptr; }
    [[nodiscard]] const WeatherChannels& channels() const noexcept { return channels_; }
    void reset(const WeatherSettings& settings) noexcept {
        const auto next = api_ ? active(settings) : settings;
        if (!valid_weather(next)) return;
        if (api_) api_->reset(*this, next);
        else water_clock_ = 0;
        // Older WeatherV1 providers only copy the original fields.
        target_.stars = next.stars;
    }
    void set(const WeatherSettings& settings) noexcept {
        const auto next = api_ ? active(settings) : settings;
        if (next.stars != target_.stars) {
            if (!valid_weather(next)) return;
            // Slider changes are immediate and must not restart cloud or moon blends.
            target_.stars = next.stars;
        }
        if (api_) api_->set(*this, next);
    }
    void advance(double dt) noexcept {
        if (paused_ || !std::isfinite(dt) || dt <= 0) return;
        if (api_) api_->advance(*this, dt, channels_);
        else water_clock_ += dt;
    }
    double advance_hour(double hour, double dt, double day) const noexcept {
        if (!api_ || paused_ || !(dt > 0 && day > 0)) return hour;
        const double next = api_->advance_hour(hour, dt, day);
        return next >= 0 && next < 24 ? next : hour;
    }
private:
    WeatherSettings active(WeatherSettings s) const noexcept {
        api_->prepare(channels_, s);
        return s;
    }
    const WeatherV1* api_{}; // observer, unloaded after the last render
    WeatherChannels channels_{};
};
} // namespace nane
