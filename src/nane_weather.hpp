#pragma once

#include "ocean_settings.hpp"
#include "nane_services.h"
#include <type_traits>
#include <cstddef>
#include <cstdint>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace nane {

// World Y is altitude. Wind headings turn from +X toward +Z.
struct CloudSettings {
    bool enabled = false;
    float coverage = 0.55F;
    float density = 1.0F;
    float base_height = 600.0F;
    float thickness = 350.0F;
    float wind_direction = 20.0F;
    float wind_speed = 12.0F;
    float shadow_strength = 1.0F;
    float variation_chance = 0.0F;
    float variation_amount = 0.45F;
    float gradient_strength = 0.0F;
    float gradient_heading = 0.0F;
    float gradient_offset = 0.0F; // initial signed distance along the heading, metres
    float gradient_width = 600.0F;
    float gradient_blend = 0.75F;
    friend bool operator==(const CloudSettings&, const CloudSettings&) = default;
};

struct StormSettings {
    float rain_buildup = 0.0F;
    bool enabled = false;
    float interval_seconds = 12.0F;
    float flash_strength = 0.70F;
    float thunder_volume = 0.80F;
    float thunder_duration = 4.0F;
    friend bool operator==(const StormSettings&, const StormSettings&) = default;
};

struct RainSettings {
    bool enabled = false;
    // Shared precipitation storage: use a spare byte to keep WeatherV1 offsets.
    // Only the snow channel edits this value, even when rain is unavailable.
    std::uint8_t snow_fall_speed_percent = 100;
    float intensity = 0.65F;
    float fall_speed = 9.0F;
    float splashes = 1.0F;
    float volume = 0.8F;
    friend bool operator==(const RainSettings&, const RainSettings&) = default;
};

static_assert(sizeof(RainSettings) == 20 && offsetof(RainSettings, intensity) == 4);
inline constexpr int max_snow_fall_speed_percent = 250;
inline constexpr char snow_speed_hint[] =
    "Vertical fall rate relative to the current weather. Wind and turbulence remain active at 0%.";

struct SnowSettings {
    bool enabled = false;
    // Use the three former padding bytes to preserve WeatherV1 and WeatherFrame.
    std::uint8_t flake_size_percent = 100;
    std::uint8_t size_spread_percent = 100;
    std::uint8_t turbulence_percent = 100;
    float intensity = 0.3F;
    float blizzard = 0.0F; // wind-driven blowing snow and loss of visibility
    constexpr SnowSettings() = default;
    constexpr SnowSettings(bool active, float amount = .3F, float blowing = 0.F) noexcept
        : enabled(active), intensity(amount), blizzard(blowing) {}
    friend bool operator==(const SnowSettings&, const SnowSettings&) = default;
};
static_assert(sizeof(SnowSettings) == 12 && offsetof(SnowSettings, intensity) == 4 &&
              offsetof(SnowSettings, blizzard) == 8);

struct SnowFlakeField {
    const char* key;
    const char* label;
    std::uint8_t SnowSettings::*member;
    int minimum, maximum;
    const char* description;
};
inline constexpr std::array snow_flake_fields{
    SnowFlakeField{"flake_size_percent", "Flake size", &SnowSettings::flake_size_percent, 25, 250,
        "Scale flake diameters. At 100% the default distribution covers 3 to 11 mm."},
    SnowFlakeField{"size_spread_percent", "Size spread", &SnowSettings::size_spread_percent, 0, 200,
        "Variation around the mean diameter. At 0% all flakes have the same physical size."},
    SnowFlakeField{"turbulence_percent", "Turbulence", &SnowSettings::turbulence_percent, 0, 250,
        "Random swirling motion. At 0% flakes follow gravity and the prevailing wind."}
};

struct MoonSettings {
    bool enabled = false;
    float phase = 0.5F; // One turn from new through waxing, full and waning to new.
    float diameter_degrees = 3.5F;
    float intensity = 1.0F;
    std::array<float, 3> color{0.82F, 0.90F, 1.0F};
    friend bool operator==(const MoonSettings&, const MoonSettings&) = default;
};

