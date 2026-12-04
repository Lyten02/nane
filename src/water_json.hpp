#pragma once

#include "ocean_settings.hpp"
#include <nlohmann/json.hpp>

namespace nane {
struct WaterField {
    const char* key;
    float OceanSettings::*member;
    float minimum, maximum;
};
inline constexpr std::array water_fields{
    WaterField{"wave_height", &OceanSettings::wave_height, 0, 10},
    WaterField{"wave_speed", &OceanSettings::wave_speed, 0, 10},
    WaterField{"wave_length", &OceanSettings::wave_length, 1, 200},
    WaterField{"wave_direction_degrees", &OceanSettings::wave_direction_degrees, 0, 360},
    WaterField{"depth", &OceanSettings::depth, 0, 1000},
    WaterField{"transparency", &OceanSettings::transparency, 0, 1},
    WaterField{"shore_reflections", &OceanSettings::shore_reflections, 0, 1},
    WaterField{"foam", &OceanSettings::foam, 0, 1},
    WaterField{"sound_volume", &OceanSettings::sound_volume, 0, 1}
};
inline constexpr std::array ocean_fields{
    WaterField{"wave_variation", &OceanSettings::wave_variation, 0, 1},
    WaterField{"sound_wash", &OceanSettings::sound_wash, 0, 2},
    WaterField{"sound_breakers", &OceanSettings::sound_breakers, 0, 2}
};
inline constexpr std::array inland_fields{
    WaterField{"width", &OceanSettings::width, 0.1F, 10000},
    WaterField{"length", &OceanSettings::length, 0.1F, 10000},
    WaterField{"flow_speed", &OceanSettings::flow_speed, 0, 12},
    WaterField{"bend", &OceanSettings::bend, -3, 3}
};

inline nlohmann::json water_json(const OceanSettings& w, bool inland) {
    nlohmann::json result{{"color", w.color}};
    for (const auto& f : water_fields) result[f.key] = w.*f.member;
    if (inland) {
        for (const auto& f : inland_fields) result[f.key] = w.*f.member;
    } else {
        for (const auto& f : ocean_fields) result[f.key] = w.*f.member;
        result["auto_wave_variation"] = w.auto_wave_variation;
    }
    return result;
}

inline bool read_water(const nlohmann::json& source, OceanSettings& w, bool inland) {
    if (!source.is_object()) return false;
    auto next = w;
    const auto bounded = [](const nlohmann::json& v, float lo, float hi, float& out) {
        if (!v.is_number()) return false;
        const double x = v.get<double>();
        if (!(x >= lo && x <= hi)) return false;
        out = static_cast<float>(x);
        return true;
    };
    if (const auto c = source.find("color"); c != source.end()) {
        if (!c->is_array() || c->size() != 3) return false;
        for (std::size_t i = 0; i < 3; ++i)
            if (!bounded((*c)[i], 0, 1, next.color[i])) return false;
    }
    const auto read = [&](const auto& fields) {
        for (const auto& f : fields) {
            const auto it = source.find(f.key);
            if (it != source.end() && !bounded(*it, f.minimum, f.maximum, next.*f.member)) return false;
        }
        return true;
    };
    if (!inland) {
        if (const auto a = source.find("auto_wave_variation"); a != source.end()) {
            if (!a->is_boolean()) return false;
            next.auto_wave_variation = a->get<bool>();
        }
    }
    if (!read(water_fields) || !(inland ? read(inland_fields) : read(ocean_fields)) || !valid_ocean_settings(next)) return false;
    w = next;
    return true;
}
} // namespace nane
