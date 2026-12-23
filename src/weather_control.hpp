#pragma once

#include "renderer.hpp"
#include "weather_json.hpp"
#include "water_json.hpp"

namespace nane {

// Called on the render thread by both stdio hosts. The editor supplies its
// normal undo checkpoint immediately before committing an authored change.
template<class BeforeEdit>
bool apply_weather_command(const nlohmann::json& request, SceneDocument& scene,
                           Renderer& renderer, BeforeEdit before_edit, std::string& error,
                           std::span<const SnowControl> controls = {}) {
    auto patch = request;
    auto next = scene.weather;
    auto cover = scene.snow_cover;
    auto clock = renderer.lighting_settings();
    bool change_clock = false;
    const auto node = scene.node(scene.visible_ocean());
    OceanSettings ocean = node ? node->get().ocean : OceanSettings{};
    bool change_ocean = false;
    if (const auto it = patch.find("ocean"); it != patch.end()) {
        if (!node) { error = "Add a visible ocean to the scene first"; return false; }
        if (!it->is_object()) { error = "ocean must be an object"; return false; }
        for (const auto& [key, value] : it->items()) {
            const auto matches = [&](const WaterField& f) { return key == f.key; };
            if (key != "color" && key != "auto_wave_variation" && std::ranges::none_of(water_fields,matches) &&
                std::ranges::none_of(ocean_fields,matches)) { error = "Unknown ocean field: " + key; return false; }
        }
        if (!read_water(*it, ocean, false)) { error = "Invalid ocean parameters"; return false; }
        change_ocean = ocean != node->get().ocean;
        patch.erase(it);
    }
    if (auto it = patch.find("hour"); it != patch.end()) {
        if (!it->is_number() || !(it->get<double>() >= 0 && it->get<double>() < 24)) {
            error = "hour must be in [0, 24)";
            return false;
        }
        clock.hour = it->get<double>();
        change_clock = true;
        patch.erase(it);
    }
    if (auto it = patch.find("cycle"); it != patch.end()) {
        if (!it->is_boolean()) { error = "cycle must be a boolean"; return false; }
        clock.cycle = it->get<bool>();
        change_clock = true;
        patch.erase(it);
    }
    if (auto it = patch.find("day_seconds"); it != patch.end()) {
        if (!it->is_number() || !(it->get<double>() >= 1 && it->get<double>() <= 864000)) {
            error = "day_seconds must be in [1, 864000]";
            return false;
        }
        clock.day_seconds = it->get<double>();
        change_clock = true;
        patch.erase(it);
    }
    if (!patch.contains("sea_state") && patch.contains("storm") && patch["storm"].is_object() &&
        patch["storm"].contains("enabled") && patch["storm"]["enabled"] == true)
        next.sea_state = 1.0F;
    if (!read_weather(patch, next, &cover)) { error = "Invalid weather parameters"; return false; }
    if (patch.contains("snow_cover")) {
        for (const auto& [key, value] : patch.at("snow_cover").items()) {
            if (key == "enabled" || key == "automatic" ||
                std::ranges::any_of(snow_cover_fields, [&](const auto& f){ return key == f.key; })) continue;
            const auto it = std::ranges::find_if(controls, [&](const auto& f){ return key == f.key; });
            if (it == controls.end() || value < it->minimum || value > it->maximum) {
                error = "Invalid project snow parameter: " + key;
                return false;
            }
        }
    }
    if ((next.clouds.enabled || next.rain.enabled || next.snow.enabled) && !renderer.fog_supported()) {
        error = "Clouds and precipitation require sampled depth and HDR blending";
        return false;
    }
    if (change_clock) clock.dynamic = true;
    const bool follow_scene = patch.contains("storm") && patch["storm"].contains("enabled");
    if (!change_clock && !change_ocean && next == scene.weather && cover == scene.snow_cover) {
        if (follow_scene) renderer.thunderstorm().set_override(std::nullopt);
        return true;
    }
    if (change_clock && !renderer.set_lighting_settings(clock)) {
        error = "Dynamic daylight is unavailable";
        return false;
    }
    before_edit();
    if (change_ocean) {
        node->get().ocean = ocean;
        renderer.set_ocean_surface(ocean);
    }
    if (change_clock) scene.lighting = clock;
    scene.weather = next;
    scene.snow_cover = cover;
    if (cover.enabled && scene.snow_surface.enabled) {
        scene.snow_surface.enabled = false;
        scene.mark_content_changed();
    }
    renderer.set_weather(next);
    if (follow_scene) renderer.thunderstorm().set_override(std::nullopt);
    return true;
}

inline nlohmann::json weather_state(const SceneDocument& scene, const Renderer& renderer,
                                    std::span<const SnowControl> controls = {}) {
    auto result = weather_json(scene.weather);
    result["snow_cover"] = snow_cover_json(scene.snow_cover);
    for (const auto& control : controls)
        result["snow_cover"][control.key] = scene.snow_cover.value(control);
    const auto& channels = renderer.weather().channels();
    result["providers"] = {{"weather", renderer.weather().available()}, {"storm", renderer.thunderstorm().available()}, {"clouds", channels.clouds != nullptr},
                           {"snow", channels.snow != nullptr}, {"rain", channels.rain != nullptr}};
    result["current_clouds"] = weather_json({renderer.current_clouds()})["clouds"];
    result["active"] = renderer.clouds_active();
    result["wind_offset"] = {renderer.weather().offset_x(), renderer.weather().offset_z()};
    const auto ocean = scene.node(scene.visible_ocean());
    result["ocean"] = ocean ? water_json(ocean->get().ocean, false) : nlohmann::json(nullptr);
    result["current_sea_state"] = renderer.weather().sea_state();
    if (ocean) result["current_wave_variation"] = ocean_at_sea_state(ocean->get().ocean, renderer.weather().sea_state()).wave_variation;
    result["water_time"] = renderer.weather().water_clock();
    result["current_storm"] = storm_json(renderer.current_storm());
    result["current_rain"] = rain_json(renderer.weather().rain());
    result["current_snow"] = snow_json(renderer.weather().snow(), renderer.weather().rain().snow_fall_speed_percent);
    result["current_moon"] = moon_json(renderer.weather().moon());
    if (renderer.weather().moon().enabled) {
        const auto pose = observe_moon(renderer.weather().moon(), renderer.lighting_settings(), renderer.solar_orbit());
        result["current_moon"]["azimuth"] = pose.azimuth;
        result["current_moon"]["elevation"] = pose.elevation;
        result["current_moon"]["illuminated_fraction"] = pose.illuminated_fraction;
    }
    result["snow_active"] = renderer.snow_active();
    result["snow_offset"] = renderer.weather().snow_offset();
    result["rain_active"] = renderer.rain_active();
    result["surface_wetness"] = renderer.weather().wetness();
    result["storm_running"] = renderer.thunderstorm().running();
    result["discharges"] = renderer.thunderstorm().sequence();
    result["flash"] = renderer.thunderstorm().light();
    if (renderer.lighting_settings().dynamic) {
        const auto& orbit = renderer.solar_orbit();
        const auto sun = evaluate_sun(renderer.lighting_settings().hour, orbit).direction_intensity;
        result["current_sun"] = {{"solar_noon", orbit.noon_hour},
            {"elevation", glm::degrees(std::asin(std::clamp(sun.y, -1.F, 1.F)))},
            {"bearing", std::fmod(glm::degrees(std::atan2(sun.x, -sun.z)) + 360.F, 360.F)}};
    }
    result["hour"] = renderer.lighting_settings().hour;
    result["cycle"] = renderer.lighting_settings().cycle;
    result["day_seconds"] = renderer.lighting_settings().day_seconds;
    return result;
}
} // namespace nane