// Whole percentages fit the three former padding bytes after starlight.
// Keep WeatherV1 offsets stable for projects with separately installed plugins.
struct StarLevels {
    std::uint8_t fill = 100;
    std::uint8_t brightness = 100;
    std::uint8_t milky_way = 100;
    friend bool operator==(const StarLevels&, const StarLevels&) = default;
};

struct WeatherSettings {
    CloudSettings clouds{};
    float transition_seconds = 0.0F;
    StormSettings storm{};
    RainSettings rain{};
    float sea_state = default_sea_state;
    SnowSettings snow{};
    MoonSettings moon{};
    bool starlight = true;
    StarLevels stars{};
    friend bool operator==(const WeatherSettings&, const WeatherSettings&) = default;
};

static_assert(sizeof(WeatherSettings) == 156);

inline bool valid_weather(const WeatherSettings& weather) noexcept {
    const auto& c = weather.clouds;
    const auto within = [](float x, float lo, float hi) { return x >= lo && x <= hi; };
    const auto& s = weather.storm;
    const auto& r = weather.rain;
    const auto& m = weather.moon;
    return weather.stars.fill <= 100 && weather.stars.brightness <= 100 && weather.stars.milky_way <= 100 &&
        within(m.phase, 0, 1) && within(m.diameter_degrees, 0.1F, 45) &&
        within(m.intensity, 0, 16) &&
        std::ranges::all_of(m.color, [&](float v) { return within(v, 0, 1); }) &&
        r.snow_fall_speed_percent <= max_snow_fall_speed_percent &&
        within(weather.snow.intensity, 0, 1) && within(weather.snow.blizzard, 0, 1) &&
        std::ranges::all_of(snow_flake_fields, [&](const auto& f) {
            const int value = weather.snow.*f.member;
            return value >= f.minimum && value <= f.maximum;
        }) &&
        within(weather.sea_state, 0, 1) && within(r.intensity, 0, 1) && within(r.fall_speed, 1, 20) &&
        within(r.splashes, 0, 1) && within(r.volume, 0, 1) &&
        within(s.rain_buildup, 0, 1) && within(s.interval_seconds, 2, 120) &&
        within(s.flash_strength, 0, 1) && within(s.thunder_volume, 0, 1) &&
        within(s.thunder_duration, 0.5F, 15) && within(c.coverage, 0, 1) && within(c.density, 0, 4) &&
        within(c.base_height, -10000, 20000) && within(c.thickness, 10, 10000) &&
        within(c.wind_direction, 0, 360) && within(c.wind_speed, 0, 200) &&
        within(c.shadow_strength, 0, 1) && within(c.variation_chance, 0, 1) &&
        within(c.variation_amount, 0, 1) && within(c.gradient_strength, 0, 1) &&
        within(c.gradient_heading, 0, 360) && within(c.gradient_offset, -1000000, 1000000) &&
        within(c.gradient_width, 1, 100000) && within(c.gradient_blend, 0, 1) &&
        within(weather.transition_seconds, 0, 86400);
}

// All state lives in the host. Tables are immutable for the project lifetime.
// Only fixed-layout fields and borrowed addresses cross DLL boundaries.
struct WeatherFrame {
    WeatherSettings target_{};
    StormSettings storm_{}, start_storm_{};
    RainSettings rain_{}, start_rain_{};
    SnowSettings snow_{}, start_snow_{};
    MoonSettings moon_{}, start_moon_{};
    std::array<double, 3> snow_offset_{};
    double snow_phase_ = 0;
    float sea_state_ = default_sea_state, start_sea_state_ = default_sea_state;
    double water_clock_ = 0;
    float wetness_ = 0;
    double rain_x_ = 0, rain_z_ = 0, rain_fall_ = 0, rain_clock_ = 0;
    CloudSettings start_{}, current_{};
    double remaining_ = 0;
    double offset_x_ = 0, offset_z_ = 0;
    double travel_x_ = 0, travel_z_ = 0;
    bool paused_ = false;

