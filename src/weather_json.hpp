#pragma once

#include "weather.hpp"
#include "nane_snow_cover.hpp"
#include <array>
#include <nlohmann/json.hpp>

namespace nane {
struct CloudField {
    const char* key;
    float CloudSettings::*member;
    float minimum, maximum;
};
inline constexpr std::array cloud_fields{
    CloudField{"coverage", &CloudSettings::coverage, 0, 1},
    CloudField{"density", &CloudSettings::density, 0, 4},
    CloudField{"base_height", &CloudSettings::base_height, -10000, 20000},
    CloudField{"thickness", &CloudSettings::thickness, 10, 10000},
    CloudField{"wind_direction", &CloudSettings::wind_direction, 0, 360},
    CloudField{"wind_speed", &CloudSettings::wind_speed, 0, 200},
    CloudField{"shadow_strength", &CloudSettings::shadow_strength, 0, 1},
    CloudField{"variation_chance", &CloudSettings::variation_chance, 0, 1},
    CloudField{"variation_amount", &CloudSettings::variation_amount, 0, 1},
    CloudField{"gradient_strength", &CloudSettings::gradient_strength, 0, 1},
    CloudField{"gradient_heading", &CloudSettings::gradient_heading, 0, 360},
    CloudField{"gradient_offset", &CloudSettings::gradient_offset, -1000000, 1000000},
    CloudField{"gradient_width", &CloudSettings::gradient_width, 1, 100000},
    CloudField{"gradient_blend", &CloudSettings::gradient_blend, 0, 1}
};

struct StormField {
    const char* key;
    float StormSettings::*member;
    float minimum, maximum;
};
inline constexpr std::array storm_fields{
    StormField{"rain_buildup", &StormSettings::rain_buildup, 0, 1},
    StormField{"interval_seconds", &StormSettings::interval_seconds, 2, 120},
    StormField{"flash_strength", &StormSettings::flash_strength, 0, 1},
    StormField{"thunder_volume", &StormSettings::thunder_volume, 0, 1},
    StormField{"thunder_duration", &StormSettings::thunder_duration, 0.5F, 15}
};

inline nlohmann::json storm_json(const StormSettings& settings) {
    nlohmann::json storm{{"enabled", settings.enabled}};
    for (const auto& f : storm_fields) storm[f.key] = settings.*f.member;
    return storm;
}

struct RainField {
    const char* key;
    float RainSettings::*member;
    float minimum, maximum;
};
inline constexpr std::array rain_fields{
    RainField{"intensity", &RainSettings::intensity, 0, 1},
    RainField{"fall_speed", &RainSettings::fall_speed, 1, 20},
    RainField{"splashes", &RainSettings::splashes, 0, 1},
    RainField{"volume", &RainSettings::volume, 0, 1}
};
inline nlohmann::json rain_json(const RainSettings& settings) {
    nlohmann::json rain{{"enabled", settings.enabled}};
    for (const auto& f : rain_fields) rain[f.key] = settings.*f.member;
    return rain;
}

struct SnowField {
    const char* key;
    float SnowSettings::*member;
    float minimum, maximum;
};
inline constexpr std::array snow_fields{
    SnowField{"intensity", &SnowSettings::intensity, 0, 1},
    SnowField{"blizzard", &SnowSettings::blizzard, 0, 1}
};
inline nlohmann::json snow_json(const SnowSettings& snow, std::uint8_t speed) {
    nlohmann::json result{{"enabled", snow.enabled}, {"fall_speed_percent", speed}};
    for (const auto& f : snow_fields) result[f.key] = snow.*f.member;
    for (const auto& f : snow_flake_fields) result[f.key] = snow.*f.member;
    return result;
}

struct MoonField {
    const char* key;
    float MoonSettings::*member;
    double minimum, maximum;
};
inline constexpr std::array moon_fields{
    MoonField{"phase", &MoonSettings::phase, 0, 1},
    MoonField{"diameter_degrees", &MoonSettings::diameter_degrees, 0.1, 45},
    MoonField{"intensity", &MoonSettings::intensity, 0, 16}
};
inline nlohmann::json moon_json(const MoonSettings& moon) {
    nlohmann::json result{{"enabled", moon.enabled}, {"color", moon.color}};
    for (const auto& f : moon_fields) result[f.key] = moon.*f.member;
    return result;
}

inline nlohmann::json weather_json(const WeatherSettings& settings) {
    nlohmann::json clouds{{"enabled", settings.clouds.enabled}};
    for (const auto& f : cloud_fields) clouds[f.key] = settings.clouds.*f.member;
    return {{"clouds", std::move(clouds)}, {"transition_seconds", settings.transition_seconds}, {"sea_state", settings.sea_state},
            {"storm", storm_json(settings.storm)}, {"rain", rain_json(settings.rain)}, {"snow", snow_json(settings.snow, settings.rain.snow_fall_speed_percent)},
            {"moon", moon_json(settings.moon)}, {"starlight", settings.starlight},
            {"starlight_percent", settings.stars.fill}, {"star_brightness_percent", settings.stars.brightness},
            {"milky_way_percent", settings.stars.milky_way}};
}

inline nlohmann::json snow_cover_json(const SnowCoverSettings& cover) {
    nlohmann::json result{{"enabled", cover.enabled}, {"automatic", cover.automatic}};
    for (const auto& f : snow_cover_fields) result[f.key] = cover.*f.member;
    for (const auto& p : cover.parameters) {
        if (!p.key[0]) break;
        result[p.key.data()] = p.value;
    }
    return result;
}

template<class Settings, class Fields>
bool read_weather_fields(const nlohmann::json& object, Settings& settings, const Fields& fields, std::uint8_t* snow_speed = nullptr) {
    for (const auto& [key, value] : object.items()) {
        if (key == "enabled") {
            if (!value.is_boolean()) return false;
            settings.enabled = value.template get<bool>();
            continue;
        }
        if constexpr (requires { settings.automatic; }) {
            if (key == "automatic") {
                if (!value.is_boolean()) return false;
                settings.automatic = value.template get<bool>();
                continue;
            }
        }
        if constexpr (requires { settings.color; }) {
            if (key == "color") {
                if (!value.is_array() || value.size() != settings.color.size()) return false;
                for (std::size_t i = 0; i < settings.color.size(); ++i) {
                    if (!value[i].is_number()) return false;
                    const double x = value[i].template get<double>();
                    if (!(x >= 0 && x <= 1)) return false;
                    settings.color[i] = static_cast<float>(x);
                }
                continue;
            }
        }
        const auto field = std::find_if(fields.begin(), fields.end(), [&](const auto& f) { return key == f.key; });
        if (!value.is_number()) return false;
        if (field == fields.end()) {
            if constexpr (std::is_same_v<Settings, SnowSettings>) {
                if (key == "fall_speed_percent" && snow_speed) {
                    if (!value.is_number_integer() || value < 0 || value > max_snow_fall_speed_percent) return false;
                    *snow_speed = value.template get<std::uint8_t>();
                    continue;
                }
                const auto it = std::ranges::find_if(snow_flake_fields, [&](const auto& f) { return key == f.key; });
                if (it == snow_flake_fields.end() || !value.is_number_integer() ||
                    value < it->minimum || value > it->maximum) return false;
                settings.*(it->member) = value.template get<std::uint8_t>();
                continue;
            }
            if constexpr (requires { settings.parameters; }) {
                if (settings.set(key, value.template get<float>())) continue;
            }
            return false;
        }
        const double x = value.template get<double>();
        if (!(x >= field->minimum && x <= field->maximum)) return false;
        settings.*(field->member) = static_cast<float>(x);
    }
    return true;
}

// Omitted properties retain their previous values. Invalid patches are atomic.
inline bool read_weather(const nlohmann::json& source, WeatherSettings& target, SnowCoverSettings* cover = nullptr) {
    SnowCoverSettings next_cover = cover ? *cover : SnowCoverSettings{};
    if (!source.is_object()) return false;
    WeatherSettings next = target;
    for (const auto& [key, value] : source.items()) {
        if (key == "sea_state") {
            if (!value.is_number() || !(value.template get<double>() >= 0 && value.template get<double>() <= 1)) return false;
            next.sea_state = value.get<float>();
        } else if (key == "transition_seconds") {
            if (!value.is_number() || value.template get<double>() < 0 || value.template get<double>() > 86400) return false;
            next.transition_seconds = value.get<float>();
        } else if (key == "starlight") {
            if (!value.is_boolean()) return false;
            next.starlight = value.get<bool>();
        } else if (key == "starlight_percent" || key == "star_brightness_percent" || key == "milky_way_percent") {
            if (!value.is_number_integer() || value < 0 || value > 100) return false;
            const auto percent = value.get<std::uint8_t>();
            if (key == "starlight_percent") next.stars.fill = percent;
            else if (key == "star_brightness_percent") next.stars.brightness = percent;
            else next.stars.milky_way = percent;
        } else if (key == "clouds" && value.is_object()) {
            if (!read_weather_fields(value, next.clouds, cloud_fields)) return false;
        } else if (key == "moon" && value.is_object()) {
            if (!read_weather_fields(value, next.moon, moon_fields)) return false;
        } else if (key == "storm" && value.is_object()) {
            if (!read_weather_fields(value, next.storm, storm_fields)) return false;
        } else if (key == "snow_cover" && cover && value.is_object()) {
            if (!read_weather_fields(value, next_cover, snow_cover_fields)) return false;
        } else if (key == "snow" && value.is_object()) {
            if (!read_weather_fields(value, next.snow, snow_fields, &next.rain.snow_fall_speed_percent)) return false;
        } else if (key == "rain" && value.is_object()) {
            if (!read_weather_fields(value, next.rain, rain_fields)) return false;
        } else return false;
    }
    if (!valid_weather(next)) return false;
    if (cover) *cover = next_cover;
    target = next;
    return true;
}
} // namespace nane
