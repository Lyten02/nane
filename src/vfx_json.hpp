#pragma once
#include "scene_document.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <string_view>

namespace nane {
inline constexpr std::array<std::string_view, 4> decal_patterns{"impact", "footprint", "dirt", "puddle"};
inline constexpr std::array<std::string_view, 5> particle_shapes{"soft", "flame", "cloud", "ribbon", "pollen"};

inline nlohmann::json encode_vfx(const VfxSettings& v, SceneNodeKind kind) {
    if (kind == SceneNodeKind::particle_emitter) {
        const auto shape = static_cast<std::size_t>(v.shape);
        return {{"simulation", v.cpu_simulation ? "cpu" : "gpu"},
                {"particles", v.particles},
                {"lifetime", v.lifetime},
                {"speed", v.speed},
                {"radius", v.radius},
                {"shape", shape < particle_shapes.size() ? particle_shapes.at(shape) : ""},
                {"blend", v.additive ? "additive" : "alpha"},
                {"end_tint", {v.end_tint.r, v.end_tint.g, v.end_tint.b, v.end_tint.a}},
                {"end_size", v.end_size}, {"spread", v.spread}, {"turbulence", v.turbulence},
                {"source_radius", v.source_radius}, {"brightness", v.brightness},
                {"beam_length", v.beam_length}, {"branches", v.branches}, {"seed", v.seed}};
    }
    const auto index = static_cast<std::size_t>(v.pattern);
    return {{"pattern", index < decal_patterns.size() ? decal_patterns.at(index) : ""}};
}

inline bool read_vfx(const nlohmann::json& json, SceneNodeKind kind, VfxSettings& v) {
    if (!json.is_object())
        return false;
    if (kind == SceneNodeKind::projected_decal) {
        if (!json.contains("pattern") || !json["pattern"].is_string())
            return false;
        const std::string_view pattern = json["pattern"].get_ref<const std::string&>();
        for (std::size_t i = 0; i < decal_patterns.size(); ++i) {
            if (pattern == decal_patterns.at(i)) {
                v.pattern = static_cast<DecalPattern>(i);
                return true;
            }
        }
        return false;
    }
    if (kind != SceneNodeKind::particle_emitter || !json.contains("particles") ||
        !json["particles"].is_number_integer() || json["particles"] < 1 || json["particles"] > 4096)
        return false;
    VfxSettings emitter;
    emitter.particles = json["particles"].get<int>();
    if (json.contains("simulation")) {
        if (json["simulation"] != "cpu" && json["simulation"] != "gpu")
            return false;
        emitter.cpu_simulation = json["simulation"] == "cpu";
    }
    auto number = [&](const char* field, float& value) {
        if (!json.contains(field) || !json[field].is_number())
            return false;
        value = json[field].get<float>();
        return true;
    };
    auto optional_integer = [&](const char* field, int maximum, int& out) {
        const auto it = json.find(field);
        if (it == json.end()) return true;
        if (!it->is_number_integer() || *it < 0 || *it > maximum) return false;
        out = it->get<int>();
        return true;
    };
    if (const auto shape = json.find("shape"); shape != json.end()) {
        if (!shape->is_string()) return false;
        const auto it = std::find(particle_shapes.begin(), particle_shapes.end(), shape->get_ref<const std::string&>());
        if (it == particle_shapes.end()) return false;
        emitter.shape = static_cast<ParticleShape>(it - particle_shapes.begin());
    }
    if (const auto blend = json.find("blend"); blend != json.end()) {
        if (*blend != "alpha" && *blend != "additive") return false;
        emitter.additive = *blend == "additive";
    }
    if (const auto tint = json.find("end_tint"); tint != json.end()) {
        if (!tint->is_array() || tint->size() != 4) return false;
        for (int i = 0; i < 4; ++i) {
            if (!(*tint)[i].is_number()) return false;
            emitter.end_tint[i] = (*tint)[i].get<float>();
        }
    }
    if (!number("lifetime", emitter.lifetime) || !number("speed", emitter.speed) ||
        !number("radius", emitter.radius) ||
        (json.contains("end_size") && !number("end_size", emitter.end_size)) ||
        (json.contains("spread") && !number("spread", emitter.spread)) ||
        (json.contains("turbulence") && !number("turbulence", emitter.turbulence)) ||
        (json.contains("source_radius") && !number("source_radius", emitter.source_radius)) ||
        (json.contains("brightness") && !number("brightness", emitter.brightness)) ||
        (json.contains("beam_length") && !number("beam_length", emitter.beam_length)) ||
        !optional_integer("branches", 4, emitter.branches) || !optional_integer("seed", 65535, emitter.seed) ||
        !valid_particle_emitter(emitter)) return false;
    v = emitter;
    return true;
}
} // namespace nane