    [[nodiscard]] const CloudSettings& clouds() const noexcept { return current_; }
    [[nodiscard]] const StormSettings& storm() const noexcept { return storm_; }
    [[nodiscard]] const RainSettings& rain() const noexcept { return rain_; }
    [[nodiscard]] const SnowSettings& snow() const noexcept { return snow_; }
    [[nodiscard]] const MoonSettings& moon() const noexcept { return moon_; }
    [[nodiscard]] bool starlight() const noexcept { return target_.starlight; }
    [[nodiscard]] float snowfall() const noexcept { return snow_.enabled ? snow_.intensity : 0.0F; }
    [[nodiscard]] const std::array<double, 3>& snow_offset() const noexcept { return snow_offset_; }
    [[nodiscard]] double snow_phase() const noexcept { return snow_phase_; }
    [[nodiscard]] float rainfall() const noexcept { return !paused_ && rain_.enabled ? rain_.intensity : 0; }
    [[nodiscard]] float wetness() const noexcept { return paused_ ? 0.0F : wetness_; }
    [[nodiscard]] double rain_x() const noexcept { return rain_x_; }
    [[nodiscard]] double rain_z() const noexcept { return rain_z_; }
    [[nodiscard]] double rain_fall() const noexcept { return rain_fall_; }
    [[nodiscard]] float sea_state() const noexcept { return sea_state_; }
    [[nodiscard]] double water_clock() const noexcept { return water_clock_; }
    [[nodiscard]] double rain_clock() const noexcept { return rain_clock_; }
    [[nodiscard]] double offset_x() const noexcept { return offset_x_; }
    [[nodiscard]] double offset_z() const noexcept { return offset_z_; }
    // The noise tiles repeat, while a cloud front continues past each tile boundary.
    [[nodiscard]] double wrapped_travel_x() const noexcept { return travel_x_ - offset_x_; }
    [[nodiscard]] double wrapped_travel_z() const noexcept { return travel_z_ - offset_z_; }
    void set_paused(bool paused) noexcept { paused_ = paused; }
    [[nodiscard]] bool paused() const noexcept { return paused_; }

    void reset(const WeatherSettings&) noexcept;
    void set(const WeatherSettings&) noexcept;
    void advance(double, const struct WeatherChannels&) noexcept;
    void blend_clouds(float) noexcept;
    void blend_rain(float) noexcept;
    void blend_snow(float) noexcept;
    void move_clouds(double) noexcept;
    void move_rain(double) noexcept;
    void move_snow(double) noexcept;
};
static_assert(std::is_standard_layout_v<WeatherFrame> && std::is_trivially_copyable_v<WeatherFrame>);

struct WeatherChannelV1 {
    void (*blend)(WeatherFrame&, float progress) noexcept;
    void (*move)(WeatherFrame&, double dt) noexcept;
};
// Multiple independent packages may publish nane.weather.modifier.<unique-id>.
// Each transforms a copy of the target. Never modify the saved scene.
struct WeatherModifierV1 {
    void (*apply)(WeatherSettings&) noexcept;
};
struct WeatherChannels {
    const WeatherChannelV1* clouds{};
    const WeatherChannelV1* rain{};
    const WeatherChannelV1* snow{};
    std::array<const WeatherModifierV1*, 128> modifiers{};
    uint32_t count{};
};
struct WeatherV1 {
    bool (*compose)(NaneServices, WeatherChannels&) noexcept;
    void (*prepare)(const WeatherChannels&, WeatherSettings&) noexcept;
    void (*reset)(WeatherFrame&, const WeatherSettings&) noexcept;
    void (*set)(WeatherFrame&, const WeatherSettings&) noexcept;
    void (*advance)(WeatherFrame&, double, const WeatherChannels&) noexcept;
    double (*advance_hour)(double hour, double dt, double day_seconds) noexcept;
};
struct StormPulse {
    std::array<float,3> center{};
    double clock = 0, phase = 0, flash_start = 0;
    float interval_scale = 1, second_pulse = 0, light = 0;
    uint32_t sequence = 0, random = 0x8c41db27U;
    bool running = false;
};

struct StormV1 {
    // Returns seconds to thunder, or a negative value when there is no new event.
    double (*advance)(StormPulse&, double dt, const StormSettings&, std::array<float,3> camera,
                      std::array<float,3> forward, float base, float thickness) noexcept;
};
} // namespace nane
