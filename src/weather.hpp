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
        if (api_) api_->reset(*this, active(settings));
        else water_clock_ = 0;
    }
    void set(const WeatherSettings& settings) noexcept {
        if (api_) api_->set(*this, active(settings));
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
