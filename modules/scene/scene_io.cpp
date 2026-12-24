#include "water_json.hpp"
#include "ocean_bathymetry.hpp"
#include "vfx_json.hpp"
#include "weather_json.hpp"
#include "project_system.hpp"
#include "scene_io.hpp"
#include "model_lod_limits.hpp"
#include "scene_component_json.hpp"
#include "vegetation_layer.hpp"
#include "vegetation_preset.hpp"
#include "object_lod_json.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <type_traits>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nane {
namespace {

using Json = nlohmann::json;

[[nodiscard]] std::string_view serialized_kind(
    const SceneNodeKind kind) noexcept {
    switch (kind) {
    case SceneNodeKind::folder: return "folder";
    case SceneNodeKind::cube: return "cube";
    case SceneNodeKind::model: return "model";
    case SceneNodeKind::vegetation_layer: return "vegetation_layer";
    case SceneNodeKind::vegetation_preset: return "vegetation_preset";
    case SceneNodeKind::ground: return "ground";
    case SceneNodeKind::terrain: return "terrain";
    case SceneNodeKind::camera: return "camera";
    case SceneNodeKind::directional_light:
        return "directional_light";
    case SceneNodeKind::point_light: return "point_light";
    case SceneNodeKind::spot_light: return "spot_light";
    case SceneNodeKind::environment: return "environment";
    case SceneNodeKind::particle_emitter: return "particle_emitter";
    case SceneNodeKind::projected_decal: return "projected_decal";
    case SceneNodeKind::ocean: return "ocean";
    case SceneNodeKind::lake: return "lake";
    case SceneNodeKind::river: return "river";
    case SceneNodeKind::stream: return "stream";
    }
    return "folder";
}

[[nodiscard]] std::optional<SceneNodeKind> parse_kind(
    const std::string_view value) noexcept {
    if (value == "folder") return SceneNodeKind::folder;
    if (value == "cube") return SceneNodeKind::cube;
    if (value == "model") return SceneNodeKind::model;
    if (value == "vegetation_layer") return SceneNodeKind::vegetation_layer;
    if (value == "vegetation_preset") return SceneNodeKind::vegetation_preset;
    if (value == "ground") return SceneNodeKind::ground;
    if (value == "particle_emitter") return SceneNodeKind::particle_emitter;
    if (value == "projected_decal") return SceneNodeKind::projected_decal;
    if (value == "ocean") return SceneNodeKind::ocean;
    if (value == "lake") return SceneNodeKind::lake;
    if (value == "river") return SceneNodeKind::river;
    if (value == "stream") return SceneNodeKind::stream;
    if (value == "terrain") return SceneNodeKind::terrain;
    if (value == "camera") return SceneNodeKind::camera;
    if (value == "directional_light") {
        return SceneNodeKind::directional_light;
    }
    if (value == "point_light") return SceneNodeKind::point_light;
    if (value == "spot_light") return SceneNodeKind::spot_light;
    if (value == "environment") {
        return SceneNodeKind::environment;
    }
    return std::nullopt;
}

template <std::size_t Size>
[[nodiscard]] bool read_float_array(
    const Json& source,
    std::array<float, Size>& output) {
    if (!source.is_array() || source.size() != Size) {
        return false;
    }
    for (std::size_t index = 0U; index < Size; ++index) {
        if (!source[index].is_number()) {
            return false;
        }
        const double value = source[index].get<double>();
        if (!std::isfinite(value) ||
            value < -static_cast<double>(
                        std::numeric_limits<float>::max()) ||
            value > static_cast<double>(
                        std::numeric_limits<float>::max())) {
            return false;
        }
        output[index] = static_cast<float>(value);
    }
    return true;
}

[[nodiscard]] bool read_bounded_float(
    const Json& source,
    const float minimum,
    const float maximum,
    float& output) {
    if (!source.is_number()) {
        return false;
    }
    const double value = source.get<double>();
    if (!std::isfinite(value) ||
        value < static_cast<double>(minimum) ||
        value > static_cast<double>(maximum)) {
        return false;
    }
    output = static_cast<float>(value);
    return true;
}

template <typename T>
[[nodiscard]] bool read_setting(const Json &source, const char *key, T &output,
                                double minimum, double maximum) {
    if (!source.contains(key)) return true;
    const auto &value = source[key];
    if (!value.is_number()) return false;
    const double number = value.get<double>();
    if (!std::isfinite(number) || number < minimum || number > maximum) return false;
    if constexpr (std::is_integral_v<T>) {
        if (!value.is_number_integer()) return false;
    }
    output = static_cast<T>(number);
    return true;
}

[[nodiscard]] bool read_probe_volume(const Json& json, BakedProbeVolume& volume) {
    if (!json.is_object() || !json.contains("dimensions") || !json.contains("samples") ||
        !json.contains("minimum") || !json.contains("maximum") ||
        !read_float_array(json.at("minimum"), volume.minimum) ||
        !read_float_array(json.at("maximum"), volume.maximum)) return false;
    if (json.contains("enabled")) {
        if (!json.at("enabled").is_boolean()) return false;
        volume.enabled = json.at("enabled").get<bool>();
    }
    const auto& dims = json.at("dimensions");
    if (!dims.is_array() || dims.size() != 3) return false;
    unsigned count = 1;
    for (unsigned i = 0; i < 3; ++i) {
        if (!dims[i].is_number_unsigned() || volume.maximum[i] - volume.minimum[i] < 0.001F)
            return false;
        const auto n = dims[i].get<std::uint64_t>();
        if (n < 2 || n > BakedProbeVolume::capacity / count) return false;
        volume.dimensions[i] = static_cast<unsigned>(n);
        count *= volume.dimensions[i];
    }
    if (json.contains("anchor")) {
        if (!json.at("anchor").is_string()) return false;
        const auto uuid = parse_scene_uuid(json.at("anchor").get<std::string_view>());
        if (!uuid || !*uuid) return false;
        volume.anchor = *uuid;
    }
    const auto& samples = json.at("samples");
    if (!samples.is_array() || samples.size() != count) return false;
    volume.samples.resize(count);
    for (unsigned i = 0; i < count; ++i)
        if (!read_float_array(samples[i], volume.samples[i])) return false;
    return volume.valid();
}

[[nodiscard]] bool read_lighting(const Json &source, LightingSettings &s) {
    if (!source.is_object()) return false;
    if (source.contains("shadow_depth")) {
        if (!source["shadow_depth"].is_string()) return false;
        const auto depth = parse_shadow_depth_format(source["shadow_depth"].get<std::string_view>());
        if (!depth) return false;
        s.shadow_depth = *depth;
    }
    for (const auto &[key, target] : std::array{
             std::pair{"dynamic", &s.dynamic}, std::pair{"voxel_gi", &s.voxel_gi},
             std::pair{"background_gi", &s.background_gi},
             std::pair{"background_clouds", &s.background_clouds},
             std::pair{"background_snow", &s.background_snow},
             std::pair{"cycle", &s.cycle}, std::pair{"cascade_cache", &s.cascade_cache}}) {
        if (source.contains(key)) {
            if (!source[key].is_boolean()) return false;
            *target = source[key].get<bool>();
        }
    }
    if (!s.dynamic) {
        if (!source.contains("voxel_gi")) s.voxel_gi = false;
        if (!source.contains("cycle")) s.cycle = false;
    }
    if ((source.contains("sun_tint") && !read_float_array(source["sun_tint"], s.sun_tint)) ||
        (source.contains("sky_tint") && !read_float_array(source["sky_tint"], s.sky_tint))) return false;
    return read_setting(source, "hour", s.hour, 0, 24) && s.hour < 24 &&
        read_setting(source, "day_seconds", s.day_seconds, 1, 864000) &&
        read_setting(source, "gi_extent", s.gi_extent, 16, 256) &&
        read_setting(source, "gi_distance", s.gi_distance, 0, gi_max_distance) &&
        read_setting(source, "gi_strength", s.gi_strength, 0, 4) &&
        read_setting(source, "sky_intensity", s.sky_intensity, 0, 64) &&
        read_setting(source, "triangle_budget", s.triangle_budget, 1024, 262144) &&
        read_setting(source, "gi_update_hz", s.gi_update_hz, 1, 120) &&
        read_setting(source, "shadow_resolution", s.shadow_resolution, 1024, 8192) &&
        valid_lighting_settings(s);
}

[[nodiscard]] Json lighting_json(const LightingSettings &s) {
    return Json{{"dynamic", s.dynamic}, {"voxel_gi", s.voxel_gi},
                {"background_gi", s.background_gi},
                {"background_clouds", s.background_clouds},
                {"background_snow", s.background_snow}, {"cycle", s.cycle},
                {"hour", s.hour}, {"day_seconds", s.day_seconds}, {"gi_extent", s.gi_extent},
                {"gi_distance", s.gi_distance}, {"gi_strength", s.gi_strength}, {"sky_intensity", s.sky_intensity},
                {"sun_tint", s.sun_tint}, {"sky_tint", s.sky_tint},
                {"triangle_budget", s.triangle_budget},
                {"gi_update_hz", s.gi_update_hz}, {"shadow_resolution", s.shadow_resolution},
                {"shadow_depth", to_token(s.shadow_depth)},
                {"cascade_cache", s.cascade_cache}};
}

[[nodiscard]] bool read_fog(const Json& source, FogSettings& settings) {
    if (!source.is_object()) return false;
    if (source.contains("enabled")) {
        if (!source["enabled"].is_boolean()) return false;
        settings.enabled = source["enabled"].get<bool>();
    }
    if (source.contains("color")) {
        if (!read_float_array(source["color"], settings.color)) return false;
    }
    if (source.contains("filter_light_shafts")) {
        if (!source["filter_light_shafts"].is_boolean()) return false;
        settings.filter_light_shafts = source["filter_light_shafts"].get<bool>();
    }
    return read_setting(source, "sun_directionality", settings.sun_directionality, 0, 90) &&
        read_setting(source, "density", settings.density, 0.0, 1.0) &&
        read_setting(source, "height_falloff", settings.height_falloff, 0.0, 10.0) &&
        read_setting(source, "base_height", settings.base_height, -100'000.0, 100'000.0) &&
        read_setting(source, "start_distance", settings.start_distance, 0.0, 100'000.0) &&
        read_setting(source, "maximum_distance", settings.maximum_distance, 0.0, 100'000.0) &&
        read_setting(source, "maximum_opacity", settings.maximum_opacity, 0.0, 1.0) &&
        read_setting(source, "sun_scattering", settings.sun_scattering, 0.0, 8.0) &&
        valid_fog_settings(settings);
}

[[nodiscard]] Json fog_json(const FogSettings& settings) {
    return Json{
        {"enabled", settings.enabled},
        {"color", settings.color},
        {"density", settings.density},
        {"height_falloff", settings.height_falloff},
        {"base_height", settings.base_height},
        {"start_distance", settings.start_distance},
        {"maximum_distance", settings.maximum_distance},
        {"maximum_opacity", settings.maximum_opacity},
        {"sun_scattering", settings.sun_scattering},
        {"sun_directionality", settings.sun_directionality},
        {"filter_light_shafts", settings.filter_light_shafts},
    };
}

[[nodiscard]] Json collider_json(const ColliderComponent& collider) {
    return Json{
        {"enabled", collider.enabled},
        {"is_trigger", collider.is_trigger},
        {"shape", to_token(collider.shape)},
        {"center_offset",
         {collider.center_offset.x,
          collider.center_offset.y,
          collider.center_offset.z}},
        {"half_extents",
         {collider.half_extents.x,
          collider.half_extents.y,
          collider.half_extents.z}},
        {"radius", collider.radius},
        {"half_height", collider.half_height},
        {"collision_layer", collider.collision_layer},
        {"collision_mask", collider.collision_mask},
    };
}

[[nodiscard]] bool read_collider(
    const Json& source,
    ColliderComponent& collider) {
    if (!source.is_object()) {
        return false;
    }
    for (const auto& [key, _] : source.items()) {
        if (key != "enabled" &&
            key != "is_trigger" &&
            key != "shape" &&
            key != "center_offset" &&
            key != "half_extents" &&
            key != "radius" &&
            key != "half_height" &&
            key != "collision_layer" &&
            key != "collision_mask") {
            return false;
        }
    }
    if (source.contains("enabled")) {
        if (!source["enabled"].is_boolean()) return false;
        collider.enabled = source["enabled"].get<bool>();
    }
    if (source.contains("is_trigger")) {
        if (!source["is_trigger"].is_boolean()) return false;
        collider.is_trigger = source["is_trigger"].get<bool>();
    }
    if (source.contains("shape")) {
        if (!source["shape"].is_string()) return false;
        const auto shape = parse_collider_shape(
            source["shape"].get_ref<const std::string&>());
        if (!shape) return false;
        collider.shape = *shape;
    }
    if (source.contains("center_offset")) {
        std::array<float, 3> offset{};
        if (!read_float_array(source["center_offset"], offset)) {
            return false;
        }
        collider.center_offset = {offset[0], offset[1], offset[2]};
    }
    if (source.contains("half_extents")) {
        std::array<float, 3> extents{};
        if (!read_float_array(source["half_extents"], extents)) {
            return false;
        }
        collider.half_extents = {extents[0], extents[1], extents[2]};
    }
    if (source.contains("radius") &&
        !read_bounded_float(
            source["radius"],
            minimum_collider_dimension,
            maximum_collider_dimension,
            collider.radius)) {
        return false;
    }
    if (source.contains("half_height") &&
        !read_bounded_float(
            source["half_height"],
            0.0F,
            maximum_collider_dimension,
            collider.half_height)) {
        return false;
    }
    if (source.contains("collision_layer")) {
        if (!source["collision_layer"].is_number_unsigned()) {
            return false;
        }
        const auto layer = source["collision_layer"].get<std::uint64_t>();
        if (layer > UINT32_MAX) return false;
        collider.collision_layer = static_cast<std::uint32_t>(layer);
    }
    if (source.contains("collision_mask")) {
        if (!source["collision_mask"].is_number_unsigned()) {
            return false;
        }
        const auto mask = source["collision_mask"].get<std::uint64_t>();
        if (mask > UINT32_MAX) return false;
        collider.collision_mask = static_cast<std::uint32_t>(mask);
    }
    return valid_collider_component(collider);
}

[[nodiscard]] Json rigid_body_json(const RigidBodyComponent& body) {
    return Json{
        {"enabled", body.enabled},
        {"motion_type", to_token(body.motion_type)},
        {"mass", body.mass},
        {"linear_damping", body.linear_damping},
        {"angular_damping", body.angular_damping},
        {"restitution", body.restitution},
        {"friction", body.friction},
        {"gravity_scale", body.gravity_scale},
        {"lock_rotation", body.lock_rotation},
    };
}

[[nodiscard]] bool read_rigid_body(
    const Json& source,
    RigidBodyComponent& body) {
    if (!source.is_object()) {
        return false;
    }
    for (const auto& [key, _] : source.items()) {
        if (key != "enabled" &&
            key != "motion_type" &&
            key != "mass" &&
            key != "linear_damping" &&
            key != "angular_damping" &&
            key != "restitution" &&
            key != "friction" &&
            key != "gravity_scale" &&
            key != "lock_rotation") {
            return false;
        }
    }
    if (source.contains("enabled")) {
        if (!source["enabled"].is_boolean()) return false;
        body.enabled = source["enabled"].get<bool>();
    }
    if (source.contains("lock_rotation")) {
        if (!source["lock_rotation"].is_boolean()) return false;
        body.lock_rotation = source["lock_rotation"].get<bool>();
    }
    if (source.contains("motion_type")) {
        if (!source["motion_type"].is_string()) return false;
        const auto motion = parse_rigid_body_motion_type(
            source["motion_type"].get_ref<const std::string&>());
        if (!motion) return false;
        body.motion_type = *motion;
    }
    if (source.contains("mass") &&
        !read_bounded_float(
            source["mass"],
            minimum_rigid_body_mass,
            maximum_rigid_body_mass,
            body.mass)) {
        return false;
    }
    if (source.contains("linear_damping") &&
        !read_bounded_float(
            source["linear_damping"],
            0.0F,
            maximum_rigid_body_damping,
            body.linear_damping)) {
        return false;
    }
    if (source.contains("angular_damping") &&
        !read_bounded_float(
            source["angular_damping"],
            0.0F,
            maximum_rigid_body_damping,
            body.angular_damping)) {
        return false;
    }
    if (source.contains("restitution") &&
        !read_bounded_float(
            source["restitution"], 0.0F, 1.0F, body.restitution)) {
        return false;
    }
    if (source.contains("friction") &&
        !read_bounded_float(
            source["friction"],
            0.0F,
            maximum_rigid_body_friction,
            body.friction)) {
        return false;
    }
    if (source.contains("gravity_scale") &&
        !read_bounded_float(
            source["gravity_scale"],
            -maximum_rigid_body_gravity_scale,
            maximum_rigid_body_gravity_scale,
            body.gravity_scale)) {
        return false;
    }
    return valid_rigid_body_component(body);
}

[[nodiscard]] Json prefab_instance_json(
    const PrefabInstanceComponent& instance) {
    return Json{
        {"prefab_path", std::string(instance.path_view())},
        {"source_node_uuid", format_scene_uuid(instance.source_node_uuid)},
        {"is_prefab_root", instance.is_prefab_root},
    };
}

[[nodiscard]] bool read_prefab_instance(
    const Json& source,
    PrefabInstanceComponent& instance) {
    if (!source.is_object() ||
        source.size() != 3U ||
        !source.contains("prefab_path") ||
        !source["prefab_path"].is_string() ||
        !source.contains("source_node_uuid") ||
        !source["source_node_uuid"].is_string() ||
        !source.contains("is_prefab_root") ||
        !source["is_prefab_root"].is_boolean()) {
        return false;
    }
    const auto uuid = parse_scene_uuid(
        source["source_node_uuid"].get_ref<const std::string&>());
    if (!uuid) {
        return false;
    }
    PrefabInstanceComponent parsed{};
    if (!parsed.set_path(
            source["prefab_path"].get_ref<const std::string&>())) {
        return false;
    }
    parsed.source_node_uuid = *uuid;
    parsed.is_prefab_root = source["is_prefab_root"].get<bool>();
    if (!valid_prefab_instance_component(parsed)) {
        return false;
    }
    instance = parsed;
    return true;
}

[[nodiscard]] Json audio_source_json(const AudioSourceComponent& src) {
    return Json{
        {"enabled", src.enabled},
        {"asset_path", std::string(src.path_view())},
        {"bus", to_token(src.bus)},
        {"volume", src.volume},
        {"pitch", src.pitch},
        {"volume_variance", src.volume_variance},
        {"pitch_variance", src.pitch_variance},
        {"spatial", src.spatial},
        {"loop", src.loop},
        {"play_on_start", src.play_on_start},
        {"streaming", src.streaming},
        {"occlusion", src.occlusion},
        {"attenuation", to_token(src.attenuation)},
        {"min_distance", src.min_distance},
        {"max_distance", src.max_distance},
        {"rolloff", src.rolloff},
        {"doppler_factor", src.doppler_factor},
        {"inner_cone_degrees", src.inner_cone_degrees},
        {"outer_cone_degrees", src.outer_cone_degrees},
        {"outer_cone_gain", src.outer_cone_gain},
    };
}

[[nodiscard]] bool read_audio_source(
    const Json& source,
    AudioSourceComponent& out_src) {
    if (!source.is_object()) return false;
    for (const auto& [key, _] : source.items()) {
        if (key != "enabled" &&
            key != "asset_path" &&
            key != "bus" &&
            key != "volume" &&
            key != "pitch" &&
            key != "volume_variance" &&
            key != "pitch_variance" &&
            key != "spatial" &&
            key != "loop" &&
            key != "play_on_start" &&
            key != "streaming" &&
            key != "occlusion" &&
            key != "attenuation" &&
            key != "min_distance" &&
            key != "max_distance" &&
            key != "rolloff" &&
            key != "doppler_factor" &&
            key != "inner_cone_degrees" &&
            key != "outer_cone_degrees" &&
            key != "outer_cone_gain") {
            return false;
        }
    }
    AudioSourceComponent parsed{};
    if (source.contains("enabled")) {
        if (!source["enabled"].is_boolean()) return false;
        parsed.enabled = source["enabled"].get<bool>();
    }
    if (source.contains("asset_path")) {
        if (!source["asset_path"].is_string() ||
            !parsed.set_path(source["asset_path"].get_ref<const std::string&>())) {
            return false;
        }
    }
    if (source.contains("bus")) {
        if (!source["bus"].is_string()) return false;
        const auto bus = parse_audio_bus_id(
            source["bus"].get_ref<const std::string&>());
        if (!bus) return false;
        parsed.bus = *bus;
    }
    if (source.contains("attenuation")) {
        if (!source["attenuation"].is_string()) return false;
        const auto att = parse_audio_attenuation_model(
            source["attenuation"].get_ref<const std::string&>());
        if (!att) return false;
        parsed.attenuation = *att;
    }
    const auto read_bool = [&](const char* k, bool& dst) {
        if (!source.contains(k)) return true;
        if (!source[k].is_boolean()) return false;
        dst = source[k].get<bool>();
        return true;
    };
    if (!read_bool("spatial", parsed.spatial) ||
        !read_bool("loop", parsed.loop) ||
        !read_bool("play_on_start", parsed.play_on_start) ||
        !read_bool("streaming", parsed.streaming) ||
        !read_bool("occlusion", parsed.occlusion)) {
        return false;
    }
    if ((source.contains("volume") &&
         !read_bounded_float(source["volume"], 0.0F, 4.0F, parsed.volume)) ||
        (source.contains("pitch") &&
         !read_bounded_float(source["pitch"], 0.25F, 4.0F, parsed.pitch)) ||
        (source.contains("volume_variance") &&
         !read_bounded_float(
             source["volume_variance"], 0.0F, 1.0F, parsed.volume_variance)) ||
        (source.contains("pitch_variance") &&
         !read_bounded_float(
             source["pitch_variance"], 0.0F, 1.0F, parsed.pitch_variance)) ||
        (source.contains("min_distance") &&
         !read_bounded_float(
             source["min_distance"], 0.05F, 10'000.0F, parsed.min_distance)) ||
        (source.contains("max_distance") &&
         !read_bounded_float(
             source["max_distance"], 0.05F, 100'000.0F, parsed.max_distance)) ||
        (source.contains("rolloff") &&
         !read_bounded_float(source["rolloff"], 0.01F, 16.0F, parsed.rolloff)) ||
        (source.contains("doppler_factor") &&
         !read_bounded_float(
             source["doppler_factor"], 0.0F, 5.0F, parsed.doppler_factor)) ||
        (source.contains("inner_cone_degrees") &&
         !read_bounded_float(
             source["inner_cone_degrees"],
             0.0F,
             360.0F,
             parsed.inner_cone_degrees)) ||
        (source.contains("outer_cone_degrees") &&
         !read_bounded_float(
             source["outer_cone_degrees"],
             0.0F,
             360.0F,
             parsed.outer_cone_degrees)) ||
        (source.contains("outer_cone_gain") &&
         !read_bounded_float(
             source["outer_cone_gain"], 0.0F, 1.0F, parsed.outer_cone_gain))) {
        return false;
    }
    if (!valid_audio_source_component(parsed)) {
        return false;
    }
    out_src = parsed;
    return true;
}

[[nodiscard]] Json audio_listener_json(const AudioListenerComponent& listener) {
    return Json{
        {"enabled", listener.enabled},
        {"volume_scale", listener.volume_scale},
        {"doppler_scale", listener.doppler_scale},
    };
}

[[nodiscard]] bool read_audio_listener(
    const Json& source,
    AudioListenerComponent& out_listener) {
    if (!source.is_object()) return false;
    for (const auto& [key, _] : source.items()) {
        if (key != "enabled" &&
            key != "volume_scale" &&
            key != "doppler_scale") {
            return false;
        }
    }
    AudioListenerComponent parsed{};
    if (source.contains("enabled")) {
        if (!source["enabled"].is_boolean()) return false;
        parsed.enabled = source["enabled"].get<bool>();
    }
    if ((source.contains("volume_scale") &&
         !read_bounded_float(
             source["volume_scale"], 0.0F, 4.0F, parsed.volume_scale)) ||
        (source.contains("doppler_scale") &&
         !read_bounded_float(
             source["doppler_scale"], 0.0F, 5.0F, parsed.doppler_scale)) ||
        !valid_audio_listener_component(parsed)) {
        return false;
    }
    out_listener = parsed;
    return true;
}

[[nodiscard]] Json reverb_zone_json(const AudioReverbZoneComponent& zone) {
    return Json{
        {"enabled", zone.enabled},
        {"inner_radius", zone.inner_radius},
        {"outer_radius", zone.outer_radius},
        {"wet_level", zone.wet_level},
        {"decay_seconds", zone.decay_seconds},
        {"damping", zone.damping},
    };
}

[[nodiscard]] bool read_reverb_zone(
    const Json& source,
    AudioReverbZoneComponent& out_zone) {
    if (!source.is_object()) return false;
    for (const auto& [key, _] : source.items()) {
        if (key != "enabled" &&
            key != "inner_radius" &&
            key != "outer_radius" &&
            key != "wet_level" &&
            key != "decay_seconds" &&
            key != "damping") {
            return false;
        }
    }
    AudioReverbZoneComponent parsed{};
    if (source.contains("enabled")) {
        if (!source["enabled"].is_boolean()) return false;
        parsed.enabled = source["enabled"].get<bool>();
    }
    if ((source.contains("inner_radius") &&
         !read_bounded_float(
             source["inner_radius"], 0.1F, 10'000.0F, parsed.inner_radius)) ||
        (source.contains("outer_radius") &&
         !read_bounded_float(
             source["outer_radius"], 0.1F, 100'000.0F, parsed.outer_radius)) ||
        (source.contains("wet_level") &&
         !read_bounded_float(
             source["wet_level"], 0.0F, 1.0F, parsed.wet_level)) ||
        (source.contains("decay_seconds") &&
         !read_bounded_float(
             source["decay_seconds"], 0.1F, 20.0F, parsed.decay_seconds)) ||
        (source.contains("damping") &&
         !read_bounded_float(source["damping"], 0.0F, 1.0F, parsed.damping)) ||
        !valid_audio_reverb_zone_component(parsed)) {
        return false;
    }
    out_zone = parsed;
    return true;
}

[[nodiscard]] bool replace_scene_file(
    const std::filesystem::path& temporary,
    const std::filesystem::path& destination,
    std::string& error) {
#if defined(_WIN32)
    if (MoveFileExW(
            temporary.c_str(),
            destination.c_str(),
            MOVEFILE_REPLACE_EXISTING |
                MOVEFILE_WRITE_THROUGH) == 0) {
        error =
            "Unable to replace the scene file (Win32 error " +
            std::to_string(GetLastError()) +
            "). The complete temporary file was retained.";
        return false;
    }
    return true;
#else
    std::error_code filesystem_error;
    std::filesystem::rename(
        temporary, destination, filesystem_error);
    if (filesystem_error) {
        error =
            "Unable to replace the scene file. The complete temporary "
            "file was retained.";
        return false;
    }
    return true;
#endif
}

} // namespace

bool save_scene_file(
    const SceneDocument& scene,
    const std::filesystem::path& destination,
    std::string& error) {
    error.clear();
    if (destination.empty()) {
        error = "Scene destination is empty.";
        return false;
    }

    try {
    std::error_code filesystem_error;
    const std::filesystem::path parent =
        destination.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(
            parent, filesystem_error);
        if (filesystem_error) {
            error = "Unable to create the scene directory.";
            return false;
        }
    }

    std::vector<SceneNodeRecord> records;
    scene.build_node_records(records);
    if (records.size() > max_scene_nodes) {
        error = "Scene exceeds the bounded node capacity.";
        return false;
    }
    std::uint32_t local_light_count = 0U;
    for (const SceneNodeRecord& record : records) {
        if (!record.uuid) {
            error = "Scene node UUID is missing.";
            return false;
        }
        if (record.collider && !valid_collider_component(*record.collider)) {
            error = "Scene collider component values are invalid.";
            return false;
        }
        if (record.rigid_body &&
            !valid_rigid_body_component(*record.rigid_body)) {
            error = "Scene rigid body component values are invalid.";
            return false;
        }
        if (record.prefab_instance &&
            !valid_prefab_instance_component(*record.prefab_instance)) {
            error = "Scene prefab instance component values are invalid.";
            return false;
        }
        if (record.nav_obstacle &&
            !valid_nav_obstacle_component(*record.nav_obstacle)) {
            error = "Scene nav_obstacle component values are invalid.";
            return false;
        }
        if (record.off_mesh_link &&
            !valid_off_mesh_link_component(*record.off_mesh_link)) {
            error = "Scene off_mesh_link component values are invalid.";
            return false;
        }
        if (record.npc_ai &&
            !valid_npc_ai_component(*record.npc_ai)) {
            error = "Scene npc_ai component values are invalid.";
            return false;
        }
        const SceneNode& node = record.value;
        if (water_kind(node.kind) && !valid_ocean_settings(node.ocean)) {
            error = "Scene ocean settings are invalid.";
            return false;
        }
        if (static_cast<std::uint32_t>(node.material.subsurface_profile) >
                maximum_subsurface_profile ||
            !std::isfinite(node.material.subsurface_strength) ||
            node.material.subsurface_strength < 0.0F ||
            node.material.subsurface_strength > 1.0F) {
            error = "Scene subsurface material values are invalid.";
            return false;
        }
        if ((uses_model_asset(node.kind) &&
             !valid_scene_asset_path(node.asset_path)) ||
            (!uses_model_asset(node.kind) &&
             !node.asset_path.empty())) {
            error =
                "Scene model asset path is invalid or assigned to "
                "a non-model node.";
            return false;
        }
        if (node.kind == SceneNodeKind::point_light ||
            node.kind == SceneNodeKind::spot_light) {
            ++local_light_count;
            const PunctualLightType type = node.kind == SceneNodeKind::spot_light
                ? PunctualLightType::spot
                : PunctualLightType::point;
            if (local_light_count > maximum_local_lights ||
                !valid_punctual_light(node.light, type)) {
                error = "Scene local lights exceed the bounded photometric contract.";
                return false;
            }
        }
    }

    Json metadata{{"format", "nane_scene"}, {"version", scene_file_version}};
    if (!scene.diagnostic_hud) metadata["diagnostic_hud"] = false;
    if (scene.startup_camera) {
        // Deleting the selected camera restores the legacy start, never a reused slot.
        if (scene.valid(scene.startup_camera)) {
            if (!scene.startup_camera_pose()) {
                error = "Scene startup camera must reference a camera with a finite world pose.";
                return false;
            }
            for (std::size_t index = 0; index < records.size(); ++index)
                if (records[index].id == scene.startup_camera) metadata["startup_camera"] = index;
        }
    }
    if (!scene.snow_surface.valid()) {
        error = "Invalid snow surface dimensions or depth.";
        return false;
    }
    if (scene.snow_surface != SnowSurfaceSettings{}) {
        const auto& s = scene.snow_surface;
        metadata["snow_surface"] = {{"enabled", s.enabled}, {"center", s.center}, {"size", s.size}, {"depth", s.depth}};
    }
    if (!valid_weather(scene.weather) || !valid_snow_cover(scene.snow_cover) ||
        (scene.snow_cover.enabled && scene.snow_surface.enabled)) {
        error = "Invalid scene weather settings.";
        return false;
    }
    if (scene.weather != WeatherSettings{}) metadata["weather"] = weather_json(scene.weather);
    if (scene.snow_cover != SnowCoverSettings{}) metadata["weather"]["snow_cover"] = snow_cover_json(scene.snow_cover);
    if (const auto& floor = scene.ocean_bathymetry) {
        if (!floor->valid()) {
            error = "Invalid ocean bathymetry bounds.";
            return false;
        }
        metadata["ocean_bathymetry"] = {{"origin_xz", floor->origin_xz}, {"size_xz", floor->size_xz},
            {"datum_y", floor->datum_y}, {"samples_cm", floor->samples_cm}};
    }
    if (scene.baked_probe_volume) {
        const auto& v = *scene.baked_probe_volume;
        if (!v.valid()) {
            error = "Invalid baked light probe volume.";
            return false;
        }
        auto& json = metadata["baked_probe_volume"];
        json = {{"enabled", v.enabled}, {"minimum", v.minimum}, {"maximum", v.maximum},
                {"dimensions", v.dimensions}, {"samples", v.samples}};
        if (v.anchor) json["anchor"] = format_scene_uuid(v.anchor);
    }
    if (scene.lighting) {
        if (!valid_lighting_settings(*scene.lighting) || scene.lighting->hour < 0 ||
            scene.lighting->hour >= 24) {
            error = "Scene lighting settings are invalid.";
            return false;
        }
        metadata["lighting"] = lighting_json(*scene.lighting);
    }
    const auto type = effective_impostor_type(scene.impostor_type, scene.spherical_impostors);
    if (type == ImpostorType::spherical) metadata["spherical_impostors"] = true;
    else if (is_card(type) || type == ImpostorType::per_model)
        metadata["impostor_type"] = impostor_names[static_cast<unsigned>(type)];
    if (static_cast<unsigned>(scene.impostor_quality) >= impostor_quality_names.size()) {
        error = "Invalid impostor quality.";
        return false;
    }
    if (scene.impostor_quality != ImpostorQuality::automatic)
        metadata["impostor_quality"] = impostor_quality_names[static_cast<unsigned>(scene.impostor_quality)];
    if (scene.model_impostors.size() > max_scene_nodes) {
        error = "Too many per-model impostor settings.";
        return false;
    }
    for (const auto& [path, choice] : scene.model_impostors) {
        if (!valid_scene_asset_path(path) || choice >= ImpostorType::per_model) {
            error = "Invalid per-model impostor setting.";
            return false;
        }
        metadata["model_impostors"][path] = impostor_names[static_cast<unsigned>(choice)];
    }
    if (scene.impostor_diameter_pixels != default_impostor_diameter_pixels) {
        if (!valid_impostor_diameter_pixels(scene.impostor_diameter_pixels)) {
            error = "Impostor switch diameter must be between 8 and 256 pixels.";
            return false;
        }
        metadata["impostor_diameter_pixels"] = scene.impostor_diameter_pixels;
    }
    if (scene.foliage_alpha != FoliageAlphaSettings{}) {
        if (!valid_foliage_alpha_distance(scene.foliage_alpha.distance_m)) {
            error = "Foliage alpha distance must be between 1 and 5000 meters.";
            return false;
        }
        metadata["foliage_alpha"] = {{"mode", to_token(scene.foliage_alpha.mode)}, {"distance_m", scene.foliage_alpha.distance_m}};
    }
    if (scene.vegetation_aa) metadata["vegetation_aa"] = true;
    if (scene.lod_error_pixels) {
        if (!valid_lod_error_pixels(*scene.lod_error_pixels)) {
            error = "Scene LOD error must be between 0.1 and 8 pixels.";
            return false;
        }
        metadata["cluster_error_pixels"] = *scene.lod_error_pixels;
    }
    if (scene.lod_fade) {
        const auto token = to_token(*scene.lod_fade);
        if (!parse_lod_fade_pattern(token)) {
            error = "Scene LOD fade pattern is invalid.";
            return false;
        }
        metadata["lod_fade"] = token;
    }
    if (scene.tone_mapper) {
        if (*scene.tone_mapper != ToneMapper::reinhard &&
            *scene.tone_mapper != ToneMapper::gt7) {
            error = "Scene tone mapper is invalid.";
            return false;
        }
        metadata["tone_mapper"] = to_token(*scene.tone_mapper);
    }
    if (scene.subsurface) {
        if (*scene.subsurface != SubsurfaceMode::off &&
            *scene.subsurface != SubsurfaceMode::full_resolution) {
            error = "Scene subsurface mode is invalid.";
            return false;
        }
        metadata["subsurface"] = to_token(*scene.subsurface);
    }
    if (scene.exposure) {
        const auto& e = *scene.exposure;
        if (!valid_exposure_settings(e)) {
            error = "Scene exposure settings are invalid.";
            return false;
        }
        metadata["exposure"] = Json{
            {"mode", to_token(e.mode)}, {"metering", to_token(e.metering)},
            {"compensation_ev", e.compensation_ev}, {"minimum_ev", e.minimum_ev},
            {"maximum_ev", e.maximum_ev},
            {"low_percentile", e.low_percentile}, {"high_percentile", e.high_percentile},
            {"brighten_seconds", e.brighten_seconds}, {"darken_seconds", e.darken_seconds}};
    }
    if (scene.sublevels.size() > max_sublevels) { error = "Too many sublevels."; return false; }
    for (auto it = scene.sublevels.begin(); it != scene.sublevels.end(); ++it) {
        const auto& level = *it;
        if (std::any_of(scene.sublevels.begin(), it, [&](const auto& other) { return other.scene_path == level.scene_path; }) ||
            !valid_project_scene_relative_path(level.scene_path) || !std::isfinite(level.radius) ||
            level.radius <= 0 || level.radius > 100000 || !std::isfinite(level.center.x) ||
            !std::isfinite(level.center.y) || !std::isfinite(level.center.z)) {
            error = "Invalid sublevel reference."; return false;
        }
        metadata["sublevels"].push_back({{"scene",level.scene_path},{"center",{level.center.x,level.center.y,level.center.z}},
            {"radius",level.radius}});
    }
    if (scene.fog) {
        if (!valid_fog_settings(*scene.fog)) {
            error = "Scene fog settings are invalid.";
            return false;
        }
        metadata["fog"] = fog_json(*scene.fog);
    }

    std::filesystem::path temporary = destination;
    temporary += ".tmp";
    std::ofstream output(
        temporary,
        std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "Unable to open the temporary scene file.";
        return false;
    }

    auto header = metadata.dump();
    header.pop_back();
    output << header << ",\"nodes\":[";
    for (std::size_t index = 0U;
         index < records.size();
         ++index) {
        const SceneNodeRecord& record = records[index];
        const SceneNode& node = record.value;
        const PbrMaterial material =
            sanitize_pbr_material(node.material);
        Json encoded{
            {"uuid", format_scene_uuid(record.uuid)},
            {"name", node.name},
            {"kind", std::string(serialized_kind(node.kind))},
            {"visible", node.visible},
            {"expanded", node.expanded},
            {"transform",
             {
                 {"translation",
                  {node.transform.translation.x,
                   node.transform.translation.y,
                   node.transform.translation.z}},
                 {"rotation_degrees",
                  {node.transform.rotation_degrees.x,
                   node.transform.rotation_degrees.y,
                   node.transform.rotation_degrees.z}},
                 {"scale",
                  {node.transform.scale.x,
                   node.transform.scale.y,
                   node.transform.scale.z}},
            }},
            {"color",
             {material.base_color.x,
              material.base_color.y,
              material.base_color.z,
              material.base_color.w}},
            {"pbr",
             {
                 {"metallic", material.metallic},
                 {"roughness", material.roughness},
                 {"ior", material.ior},
                 {"model", to_token(material.model)},
                 {"subsurface_profile",
                  to_token(material.subsurface_profile)},
                 {"subsurface_strength",
                  material.subsurface_strength},
                 {"ambient_occlusion",
                  material.ambient_occlusion},
             }},
        };
        encoded["parent"] =
            record.parent_record_index ==
                    invalid_scene_node_index
            ? Json(nullptr)
            : Json(record.parent_record_index);
        if (!write_object_lods(encoded, node)) {
            error = "Invalid object or placement LOD settings.";
            return false;
        }
        if (node.kind == SceneNodeKind::vegetation_preset) {
            if (!node.planting || !node.planting->sources || !valid_planting_controls(*node.planting)) {
                error = "Invalid vegetation preset.";
                return false;
            }
            encoded["planting"] = encode_vegetation_preset(*node.planting);
        }
        if (node.kind == SceneNodeKind::vegetation_layer) {
            if (!node.vegetation || !valid_vegetation_layer(*node.vegetation)) {
                error = "Invalid vegetation layer settings or density mask.";
                return false;
            }
            encoded["vegetation"] = encode_vegetation_layer(*node.vegetation);
        }
        if (uses_model_asset(node.kind)) {
            encoded["asset_path"] = node.asset_path;
            if (node.detail_aa != ObjectAntiAliasing::asset)
                encoded["detail_aa"] = node.detail_aa == ObjectAntiAliasing::coverage ? "coverage" : "off";
        }
        if (node.kind == SceneNodeKind::particle_emitter || node.kind == SceneNodeKind::projected_decal) {
            encoded["vfx"] = encode_vfx(node.vfx, node.kind);
            VfxSettings checked{};
            if (!read_vfx(encoded["vfx"], node.kind, checked)) {
                error = "Invalid visual effect parameters.";
                return false;
            }
        }
        if (water_kind(node.kind)) {
            const bool inland = node.kind != SceneNodeKind::ocean;
            encoded[inland ? "water" : "ocean"] = water_json(node.ocean, inland);
        }
        if (node.kind == SceneNodeKind::point_light ||
            node.kind == SceneNodeKind::spot_light) {
            encoded["light"] = Json{
                {"color", {node.light.color.r, node.light.color.g, node.light.color.b}},
                {"intensity_candela", node.light.intensity_candela},
                {"range", node.light.range},
            };
            if (node.light.night_only) {
                encoded["light"]["night_only"] = true;
            }
            if (!node.light.voxel_gi) encoded["light"]["voxel_gi"] = false;
            if (node.kind == SceneNodeKind::spot_light) {
                if (node.light.cast_shadows) encoded["light"]["cast_shadows"] = true;
                encoded["light"]["inner_cone_degrees"] =
                    node.light.inner_cone_degrees;
                encoded["light"]["outer_cone_degrees"] =
                    node.light.outer_cone_degrees;
            }
        }
        if (record.collider || record.rigid_body || record.prefab_instance ||
            record.audio_source || record.audio_listener ||
            record.reverb_zone || record.animator || record.gameplay ||
            record.ui_marker || record.spline || record.nav_obstacle ||
            record.off_mesh_link || record.npc_ai) {
            Json components = Json::object();
            if (record.collider) {
                components["collider"] = collider_json(*record.collider);
            }
            if (record.rigid_body) {
                components["rigid_body"] = rigid_body_json(*record.rigid_body);
            }
            if (record.prefab_instance) {
                components["prefab_instance"] =
                    prefab_instance_json(*record.prefab_instance);
            }
            if (record.audio_source) {
                components["audio_source"] =
                    audio_source_json(*record.audio_source);
            }
            if (record.audio_listener) {
                components["audio_listener"] =
                    audio_listener_json(*record.audio_listener);
            }
            if (record.reverb_zone) {
                components["reverb_zone"] =
                    reverb_zone_json(*record.reverb_zone);
            }
            if (record.animator) {
                components["animator"] =
                    component_json::animator_to_json(*record.animator);
            }
            if (record.gameplay) {
                components["gameplay"] =
                    component_json::gameplay_to_json(*record.gameplay);
            }
            if (record.ui_marker) {
                components["ui_marker"] =
                    component_json::ui_marker_to_json(*record.ui_marker);
            }
            if (record.spline) {
                components["spline"] =
                    component_json::spline_to_json(*record.spline);
            }
            if (record.nav_obstacle) {
                components["nav_obstacle"] =
                    component_json::nav_obstacle_to_json(*record.nav_obstacle);
            }
            if (record.off_mesh_link) {
                components["off_mesh_link"] =
                    component_json::off_mesh_link_to_json(*record.off_mesh_link);
            }
            if (record.npc_ai) {
                components["npc_ai"] =
                    component_json::npc_ai_to_json(*record.npc_ai);
            }
            encoded["components"] = std::move(components);
        }
        if (index != 0U) {
            output.put(',');
        }
        output << encoded.dump();
        if (!output) {
            error = "Unable to write the complete scene file.";
            output.close();
            return false;
        }
    }
    output << "]}\n";
    output.flush();
    if (!output) {
        error = "Unable to flush the complete scene file.";
        output.close();
        return false;
    }
    output.close();
    if (!output) {
        error = "Unable to close the complete scene file.";
        return false;
    }

    const std::uintmax_t file_size =
        std::filesystem::file_size(
            temporary, filesystem_error);
    if (filesystem_error ||
        file_size == 0U ||
        file_size > maximum_scene_file_bytes) {
        error =
            "Serialized scene is empty or exceeds the 128 MiB safety limit.";
        return false;
    }
    return replace_scene_file(
        temporary, destination, error);
    } catch (const std::exception&) {
        error =
            "Unable to encode the scene as valid UTF-8 JSON.";
        return false;
    }
}

bool load_startup_scene(
    const std::filesystem::path& source,
    SceneDocument& output,
    std::string& error) {
    std::error_code filesystem_error;
    const bool exists = std::filesystem::exists(source, filesystem_error);
    if (filesystem_error) {
        error = "Unable to inspect startup scene: " + filesystem_error.message();
        return false;
    }
    if (exists) {
        return load_scene_file(source, output, error);
    }
    output = SceneDocument::make_default();
    error.clear();
    return true;
}

bool load_scene_file(
    const std::filesystem::path& source,
    SceneDocument& output,
    std::string& error) {
    error.clear();
    std::error_code filesystem_error;
    const std::uintmax_t file_size =
        std::filesystem::file_size(
            source, filesystem_error);
    if (filesystem_error ||
        file_size == 0U ||
        file_size > maximum_scene_file_bytes) {
        error =
            "Scene file is unavailable, empty, or exceeds 128 MiB.";
        return false;
    }

    std::ifstream input(source, std::ios::binary);
    if (!input) {
        error = "Unable to open the scene file.";
        return false;
    }

    try {
        Json root =
            Json::parse(input, nullptr, false);
        if (root.is_discarded() ||
            !root.is_object() ||
            root.value("format", std::string{}) !=
                "nane_scene" ||
            !root.contains("version") ||
            !root["version"].is_number_unsigned() ||
            root["version"].get<std::uint64_t>() !=
                scene_file_version ||
            !root.contains("nodes") ||
            !root["nodes"].is_array()) {
            error = "Scene file header or version is invalid.";
            return false;
        }
        const Json& nodes = root["nodes"];
        if (nodes.size() > max_scene_nodes) {
            error = "Scene file exceeds the bounded node capacity.";
            return false;
        }

        SceneDocument loaded;
        std::vector<SceneNodeId> ids;
        ids.reserve(nodes.size());
        std::uint32_t local_light_count = 0U;
        for (std::size_t index = 0U;
             index < nodes.size();
             ++index) {
            const Json& encoded = nodes[index];
            if (!encoded.is_object() ||
                !encoded.contains("name") ||
                !encoded["name"].is_string() ||
                !encoded.contains("kind") ||
                !encoded["kind"].is_string() ||
                !encoded.contains("parent") ||
                !encoded.contains("visible") ||
                !encoded["visible"].is_boolean() ||
                !encoded.contains("expanded") ||
                !encoded["expanded"].is_boolean() ||
                !encoded.contains("transform") ||
                !encoded["transform"].is_object() ||
                !encoded.contains("color")) {
                error = "Scene node schema is invalid.";
                return false;
            }
            const std::string& name =
                encoded["name"].get_ref<const std::string&>();
            if (name.size() > max_scene_node_name_bytes) {
                error = "Scene node name exceeds 255 bytes.";
                return false;
            }
            const std::string& kind_text =
                encoded["kind"].get_ref<const std::string&>();
            const auto kind = parse_kind(kind_text);
            if (!kind) {
                error = "Scene node kind is unknown.";
                return false;
            }
            std::shared_ptr<const VegetationPreset> planting;
            if (*kind == SceneNodeKind::vegetation_preset &&
                (!encoded.contains("planting") || !(planting = decode_vegetation_preset(encoded["planting"])))) {
                error = "Invalid vegetation preset.";
                return false;
            }
            std::shared_ptr<const VegetationLayer> vegetation;
            if (*kind == SceneNodeKind::vegetation_layer) {
                if (!encoded.contains("vegetation") || !(vegetation = decode_vegetation_layer(encoded["vegetation"]))) {
                    error = "Invalid vegetation layer settings or density mask.";
                    return false;
                }
            }
            ObjectAntiAliasing detail_aa = ObjectAntiAliasing::asset;
            if (const auto aa = encoded.find("detail_aa"); aa != encoded.end()) {
                if (!uses_model_asset(*kind) || !aa->is_string() || (*aa != "off" && *aa != "coverage" && *aa != "asset")) {
                    error = "Unknown object detail_aa setting.";
                    return false;
                }
                if (*aa == "off") detail_aa = ObjectAntiAliasing::off;
                if (*aa == "coverage") detail_aa = ObjectAntiAliasing::coverage;
            }
            std::string asset_path;
            if (uses_model_asset(*kind)) {
                if (!encoded.contains("asset_path") ||
                    !encoded["asset_path"].is_string()) {
                    error =
                        "Scene model asset path is missing.";
                    return false;
                }
                asset_path =
                    encoded["asset_path"].get<std::string>();
                if (!valid_scene_asset_path(asset_path)) {
                    error =
                        "Scene model asset path is invalid.";
                    return false;
                }
            } else if (encoded.contains("asset_path")) {
                if (!encoded["asset_path"].is_string() ||
                    !encoded["asset_path"]
                         .get_ref<const std::string&>()
                         .empty()) {
                    error =
                        "Scene asset path belongs only to model nodes.";
                    return false;
                }
            }

            SceneNodeId parent_id{};
            const Json& parent_value = encoded["parent"];
            if (!parent_value.is_null()) {
                if (!parent_value.is_number_unsigned()) {
                    error = "Scene parent index is invalid.";
                    return false;
                }
                const std::uint64_t parent_index =
                    parent_value.get<std::uint64_t>();
                if (parent_index >= index) {
                    error =
                        "Scene parent must precede its child.";
                    return false;
                }
                parent_id =
                    ids[static_cast<std::size_t>(
                        parent_index)];
            }

            const Json& transform = encoded["transform"];
            if (!transform.contains("translation") ||
                !transform.contains("rotation_degrees") ||
                !transform.contains("scale")) {
                error = "Scene transform schema is invalid.";
                return false;
            }
            std::array<float, 3> translation{};
            std::array<float, 3> rotation{};
            std::array<float, 3> scale{};
            std::array<float, 4> color{};
            if (!read_float_array(
                    transform["translation"], translation) ||
                !read_float_array(
                    transform["rotation_degrees"], rotation) ||
                !read_float_array(
                    transform["scale"], scale) ||
                !read_float_array(encoded["color"], color) ||
                scale[0] < 0.0001F ||
                scale[1] < 0.0001F ||
                scale[2] < 0.0001F ||
                std::ranges::any_of(
                    color,
                    [](const float value) {
                        return value < 0.0F || value > 1.0F;
                    })) {
                error =
                    "Scene transform or color contains invalid values.";
                return false;
            }
            PbrMaterial material{
                .base_color = {
                    color[0],
                    color[1],
                    color[2],
                    color[3]},
            };
            PunctualLight light{};
            VfxSettings vfx{};
            if (encoded.contains("vfx") && !read_vfx(encoded["vfx"], *kind, vfx)) {
                error = "Invalid visual effect parameters.";
                return false;
            }
            const auto water_type = water_kind(*kind);
            OceanSettings ocean = water_preset(water_type.value_or(WaterKind::ocean));
            const bool inland = water_type && *water_type != WaterKind::ocean;
            if (encoded.contains(inland ? "ocean" : "water") ||
                (encoded.contains(inland ? "water" : "ocean") &&
                 (!water_type || !read_water(encoded[inland ? "water" : "ocean"], ocean, inland)))) {
                error = "Invalid water settings or water payload on the wrong node kind.";
                return false;
            }
            const bool is_point = *kind == SceneNodeKind::point_light;
            const bool is_spot = *kind == SceneNodeKind::spot_light;
            if (is_point || is_spot) {
                if (!encoded.contains("light") || !encoded["light"].is_object()) {
                    error = "Point and spot nodes require a light payload.";
                    return false;
                }
                const Json& light_json = encoded["light"];
                const bool has_night_only = light_json.contains("night_only");
                const std::size_t expected_size = (is_spot ? 5U : 3U) +
                    (has_night_only ? 1U : 0U) + (light_json.contains("voxel_gi") ? 1U : 0U) +
                    ((light_json.contains("cast_shadows") || light_json.contains("ray_shadow")) ? 1U : 0U);
                if (light_json.size() != expected_size ||
                    !light_json.contains("color") ||
                    !light_json.contains("intensity_candela") ||
                    !light_json.contains("range") ||
                    (is_spot &&
                     (!light_json.contains("inner_cone_degrees") ||
                      !light_json.contains("outer_cone_degrees"))) ||
                    (has_night_only && !light_json["night_only"].is_boolean())) {
                    error = "Local light payload schema is invalid.";
                    return false;
                }
                std::array<float, 3> light_color{};
                if (!read_float_array(light_json["color"], light_color) ||
                    std::ranges::any_of(light_color, [](const float value) {
                        return value < 0.0F || value > 1.0F;
                    }) ||
                    !read_bounded_float(light_json["intensity_candela"], 0.0F,
                                        1'000'000.0F, light.intensity_candela) ||
                    !read_bounded_float(light_json["range"], 0.05F, 1'000.0F,
                                        light.range)) {
                    error = "Local light values are outside the engine contract.";
                    return false;
                }
                light.color = {light_color[0], light_color[1], light_color[2]};
                if (light_json.contains("voxel_gi")) {
                    if (!light_json["voxel_gi"].is_boolean()) {
                        error = "Light voxel_gi must be boolean.";
                        return false;
                    }
                    light.voxel_gi = light_json["voxel_gi"].get<bool>();
                }
                // Read the old experimental name, always write the method-independent property.
                const char* shadow_key = light_json.contains("cast_shadows") ? "cast_shadows" : "ray_shadow";
                if (light_json.contains(shadow_key)) {
                    if (!is_spot || !light_json[shadow_key].is_boolean() ||
                        (light_json.contains("cast_shadows") && light_json.contains("ray_shadow"))) {
                        error = "Expected a single boolean cast_shadows property on a spot light.";
                        return false;
                    }
                    light.cast_shadows = light_json[shadow_key].get<bool>();
                }
                if (has_night_only) {
                    light.night_only = light_json["night_only"].get<bool>();
                }
                if (is_spot &&
                    (!read_bounded_float(light_json["inner_cone_degrees"], 0.0F,
                                         90.0F, light.inner_cone_degrees) ||
                     !read_bounded_float(light_json["outer_cone_degrees"], 0.0F,
                                         90.0F, light.outer_cone_degrees))) {
                    error = "Spot cone angles are invalid.";
                    return false;
                }
                const PunctualLightType type = is_spot
                    ? PunctualLightType::spot
                    : PunctualLightType::point;
                if (!valid_punctual_light(light, type)) {
                    error = "Local light values are inconsistent.";
                    return false;
                }
            } else if (encoded.contains("light")) {
                error = "Light payload belongs only to point and spot nodes.";
                return false;
            }
            if (*kind == SceneNodeKind::point_light ||
                *kind == SceneNodeKind::spot_light) {
                ++local_light_count;
                if (local_light_count > maximum_local_lights) {
                    error = "Scene exceeds the bounded 4096 local-light capacity.";
                    return false;
                }
            }
            if (encoded.contains("pbr")) {
                const Json& pbr = encoded["pbr"];
                if (!pbr.is_object() ||
                    !pbr.contains("metallic") ||
                    !pbr.contains("roughness") ||
                    !pbr.contains("ambient_occlusion") ||
                    !read_bounded_float(
                        pbr["metallic"],
                        0.0F,
                        1.0F,
                        material.metallic) ||
                    !read_bounded_float(
                        pbr["roughness"],
                        minimum_pbr_roughness,
                        1.0F,
                        material.roughness) ||
                    !read_bounded_float(
                        pbr["ambient_occlusion"],
                        0.0F,
                        1.0F,
                        material.ambient_occlusion)) {
                    error =
                        "Scene PBR material contains invalid values.";
                    return false;
                }
                if (pbr.contains("ior") && !read_bounded_float(
                        pbr["ior"], 1.0F, std::numeric_limits<float>::max(), material.ior)) {
                    error = "Scene PBR IOR must be a finite float greater than or equal to 1.";
                    return false;
                }
                if (pbr.contains("model")) {
                    if (!pbr["model"].is_string()) {
                        error = "Expected a scene primitive material model token.";
                        return false;
                    }
                    const auto model = parse_material_model(pbr["model"].get_ref<const std::string&>());
                    if (!model || *model == MaterialModel::gpu_grass) {
                        error = "Unsupported scene primitive material model.";
                        return false;
                    }
                    material.model = *model;
                }
                if (pbr.contains("subsurface_profile")) {
                    if (!pbr["subsurface_profile"].is_string()) {
                        error = "Scene PBR subsurface profile is invalid.";
                        return false;
                    }
                    const auto profile = parse_subsurface_profile(
                        pbr["subsurface_profile"].get_ref<const std::string&>());
                    if (!profile) {
                        error = "Scene PBR subsurface profile is invalid.";
                        return false;
                    }
                    material.subsurface_profile = *profile;
                }
                if (pbr.contains("subsurface_strength") &&
                    !read_bounded_float(
                        pbr["subsurface_strength"],
                        0.0F,
                        1.0F,
                        material.subsurface_strength)) {
                    error = "Scene PBR subsurface strength must be a finite float in [0, 1].";
                    return false;
                }
            }

            std::optional<SceneUuid> parsed_uuid{};
            if (encoded.contains("uuid")) {
                if (!encoded["uuid"].is_string()) {
                    error = "Scene node UUID must be a canonical UUID string.";
                    return false;
                }
                parsed_uuid = parse_scene_uuid(
                    encoded["uuid"].get_ref<const std::string&>());
                if (!parsed_uuid) {
                    error = "Scene node UUID is malformed or zero.";
                    return false;
                }
                if (loaded.find_by_uuid(*parsed_uuid)) {
                    error = "Scene contains duplicate node UUIDs.";
                    return false;
                }
            }
            std::optional<ColliderComponent> parsed_collider{};
            std::optional<RigidBodyComponent> parsed_rigid_body{};
            std::optional<PrefabInstanceComponent> parsed_prefab_instance{};
            std::optional<AudioSourceComponent> parsed_audio_source{};
            std::optional<AudioListenerComponent> parsed_audio_listener{};
            std::optional<AudioReverbZoneComponent> parsed_reverb_zone{};
            std::optional<AnimatorComponent> parsed_animator{};
            std::optional<GameplayComponent> parsed_gameplay{};
            std::optional<UiMarkerComponent> parsed_ui_marker{};
            std::optional<SplineComponent> parsed_spline{};
            std::optional<NavObstacleComponent> parsed_nav_obstacle{};
            std::optional<OffMeshLinkComponent> parsed_off_mesh_link{};
            std::optional<NpcAiComponent> parsed_npc_ai{};
            if (encoded.contains("components")) {
                const Json& components = encoded["components"];
                if (!components.is_object()) {
                    error = "Scene node components must be an object.";
                    return false;
                }
                for (const auto& [component_key, _] : components.items()) {
                    if (component_key != "collider" &&
                        component_key != "rigid_body" &&
                        component_key != "prefab_instance" &&
                        component_key != "audio_source" &&
                        component_key != "audio_listener" &&
                        component_key != "reverb_zone" &&
                        component_key != "animator" &&
                        component_key != "gameplay" &&
                        component_key != "ui_marker" &&
                        component_key != "spline" &&
                        component_key != "nav_obstacle" &&
                        component_key != "off_mesh_link" &&
                        component_key != "npc_ai") {
                        error = "Scene node contains an unknown component.";
                        return false;
                    }
                }
                if (components.contains("collider")) {
                    ColliderComponent collider_value{};
                    if (!read_collider(components["collider"], collider_value)) {
                        error = "Scene node collider component is invalid.";
                        return false;
                    }
                    parsed_collider = collider_value;
                }
                if (components.contains("rigid_body")) {
                    RigidBodyComponent rb_value{};
                    if (!read_rigid_body(components["rigid_body"], rb_value)) {
                        error = "Scene node rigid_body component is invalid.";
                        return false;
                    }
                    parsed_rigid_body = rb_value;
                }
                if (components.contains("prefab_instance")) {
                    PrefabInstanceComponent pf_value{};
                    if (!read_prefab_instance(
                            components["prefab_instance"], pf_value)) {
                        error =
                            "Scene node prefab_instance component is invalid.";
                        return false;
                    }
                    parsed_prefab_instance = pf_value;
                }
                if (components.contains("audio_source")) {
                    AudioSourceComponent as_value{};
                    if (!read_audio_source(
                            components["audio_source"], as_value)) {
                        error =
                            "Scene node audio_source component is invalid.";
                        return false;
                    }
                    parsed_audio_source = as_value;
                }
                if (components.contains("audio_listener")) {
                    AudioListenerComponent al_value{};
                    if (!read_audio_listener(
                            components["audio_listener"], al_value)) {
                        error =
                            "Scene node audio_listener component is invalid.";
                        return false;
                    }
                    parsed_audio_listener = al_value;
                }
                if (components.contains("reverb_zone")) {
                    AudioReverbZoneComponent rz_value{};
                    if (!read_reverb_zone(
                            components["reverb_zone"], rz_value)) {
                        error =
                            "Scene node reverb_zone component is invalid.";
                        return false;
                    }
                    parsed_reverb_zone = rz_value;
                }
                if (components.contains("animator")) {
                    AnimatorComponent anim_value{};
                    if (!component_json::read_animator_json(
                            components["animator"], anim_value)) {
                        error = "Scene node animator component is invalid.";
                        return false;
                    }
                    parsed_animator = anim_value;
                }
                if (components.contains("gameplay")) {
                    GameplayComponent gp_value{};
                    if (!component_json::read_gameplay_json(
                            components["gameplay"], gp_value)) {
                        error = "Scene node gameplay component is invalid.";
                        return false;
                    }
                    parsed_gameplay = gp_value;
                }
                if (components.contains("ui_marker")) {
                    UiMarkerComponent marker_value{};
                    if (!component_json::parse_ui_marker_json(
                            components["ui_marker"], marker_value)) {
                        error = "Scene node ui_marker component is invalid.";
                        return false;
                    }
                    parsed_ui_marker = marker_value;
                }
                if (components.contains("spline")) {
                    SplineComponent spline_value{};
                    if (!component_json::parse_spline_json(
                            components["spline"], spline_value)) {
                        error = "Scene node spline component is invalid.";
                        return false;
                    }
                    parsed_spline = spline_value;
                }
                if (components.contains("nav_obstacle")) {
                    NavObstacleComponent obs_value{};
                    if (!component_json::parse_nav_obstacle_json(
                            components["nav_obstacle"], obs_value)) {
                        error = "Scene node nav_obstacle component is invalid.";
                        return false;
                    }
                    parsed_nav_obstacle = obs_value;
                }
                if (components.contains("off_mesh_link")) {
                    OffMeshLinkComponent oml_value{};
                    if (!component_json::parse_off_mesh_link_json(
                            components["off_mesh_link"], oml_value)) {
                        error = "Scene node off_mesh_link component is invalid.";
                        return false;
                    }
                    parsed_off_mesh_link = oml_value;
                }
                if (components.contains("npc_ai")) {
                    NpcAiComponent npc_value{};
                    if (!component_json::parse_npc_ai_json(
                            components["npc_ai"], npc_value)) {
                        error = "Scene node npc_ai component is invalid.";
                        return false;
                    }
                    parsed_npc_ai = npc_value;
                }
            }
            const SceneNodeId id = parsed_uuid
                ? loaded.create_node_with_uuid(name, *kind, *parsed_uuid, parent_id)
                : loaded.create_node(
                name, *kind, parent_id);
            if (!id) {
                error = "Unable to create a bounded scene node.";
                return false;
            }
            if (parsed_collider && !loaded.set_collider(id, *parsed_collider)) {
                error = "Unable to attach scene collider component.";
                return false;
            }
            if (parsed_rigid_body &&
                !loaded.set_rigid_body(id, *parsed_rigid_body)) {
                error = "Unable to attach scene rigid_body component.";
                return false;
            }
            if (parsed_prefab_instance &&
                !loaded.set_prefab_instance(id, *parsed_prefab_instance)) {
                error = "Unable to attach scene prefab_instance component.";
                return false;
            }
            if (parsed_audio_source &&
                !loaded.set_audio_source(id, *parsed_audio_source)) {
                error = "Unable to attach scene audio_source component.";
                return false;
            }
            if (parsed_audio_listener &&
                !loaded.set_audio_listener(id, *parsed_audio_listener)) {
                error = "Unable to attach scene audio_listener component.";
                return false;
            }
            if (parsed_reverb_zone &&
                !loaded.set_reverb_zone(id, *parsed_reverb_zone)) {
                error = "Unable to attach scene reverb_zone component.";
                return false;
            }
            if (parsed_animator &&
                !loaded.set_animator(id, *parsed_animator)) {
                error = "Unable to attach scene animator component.";
                return false;
            }
            if (parsed_gameplay &&
                !loaded.set_gameplay(id, *parsed_gameplay)) {
                error = "Unable to attach scene gameplay component.";
                return false;
            }
            if (parsed_ui_marker &&
                !loaded.set_ui_marker(id, *parsed_ui_marker)) {
                error = "Unable to attach scene ui_marker component.";
                return false;
            }
            if (parsed_spline &&
                !loaded.set_spline(id, *parsed_spline)) {
                error = "Unable to attach scene spline component.";
                return false;
            }
            if (parsed_nav_obstacle &&
                !loaded.set_nav_obstacle(id, *parsed_nav_obstacle)) {
                error = "Unable to attach scene nav_obstacle component.";
                return false;
            }
            if (parsed_off_mesh_link &&
                !loaded.set_off_mesh_link(id, *parsed_off_mesh_link)) {
                error = "Unable to attach scene off_mesh_link component.";
                return false;
            }
            if (parsed_npc_ai &&
                !loaded.set_npc_ai(id, *parsed_npc_ai)) {
                error = "Unable to attach scene npc_ai component.";
                return false;
            }
            auto node = loaded.node(id);
            if (!node) {
                error = "Created scene node became invalid.";
                return false;
            }
            node->get().visible =
                encoded["visible"].get<bool>();
            node->get().expanded =
                encoded["expanded"].get<bool>();
            node->get().transform = SceneTransform{
                .translation = {
                    translation[0],
                    translation[1],
                    translation[2]},
                .rotation_degrees = {
                    rotation[0],
                    rotation[1],
                    rotation[2]},
                .scale = {
                    scale[0],
                    scale[1],
                    scale[2]},
            };
            node->get().material = material;
            node->get().light = light;
            node->get().ocean = ocean;
            node->get().vfx = vfx;
            node->get().asset_path = std::move(asset_path);
            node->get().vegetation = std::move(vegetation);
            node->get().planting = std::move(planting);
            node->get().detail_aa = detail_aa;
            if (!read_object_lods(encoded, node->get())) {
                error = "Invalid object or placement LOD settings.";
                return false;
            }
            ids.push_back(id);
        }
        if (root.contains("startup_camera")) {
            const auto &camera = root["startup_camera"];
            bool valid_camera_ref = false;
            if (camera.is_number_unsigned() && camera.get<std::uint64_t>() < ids.size()) {
                const auto camera_index = camera.get<std::size_t>();
                loaded.startup_camera = ids[camera_index];
                valid_camera_ref = true;
            } else if (camera.is_string()) {
                if (const auto camera_uuid = parse_scene_uuid(camera.get_ref<const std::string&>())) {
                    loaded.startup_camera = loaded.find_by_uuid(*camera_uuid);
                    valid_camera_ref = static_cast<bool>(loaded.startup_camera);
                }
            }
            if (!valid_camera_ref) {
                error = "Scene startup_camera must be a valid node index.";
                return false;
            }
            // Startup camera resolved above.
            if (!loaded.startup_camera_pose()) {
                error = "Scene startup_camera must reference a camera with a finite world pose.";
                return false;
            }
        }
        if (const auto it = root.find("ocean_bathymetry"); it != root.end()) {
            auto floor = std::make_shared<OceanBathymetry>();
            if (!it->is_object() || !it->contains("origin_xz") || !it->contains("size_xz") ||
                !read_float_array(it->at("origin_xz"), floor->origin_xz) ||
                !read_float_array(it->at("size_xz"), floor->size_xz) ||
                !it->contains("datum_y") || !it->at("datum_y").is_number() ||
                !it->contains("samples_cm") || !it->at("samples_cm").is_array() ||
                it->at("samples_cm").size() != floor->samples_cm.size()) {
                error = "Ocean bathymetry requires XZ bounds, a vertical datum and 64 x 64 bed elevations.";
                return false;
            }
            floor->datum_y = it->at("datum_y").get<float>();
            if (!floor->valid()) { error = "Invalid ocean bathymetry bounds."; return false; }
            std::size_t index = 0;
            for (const auto& sample : it->at("samples_cm")) {
                if (!sample.is_number_integer() || sample.get<double>() < -32768.0 || sample.get<double>() > 32767.0) {
                    error = "Ocean bed elevations must fit signed 16-bit centimetres.";
                    return false;
                }
                floor->samples_cm[index++] = sample.get<std::int16_t>();
            }
            loaded.ocean_bathymetry = std::move(floor);
        }
        if (const auto it = root.find("snow_surface"); it != root.end()) {
            auto& s = loaded.snow_surface;
            if (!it->is_object() || !it->contains("center") || !read_float_array(it->at("center"), s.center) ||
                !it->contains("size") || !read_float_array(it->at("size"), s.size) ||
                (it->contains("enabled") && !it->at("enabled").is_boolean()) ||
                !read_setting(*it, "depth", s.depth, 0.02F, 1.0F)) {
                error = "Snow surface requires a center (XYZ) and size (XZ).";
                return false;
            }
            s.enabled = it->value("enabled", true);
            if (!s.valid()) { error = "Invalid snow surface dimensions or depth."; return false; }
        }
        if (auto weather = root.find("weather"); weather != root.end()) {
            // Only old scene files may contain manual lunar coordinates. Live patches stay strict.
            if (auto moon = weather->find("moon"); moon != weather->end() && moon->is_object()) {
                moon->erase("azimuth");
                moon->erase("elevation");
            }
            if (!read_weather(*weather, loaded.weather, &loaded.snow_cover) ||
                (loaded.snow_cover.enabled && loaded.snow_surface.enabled)) {
                error = "Invalid scene weather settings.";
                return false;
            }
        }
        if (root.contains("baked_probe_volume") &&
            !read_probe_volume(root.at("baked_probe_volume"), loaded.baked_probe_volume.emplace())) {
            error = "Invalid baked light probe volume.";
            return false;
        }
        if (root.contains("lighting")) {
            LightingSettings settings;
            if (!read_lighting(root["lighting"], settings)) {
                error = "Scene lighting settings are invalid.";
                return false;
            }
            loaded.lighting = settings;
        }
        if (const auto v = root.find("vegetation_aa"); v != root.end()) {
            if (!v->is_boolean()) {
                error = "Scene vegetation_aa must be boolean.";
                return false;
            }
            loaded.vegetation_aa = v->get<bool>();
        }
        if (const auto v = root.find("spherical_impostors"); v != root.end()) {
            if (!v->is_boolean()) { error = "Scene spherical_impostors must be boolean."; return false; }
            loaded.spherical_impostors = v->get<bool>();
        }
        if (const auto v = root.find("impostor_type"); v != root.end()) {
            const auto type = v->is_string() ? parse_impostor_option<ImpostorType>(
                v->get_ref<const std::string&>(), impostor_names) : std::nullopt;
            if (!type) { error = "Invalid scene impostor_type."; return false; }
            loaded.impostor_type = *type;
            loaded.spherical_impostors = *type == ImpostorType::spherical;
        }
        if (const auto v = root.find("impostor_quality"); v != root.end()) {
            const auto quality = v->is_string() ? parse_impostor_option<ImpostorQuality>(
                v->get_ref<const std::string&>(), impostor_quality_names) : std::nullopt;
            if (!quality) { error = "Invalid scene impostor_quality."; return false; }
            loaded.impostor_quality = *quality;
        }
        if (const auto v = root.find("model_impostors"); v != root.end()) {
            if (!v->is_object() || v->size() > max_scene_nodes) {
                error = "Expected a bounded map of model impostors."; return false;
            }
            for (const auto& [path, value] : v->items()) {
                const auto type = value.is_string() ? parse_impostor_option<ImpostorType>(
                    value.get_ref<const std::string&>(), impostor_names) : std::nullopt;
                if (!valid_scene_asset_path(path) || !type || *type == ImpostorType::per_model) {
                    error = "Invalid per-model impostor setting."; return false;
                }
                loaded.model_impostors.push_back({path, *type});
            }
            std::ranges::sort(loaded.model_impostors, {}, &ModelImpostor::path);
        }
        if (const auto v = root.find("foliage_alpha"); v != root.end()) {
            if (!v->is_object() || !v->contains("mode") || !(*v)["mode"].is_string()) {
                error = "Scene foliage_alpha requires a mode.";
                return false;
            }
            const auto mode = parse_foliage_alpha_mode((*v)["mode"].get_ref<const std::string&>());
            if (!mode) { error = "Invalid foliage alpha mode."; return false; }
            loaded.foliage_alpha.mode = *mode;
            if (const auto d = v->find("distance_m"); d != v->end()) {
                if (!d->is_number() || !valid_foliage_alpha_distance(d->get<double>())) {
                    error = "Foliage alpha distance must be between 1 and 5000 meters.";
                    return false;
                }
                loaded.foliage_alpha.distance_m = d->get<float>();
            }
        }
        if (const auto v = root.find("impostor_diameter_pixels"); v != root.end()) {
            if (!v->is_number() || !valid_impostor_diameter_pixels(v->get<double>())) {
                error = "Impostor switch diameter must be between 8 and 256 pixels.";
                return false;
            }
            loaded.impostor_diameter_pixels = v->get<float>();
        }
        if (const auto v = root.find(root.contains("cluster_error_pixels") ? "cluster_error_pixels" : "lod_error_pixels"); v != root.end()) {
            if (!v->is_number() || !valid_lod_error_pixels(v->get<double>())) {
                error = "Scene LOD error must be between 0.1 and 8 pixels.";
                return false;
            }
            loaded.lod_error_pixels = v->get<float>();
        }
        if (const auto fade = root.find("lod_fade"); fade != root.end()) {
            if (!fade->is_string() ||
                !(loaded.lod_fade = parse_lod_fade_pattern(fade->get_ref<const std::string&>()))) {
                error = "Scene LOD fade pattern is invalid.";
                return false;
            }
        }
        if (const auto flag = root.find("diagnostic_hud"); flag != root.end()) {
            if (!flag->is_boolean()) { error = "Scene diagnostic_hud must be boolean."; return false; }
            loaded.diagnostic_hud = flag->get<bool>();
        }
        if (root.contains("tone_mapper")) {
            if (!root["tone_mapper"].is_string()) {
                error = "Scene tone mapper is invalid.";
                return false;
            }
            const auto mapper = parse_tone_mapper(
                root["tone_mapper"].get_ref<const std::string&>());
            if (!mapper) {
                error = "Scene tone mapper is invalid.";
                return false;
            }
            loaded.tone_mapper = *mapper;
        }
        if (root.contains("subsurface")) {
            if (!root["subsurface"].is_string()) {
                error = "Scene subsurface mode is invalid.";
                return false;
            }
            const auto mode = parse_subsurface_mode(
                root["subsurface"].get_ref<const std::string&>());
            if (!mode) {
                error = "Scene subsurface mode is invalid.";
                return false;
            }
            loaded.subsurface = *mode;
        }
        if (root.contains("exposure")) {
            const auto& v = root["exposure"];
            ExposureSettings e;
            if (!v.is_object() || (v.contains("mode") && !v["mode"].is_string()) ||
                (v.contains("metering") && !v["metering"].is_string())) {
                error = "Scene exposure schema is invalid.";
                return false;
            }
            const auto mode = parse_exposure_mode(v.value("mode", std::string("fixed")));
            const auto metering = parse_exposure_metering(v.value("metering", std::string("uniform")));
            if (!mode || !metering ||
                !read_setting(v, "compensation_ev", e.compensation_ev, -24, 24) ||
                !read_setting(v, "minimum_ev", e.minimum_ev, -24, 24) ||
                !read_setting(v, "maximum_ev", e.maximum_ev, -24, 24) ||
                !read_setting(v, "low_percentile", e.low_percentile, 0, 1) ||
                !read_setting(v, "high_percentile", e.high_percentile, 0, 1) ||
                !read_setting(v, "brighten_seconds", e.brighten_seconds, .01, 60) ||
                !read_setting(v, "darken_seconds", e.darken_seconds, .01, 60)) {
                error = "Scene exposure settings are invalid.";
                return false;
            }
            e.mode = *mode;
            e.metering = *metering;
            if (!valid_exposure_settings(e)) {
                error = "Scene exposure ranges are invalid.";
                return false;
            }
            loaded.exposure = e;
        }
        if (root.contains("sublevels")) {
            const auto& refs = root["sublevels"];
            if (!refs.is_array() || refs.size() > max_sublevels) { error = "Invalid sublevel list."; return false; }
            for (const auto& ref : refs) {
                SublevelReference level;
                level.scene_path = ref.at("scene").get<std::string>();
                level.radius = ref.at("radius").get<float>();
                const auto& c = ref.at("center");
                if (!valid_project_scene_relative_path(level.scene_path) || !c.is_array() || c.size() != 3 ||
                    !std::isfinite(level.radius) || level.radius <= 0 || level.radius > 100000 ||
                    std::ranges::any_of(loaded.sublevels, [&](const auto& r) { return r.scene_path == level.scene_path; })) {
                    error = "Invalid or duplicate sublevel reference."; return false;
                }
                level.center = {c.at(0).get<float>(),c.at(1).get<float>(),c.at(2).get<float>()};
                if (!std::isfinite(level.center.x) || !std::isfinite(level.center.y) || !std::isfinite(level.center.z)) {
                    error = "Invalid sublevel center."; return false;
                }
                loaded.sublevels.push_back(std::move(level));
            }
        }
        if (root.contains("fog")) {
            FogSettings settings;
            if (!read_fog(root["fog"], settings)) {
                error = "Scene fog settings are invalid.";
                return false;
            }
            loaded.fog = settings;
        }
        loaded.mark_content_changed();
        output = std::move(loaded);
        return true;
    } catch (const std::exception&) {
        error = "Scene JSON contains an invalid numeric or string value.";
        return false;
    }
}

} // namespace nane
