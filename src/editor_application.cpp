#include "editor_application.hpp"
#include "editor_panels.hpp"
#include "weather_control.hpp"
#include "frame_plugins.hpp"
#include "mcp_performance_json.hpp"

#include "asset_browser.hpp"
#include "editor_scene_tools.hpp"
#include "vegetation_layer.hpp"
#include "game_module_loader.hpp"
#include "icon_system.hpp"
#include "prefab_io.hpp"
#include "project_system.hpp"
#include "renderer_gameplay_bridge.hpp"
#include "runtime_assets.hpp"
#include "scene_component_json.hpp"
#include "scene_io.hpp"
#include "fatal.hpp"
#include "window_icon_sdl.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace nane {
namespace {

using Json = nlohmann::json;

[[nodiscard]] std::string_view scene_kind_token(
    const SceneNodeKind kind) noexcept {
    switch (kind) {
    case SceneNodeKind::folder: return "folder";
    case SceneNodeKind::cube: return "cube";
    case SceneNodeKind::ground: return "ground";
    case SceneNodeKind::terrain: return "terrain";
    case SceneNodeKind::camera: return "camera";
    case SceneNodeKind::directional_light: return "directional_light";
    case SceneNodeKind::point_light: return "point_light";
    case SceneNodeKind::spot_light: return "spot_light";
    case SceneNodeKind::environment: return "environment";
    case SceneNodeKind::particle_emitter: return "particle_emitter";
    case SceneNodeKind::projected_decal: return "projected_decal";
    case SceneNodeKind::ocean: return "ocean";
    case SceneNodeKind::lake: return "lake";
    case SceneNodeKind::river: return "river";
    case SceneNodeKind::stream: return "stream";
    case SceneNodeKind::model: return "model";
    case SceneNodeKind::vegetation_layer: return "vegetation_layer";
    case SceneNodeKind::vegetation_preset: return "vegetation_preset";
    }
    return "unknown";
}

[[nodiscard]] std::string_view gizmo_operation_token(
    const EditorGizmoOperation operation) noexcept {
    switch (operation) {
    case EditorGizmoOperation::translate: return "translate";
    case EditorGizmoOperation::rotate: return "rotate";
    case EditorGizmoOperation::scale: return "scale";
    }
    return "translate";
}

[[nodiscard]] std::string_view gizmo_space_token(
    const EditorGizmoSpace space) noexcept {
    return space == EditorGizmoSpace::local ? "local" : "world";
}

[[nodiscard]] Json node_id_json(const SceneNodeId id) {
    if (!id) {
        return nullptr;
    }
    return Json{{"index", id.index}, {"generation", id.generation}};
}

[[nodiscard]] Json vec3_json(const glm::vec3 value) {
    return Json::array({value.x, value.y, value.z});
}

[[nodiscard]] Json scene_node_json(
    const SceneDocument& scene,
    const SceneNodeId id,
    const std::optional<std::uint32_t> depth = std::nullopt,
    const Renderer* const renderer = nullptr) {
    const auto node = scene.node(id);
    if (!node) {
        return Json::object();
    }
    const SceneNode& value = node->get();
    Json result{
        {"id", node_id_json(id)},
        {"uuid", scene.uuid(id) ? Json(format_scene_uuid(*scene.uuid(id))) : Json(nullptr)},
        {"parent", node_id_json(scene.parent(id))},
        {"name", value.name},
        {"kind", std::string(scene_kind_token(value.kind))},
        {"visible", value.visible},
        {"expanded", value.expanded},
        {"asset_path", value.asset_path},
        {"transform", Json{
            {"translation", vec3_json(value.transform.translation)},
            {"rotation_degrees", vec3_json(value.transform.rotation_degrees)},
            {"scale", vec3_json(value.transform.scale)},
        }},
        {"pbr", Json{
            {"base_color", Json::array({
                value.material.base_color.r,
                value.material.base_color.g,
                value.material.base_color.b,
                value.material.base_color.a})},
            {"metallic", value.material.metallic},
            {"roughness", value.material.roughness},
            {"ambient_occlusion", value.material.ambient_occlusion},
            {"ior", value.material.ior},
            {"model", to_token(value.material.model)},
            {"subsurface_profile", to_token(value.material.subsurface_profile)},
            {"subsurface_strength", value.material.subsurface_strength},
        }},
        {"light", Json{
            {"color", vec3_json(value.light.color)},
            {"intensity_candela", value.light.intensity_candela},
            {"range", value.light.range},
            {"affect_gi", value.light.voxel_gi},
            {"cast_shadows", value.light.cast_shadows},
            {"inner_cone_degrees", value.light.inner_cone_degrees},
            {"outer_cone_degrees", value.light.outer_cone_degrees},
        }},
    };
    if (const auto collider = scene.collider(id)) {
        const ColliderComponent& c = collider->get();
        result["collider"] = Json{
            {"enabled", c.enabled},
            {"is_trigger", c.is_trigger},
            {"shape", to_token(c.shape)},
            {"center_offset", vec3_json(c.center_offset)},
            {"half_extents", vec3_json(c.half_extents)},
            {"radius", c.radius},
            {"half_height", c.half_height},
            {"collision_layer", c.collision_layer},
            {"collision_mask", c.collision_mask},
        };
    } else {
        result["collider"] = nullptr;
    }
    if (const auto rb = scene.rigid_body(id)) {
        const RigidBodyComponent& r = rb->get();
        result["rigid_body"] = Json{
            {"enabled", r.enabled},
            {"motion_type", to_token(r.motion_type)},
            {"mass", r.mass},
            {"gravity_scale", r.gravity_scale},
            {"linear_damping", r.linear_damping},
            {"angular_damping", r.angular_damping},
            {"lock_rotation", r.lock_rotation},
            {"friction", r.friction},
            {"restitution", r.restitution},
        };
    } else {
        result["rigid_body"] = nullptr;
    }
    if (const auto prefab = scene.prefab_instance(id)) {
        const PrefabInstanceComponent& p = prefab->get();
        result["prefab_instance"] = Json{
            {"prefab_path", std::string(p.path_view())},
            {"source_node_uuid", format_scene_uuid(p.source_node_uuid)},
            {"is_prefab_root", p.is_prefab_root},
        };
    } else {
        result["prefab_instance"] = nullptr;
    }
    if (const auto audio_src = scene.audio_source(id)) {
        const AudioSourceComponent& s = audio_src->get();
        result["audio_source"] = Json{
            {"enabled", s.enabled},
            {"asset_path", std::string(s.path_view())},
            {"bus", to_token(s.bus)},
            {"volume", s.volume},
            {"pitch", s.pitch},
            {"volume_variance", s.volume_variance},
            {"pitch_variance", s.pitch_variance},
            {"spatial", s.spatial},
            {"loop", s.loop},
            {"play_on_start", s.play_on_start},
            {"streaming", s.streaming},
            {"occlusion", s.occlusion},
            {"attenuation", to_token(s.attenuation)},
            {"min_distance", s.min_distance},
            {"max_distance", s.max_distance},
            {"rolloff", s.rolloff},
            {"doppler_factor", s.doppler_factor},
            {"inner_cone_degrees", s.inner_cone_degrees},
            {"outer_cone_degrees", s.outer_cone_degrees},
            {"outer_cone_gain", s.outer_cone_gain},
        };
    } else {
        result["audio_source"] = nullptr;
    }
    if (const auto water = water_kind(value.kind))
        result[*water == WaterKind::ocean ? "ocean" : "water"] = water_json(value.ocean, *water != WaterKind::ocean);
    if (const auto listener = scene.audio_listener(id)) {
        const AudioListenerComponent& l = listener->get();
        result["audio_listener"] = Json{
            {"enabled", l.enabled},
            {"volume_scale", l.volume_scale},
            {"doppler_scale", l.doppler_scale},
        };
    } else {
        result["audio_listener"] = nullptr;
    }
    if (const auto zone = scene.reverb_zone(id)) {
        const AudioReverbZoneComponent& z = zone->get();
        result["reverb_zone"] = Json{
            {"enabled", z.enabled},
            {"inner_radius", z.inner_radius},
            {"outer_radius", z.outer_radius},
            {"wet_level", z.wet_level},
            {"decay_seconds", z.decay_seconds},
            {"damping", z.damping},
        };
    } else {
        result["reverb_zone"] = nullptr;
    }
    if (const auto anim = scene.animator(id)) {
        const AnimatorComponent& a = anim->get();
        result["animator"] = Json{
            {"mode", to_token(a.mode)},
            {"clip_name", std::string(a.clip_name_view())},
            {"secondary_clip_name", std::string(a.secondary_clip_view())},
            {"upper_body_root_bone", std::string(a.upper_body_bone_view())},
            {"upper_body_weight", a.upper_body_weight},
            {"upper_body_additive", a.upper_body_additive},
            {"playback_speed", a.playback_speed},
            {"start_time_seconds", a.start_time_seconds},
            {"looping", a.looping},
            {"playing", a.playing},
            {"root_motion_enabled", a.root_motion_enabled},
            {"foot_ik_enabled", a.foot_ik_enabled},
            {"foot_ik_weight", a.foot_ik_weight},
            {"look_at_ik_enabled", a.look_at_ik_enabled},
            {"look_at_ik_weight", a.look_at_ik_weight},
            {"look_at_target_world", vec3_json(a.look_at_target_world)},
            {"param_x", a.param_x},
            {"param_y", a.param_y},
        };
    } else {
        result["animator"] = nullptr;
    }
    if (const auto gp = scene.gameplay(id)) {
        const GameplayComponent& g = gp->get();
        result["gameplay"] = Json{
            {"enabled", g.enabled},
            {"persist_save_state", g.persist_save_state},
            {"behavior", std::string(g.behavior_view())},
            {"tag", std::string(g.tag_view())},
            {"on_trigger_sound_cue",
             std::string(g.on_trigger_sound_cue_view())},
            {"health", g.health},
            {"max_health", g.max_health},
            {"move_speed", g.move_speed},
            {"interaction_radius", g.interaction_radius},
            {"patrol_point_a", vec3_json(g.patrol_point_a)},
            {"patrol_point_b", vec3_json(g.patrol_point_b)},
            {"target_node_uuid",
             static_cast<bool>(g.target_node_uuid)
                 ? Json(format_scene_uuid(g.target_node_uuid))
                 : Json(nullptr)},
            {"custom_param_0", g.custom_param_0},
            {"custom_param_1", g.custom_param_1},
        };
    } else {
        result["gameplay"] = nullptr;
    }
    if (const auto um = scene.ui_marker(id)) {
        result["ui_marker"] = component_json::ui_marker_to_json(um->get());
    } else {
        result["ui_marker"] = nullptr;
    }
    if (const auto sp = scene.spline(id)) {
        result["spline"] = component_json::spline_to_json(sp->get());
    } else {
        result["spline"] = nullptr;
    }
    if (const auto obs = scene.nav_obstacle(id)) {
        result["nav_obstacle"] = component_json::nav_obstacle_to_json(obs->get());
    } else {
        result["nav_obstacle"] = nullptr;
    }
    if (const auto oml = scene.off_mesh_link(id)) {
        result["off_mesh_link"] = component_json::off_mesh_link_to_json(oml->get());
    } else {
        result["off_mesh_link"] = nullptr;
    }
    if (const auto npc = scene.npc_ai(id)) {
        result["npc_ai"] = component_json::npc_ai_to_json(npc->get());
    } else {
        result["npc_ai"] = nullptr;
    }
    if (renderer != nullptr &&
        value.kind == SceneNodeKind::model &&
        !value.asset_path.empty()) {
        if (const CookedSkeletonAsset* const skel =
                renderer->find_model_skeleton(value.asset_path)) {
            const std::vector<AnimationClip>* const clips =
                renderer->find_model_animations(value.asset_path);
            Json clip_names = Json::array();
            if (clips != nullptr) {
                for (const AnimationClip& c : *clips) {
                    clip_names.push_back(c.name);
                }
            }
            result["skeleton"] = Json{
                {"bone_count", skel->bones.size()},
                {"clip_count", clips != nullptr ? clips->size() : 0U},
                {"clips", std::move(clip_names)},
            };
        } else {
            result["skeleton"] = nullptr;
        }
    } else {
        result["skeleton"] = nullptr;
    }
    if (value.vegetation) {
        const auto& layer = *value.vegetation;
        result["vegetation"] = {{"seed", layer.seed}, {"candidates", vegetation_placement_count(layer)}, {"width", layer.width},
            {"depth", layer.depth}, {"minimum_scale", layer.minimum_scale}, {"maximum_scale", layer.maximum_scale},
            {"mask_width", layer.mask.width}, {"mask_height", layer.mask.height}};
        if (layer.tile_pitch > 0.0F) result["vegetation"]["tile_pitch"] = layer.tile_pitch;
    }
    if (depth) {
        result["depth"] = *depth;
    }
    return result;
}

[[nodiscard]] Json audio_engine_state_json(const AudioEngine& audio) {
    const AudioEngineTelemetry telem = audio.telemetry();
    Json buses = Json::object();
    for (std::size_t idx = 0U; idx < audio_bus_count; ++idx) {
        const auto bus_id = static_cast<AudioBusId>(idx);
        const AudioBusSnapshot& snap = telem.buses[idx];
        buses[std::string(to_token(bus_id))] = Json{
            {"volume", snap.volume},
            {"muted", snap.muted},
            {"peak_left", snap.peak_left},
            {"peak_right", snap.peak_right},
            {"active_voices", snap.active_voices},
        };
    }
    return Json{
        {"initialized", audio.initialized()},
        {"hardware_output_active", telem.hardware_output_active},
        {"gameplay_paused", telem.gameplay_paused},
        {"active_voices", telem.active_voice_count},
        {"active_streams", telem.active_stream_count},
        {"resident_clip_count", telem.resident_clip_count},
        {"resident_pcm_bytes", telem.resident_pcm_bytes},
        {"master_limiter_gain", telem.master_limiter_gain},
        {"preview_playing", audio.is_preview_playing()},
        {"preview_asset", std::string(audio.preview_asset_path())},
        {"buses", std::move(buses)},
    };
}

[[nodiscard]] Json material_snapshot_json(
    const MaterialEditorSnapshot& snapshot) {
    const MaterialTessellation& tessellation = snapshot.tessellation;
    return Json{
        {"path", snapshot.relative_path},
        {"name", snapshot.name},
        {"displacement_texture",
         snapshot.displacement_texture.empty()
            ? Json(nullptr) : Json(snapshot.displacement_texture)},
        {"pbr", Json{
            {"base_color", Json::array({
                snapshot.material.base_color.r,
                snapshot.material.base_color.g,
                snapshot.material.base_color.b,
                snapshot.material.base_color.a})},
            {"metallic", snapshot.material.metallic},
            {"roughness", snapshot.material.roughness},
            {"ambient_occlusion", snapshot.material.ambient_occlusion},
        }},
        {"spom", Json{
            {"enabled", tessellation.enabled_flag != 0U},
            {"active", tessellation.enabled()},
            {"displacement_scale", tessellation.displacement_scale},
            {"displacement_center", tessellation.displacement_center},
            {"max_steps", tessellation.max_steps},
            {"up_facing_only", tessellation.up_facing_only != 0U},
            {"normal_threshold", tessellation.normal_threshold},
            {"uv_edge_fade", tessellation.uv_edge_fade},
        }},

        {"tessellation", Json{
            {"enabled", tessellation.enabled_flag != 0U},
            {"active", tessellation.enabled()},
            {"displacement_scale", tessellation.displacement_scale},
            {"displacement_center", tessellation.displacement_center},
            {"target_edge_pixels", tessellation.target_edge_pixels},
            {"maximum_factor", tessellation.maximum_factor},
            {"up_facing_only", tessellation.up_facing_only != 0U},
            {"normal_threshold", tessellation.normal_threshold},
            {"uv_edge_fade", tessellation.uv_edge_fade},
        }},
    };
}

[[nodiscard]] std::filesystem::path path_from_utf8(
    const std::string_view text) {
    std::u8string encoded(text.size(), u8'\0');
    std::transform(
        text.begin(), text.end(), encoded.begin(),
        [](const char byte) {
            return static_cast<char8_t>(static_cast<unsigned char>(byte));
        });
    return std::filesystem::path(encoded);
}

[[nodiscard]] bool valid_positive_scale(const glm::vec3 scale) noexcept {
    return std::isfinite(scale.x) && std::isfinite(scale.y) &&
        std::isfinite(scale.z) && scale.x >= 0.0001F &&
        scale.y >= 0.0001F && scale.z >= 0.0001F;
}

[[nodiscard]] bool same_vec3(
    const glm::vec3 left,
    const glm::vec3 right) noexcept {
    return left.x == right.x && left.y == right.y && left.z == right.z;
}

[[nodiscard]] bool same_vec4(
    const glm::vec4 left,
    const glm::vec4 right) noexcept {
    return left.x == right.x && left.y == right.y &&
        left.z == right.z && left.w == right.w;
}

[[nodiscard]] bool supports_authored_material(
    const SceneNodeKind kind) noexcept {
    return kind == SceneNodeKind::cube || kind == SceneNodeKind::ground;
}

[[nodiscard]] bool supports_punctual_light(
    const SceneNodeKind kind) noexcept {
    return kind == SceneNodeKind::point_light ||
        kind == SceneNodeKind::spot_light;
}

void apply_light_patch(
    PunctualLight& light,
    const McpCommand& command) noexcept {
    if ((command.edit_mask & McpCommand::edit_light_gi) != 0U)
        light.voxel_gi = command.light.voxel_gi;
    if ((command.edit_mask & McpCommand::edit_spot_shadow) != 0U)
        light.cast_shadows = command.light.cast_shadows;
    if ((command.edit_mask & McpCommand::edit_light_color) != 0U)
        light.color = command.light.color;
    if ((command.edit_mask & McpCommand::edit_light_intensity) != 0U)
        light.intensity_candela = command.light.intensity_candela;
    if ((command.edit_mask & McpCommand::edit_light_range) != 0U)
        light.range = command.light.range;
    if ((command.edit_mask & McpCommand::edit_spot_inner) != 0U)
        light.inner_cone_degrees = command.light.inner_cone_degrees;
    if ((command.edit_mask & McpCommand::edit_spot_outer) != 0U)
        light.outer_cone_degrees = command.light.outer_cone_degrees;
}

[[nodiscard]] bool decode_mcp_prefab_overrides(
    const std::string_view json_text,
    std::vector<PrefabNodeOverride>& overrides,
    std::string& error) {
    overrides.clear();
    if (json_text.empty()) {
        return true;
    }
    const Json parsed = Json::parse(json_text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
        error = "invalid prefab overrides payload";
        return false;
    }
    overrides.reserve(parsed.size());
    const auto read_vec3 = [](const Json& arr) noexcept {
        return glm::vec3{
            arr[0].get<float>(),
            arr[1].get<float>(),
            arr[2].get<float>(),
        };
    };
    for (const auto& entry : parsed) {
        PrefabNodeOverride ov{};
        if (entry.contains("source_node_uuid")) {
            ov.source_node_uuid = parse_scene_uuid(
                entry["source_node_uuid"].get<std::string_view>());
        }
        if (entry.contains("node_index")) {
            ov.node_index = entry["node_index"].get<std::uint32_t>();
        }
        if (entry.contains("name")) {
            ov.name = entry["name"].get<std::string>();
        }
        if (entry.contains("visible")) {
            ov.visible = entry["visible"].get<bool>();
        }
        if (entry.contains("translation")) {
            ov.translation = read_vec3(entry["translation"]);
        }
        if (entry.contains("rotation_degrees")) {
            ov.rotation_degrees = read_vec3(entry["rotation_degrees"]);
        }
        if (entry.contains("scale")) {
            ov.scale = read_vec3(entry["scale"]);
        }
        if (entry.contains("base_color") ||
            entry.contains("metallic") ||
            entry.contains("roughness") ||
            entry.contains("ambient_occlusion")) {
            PbrMaterial mat{};
            if (entry.contains("base_color")) {
                const auto& c = entry["base_color"];
                mat.base_color = glm::vec4{
                    c[0].get<float>(),
                    c[1].get<float>(),
                    c[2].get<float>(),
                    c[3].get<float>(),
                };
            }
            if (entry.contains("metallic")) {
                mat.metallic = entry["metallic"].get<float>();
            }
            if (entry.contains("roughness")) {
                mat.roughness = entry["roughness"].get<float>();
            }
            if (entry.contains("ambient_occlusion")) {
                mat.ambient_occlusion = entry["ambient_occlusion"].get<float>();
            }
            ov.material = mat;
        }
        if (entry.contains("collider")) {
            const auto& c = entry["collider"];
            ColliderComponent col{};
            if (c.contains("enabled")) col.enabled = c["enabled"].get<bool>();
            if (c.contains("is_trigger")) col.is_trigger = c["is_trigger"].get<bool>();
            if (c.contains("shape")) {
                if (const auto s = parse_collider_shape(c["shape"].get<std::string_view>())) {
                    col.shape = *s;
                }
            }
            if (c.contains("center_offset")) col.center_offset = read_vec3(c["center_offset"]);
            if (c.contains("half_extents")) col.half_extents = read_vec3(c["half_extents"]);
            if (c.contains("radius")) col.radius = c["radius"].get<float>();
            if (c.contains("half_height")) col.half_height = c["half_height"].get<float>();
            if (c.contains("collision_layer")) col.collision_layer = c["collision_layer"].get<std::uint32_t>();
            if (c.contains("collision_mask")) col.collision_mask = c["collision_mask"].get<std::uint32_t>();
            ov.collider = col;
        }
        if (entry.contains("rigid_body")) {
            const auto& r = entry["rigid_body"];
            RigidBodyComponent rb{};
            if (r.contains("enabled")) rb.enabled = r["enabled"].get<bool>();
            if (r.contains("motion_type")) {
                if (const auto m = parse_rigid_body_motion_type(
                        r["motion_type"].get<std::string_view>())) {
                    rb.motion_type = *m;
                }
            }
            if (r.contains("mass")) rb.mass = r["mass"].get<float>();
            if (r.contains("gravity_scale")) rb.gravity_scale = r["gravity_scale"].get<float>();
            if (r.contains("linear_damping")) rb.linear_damping = r["linear_damping"].get<float>();
            if (r.contains("angular_damping")) rb.angular_damping = r["angular_damping"].get<float>();
            if (r.contains("lock_rotation")) rb.lock_rotation = r["lock_rotation"].get<bool>();
            if (r.contains("friction")) rb.friction = r["friction"].get<float>();
            if (r.contains("restitution")) rb.restitution = r["restitution"].get<float>();
            ov.rigid_body = rb;
        }
        if (entry.contains("audio_source")) {
            const auto& s = entry["audio_source"];
            AudioSourceComponent src{};
            if (s.contains("asset_path")) {
                static_cast<void>(
                    src.set_path(s["asset_path"].get<std::string_view>()));
            }
            if (s.contains("bus")) {
                if (const auto b =
                        parse_audio_bus_id(s["bus"].get<std::string_view>())) {
                    src.bus = *b;
                }
            }
            if (s.contains("attenuation")) {
                if (const auto a = parse_audio_attenuation_model(
                        s["attenuation"].get<std::string_view>())) {
                    src.attenuation = *a;
                }
            }
            if (s.contains("enabled")) src.enabled = s["enabled"].get<bool>();
            if (s.contains("spatial")) src.spatial = s["spatial"].get<bool>();
            if (s.contains("loop")) src.loop = s["loop"].get<bool>();
            if (s.contains("play_on_start")) {
                src.play_on_start = s["play_on_start"].get<bool>();
            }
            if (s.contains("streaming")) src.streaming = s["streaming"].get<bool>();
            if (s.contains("occlusion")) src.occlusion = s["occlusion"].get<bool>();
            if (s.contains("volume")) src.volume = s["volume"].get<float>();
            if (s.contains("pitch")) src.pitch = s["pitch"].get<float>();
            if (s.contains("volume_variance")) {
                src.volume_variance = s["volume_variance"].get<float>();
            }
            if (s.contains("pitch_variance")) {
                src.pitch_variance = s["pitch_variance"].get<float>();
            }
            if (s.contains("min_distance")) {
                src.min_distance = s["min_distance"].get<float>();
            }
            if (s.contains("max_distance")) {
                src.max_distance = s["max_distance"].get<float>();
            }
            if (s.contains("rolloff")) src.rolloff = s["rolloff"].get<float>();
            if (s.contains("doppler_factor")) {
                src.doppler_factor = s["doppler_factor"].get<float>();
            }
            if (s.contains("inner_cone_degrees")) {
                src.inner_cone_degrees = s["inner_cone_degrees"].get<float>();
            }
            if (s.contains("outer_cone_degrees")) {
                src.outer_cone_degrees = s["outer_cone_degrees"].get<float>();
            }
            if (s.contains("outer_cone_gain")) {
                src.outer_cone_gain = s["outer_cone_gain"].get<float>();
            }
            ov.audio_source = src;
        }
        if (entry.contains("audio_listener")) {
            const auto& l = entry["audio_listener"];
            AudioListenerComponent listener{};
            if (l.contains("enabled")) listener.enabled = l["enabled"].get<bool>();
            if (l.contains("volume_scale")) {
                listener.volume_scale = l["volume_scale"].get<float>();
            }
            if (l.contains("doppler_scale")) {
                listener.doppler_scale = l["doppler_scale"].get<float>();
            }
            ov.audio_listener = listener;
        }
        if (entry.contains("reverb_zone")) {
            const auto& z = entry["reverb_zone"];
            AudioReverbZoneComponent zone{};
            if (z.contains("enabled")) zone.enabled = z["enabled"].get<bool>();
            if (z.contains("inner_radius")) {
                zone.inner_radius = z["inner_radius"].get<float>();
            }
            if (z.contains("outer_radius")) {
                zone.outer_radius = z["outer_radius"].get<float>();
            }
            if (z.contains("wet_level")) zone.wet_level = z["wet_level"].get<float>();
            if (z.contains("decay_seconds")) {
                zone.decay_seconds = z["decay_seconds"].get<float>();
            }
            if (z.contains("damping")) zone.damping = z["damping"].get<float>();
            ov.reverb_zone = zone;
        }
        if (entry.contains("nav_obstacle")) {
            NavObstacleComponent obs{};
            if (!component_json::parse_nav_obstacle_json(entry["nav_obstacle"], obs)) {
                error = "Prefab override nav_obstacle is invalid.";
                return false;
            }
            ov.nav_obstacle = obs;
        }
        if (entry.contains("off_mesh_link")) {
            OffMeshLinkComponent link{};
            if (!component_json::parse_off_mesh_link_json(entry["off_mesh_link"], link)) {
                error = "Prefab override off_mesh_link is invalid.";
                return false;
            }
            ov.off_mesh_link = link;
        }
        if (entry.contains("npc_ai")) {
            NpcAiComponent npc{};
            if (!component_json::parse_npc_ai_json(entry["npc_ai"], npc)) {
                error = "Prefab override npc_ai is invalid.";
                return false;
            }
            ov.npc_ai = npc;
        }
        overrides.push_back(std::move(ov));
    }
    return true;
}

} // namespace

void EditorWindowDeleter::operator()(
    SDL_Window* const window) const noexcept {
    if (window != nullptr) {
        SDL_DestroyWindow(window);
    }
}

EditorApplication::EditorApplication() = default;

EditorApplication::~EditorApplication() {
    shutdown();
}

int EditorApplication::run(const int argc, char** argv) {
    std::vector<char*> arguments;
    bool share_editor = false;
    bool explicit_size = false;
    for (int i = 0; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--width" || arg == "--height" || arg.starts_with("--width=") || arg.starts_with("--height="))
            explicit_size = true;
        if (i > 0 && arg == "--agent-host") share_editor = true;
        else arguments.push_back(argv[i]);
    }
    const auto parsed = parse_cli_options(static_cast<int>(arguments.size()), arguments.data());
    if (!parsed) {
        std::cerr << "error: " << parsed.error << "\n\n"
                  << cli_usage(
                         argc > 0 ? argv[0] : "nane_editor");
        return 1;
    }
    if (parsed.options.show_help) {
        std::cout << "  --agent-host            Share this editor with local MCP agent sessions\n";
        std::cout << cli_usage(
            argc > 0 ? argv[0] : "nane_editor");
        return 0;
    }
    if (parsed.options.benchmark) {
        std::cerr
            << "error: editor mode does not support --benchmark; "
               "use nane for performance automation.\n";
        return 1;
    }
    options_ = parsed.options;
    if (options_.mcp_stdio) {
        std::streambuf* const original =
            std::cout.rdbuf(std::cerr.rdbuf());
        if (original != nullptr) {
            original_stdout_buffer_.emplace(*original);
        }
    }
    initialize(options_);
    ui_.load_workspace(!explicit_size, options_.mcp_stdio);
    if (share_editor) ui_.start_agent_host();
    if (options_.mcp_stdio) {
#ifdef NANE_TEAM_UI
        mcp_server_.start(ui_.team_ui.enabled());
#else
        mcp_server_.start();
#endif
    }
    main_loop(*plugins_);
    shutdown();
    return 0;
}

void EditorApplication::initialize(const CliOptions& options) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fatal(SDL_GetError());
    }
    window_.reset(SDL_CreateWindow(
        "nane Editor",
        static_cast<int>(options.width),
        static_cast<int>(options.height),
        Renderer::window_flags() |
            SDL_WINDOW_RESIZABLE |
            SDL_WINDOW_HIGH_PIXEL_DENSITY));
    if (!window_) {
        fatal(SDL_GetError());
    }
    // SDL on Windows uses the first icon group in this EXE, as does Explorer.
    // A bundled SDK can carry an older copy of the tool artwork.
#ifndef _WIN32
    apply_window_builtin_icon(window_.get(), BuiltinIconKind::editor);
#endif
    main_window_id_ = SDL_GetWindowID(window_.get());
    if (main_window_id_ == 0U) {
        fatal(SDL_GetError());
    }

    const auto asset_root = find_runtime_asset_root(options.project_path);
    if (!asset_root) {
        fatal(options.project_path.empty()
                  ? "Unable to locate the runtime assets directory."
                  : ("Unable to open project directory: " + options.project_path));
    }
    project_name_ = asset_root->project_name;
    std::string scene_error;
    if (!load_startup_scene(
            asset_root->path / asset_root->startup_scene_relative_path,
            scene_,
            scene_error))
        fatal(scene_error);
    const auto lighting = resolve_scene_lighting(options, scene_.lighting);
    renderer_.initialize(window_.get(), options.validation, options.present,
                         RunMode::scene, 1U, options.gpu_workload_iterations, options.project_anti_aliasing(asset_root->temporal_anti_aliasing),
                         options.mcp_stdio, true, true, lighting, RenderFixture::none,
                         options.model_vertex_format, asset_root->ocean_shader_directory(),
                         options.cluster_lod.value_or(asset_root->cluster_lod) && options.visibility_backend != "cpu",
                         asset_root->scene_draw_capacity, options.mesh_shaders.value_or(asset_root->mesh_shaders),
                         asset_root->surface_shader_directory(), asset_root->solar_day);
    std::string font_error;
    if (!configure_project_overlay_font(asset_root->path, project_overlay_font_, gameplay_, renderer_, font_error)) {
        fatal(font_error);
    }
    if (!renderer_.set_local_light_backend(options.local_light_backend)) {
        fatal("Invalid local-lighting backend");
    }
    static_cast<void>(renderer_.set_tone_mapper(
        resolve_scene_tone_mapper(options, scene_.tone_mapper)));
    if (!renderer_.set_fog_settings(resolve_scene_fog(options, scene_.fog))) {
        fatal("Invalid fog settings or unsupported sampled depth/HDR blending");
    }
    if (!renderer_.set_exposure_settings(resolve_scene_exposure(options, scene_.exposure))) {
        fatal("Invalid exposure settings");
    }
    if (!renderer_.set_color_grading(
            options.color_grading, options.color_grading_lut_size)) {
        fatal("Invalid color grading settings");
    }
    if (!renderer_.set_subsurface_mode(
            resolve_scene_subsurface(options, scene_.subsurface))) {
        fatal("Invalid subsurface mode");
    }
    renderer_.set_weighted_transparency(options.wboit);
    renderer_.set_texture_budget(options.texture_budget_mib);
    if (!renderer_.set_bloom_enabled(options.bloom)) fatal("Bloom is unsupported on this device.");
    if (!renderer_.set_motion_blur_settings(options.motion_blur)) {
        fatal("Invalid motion blur settings for the selected AA mode");
    }
    if (!renderer_.set_depth_prepass(
            options.depth_prepass, options.depth_prepass_override)) {
        fatal("Invalid depth prepass mode");
    }
    if (!renderer_.set_lod_fade(resolve_scene_lod_fade(options, scene_.lod_fade), options.lod_fade_seconds)) {
        fatal("Invalid model LOD fade settings");
    }


    VisibilitySettings visibility{options.frustum_culling, options.occlusion_culling, options.lod,
                                  options.dynamic_shadows};
    project_cluster_error_pixels_ = asset_root->cluster_error_pixels;
    renderer_.set_vegetation_aa(scene_.vegetation_aa);
    visibility.impostor_type = options.impostor_type.value_or(
        options.spherical_impostors ? (*options.spherical_impostors ? ImpostorType::spherical : ImpostorType::off)
        : effective_impostor_type(scene_.impostor_type,scene_.spherical_impostors));
    visibility.spherical_impostors = visibility.impostor_type == ImpostorType::spherical;
    visibility.impostor_debug = options.impostor_debug;
    visibility.impostor_quality = options.impostor_quality.value_or(scene_.impostor_quality);
    visibility.impostor_diameter_pixels = scene_.impostor_diameter_pixels;
    visibility.foliage_alpha = scene_.foliage_alpha;
    visibility.cluster_error_pixels = options.cluster_error_pixels.value_or(scene_.lod_error_pixels.value_or(project_cluster_error_pixels_));
    visibility.coarse_front_to_back = options.coarse_front_to_back;
    visibility.cpu_hierarchy = options.cpu_hierarchy;
    visibility.backend = options.visibility_backend == "cpu" ? VisibilitySettings::Backend::cpu
                         : options.visibility_backend == "gpu"
                             ? VisibilitySettings::Backend::gpu
                             : VisibilitySettings::Backend::automatic;
    if (visibility.backend == VisibilitySettings::Backend::gpu &&
        !renderer_.gpu_visibility_available()) {
        fatal("GPU visibility is unavailable on this device");
    }
    renderer_.set_visibility_settings(visibility);
    if (options.wireframe && !renderer_.set_wireframe(true))
        fatal("Triangle wireframe requires authored geometry, fillModeNonSolid and independentBlend");
    scene_instances_.reserve(max_scene_nodes);
    scene_models_.reserve(max_scene_nodes);

    input_actions_.set_hardware_polling_enabled(true);
    {
        std::error_code fs_ec;
        const std::filesystem::path bindings_path =
            asset_root->path / "config" / "input_bindings.json";
        if (std::filesystem::is_regular_file(bindings_path, fs_ec) && !fs_ec) {
            std::string bindings_error;
            if (!load_input_bindings_file(
                    bindings_path, input_actions_, bindings_error)) {
                std::cerr << "warning: failed to load input bindings '"
                          << bindings_path.string() << "': "
                          << bindings_error << "\n";
            }
        }
    }
    {
        std::string audio_error;
        if (!audio_engine_.initialize(
                AudioEngineOptions{
                    .asset_root = asset_root->path,
                    .enable_hardware_output = true,
                },
                audio_error)) {
            std::cerr << "warning: hardware audio output unavailable ("
                      << audio_error
                      << "); falling back to headless mixer.\n";
            audio_error.clear();
            if (!audio_engine_.initialize(
                    AudioEngineOptions{
                        .asset_root = asset_root->path,
                        .enable_hardware_output = false,
                    },
                    audio_error)) {
                std::cerr << "warning: headless audio initialization failed: "
                          << audio_error << "\n";
            }
        }
    }

    ui_.initialize(
        window_.get(),
        renderer_,
        &audio_engine_,
        &input_actions_,
        options.project_path,
        &gameplay_,
        &edit_animator_preview_);
    plugins_ = std::make_unique<FramePlugins>(FramePluginServices{
        scene_, gameplay_, input_actions_, &renderer_, &audio_engine_});
#ifdef _WIN32
    try {
        plugins_->load_project(ui_.plugin_context.root, true);
    } catch (const std::exception& error) {
        // Keep the project editable so an incompatible plugin can be disabled.
        ui_.plugin_panel.startup_error = error.what();
        std::cerr << "Project plugins not loaded: " << error.what() << '\n';
        ui_.plugin_panel.open(ui_.plugin_context);
    }
#endif
    ui_.project_services = plugins_->services();
#ifdef NANE_TEAM_UI
    ui_.team_ui.bind(ui_.project_services,ui_.plugin_context.root);
#endif
    renderer_.bind_project_services(ui_.project_services);
    reset_scene_weather();
    camera_ = scene_startup_camera(scene_, options.camera_z_explicit
        ? std::optional<double>(options.camera_z) : std::nullopt);
    edit_camera_before_play_ = camera_;
    observed_play_state_ = ui_.play_state();
    update_scene_snapshot();
    renderer_.enable_async_assets();

    const auto now = std::chrono::steady_clock::now();
    last_camera_tick_ = now;
    last_title_update_ = now;
    running_ = true;
    std::cout
        << "Editor controls: LMB select, Shift+LMB toggle group, W/E/R gizmo, F focus, Ctrl+D "
           "duplicate, Delete remove, RMB + WASD fly camera, F11 fullscreen Scene View, "
           "F9 viewport statistics. Play controls: "
           "WASD move/turn, Shift run, Space jump, mouse orbit, "
           "Esc release mouse, LMB viewport recapture.\n";
}

void EditorApplication::main_loop(FramePlugins& plugins) {
    using Clock = std::chrono::steady_clock;
    constexpr auto ui_interval = std::chrono::nanoseconds(1'000'000'000 / 60);
    auto next_ui = Clock::time_point::min();
    ImDrawData* draw_data = nullptr; // Owned by ImGui until its next NewFrame.
    std::uint64_t draw_swapchain = 0, draw_viewport = 0;
    auto last_input = Clock::now();
    auto last_frame_end = last_input;
    auto main_mode = options_.present;
    while (running_) {
        if (draw_data && !ui_.has_visible_scene()) {
            const auto delay = next_ui - Clock::now();
            if (delay > Clock::duration::zero())
                SDL_DelayNS(std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count());
        }
        const auto frame_begin = Clock::now();
        const float delta_seconds = static_cast<float>(
            std::chrono::duration<double>(
                frame_begin - last_camera_tick_).count());
        last_camera_tick_ = frame_begin;

        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            process_event(event);
            last_input = frame_begin;
        }
        ui_.tick_agents(scene_);
#ifdef _WIN32
        if (auto reply = ui_.plugin_panel.poll()) {
            complete_mcp_result(reply->token, reply->error.empty(),
                reply->error.empty() ? "Project plugins" : reply->error, reply->data.dump());
        }
#endif
        if (options_.mcp_stdio) {
            process_mcp_commands();
            complete_mcp_screenshot();
        }
        if (!running_ || ui_.wants_quit()) break;

        int pixel_width = 0;
        int pixel_height = 0;
        SDL_GetWindowSizeInPixels(
            window_.get(), &pixel_width, &pixel_height);
        if (pixel_width <= 0 || pixel_height <= 0 ||
            ((SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_MINIMIZED) &&
             ImGui::GetPlatformIO().Viewports.Size <= 1)) {
            SDL_WaitEventTimeout(nullptr, 50);
            last_frame_end = Clock::now();
            continue;
        }

        if (draw_data) {
            const auto desired = ui_.main_has_scene() ? options_.present : PresentPreference::fifo;
            if (main_mode != desired) {
                renderer_.set_present_mode(desired);
                main_mode = desired;
            }
        }
        if (const auto extent =
                ui_.consume_viewport_resize(frame_begin)) {
            static_cast<void>(
                renderer_.prepare_editor_viewport(*extent));
        }

        if (renderer_.poll_assets()) {
            if (sublevels_.enabled() && ui_.play_state() == EditorPlayState::playing) scene_.mark_content_changed();
            submitted_scene_revision_ = 0;
        }
        if (frame_begin - last_metrics_update_ >= std::chrono::milliseconds(250)) {
            ui_metrics_ = renderer_.metrics_snapshot();
            last_metrics_update_ = frame_begin;
        }
        const bool ui_updated = !draw_data || frame_begin >= next_ui ||
            draw_swapchain != renderer_.swapchain_generation() ||
            draw_viewport != renderer_.editor_viewport_generation();
        if (ui_updated) {
            next_ui = frame_begin + ui_interval;
            ui_.synchronize_renderer(renderer_);
            const editor_panels::Scope extensions(ui_.project_services, loaded_game_module_.editor_services());
            ui_.begin_frame(scene_, renderer_, camera_, ui_metrics_, frame_begin);
            draw_data = ui_.end_frame();
            draw_swapchain = renderer_.swapchain_generation();
            draw_viewport = renderer_.editor_viewport_generation();
        }
        ui_.update_camera_input();
        if (ui_.wants_quit()) {
            running_ = false;
            break;
        }
        if (ui_.consume_startup_camera_requested()) {
            camera_ = scene_startup_camera(scene_, options_.camera_z_explicit
                ? std::optional<double>(options_.camera_z) : std::nullopt);
        }
        if (ui_.consume_scene_replaced()) {
            renderer_.set_vegetation_aa(scene_.vegetation_aa);
            auto visibility = renderer_.visibility_settings();
            visibility.impostor_type = options_.impostor_type.value_or(
                options_.spherical_impostors ? (*options_.spherical_impostors ? ImpostorType::spherical : ImpostorType::off)
                : effective_impostor_type(scene_.impostor_type,scene_.spherical_impostors));
            visibility.spherical_impostors = visibility.impostor_type == ImpostorType::spherical;
            visibility.impostor_debug = options_.impostor_debug;
            visibility.impostor_quality = options_.impostor_quality.value_or(scene_.impostor_quality);
            visibility.impostor_diameter_pixels = scene_.impostor_diameter_pixels;
            visibility.foliage_alpha = scene_.foliage_alpha;
            visibility.cluster_error_pixels = options_.cluster_error_pixels.value_or(scene_.lod_error_pixels.value_or(project_cluster_error_pixels_));
            renderer_.set_visibility_settings(visibility);
            if (!renderer_.set_lod_fade(resolve_scene_lod_fade(options_, scene_.lod_fade), options_.lod_fade_seconds))
                fatal("Scene LOD fade pattern is invalid.");

            if (!renderer_.set_exposure_settings(resolve_scene_exposure(options_, scene_.exposure)))
                fatal("Scene exposure settings are invalid.");
            if (!renderer_.set_lighting_settings(resolve_scene_lighting(options_, scene_.lighting)))
                fatal("Scene lighting is unavailable; restart the editor with --gi voxel or a supported shadow resolution.");
            if (!renderer_.set_tone_mapper(
                    resolve_scene_tone_mapper(options_, scene_.tone_mapper)))
                fatal("Scene tone mapper is invalid.");
            if (!renderer_.set_subsurface_mode(
                    resolve_scene_subsurface(options_, scene_.subsurface)))
                fatal("Scene subsurface mode is invalid.");
            reset_scene_weather();
            if (!renderer_.set_fog_settings(resolve_scene_fog(options_, scene_.fog)))
                fatal("Scene fog is unavailable on this GPU or invalid.");
            submitted_scene_revision_ = 0U;
            renderer_.invalidate_editor_scene();
        }
        if (auto material_update =
                ui_.consume_saved_material_update()) {
            if (renderer_.apply_editor_material(
                    material_update->relative_path,
                    material_update->material,
                    material_update->tessellation,
                    material_update->coverage)) {
                submitted_scene_revision_ = 0U;
                renderer_.invalidate_editor_scene();
            }
        }
        synchronize_gameplay_state();
        if (auto save_rel = ui_.consume_quick_save_request()) {
            std::string saved_path;
            std::string save_err;
            if (quick_save_gameplay(saved_path, save_err, *save_rel)) {
                ui_.report_save_load_feedback(
                    "Saved game state to " + saved_path, {});
            } else {
                ui_.report_save_load_feedback({}, std::move(save_err));
            }
        }
        if (auto load_rel = ui_.consume_quick_load_request()) {
            std::string loaded_path;
            std::string load_err;
            if (quick_load_gameplay(loaded_path, load_err, *load_rel)) {
                ui_.report_save_load_feedback(
                    "Loaded game state from " + loaded_path, {});
            } else {
                ui_.report_save_load_feedback({}, std::move(load_err));
            }
        }
        renderer_.set_lighting_paused(
            ui_.play_state() == EditorPlayState::paused);
        audio_engine_.set_gameplay_paused(
            ui_.play_state() == EditorPlayState::paused);
        if (ui_.play_state() == EditorPlayState::edit) {
            ui_.update_sequencer_edit_preview(
                delta_seconds, scene_, renderer_, camera_);
        }
        if (ui_.play_state() == EditorPlayState::playing && sublevels_.enabled()) {
            std::string error;
            sublevels_.update(scene_, camera_.position(), error);
            if (!error.empty()) std::cerr << "Sublevel: " << error << '\n';
        }
        plugins.before_update(delta_seconds);
        update_scene_snapshot();
        if (ui_.play_state() == EditorPlayState::playing) {
            update_gameplay(delta_seconds);
        } else {
            input_actions_.begin_frame(delta_seconds);
            if (ui_.play_state() == EditorPlayState::edit) {
                if (!ui_.sequencer_locks_edit_camera()) {
                    ui_.update_edit_camera(camera_, delta_seconds);
                }
                const SkeletalAssetProvider skeletal_provider =
                    make_renderer_skeletal_provider(&renderer_);
                std::span<const SceneWorldNode> preview_world_nodes{};
                if (!scene_.animators().owners().empty() &&
                    edit_animator_preview_.has_any_active_preview()) {
                    if (edit_world_instance_id_ != scene_.instance_id() ||
                        edit_world_content_revision_ !=
                            scene_.content_revision() ||
                        edit_world_structure_revision_ !=
                            scene_.structure_revision()) {
                        scene_.build_world_nodes(
                            edit_world_nodes_, edit_world_ancestors_);
                        edit_world_instance_id_ = scene_.instance_id();
                        edit_world_content_revision_ =
                            scene_.content_revision();
                        edit_world_structure_revision_ =
                            scene_.structure_revision();
                    }
                    preview_world_nodes = edit_world_nodes_;
                }
                edit_animator_preview_.update(
                    delta_seconds,
                    scene_,
                    nullptr,
                    nullptr,
                    skeletal_provider,
                    audio_engine_.initialized() ? &audio_engine_ : nullptr,
                    preview_world_nodes,
                    true);
                audio_engine_.set_listener(AudioListenerState{
                    .position = camera_.position(),
                    .forward = camera_.forward(),
                    .up = glm::vec3(0.0F, 1.0F, 0.0F),
                });
            }
            audio_engine_.update(delta_seconds);
        }
        if (renderer_.editor_scene_needs_sync()) {
            update_scene_snapshot();
        }

        if (ui_.play_state() == EditorPlayState::edit) update_light_preview();
        FrameTimings timings{};
        const std::uint64_t viewport_generation_before =
            renderer_.editor_viewport_generation();
        ui_.update_selection_highlight(scene_, renderer_);
        renderer_.set_weather(scene_.weather);
        if (ui_.play_state() == EditorPlayState::edit) update_snow_preview(delta_seconds);
        renderer_.update_baked_probe_volume(scene_);
        if (ui_.weather_playback_enabled()) {
            renderer_.update_rain_shelters(scene_, camera_.position());
        }
        const bool rendered = renderer_.draw_frame(
            timings, camera_.view_matrix(),
            (ui_updated || ui_.main_has_scene() || renderer_.screenshot_pending()) ? draw_data : nullptr,
            loaded_game_module_.spot_shadow_selector());
        plugins.after_render({.editor_preview = ui_.play_state() == EditorPlayState::edit, .submitted = rendered});
        if (const auto pick = renderer_.take_viewport_pick()) {
            if (!pick->result || !ui_.apply_viewport_pick(scene_, *pick)) {
                if (pick->token)
                    complete_mcp_result(pick->token, false, "Scene or selection changed during viewport picking");
            } else if (pick->token) {
                Json result{{"selection", node_id_json(ui_.selected_node())},
                            {"selection_count", ui_.selected_node() ? 1U + ui_.additional_selection().size() : 0U},
                            {"hit", node_id_json(pick->result->node)}};
                if (pick->result->placement) result["placement"] = pick->result->placement;
                complete_mcp_result(pick->token, true, "Viewport pick completed", result.dump());
            }
        }
        if (options_.mcp_stdio) {
            complete_mcp_screenshot();
        }
        // Dear ImGui requires the platform phase after every completed frame,
        // including a frame where the main swapchain was rebuilt and no main
        // submission was produced. Skip GPU rendering in that case because a
        // format change may have retired the old scene image descriptor.
        const bool scene_texture_still_valid =
            viewport_generation_before ==
            renderer_.editor_viewport_generation();
        ui_.finish_platform_windows(
            ui_updated, rendered && scene_texture_still_valid, options_.present);
        if (!rendered) {
            continue;
        }
        update_window_title();
        const auto frame_end = Clock::now();
        timings.cpu_frame_ms = std::chrono::duration<double, std::milli>(frame_end - last_frame_end).count();
        last_frame_end = frame_end;
        renderer_.record_metrics(timings);
        if (!ui_.has_visible_scene() && ui_.play_state() == EditorPlayState::edit &&
            frame_begin - last_input > std::chrono::milliseconds(750) && !ImGui::IsAnyItemActive()) {
            SDL_WaitEventTimeout(nullptr, 250);
        }
    }
}

void EditorApplication::bind_game_ui_callbacks() noexcept {
    const GameUiHostCallbacks callbacks{
        .user_data = this,
        .query_host_state = [](void* const ud, GameUiHostState& out_state) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            out_state.set_present_mode_label(
                self->ui_.scene_present_mode(self->renderer_));
            out_state.fullscreen = false;
            out_state.set_anti_aliasing_label(
                to_string(self->renderer_.anti_aliasing()));
            out_state.dynamic_shadows = self->renderer_.lighting_settings().dynamic;
            out_state.shadow_resolution = self->renderer_.shadow_resolution();
            bool any_sky = false;
            try {
                self->scene_.build_hierarchy_rows(
                    self->ui_sky_rows_scratch_, {}, SceneHierarchyScope::all);
                for (const SceneHierarchyRow& row : self->ui_sky_rows_scratch_) {
                    if (const auto node = self->scene_.node(row.id)) {
                        if (node->get().kind == SceneNodeKind::environment &&
                            node->get().visible) {
                            any_sky = true;
                            break;
                        }
                    }
                }
            } catch (...) {
                any_sky = true;
            }
            out_state.sky_enabled = any_sky;
            out_state.exposure_ev = self->renderer_.exposure_settings().compensation_ev;
            out_state.impostor_type = self->renderer_.visibility_settings().impostor_type;
            out_state.spherical_impostors = self->renderer_.visibility_settings().spherical_impostors;
            out_state.impostor_diameter_pixels = self->renderer_.visibility_settings().impostor_diameter_pixels;
            out_state.foliage_alpha = self->renderer_.visibility_settings().foliage_alpha;
            out_state.cluster_lod = self->renderer_.cluster_lod_enabled();
            out_state.lod_error_pixels = self->renderer_.visibility_settings().cluster_error_pixels;
            out_state.bloom_enabled = self->renderer_.bloom_enabled();
        },
        .cycle_present_mode = [](void* const ud, const int delta) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            const std::string_view cur = self->ui_.scene_present_mode(self->renderer_);
            int idx = cur == "IMMEDIATE" ? 0
                    : (cur == "MAILBOX" ? 1 : 2);
            idx = (idx + (delta >= 0 ? 1 : 2)) % 3;
            constexpr std::array<PresentPreference, 3U> kPrefs{
                PresentPreference::immediate,
                PresentPreference::mailbox,
                PresentPreference::fifo,
            };
            self->options_.present = kPrefs[static_cast<std::size_t>(idx)];
            self->renderer_.reset_metrics();
        },
        .set_fullscreen = [](void* const /*ud*/, const bool /*enabled*/) noexcept {},
        .cycle_anti_aliasing = [](void* const ud, const int /*delta*/) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            self->renderer_.cycle_anti_aliasing();
            self->renderer_.reset_metrics();
        },
        .set_dynamic_shadows = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            LightingSettings lighting = self->renderer_.lighting_settings();
            lighting.dynamic = enabled;
            if (self->renderer_.set_lighting_settings(lighting)) {
                self->renderer_.reset_metrics();
            }
        },
        .cycle_shadow_resolution = [](void* const ud, const int delta) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            LightingSettings lighting = self->renderer_.lighting_settings();
            std::size_t current_idx = 0U;
            for (std::size_t i = 0U; i < shadow_resolutions.size(); ++i) {
                if (shadow_resolutions[i] == lighting.shadow_resolution) {
                    current_idx = i;
                    break;
                }
            }
            for (std::size_t probe = 1U; probe <= shadow_resolutions.size(); ++probe) {
                const std::size_t candidate_idx = delta >= 0
                    ? (current_idx + probe) % shadow_resolutions.size()
                    : (current_idx + shadow_resolutions.size() - (probe % shadow_resolutions.size())) %
                          shadow_resolutions.size();
                const std::uint32_t candidate = shadow_resolutions[candidate_idx];
                if (self->renderer_.supports_shadow_resolution(candidate)) {
                    lighting.shadow_resolution = candidate;
                    static_cast<void>(self->renderer_.set_lighting_settings(lighting));
                    self->renderer_.reset_metrics();
                    break;
                }
            }
        },
        .set_sky_enabled = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            try {
                bool modified = false;
                self->scene_.build_hierarchy_rows(
                    self->ui_sky_rows_scratch_, {}, SceneHierarchyScope::all);
                for (const SceneHierarchyRow& row : self->ui_sky_rows_scratch_) {
                    if (auto node = self->scene_.node(row.id)) {
                        if (node->get().kind == SceneNodeKind::environment &&
                            node->get().visible != enabled) {
                            node->get().visible = enabled;
                            modified = true;
                        }
                    }
                }
                if (modified) {
                    self->scene_.mark_content_changed();
                    self->update_scene_snapshot();
                }
            } catch (...) {
            }
        },
        .adjust_exposure_ev = [](void* const ud, const float delta_ev) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            ExposureSettings exp = self->renderer_.exposure_settings();
            exp.compensation_ev = std::clamp(exp.compensation_ev + delta_ev, -6.0F, 6.0F);
            static_cast<void>(self->renderer_.set_exposure_settings(exp));
        },
        .set_bloom_enabled = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            static_cast<void>(self->renderer_.set_bloom_enabled(enabled));
        },
        .set_impostor_type = [](void* ud, ImpostorType type) noexcept {
            auto& renderer = static_cast<EditorApplication*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            settings.impostor_type = type;
            settings.spherical_impostors = type == ImpostorType::spherical;
            renderer.set_visibility_settings(settings);
        },
        .set_spherical_impostors = [](void* ud, bool enabled) noexcept {
            auto& renderer = static_cast<EditorApplication*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            settings.impostor_type = enabled ? ImpostorType::spherical : ImpostorType::off;
            settings.spherical_impostors = enabled;
            renderer.set_visibility_settings(settings);
        },
        .set_impostor_diameter_pixels = [](void* ud, float pixels) noexcept {
            auto& renderer = static_cast<EditorApplication*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            if (settings.impostor_diameter_pixels != pixels) {
                settings.impostor_diameter_pixels = pixels;
                renderer.set_visibility_settings(settings);
            }
        },
        .set_foliage_alpha = [](void* ud, FoliageAlphaSettings value) noexcept {
            auto& renderer = static_cast<EditorApplication*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            if (settings.foliage_alpha != value) {
                settings.foliage_alpha = value;
                renderer.set_visibility_settings(settings);
            }
        },
        .set_lod_error_pixels = [](void* ud, float pixels) noexcept {
            auto& renderer = static_cast<EditorApplication*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            if (renderer.cluster_lod_enabled() && settings.cluster_error_pixels != pixels) {
                settings.cluster_error_pixels = pixels;
                renderer.set_visibility_settings(settings);
            }
        },
        .on_new_game = [](void* const ud) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            self->pending_gameplay_restart_ = true;
        },
        .on_restart_game = [](void* const ud) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            self->pending_gameplay_restart_ = true;
        },
        .on_quit_requested = [](void* const ud) noexcept {
            auto* const self = static_cast<EditorApplication*>(ud);
            self->pending_gameplay_stop_to_edit_ = true;
        },
    };
    gameplay_.game_ui().set_host_callbacks(callbacks);
}

void EditorApplication::reset_scene_weather() {
    renderer_.set_weather_paused(!ui_.weather_playback_enabled());
    renderer_.clear_snow_tracks();
    renderer_.reset_weather(scene_.weather);
}

void EditorApplication::synchronize_gameplay_state() {
    const EditorPlayState requested_state = ui_.play_state();
    if (requested_state == observed_play_state_) {
        return;
    }
    if (observed_play_state_ == EditorPlayState::edit &&
        requested_state != EditorPlayState::edit) {
        sublevels_.configure(ui_.asset_root(), scene_.sublevels);
        gameplay_renderer_bridge_ = make_gameplay_renderer_bridge(renderer_);
        const SkeletalAssetProvider skeletal_provider =
            gameplay_renderer_bridge_.skeletal_provider;
        edit_animator_preview_.clear(&skeletal_provider);
        renderer_.clear_skinned_model_poses();
        edit_camera_before_play_ = camera_;
        update_scene_snapshot();
        const SceneRenderView initial_view = scene_.build_render_view(
            scene_instances_, scene_models_, scene_lights_, plugins_->services());
        const FlyCamera startup_camera = scene_startup_camera(
            scene_,
            options_.camera_z_explicit
                ? std::optional<double>(options_.camera_z)
                : std::nullopt);
        if (loaded_game_module_.lighting_preview() || loaded_game_module_.dynamic_lighting_preview()) {
            dynamic_lights_ready_ = false;
            static_cast<void>(renderer_.set_runtime_lights({}, 0.F));
            preview_light_scale_.reset();
            preview_light_count_ = 0;
        }
        loaded_game_module_.unload(&gameplay_);
        if (snow_active_) (void)renderer_.set_surface_data({});
        snow_ready_ = snow_active_ = false;
        ui_.preview_snow_amount.reset();
        preview_load_pending_ = true;
        loaded_module_project_root_.clear();
        loaded_module_asset_root_.clear();
        gameplay_.set_content_asset_root(ui_.asset_root());
        std::string error;
        const std::filesystem::path project_dir = ui_.asset_root().parent_path();
        if (!project_dir.empty() &&
            std::filesystem::exists(project_dir / project_manifest_filename)) {
            const ProjectInspection proj_insp =
                inspect_project_directory(project_dir);
            const std::filesystem::path module_dll =
                resolve_project_game_module_path(proj_insp);
            if (!module_dll.empty()) {
                loaded_module_project_root_ = proj_insp.project_directory;
                loaded_module_asset_root_ = ui_.asset_root();
                const GameModuleHostContext host{
                    .project_root = &loaded_module_project_root_,
                    .asset_root = &loaded_module_asset_root_,
                    .scene = &scene_,
                    .session = &gameplay_,
                    .audio_engine = audio_engine_.initialized()
                        ? &audio_engine_
                        : nullptr,
                    .input_actions = &input_actions_,
                    .services = plugins_->services(),
                };
                if (!loaded_game_module_.load(
                        module_dll, host, true, error)) {
                    ui_.report_asset_error(std::move(error));
                    ui_.stop_play(scene_);
                    camera_ = edit_camera_before_play_;
                    submitted_scene_revision_ = 0U;
                    renderer_.invalidate_editor_scene();
                    observed_play_state_ = EditorPlayState::edit;
                    return;
                }
            }
        }
        bind_game_ui_callbacks();
        if (const NavMeshData* const ed_nav = ui_.editor_navmesh();
            ed_nav != nullptr && !ed_nav->empty()) {
            gameplay_.set_startup_navmesh(*ed_nav);
        } else {
            gameplay_.set_startup_navmesh(NavMeshData{});
        }
        gameplay_.set_startup_navmesh_path(ui_.editor_navmesh_relative_path());
        if (!gameplay_.start(
                scene_,
                initial_view,
                startup_camera,
                camera_,
                error,
                &gameplay_renderer_bridge_,
                audio_engine_.initialized() ? &audio_engine_ : nullptr,
                &input_actions_)) {
            loaded_game_module_.unload(&gameplay_);
            ui_.report_asset_error(std::move(error));
            ui_.stop_play(scene_);
            camera_ = edit_camera_before_play_;
            submitted_scene_revision_ = 0U;
            renderer_.invalidate_editor_scene();
            observed_play_state_ = EditorPlayState::edit;
            return;
        }
        submitted_scene_revision_ = 0U;
        update_scene_snapshot();
        gameplay_.transform_registry().sync_outputs(
            nullptr, &gameplay_renderer_bridge_.transform_sink);
        renderer_.snap_runtime_transforms();
    } else if (requested_state == EditorPlayState::edit) {
        sublevels_.stop();
        pending_gameplay_restart_ = false;
        pending_gameplay_stop_to_edit_ = false;
        gameplay_.stop(
            audio_engine_.initialized() ? &audio_engine_ : nullptr,
            gameplay_renderer_bridge_.context != nullptr
                ? &gameplay_renderer_bridge_
                : nullptr);
        loaded_game_module_.unload(&gameplay_);
        camera_ = edit_camera_before_play_;
        submitted_scene_revision_ = 0U;
        renderer_.invalidate_editor_scene();
    }

    if (requested_state == EditorPlayState::edit || observed_play_state_ == EditorPlayState::edit) {
        reset_scene_weather();
        audio_engine_.stop_thunder();
    }
    observed_play_state_ = requested_state;
}

void EditorApplication::update_gameplay(
    const float delta_seconds) {
    if (pending_gameplay_restart_) {
        pending_gameplay_restart_ = false;
        GameUiConfig cfg = gameplay_.game_ui().config();
        cfg.start_in_main_menu = false;
        const std::string saved_locale(gameplay_.localization().locale());
        ui_.stop_play(scene_);
        synchronize_gameplay_state();
        gameplay_.configure_game_ui(cfg);
        ui_.start_play(scene_);
        synchronize_gameplay_state();
        if (!saved_locale.empty()) {
            static_cast<void>(gameplay_.localization().set_locale(saved_locale));
        }
        return;
    }
    const GameplayFrameInput frame_input = ui_.gameplay_input(delta_seconds);
    if (ui_.play_state() != EditorPlayState::playing) {
        observed_play_state_ = ui_.play_state();
        renderer_.set_lighting_paused(
            observed_play_state_ == EditorPlayState::paused);
        audio_engine_.set_gameplay_paused(
            observed_play_state_ == EditorPlayState::paused);
        audio_engine_.update(delta_seconds);
        return;
    }
    if (!gameplay_.update(
            frame_input,
            delta_seconds,
            scene_,
            gameplay_renderer_bridge_,
            camera_,
            audio_engine_.initialized() ? &audio_engine_ : nullptr,
            &input_actions_)) {
        fatal("Gameplay runtime lost its player scene node.");
    }
    renderer_.set_lighting_paused(
        gameplay_.game_ui().blocks_gameplay_simulation());
    if (pending_gameplay_stop_to_edit_) {
        pending_gameplay_stop_to_edit_ = false;
        ui_.stop_play(scene_);
        synchronize_gameplay_state();
    }
}

void EditorApplication::process_event(
    const SDL_Event& event) {
    ui_.process_event(event);
    if (event.type == SDL_EVENT_QUIT) {
        ui_.request_quit();
        return;
    }
    if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
        event.window.windowID == main_window_id_) {
        ui_.request_quit();
        return;
    }
    if ((event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
         event.type == SDL_EVENT_WINDOW_RESIZED) &&
        event.window.windowID == main_window_id_) {
        renderer_.request_resize();
        return;
    }
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_F4 &&
        event.key.windowID == main_window_id_ && (event.key.mod & SDL_KMOD_ALT) == 0 &&
        (ImGui::GetCurrentContext() == nullptr || !ImGui::GetIO().WantTextInput)) {
        ui_.toggle_wireframe(renderer_);
        return;
    }
    if (event.type == SDL_EVENT_KEY_DOWN &&
        !event.key.repeat &&
        ui_.play_state() == EditorPlayState::playing &&
        (ImGui::GetCurrentContext() == nullptr ||
         !ImGui::GetIO().WantTextInput)) {
        if (event.key.key == SDLK_F5 &&
            (event.key.mod & SDL_KMOD_SHIFT) == 0) {
            std::string saved_path;
            std::string save_error;
            if (quick_save_gameplay(saved_path, save_error)) {
                ui_.report_save_load_feedback(
                    "Saved game state to " + saved_path, {});
            } else {
                ui_.report_save_load_feedback({}, save_error);
                ui_.report_asset_error(std::move(save_error));
            }
        } else if (event.key.key == SDLK_F9 && (event.key.mod & SDL_KMOD_SHIFT) != 0 &&
                   (event.key.mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0) {
            std::string loaded_path;
            std::string load_error;
            if (quick_load_gameplay(loaded_path, load_error)) {
                ui_.report_save_load_feedback(
                    "Loaded game state from " + loaded_path, {});
            } else {
                ui_.report_save_load_feedback({}, load_error);
                ui_.report_asset_error(std::move(load_error));
            }
        }
    }
}

std::filesystem::path EditorApplication::resolve_save_file_path(
    const std::string_view relative_path,
    std::string& error) const {
    error.clear();
    if (ui_.asset_root().empty()) {
        error = "Editor asset root is unavailable for save files.";
        return {};
    }
    if (relative_path.empty() ||
        relative_path.size() > 255U ||
        !relative_path.ends_with(".nanesave.json") ||
        relative_path.front() == '/' ||
        relative_path.front() == '\\' ||
        relative_path.find('\\') != std::string_view::npos ||
        relative_path.find(':') != std::string_view::npos) {
        error =
            "Save path must be a relative .nanesave.json path with forward slashes.";
        return {};
    }
    std::size_t seg_start = 0U;
    for (std::size_t i = 0U; i <= relative_path.size(); ++i) {
        if (i != relative_path.size() && relative_path[i] != '/') {
            continue;
        }
        const std::string_view seg =
            relative_path.substr(seg_start, i - seg_start);
        if (seg.empty() || seg == "." || seg == "..") {
            error = "Save path must not contain empty or parent segments.";
            return {};
        }
        seg_start = i + 1U;
    }
    std::filesystem::path resolved = ui_.asset_root();
    for (std::size_t pos = 0U; pos < relative_path.size();) {
        const std::size_t slash = relative_path.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos
            ? relative_path.substr(pos)
            : relative_path.substr(pos, slash - pos);
        resolved /= std::filesystem::path(seg);
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1U;
    }
    return resolved;
}

bool EditorApplication::quick_save_gameplay(
    std::string& out_relative_path,
    std::string& error,
    const std::string_view relative_path) {
    out_relative_path.clear();
    if (!gameplay_.active()) {
        error = "Quick Save requires an active Play session.";
        return false;
    }
    const std::filesystem::path full_path =
        resolve_save_file_path(relative_path, error);
    if (full_path.empty()) {
        return false;
    }
    if (!gameplay_.save_game_state(full_path, error)) {
        return false;
    }
    out_relative_path.assign(relative_path);
    return true;
}

bool EditorApplication::quick_load_gameplay(
    std::string& out_relative_path,
    std::string& error,
    const std::string_view relative_path) {
    out_relative_path.clear();
    if (!gameplay_.active()) {
        error = "Quick Load requires an active Play session.";
        return false;
    }
    const std::filesystem::path full_path =
        resolve_save_file_path(relative_path, error);
    if (full_path.empty()) {
        return false;
    }
    if (!gameplay_.load_game_state(full_path, scene_, gameplay_renderer_bridge_, camera_, error)) {
        return false;
    }
    out_relative_path.assign(relative_path);
    return true;
}

void EditorApplication::process_mcp_commands() {
    McpCommand command{};
    while (mcp_control_.try_next_command(command)) {
        execute_mcp_command(command);
        if (!running_) {
            break;
        }
    }
}

namespace {

[[nodiscard]] Json sequencer_status_json(const SequencerStatusSnapshot& s) {
    return Json{
        {"has_sequence", s.has_sequence},
        {"relative_path", s.relative_path},
        {"sequence_id", s.sequence_id},
        {"title", s.title},
        {"dirty", s.dirty},
        {"preview_active", s.preview_active},
        {"preview_playing", s.preview_playing},
        {"lock_camera", s.lock_camera},
        {"looping", s.looping},
        {"playhead_seconds", s.playhead_seconds},
        {"duration_seconds", s.duration_seconds},
        {"frame_rate", s.frame_rate},
        {"camera_cut_count", s.camera_cut_count},
        {"camera_shake_count", s.camera_shake_count},
        {"property_track_count", s.property_track_count},
        {"animation_clip_count", s.animation_clip_count},
        {"audio_clip_count", s.audio_clip_count},
        {"subtitle_count", s.subtitle_count},
        {"event_key_count", s.event_key_count},
    };
}

[[nodiscard]] Json navigation_status_json(const NavigationStatusSnapshot& n) {
    return Json{
        {"has_navmesh", n.has_navmesh},
        {"relative_path", n.relative_path},
        {"polygon_count", n.polygon_count},
        {"portal_count", n.portal_count},
        {"off_mesh_link_count", n.off_mesh_link_count},
        {"scene_obstacle_count", n.scene_obstacle_count},
        {"scene_off_mesh_count", n.scene_off_mesh_count},
        {"scene_npc_count", n.scene_npc_count},
        {"runtime_agent_count", n.runtime_agent_count},
        {"active_noise_count", n.active_noise_count},
        {"has_test_path", n.has_test_path},
        {"test_path_waypoints", n.test_path_waypoints},
        {"test_path_cost", n.test_path_cost},
        {"test_path_complete", n.test_path_complete},
        {"test_path_used_off_mesh", n.test_path_used_off_mesh},
    };
}

[[nodiscard]] bool is_scene_mutating_mcp_command(
    const McpCommandType type) noexcept {
    switch (type) {
    case McpCommandType::render_set_foliage_alpha:
    case McpCommandType::render_set_vegetation_aa:
    case McpCommandType::editor_set_collider:
    case McpCommandType::editor_remove_collider:
    case McpCommandType::editor_set_rigid_body:
    case McpCommandType::editor_remove_rigid_body:
    case McpCommandType::editor_set_audio_source:
    case McpCommandType::editor_remove_audio_source:
    case McpCommandType::editor_set_audio_listener:
    case McpCommandType::editor_remove_audio_listener:
    case McpCommandType::editor_set_reverb_zone:
    case McpCommandType::editor_remove_reverb_zone:
    case McpCommandType::editor_set_animator:
    case McpCommandType::editor_remove_animator:
    case McpCommandType::editor_set_gameplay:
    case McpCommandType::editor_remove_gameplay:
    case McpCommandType::editor_set_ui_marker:
    case McpCommandType::editor_remove_ui_marker:
    case McpCommandType::editor_set_spline:
    case McpCommandType::editor_remove_spline:
    case McpCommandType::editor_set_nav_obstacle:
    case McpCommandType::editor_remove_nav_obstacle:
    case McpCommandType::editor_set_off_mesh_link:
    case McpCommandType::editor_remove_off_mesh_link:
    case McpCommandType::editor_set_npc_ai:
    case McpCommandType::editor_remove_npc_ai:
    case McpCommandType::editor_prefab_save:
    case McpCommandType::editor_prefab_instantiate:
    case McpCommandType::editor_prefab_unpack:
    case McpCommandType::editor_create_node:
    case McpCommandType::editor_update_node:
    case McpCommandType::editor_delete_node:
    case McpCommandType::editor_reparent_node:
    case McpCommandType::editor_duplicate_node:
    case McpCommandType::editor_create_flat_ground:
    case McpCommandType::editor_place_white_box:
    case McpCommandType::editor_scatter_model:
        return true;
    default:
        return false;
    }
}

} // namespace

void EditorApplication::execute_mcp_command(
    const McpCommand& command) {
    const auto succeed = [this, &command](
                             std::string message,
                             const Json& structured) {
        complete_mcp_result(
            command.token, true, std::move(message), structured.dump());
    };
    const auto fail = [this, &command](std::string message) {
        complete_mcp_result(
            command.token, false, std::move(message));
    };
    const auto valid_parent = [this, &command]() {
        return !command.parent_supplied || !command.parent_id ||
            scene_.valid(command.parent_id);
    };
    if (ui_.agent_host_active()) {
        switch (command.type) {
        case McpCommandType::debug_get_metrics:
        case McpCommandType::editor_get_state:
        case McpCommandType::editor_set_geometry_lod:
        case McpCommandType::editor_list_nodes:
        case McpCommandType::editor_find_by_uuid:
        case McpCommandType::editor_get_node:
        case McpCommandType::editor_set_selection:
        case McpCommandType::editor_focus_selection:
        case McpCommandType::capture_screenshot:
        case McpCommandType::editor_save_scene:
        case McpCommandType::engine_request_quit:
        case McpCommandType::engine_commit_quit: break;
        case McpCommandType::editor_update_node: {
            constexpr auto inherited = McpCommand::edit_visible | McpCommand::edit_translation |
                McpCommand::edit_rotation | McpCommand::edit_scale;
            if (!ui_.agent_reserved(scene_, command.node_id, (command.edit_mask & inherited) != 0) &&
                !ui_.agent_edit_in_progress()) break;
            fail("Node is reserved or a human edit is in progress.");
            return;
        }
        default:
            fail("Editor sharing is active. Use a participant session to edit the document.");
            return;
        }
    }
    constexpr std::uint32_t material_edit_mask =
        McpCommand::edit_base_color |
        McpCommand::edit_metallic |
        McpCommand::edit_roughness |
        McpCommand::edit_ambient_occlusion |
        McpCommand::edit_ior |
        McpCommand::edit_material_model |
        McpCommand::edit_subsurface_profile |
        McpCommand::edit_subsurface_strength;
    constexpr std::uint32_t light_edit_mask =
        McpCommand::edit_light_gi |
        McpCommand::edit_light_color |
        McpCommand::edit_light_intensity |
        McpCommand::edit_light_range |
        McpCommand::edit_spot_shadow |
        McpCommand::edit_spot_inner |
        McpCommand::edit_spot_outer;
    constexpr std::uint32_t spot_edit_mask =
        McpCommand::edit_spot_shadow |
        McpCommand::edit_spot_inner |
        McpCommand::edit_spot_outer;

    if (is_scene_mutating_mcp_command(command.type) &&
        ui_.play_state() == EditorPlayState::edit) {
        ui_.stop_sequencer_preview(scene_, &renderer_, &camera_);
    }

    switch (command.type) {
    case McpCommandType::window_set_fullscreen:
        if (!ui_.set_scene_fullscreen(command.enabled)) {
            fail(std::string("Unable to change fullscreen Scene View: ") + SDL_GetError());
            return;
        }
        succeed("Fullscreen request accepted", Json{{"enabled", command.enabled}});
        return;
    case McpCommandType::editor_set_geometry_lod:
        if (!renderer_.set_cluster_lod(command.enabled)) {
            fail("Cluster LOD is unavailable with the current GPU or visibility backend.");
            return;
        }
        succeed("geometry LOD selected", Json{{"mode", command.enabled ? "cluster" : "mesh"}});
        return;
    case McpCommandType::debug_get_metrics:
        succeed("performance metrics", performance_metrics_json(renderer_.metrics_snapshot()));
        return;
    case McpCommandType::debug_reset_metrics:
        renderer_.reset_metrics();
        succeed("performance metrics reset", Json{{"reset", true}});
        return;
    case McpCommandType::editor_get_state: {
        const char* play_state = "edit";
        if (ui_.play_state() == EditorPlayState::playing) {
            play_state = "playing";
        } else if (ui_.play_state() == EditorPlayState::paused) {
            play_state = "paused";
        }
        succeed(
            "live editor state",
            Json{
                {"protocol_version", "2025-11-25"},
                {"mode", play_state},
                {"fullscreen", (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN) != 0},
                {"wireframe", renderer_.wireframe()},
                {"geometry_lod", renderer_.cluster_lod_enabled() ? "cluster" : "mesh"},
                {"assets_pending", renderer_.assets_pending()},
                {"triangles", renderer_.triangle_count()},
                {"weather_rejected", renderer_.weather_rejected()},
                {"window_title", SDL_GetWindowTitle(window_.get())},
                {"cluster_groups", renderer_.visibility_statistics().cluster_groups},
                {"mesh_shaders", to_token(renderer_.mesh_shader_stats().mode)},
                {"mesh_shaders_enabled", renderer_.mesh_shader_stats().enabled},
                {"mesh_shader_draws", renderer_.mesh_shader_stats().draw_commands},
                {"mesh_shader_terrain_draws", renderer_.mesh_shader_stats().terrain_commands},
                {"snow_grid_triangles", renderer_.snow_grid_triangles()},
                {"spherical_impostors", renderer_.visibility_settings().spherical_impostors},
                {"impostor_type", impostor_names[static_cast<unsigned>(renderer_.visibility_settings().impostor_type)]},
                {"impostor_debug", impostor_debug_names[static_cast<unsigned>(renderer_.visibility_settings().impostor_debug)]},
                {"impostor_quality", impostor_quality_names[static_cast<unsigned>(renderer_.visibility_settings().impostor_quality)]},
                {"impostor_triangles", renderer_.visibility_statistics().impostor_triangles},
                {"impostor_atlas_bytes", renderer_.visibility_statistics().impostor_atlas_bytes},
                {"impostor_diameter_pixels", renderer_.visibility_settings().impostor_diameter_pixels},
                {"foliage_alpha", {{"mode", to_token(renderer_.visibility_settings().foliage_alpha.mode)},
                                  {"distance_m", renderer_.visibility_settings().foliage_alpha.distance_m}}},
                {"impostor_instances", renderer_.visibility_statistics().impostors},
                {"lod_error_pixels", renderer_.visibility_settings().lod_pixel_error},
                {"cluster_error_pixels", renderer_.visibility_settings().cluster_error_pixels},
                {"node_count", scene_.size()},
                {"collider_count", scene_.colliders().size()},
                {"rigid_body_count", scene_.rigid_bodies().size()},
                {"audio_source_count", scene_.audio_sources().size()},
                {"audio_listener_count", scene_.audio_listeners().size()},
                {"reverb_zone_count", scene_.reverb_zones().size()},
                {"animator_count", scene_.animators().size()},
                {"gameplay_count", scene_.gameplays().size()},
                {"spline_count", scene_.splines().size()},
                {"nav_obstacle_count", scene_.nav_obstacles().size()},
                {"off_mesh_link_count", scene_.off_mesh_links().size()},
                {"npc_ai_count", scene_.npc_ais().size()},
                {"skinned_active_nodes", renderer_.skinning_active_node_count()},
                {"prefab_instance_count", scene_.prefab_instances().size()},
                {"sequencer", sequencer_status_json(ui_.sequencer_status())},
                {"navigation", navigation_status_json(ui_.navigation_status(scene_))},
                {"audio", audio_engine_state_json(audio_engine_)},
                {"animation_gameplay", Json{
                    {"animator_count", scene_.animators().size()},
                    {"gameplay_count", scene_.gameplays().size()},
                    {"skinned_active_nodes",
                     renderer_.skinning_active_node_count()},
                    {"gameplay_active", gameplay_.active()},
                    {"entity_count",
                     gameplay_.active()
                         ? gameplay_.gameplay_world().entity_count()
                         : 0U},
                    {"player_health",
                     gameplay_.active()
                         ? gameplay_.gameplay_world().player_health()
                         : 0.0F},
                    {"player_max_health",
                     gameplay_.active()
                         ? gameplay_.gameplay_world().player_max_health()
                         : 0.0F},
                    {"edit_preview_nodes",
                     edit_animator_preview_.active_node_count()},
                }},
                {"local_light_count", scene_.local_light_count()},
                {"rendered_local_light_count", renderer_.local_light_count()},
                {"light_preview_scale", preview_light_scale_.value_or(0.F)},
                {"local_light_backend_requested",
                 to_token(renderer_.local_light_backend())},
                {"local_light_backend_actual",
                 to_token(renderer_.local_light_backend_actual())},
                {"local_light_assignments",
                 renderer_.local_light_statistics().assignments},
                {"local_light_maximum_list",
                 renderer_.local_light_statistics().maximum_list_length},
                {"local_light_overflow_clusters",
                 renderer_.local_light_statistics().overflow_clusters},
                {"local_light_dropped",
                 renderer_.local_light_statistics().dropped_lights},
                {"exposure", Json{
                    {"mode_requested", to_token(renderer_.exposure_settings().mode)},
                    {"mode_actual", to_token(renderer_.exposure_mode_actual())},
                    {"metering", to_token(renderer_.exposure_settings().metering)},
                    {"multiplier", renderer_.exposure_mode_actual() == ExposureMode::fixed
                        ? fixed_exposure_multiplier(renderer_.exposure_settings())
                        : renderer_.exposure_state().exposure},
                    {"target_multiplier", renderer_.exposure_mode_actual() == ExposureMode::fixed
                        ? fixed_exposure_multiplier(renderer_.exposure_settings())
                        : renderer_.exposure_state().target_exposure},
                    {"average_luminance", renderer_.exposure_state().average_luminance},
                    {"sample_weight", renderer_.exposure_state().sample_weight},
                    {"invalid_samples", renderer_.exposure_state().invalid_sample_count},
                }},
                {"color_grading", Json{
                    {"mode_requested", to_token(renderer_.color_grading())},
                    {"mode_actual", to_token(renderer_.color_grading_actual())},
                    {"lut", "identity"},
                    {"size", grading_lut_size(renderer_.color_grading_lut_size())},
                    {"format", "rgba16f"},
                    {"domain", "linear-rec709-[0,1]"},
                    {"resident_bytes", 2'359'296U},
                }},
                {"subsurface", Json{
                    {"mode_requested", to_token(renderer_.subsurface_mode())},
                    {"mode_actual", to_token(renderer_.subsurface_mode_actual())},
                    {"supported", true},
                    {"provisioned", renderer_.subsurface_resources_provisioned()},
                    {"active_material_count", renderer_.subsurface_active_material_count()},
                    {"render_width", renderer_.render_extent().width},
                    {"render_height", renderer_.render_extent().height},
                    {"resident_bytes", renderer_.subsurface_resident_bytes()},
                }},
                {"motion_blur", Json{
                    {"mode_requested", to_token(renderer_.motion_blur_settings().mode)},
                    {"mode_actual", to_token(renderer_.motion_blur_mode_actual())},
                    {"quality", to_token(renderer_.motion_blur_settings().quality)},
                    {"shutter", to_token(renderer_.motion_blur_settings().shutter)},
                    {"angle_degrees", renderer_.motion_blur_settings().shutter_angle_degrees},
                    {"maximum_radius_pixels", renderer_.motion_blur_settings().maximum_radius_pixels},
                    {"camera_fade_start", renderer_.motion_blur_settings().camera_fade_start},
                    {"camera_fade_end", renderer_.motion_blur_settings().camera_fade_end},
                }},
                {"anti_aliasing", Json{
                    {"requested_method", to_token(
                        renderer_.anti_aliasing_requested_method())},
                    {"method", to_token(renderer_.anti_aliasing().method)},
                    {"vegetation_aa", renderer_.vegetation_aa_enabled()},
                    {"vegetation_aa_active", renderer_.vegetation_aa_active()},
                    {"display_name", to_string(renderer_.anti_aliasing())},
                    {"quality", renderer_.anti_aliasing_quality_name()},
                    {"smaa_mode", to_string(renderer_.anti_aliasing().smaa_mode)},
                    {"smaa_temporal", is_temporal_smaa(renderer_.anti_aliasing())},
                    {"smaa_history_valid", renderer_.smaa_history_valid()},
                    {"smaa_temporal_phase", renderer_.smaa_temporal_phase()},
                    {"smaa_history_resident_bytes", is_temporal_smaa(renderer_.anti_aliasing())
                        ? renderer_.smaa_history_resident_bytes() : 0U},
                    {"smaa_history_width", is_temporal_smaa(renderer_.anti_aliasing())
                        ? renderer_.render_extent().width : 0U},
                    {"smaa_history_height", is_temporal_smaa(renderer_.anti_aliasing())
                        ? renderer_.render_extent().height : 0U},
                    {"smaa_history_incremental_bytes", 0U},
                    {"smaa_history_reuses_fsr_output", is_temporal_smaa(renderer_.anti_aliasing())},
                    {"requested_sample_count", anti_aliasing_sample_count(
                        renderer_.anti_aliasing_requested_method())},
                    {"sample_count", renderer_.anti_aliasing_sample_count_actual()},
                    {"msaa_2x_supported", renderer_.supports_msaa(
                        AntiAliasingMethod::msaa2x)},
                    {"msaa_4x_supported", renderer_.supports_msaa(
                        AntiAliasingMethod::msaa4x)},
                    {"sample_shading", false},
                    {"color_format", "rgba16f"},
                    {"depth_format", renderer_.msaa_depth_format_name()},
                    {"color_resolve", is_msaa(renderer_.anti_aliasing().method)
                        ? "average" : "none"},
                    {"depth_resolve", "none"},
                    {"target_width", renderer_.msaa_target_extent().width},
                    {"target_height", renderer_.msaa_target_extent().height},
                    {"resident_bytes", renderer_.msaa_resident_bytes()},
                }},
                {"content_revision", scene_.content_revision()},
                {"structure_revision", scene_.structure_revision()},
                {"selection", node_id_json(ui_.selected_node())},
                {"selection_count", ui_.selected_node() ? 1U + ui_.additional_selection().size() : 0U},
                {"gizmo", Json{
                    {"operation", std::string(gizmo_operation_token(
                        ui_.gizmo_operation()))},
                    {"space", std::string(gizmo_space_token(
                        ui_.gizmo_space()))},
                    {"snap", ui_.gizmo_snap_enabled()},
                }},
                {"dirty", ui_.scene_is_dirty(scene_)},
                {"can_undo", ui_.can_undo()},
                {"can_redo", ui_.can_redo()},
                {"asset_root", ui_.asset_root().generic_string()},
                {"asset_import_pending", ui_.asset_import_pending()},
                {"asset_import_status", std::string(ui_.asset_import_status())},
                {"screenshot_pending", renderer_.screenshot_pending()},
                {"limits", Json{
                    {"max_scene_nodes", max_scene_nodes},
                    {"max_local_lights", maximum_local_lights},
                    {"max_scatter_instances", maximum_scatter_instances},
                    {"max_vegetation_candidates_per_layer", max_vegetation_candidates},
                    {"history_entries", 32},
                }},
            });
        return;
    }
    case McpCommandType::editor_get_material: {
        MaterialEditorSnapshot snapshot;
        std::string error;
        if (!ui_.inspect_material(
                path_from_utf8(command.text.data()), snapshot, error)) {
            fail(error);
            return;
        }
        succeed(
            "material asset",
            Json{{"material", material_snapshot_json(snapshot)}});
        return;
    }
    case McpCommandType::editor_set_material_tessellation: {
        MaterialEditorSnapshot snapshot;
        std::string error;
        if (!ui_.set_material_tessellation(
                path_from_utf8(command.text.data()),
                command.tessellation,
                snapshot,
                error)) {
            fail(error);
            return;
        }
        succeed(
            "material SPOM saved",
            Json{{"material", material_snapshot_json(snapshot)}});
        return;
    }
    case McpCommandType::editor_set_selection: {
        if (command.viewport_pick) {
            if (!ui_.request_viewport_pick(scene_, renderer_, *command.viewport_pick, command.enabled, {}, command.token))
                fail("Viewport picking requires an available scene in Edit mode");
            return;
        }
        PlacementId placement = 0;
        if (command.pick_direction != glm::vec3{}) {
            placement = renderer_.pick_editor_instance(
                command.pick_origin, command.pick_direction, command.node_id).placement;
            if (!placement) {
                fail("No placement of this node intersects the ray");
                return;
            }
        }
        if (command.enabled) {
            if (!scene_.valid(command.node_id)) {
                fail("scene node handle is stale or invalid");
                return;
            }
            ui_.pick_node(scene_, command.node_id, true);
        } else if (!ui_.select_node(scene_, command.node_id, placement)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        Json result{{"selection", node_id_json(ui_.selected_node())},
                    {"selection_count", ui_.selected_node() ? 1U + ui_.additional_selection().size() : 0U}};
        if (placement) result["placement"] = placement;
        succeed(ui_.selected_node() ? "scene selection updated" : "scene selection cleared", std::move(result));
        return;
    }
    case McpCommandType::editor_list_nodes: {
        std::vector<SceneHierarchyRow> rows;
        rows.reserve(scene_.size());
        // MCP enumerates the document, independently of the editor tree expansion.
        scene_.build_hierarchy_rows(rows, {}, SceneHierarchyScope::all);
        const std::size_t begin = std::min<std::size_t>(
            command.value, rows.size());
        const std::size_t end = std::min<std::size_t>(
            rows.size(), begin + command.count);
        Json nodes = Json::array();
        for (std::size_t index = begin; index < end; ++index) {
            nodes.push_back(scene_node_json(
                scene_, rows[index].id, rows[index].depth, &renderer_));
        }
        succeed(
            "scene node page",
            Json{
                {"nodes", std::move(nodes)},
                {"offset", begin},
                {"returned", end - begin},
                {"total", rows.size()},
                {"next_offset", end < rows.size() ? Json(end) : Json(nullptr)},
            });
        return;
    }
    case McpCommandType::editor_find_by_uuid: {
        const SceneNodeId found = scene_.find_by_uuid(command.node_uuid);
        if (!found) {
            fail("no live scene node matches the requested UUID");
            return;
        }
        succeed(
            "scene node found by UUID",
            Json{{"node", scene_node_json(scene_, found, std::nullopt, &renderer_)}});
        return;
    }
    case McpCommandType::editor_set_collider: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_collider_component(command.collider)) {
            fail("collider component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.collider(command.node_id);
            existing && existing->get() == command.collider) {
            succeed(
                "collider component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_collider(command.node_id, command.collider)) {
            fail("unable to attach collider component");
            return;
        }
        succeed(
            "collider component updated",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_collider:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_collider(command.node_id)) {
            succeed(
                "node has no collider component",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_collider(command.node_id));
        succeed(
            "collider component removed",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_set_rigid_body: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_rigid_body_component(command.rigid_body)) {
            fail("rigid_body component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.rigid_body(command.node_id);
            existing && existing->get() == command.rigid_body) {
            succeed(
                "rigid_body component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_rigid_body(command.node_id, command.rigid_body)) {
            fail("unable to attach rigid_body component");
            return;
        }
        succeed(
            "rigid_body component updated",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_rigid_body:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_rigid_body(command.node_id)) {
            succeed(
                "node has no rigid_body component",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_rigid_body(command.node_id));
        succeed(
            "rigid_body component removed",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_set_audio_source: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        AudioSourceComponent src{};
        if (!src.set_path(command.text.data())) {
            fail("audio_source asset_path is invalid");
            return;
        }
        src.bus = command.audio_source.bus;
        src.attenuation = command.audio_source.attenuation;
        src.enabled = command.audio_source.enabled;
        src.spatial = command.audio_source.spatial;
        src.loop = command.audio_source.loop;
        src.play_on_start = command.audio_source.play_on_start;
        src.streaming = command.audio_source.streaming;
        src.occlusion = command.audio_source.occlusion;
        src.volume = command.audio_source.volume;
        src.pitch = command.audio_source.pitch;
        src.pitch_variance = command.audio_source.pitch_variance;
        src.volume_variance = command.audio_source.volume_variance;
        src.min_distance = command.audio_source.min_distance;
        src.max_distance = command.audio_source.max_distance;
        src.rolloff = command.audio_source.rolloff;
        src.doppler_factor = command.audio_source.doppler_factor;
        src.inner_cone_degrees = command.audio_source.inner_cone_degrees;
        src.outer_cone_degrees = command.audio_source.outer_cone_degrees;
        src.outer_cone_gain = command.audio_source.outer_cone_gain;
        if (!valid_audio_source_component(src)) {
            fail("audio_source component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.audio_source(command.node_id);
            existing && existing->get() == src) {
            succeed(
                "audio_source component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_audio_source(command.node_id, src)) {
            fail("unable to attach audio_source component");
            return;
        }
        succeed(
            "audio_source component updated",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_audio_source:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_audio_source(command.node_id)) {
            succeed(
                "node has no audio_source component",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_audio_source(command.node_id));
        succeed(
            "audio_source component removed",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_set_audio_listener: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_audio_listener_component(command.audio_listener)) {
            fail("audio_listener component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.audio_listener(command.node_id);
            existing && existing->get() == command.audio_listener) {
            succeed(
                "audio_listener component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_audio_listener(command.node_id, command.audio_listener)) {
            fail("unable to attach audio_listener component");
            return;
        }
        succeed(
            "audio_listener component updated",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_audio_listener:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_audio_listener(command.node_id)) {
            succeed(
                "node has no audio_listener component",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_audio_listener(command.node_id));
        succeed(
            "audio_listener component removed",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_set_reverb_zone: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_audio_reverb_zone_component(command.reverb_zone)) {
            fail("reverb_zone component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.reverb_zone(command.node_id);
            existing && existing->get() == command.reverb_zone) {
            succeed(
                "reverb_zone component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_reverb_zone(command.node_id, command.reverb_zone)) {
            fail("unable to attach reverb_zone component");
            return;
        }
        succeed(
            "reverb_zone component updated",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_reverb_zone:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_reverb_zone(command.node_id)) {
            succeed(
                "node has no reverb_zone component",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_reverb_zone(command.node_id));
        succeed(
            "reverb_zone component removed",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_audio_set_bus: {
        if (!audio_engine_.initialized()) {
            fail("audio engine is unavailable");
            return;
        }
        const AudioBusId bus = command.audio_source.bus;
        if (command.audio_bus_volume_supplied) {
            audio_engine_.set_bus_volume(bus, command.audio_source.volume);
        }
        if (command.audio_bus_muted_supplied) {
            audio_engine_.set_bus_muted(bus, command.enabled);
        }
        succeed(
            "audio bus updated",
            Json{
                {"bus", to_token(bus)},
                {"volume", audio_engine_.bus_volume(bus)},
                {"muted", audio_engine_.bus_muted(bus)},
                {"audio", audio_engine_state_json(audio_engine_)},
            });
        return;
    }
    case McpCommandType::editor_audio_preview: {
        if (!audio_engine_.initialized()) {
            fail("audio engine is unavailable");
            return;
        }
        if (command.enabled) {
            audio_engine_.stop_preview();
            succeed(
                "audio preview stopped",
                Json{{"audio", audio_engine_state_json(audio_engine_)}});
            return;
        }
        std::string error;
        if (!audio_engine_.play_preview(command.text.data(), error)) {
            fail(std::move(error));
            return;
        }
        succeed(
            "audio preview started",
            Json{
                {"path", std::string(command.text.data())},
                {"audio", audio_engine_state_json(audio_engine_)},
            });
        return;
    }
    case McpCommandType::editor_set_animator: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_animator_component(command.animator)) {
            fail("animator component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.animator(command.node_id);
            existing && existing->get() == command.animator) {
            succeed(
                "animator component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_animator(command.node_id, command.animator)) {
            fail("unable to attach animator component");
            return;
        }
        succeed(
            "animator component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_animator:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_animator(command.node_id)) {
            succeed(
                "node has no animator component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_animator(command.node_id));
        edit_animator_preview_.clear_preview(command.node_id);
        renderer_.remove_skinned_model_pose(command.node_id);
        succeed(
            "animator component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_animation_preview: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("animation preview override is only active in Edit mode");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (command.preview_stop) {
            edit_animator_preview_.clear_preview(command.node_id);
            renderer_.remove_skinned_model_pose(command.node_id);
            succeed(
                "animation preview stopped",
                Json{
                    {"preview_active",
                     edit_animator_preview_.has_active_preview(command.node_id)},
                    {"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                });
            return;
        }
        if (command.preview_params_supplied) {
            edit_animator_preview_.set_param_override(
                command.node_id,
                command.animator.param_x,
                command.animator.param_y);
        }
        edit_animator_preview_.set_preview(
            command.node_id,
            command.text.data(),
            command.enabled,
            command.preview_time_seconds);
        const SkeletalAssetProvider provider =
            make_renderer_skeletal_provider(&renderer_);
        edit_animator_preview_.update(
            0.0F, scene_, nullptr, nullptr, provider, nullptr, {}, true);
        const AnimatorNodeRuntime* const rt =
            edit_animator_preview_.node_runtime(command.node_id);
        succeed(
            "animation preview updated",
            Json{
                {"preview_active",
                 edit_animator_preview_.has_active_preview(command.node_id)},
                {"playing", command.enabled},
                {"current_time", rt != nullptr ? rt->current_time : 0.0F},
                {"normalized_phase", rt != nullptr ? rt->normalized_phase : 0.0F},
                {"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
            });
        return;
    }
    case McpCommandType::editor_set_gameplay: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_gameplay_component(command.gameplay)) {
            fail("gameplay component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.gameplay(command.node_id);
            existing && existing->get() == command.gameplay) {
            succeed(
                "gameplay component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_gameplay(command.node_id, command.gameplay)) {
            fail("unable to attach gameplay component");
            return;
        }
        succeed(
            "gameplay component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_gameplay:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_gameplay(command.node_id)) {
            succeed(
                "node has no gameplay component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_gameplay(command.node_id));
        succeed(
            "gameplay component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_gameplay_save_or_load: {
        if (command.gameplay_io_action == 2U) {
            if (ui_.play_state() == EditorPlayState::edit) {
                ui_.start_play(scene_);
                synchronize_gameplay_state();
            }
            if (!gameplay_.active()) {
                fail("unable to start Play session");
                return;
            }
            succeed(
                "play mode active",
                Json{
                    {"action", "start_play"},
                    {"mode", "playing"},
                    {"gameplay_active", true},
                    {"entity_count", gameplay_.gameplay_world().entity_count()},
                    {"player_health", gameplay_.gameplay_world().player_health()},
                });
            return;
        }
        if (command.gameplay_io_action == 3U) {
            if (ui_.play_state() != EditorPlayState::edit) {
                ui_.stop_play(scene_);
                synchronize_gameplay_state();
            }
            succeed(
                "play mode stopped",
                Json{
                    {"action", "stop_play"},
                    {"mode", "edit"},
                    {"gameplay_active", gameplay_.active()},
                });
            return;
        }
        std::string resolved_rel;
        std::string io_error;
        if (command.gameplay_io_action == 0U) {
            if (!quick_save_gameplay(
                    resolved_rel, io_error, command.text.data())) {
                ui_.report_save_load_feedback({}, io_error);
                fail(std::move(io_error));
                return;
            }
            ui_.report_save_load_feedback(
                "Saved game state to " + resolved_rel, {});
            succeed(
                "game state saved",
                Json{
                    {"action", "save"},
                    {"path", resolved_rel},
                    {"entity_count", gameplay_.gameplay_world().entity_count()},
                    {"player_health", gameplay_.gameplay_world().player_health()},
                });
            return;
        }
        if (!quick_load_gameplay(resolved_rel, io_error, command.text.data())) {
            ui_.report_save_load_feedback({}, io_error);
            fail(std::move(io_error));
            return;
        }
        ui_.report_save_load_feedback(
            "Loaded game state from " + resolved_rel, {});
        succeed(
            "game state loaded",
            Json{
                {"action", "load"},
                {"path", resolved_rel},
                {"entity_count", gameplay_.gameplay_world().entity_count()},
                {"player_health", gameplay_.gameplay_world().player_health()},
            });
        return;
    }
    case McpCommandType::editor_set_ui_marker: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_ui_marker_component(command.ui_marker)) {
            fail("ui_marker component values are outside engine bounds");
            return;
        }
        if (const auto existing = scene_.ui_marker(command.node_id);
            existing && existing->get() == command.ui_marker) {
            succeed(
                "ui_marker component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_ui_marker(command.node_id, command.ui_marker)) {
            fail("unable to attach ui_marker component");
            return;
        }
        succeed(
            "ui_marker component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_ui_marker:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_ui_marker(command.node_id)) {
            succeed(
                "node has no ui_marker component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_ui_marker(command.node_id));
        succeed(
            "ui_marker component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_configure_ui: {
        const McpUiConfigPayload& p = command.ui_config;
        GameUiConfig cfg = gameplay_.game_ui().config();
        if ((p.mask & McpUiConfigPayload::flag_start_in_main_menu) != 0U) {
            cfg.start_in_main_menu = p.start_in_main_menu;
        }
        if ((p.mask & McpUiConfigPayload::flag_auto_pause_enabled) != 0U) {
            cfg.auto_pause_enabled = p.auto_pause_enabled;
        }
        if ((p.mask & McpUiConfigPayload::flag_show_default_hud) != 0U) {
            cfg.show_default_hud = p.show_default_hud;
        }
        if ((p.mask & McpUiConfigPayload::flag_show_crosshair) != 0U) {
            cfg.show_crosshair = p.show_crosshair;
        }
        if ((p.mask & McpUiConfigPayload::flag_show_fps) != 0U) {
            cfg.show_fps = p.show_fps;
        }
        if ((p.mask & McpUiConfigPayload::flag_show_subtitles) != 0U) {
            cfg.show_subtitles = p.show_subtitles;
        }
        if ((p.mask & McpUiConfigPayload::flag_show_world_markers) != 0U) {
            cfg.show_world_markers = p.show_world_markers;
        }
        if ((p.mask & McpUiConfigPayload::flag_auto_trigger_marker_dialogue) != 0U) {
            cfg.auto_trigger_marker_dialogue = p.auto_trigger_marker_dialogue;
        }
        if ((p.mask & McpUiConfigPayload::flag_scale_mode) != 0U) {
            cfg.scale_config.mode = static_cast<UiScaleMode>(p.scale_mode);
        }
        if ((p.mask & McpUiConfigPayload::flag_user_scale) != 0U) {
            cfg.scale_config.user_scale = p.user_scale;
        }
        if ((p.mask & McpUiConfigPayload::flag_safe_area_fraction) != 0U) {
            cfg.scale_config.safe_area_fraction = p.safe_area_fraction;
        }
        gameplay_.configure_game_ui(cfg);

        if ((p.mask & McpUiConfigPayload::flag_reload_assets) != 0U && p.reload_assets) {
            const std::string saved_locale(gameplay_.localization().locale());
            gameplay_.localization().reset_to_builtins();
            const std::filesystem::path loc_dir = ui_.asset_root() / "localization";
            if (!ui_.asset_root().empty() && std::filesystem::exists(loc_dir)) {
                static_cast<void>(gameplay_.localization().load_directory(loc_dir, nullptr));
            }
            if (!saved_locale.empty()) {
                static_cast<void>(gameplay_.localization().set_locale(saved_locale));
            }
            gameplay_.game_ui().clear_dialogues();
            const std::filesystem::path dlg_dir = ui_.asset_root() / "dialogues";
            if (!ui_.asset_root().empty() && std::filesystem::exists(dlg_dir)) {
                static_cast<void>(gameplay_.game_ui().load_dialogue_directory(dlg_dir, nullptr));
            }
        }
        if ((p.mask & McpUiConfigPayload::flag_locale) != 0U) {
            if (!gameplay_.localization().set_locale(p.locale.data())) {
                fail(std::string("unknown locale: ") + p.locale.data());
                return;
            }
        }
        if ((p.mask & McpUiConfigPayload::flag_screen) != 0U) {
            gameplay_.game_ui().open_screen(static_cast<GameUiScreen>(p.screen));
        }
        if ((p.mask & McpUiConfigPayload::flag_subtitle) != 0U) {
            gameplay_.game_ui().push_subtitle(
                p.speaker.data(), command.text.data(), p.duration_seconds);
        }
        if ((p.mask & McpUiConfigPayload::flag_toast) != 0U) {
            gameplay_.game_ui().show_toast(command.secondary_text.data(), p.duration_seconds);
        }
        if ((p.mask & McpUiConfigPayload::flag_dialogue) != 0U) {
            if (!gameplay_.game_ui().start_dialogue(p.dialogue_id.data())) {
                fail(std::string("dialogue_id not found: ") + p.dialogue_id.data());
                return;
            }
        }
        std::size_t active_entry_count = 0U;
        for (const auto& info : gameplay_.localization().available_locales()) {
            if (info.locale == gameplay_.localization().locale()) {
                active_entry_count = info.entry_count;
                break;
            }
        }
        const GameUiConfig& final_cfg = gameplay_.game_ui().config();
        succeed(
            "ui configuration applied",
            Json{
                {"locale", std::string(gameplay_.localization().locale())},
                {"locale_entries", active_entry_count},
                {"screen", static_cast<std::uint32_t>(gameplay_.game_ui().screen())},
                {"active_subtitles", gameplay_.game_ui().active_subtitle_count()},
                {"start_in_main_menu", final_cfg.start_in_main_menu},
                {"auto_pause_enabled", final_cfg.auto_pause_enabled},
                {"show_default_hud", final_cfg.show_default_hud},
                {"show_crosshair", final_cfg.show_crosshair},
                {"show_fps", final_cfg.show_fps},
                {"show_subtitles", final_cfg.show_subtitles},
                {"show_world_markers", final_cfg.show_world_markers},
                {"user_scale", final_cfg.scale_config.user_scale},
                {"safe_area_fraction", final_cfg.scale_config.safe_area_fraction},
            });
        return;
    }
    case McpCommandType::editor_set_spline: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_spline_component(command.spline)) {
            fail("spline component values are outside engine bounds");
            return;
        }
        const SplineComponent sanitized = sanitize_spline_component(command.spline);
        if (const auto existing = scene_.spline(command.node_id);
            existing && existing->get() == sanitized) {
            succeed(
                "spline component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_spline(command.node_id, sanitized)) {
            fail("unable to attach spline component");
            return;
        }
        succeed(
            "spline component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_spline:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_spline(command.node_id)) {
            succeed(
                "node has no spline component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_spline(command.node_id));
        succeed(
            "spline component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_sequencer_control: {
        const McpSequencerControlPayload& sq = command.sequencer;
        std::string error;
        std::string saved_path;
        bool ok = false;
        const std::optional<float> scrub_opt = sq.has_scrub_time
            ? std::optional<float>{sq.scrub_time_seconds}
            : std::nullopt;
        const std::optional<bool> lock_opt = sq.has_lock_camera
            ? std::optional<bool>{sq.lock_camera}
            : std::nullopt;
        switch (sq.action) {
        case McpSequencerAction::new_sequence:
            ok = ui_.mcp_sequencer_new(
                scene_,
                sq.id.data(),
                sq.title.data(),
                sq.duration_seconds,
                sq.frame_rate,
                sq.looping,
                error);
            break;
        case McpSequencerAction::open_sequence:
            ok = ui_.mcp_sequencer_open(scene_, command.text.data(), error);
            break;
        case McpSequencerAction::save_sequence:
            ok = ui_.mcp_sequencer_save(
                command.text.data(), saved_path, error);
            break;
        case McpSequencerAction::play_preview:
            ok = ui_.mcp_sequencer_set_playback(
                scene_,
                renderer_,
                camera_,
                true,
                true,
                scrub_opt,
                lock_opt,
                error);
            break;
        case McpSequencerAction::pause_preview:
            ok = ui_.mcp_sequencer_set_playback(
                scene_,
                renderer_,
                camera_,
                true,
                false,
                scrub_opt,
                lock_opt,
                error);
            break;
        case McpSequencerAction::stop_preview:
            ok = ui_.mcp_sequencer_set_playback(
                scene_,
                renderer_,
                camera_,
                false,
                false,
                scrub_opt,
                lock_opt,
                error);
            break;
        case McpSequencerAction::scrub_preview:
            ok = ui_.mcp_sequencer_set_playback(
                scene_,
                renderer_,
                camera_,
                true,
                false,
                scrub_opt,
                lock_opt,
                error);
            break;
        }
        if (!ok) {
            fail(std::move(error));
            return;
        }
        Json out{
            {"sequencer", sequencer_status_json(ui_.sequencer_status())},
        };
        if (!saved_path.empty()) {
            out["saved_path"] = saved_path;
        }
        succeed("sequencer state updated", out);
        return;
    }
    case McpCommandType::editor_set_nav_obstacle: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_nav_obstacle_component(command.nav_obstacle)) {
            fail("nav_obstacle component values are outside engine bounds");
            return;
        }
        const NavObstacleComponent sanitized =
            sanitize_nav_obstacle_component(command.nav_obstacle);
        if (const auto existing = scene_.nav_obstacle(command.node_id);
            existing && existing->get() == sanitized) {
            succeed(
                "nav_obstacle component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_nav_obstacle(command.node_id, sanitized)) {
            fail("unable to attach nav_obstacle component");
            return;
        }
        succeed(
            "nav_obstacle component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_nav_obstacle:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_nav_obstacle(command.node_id)) {
            succeed(
                "node has no nav_obstacle component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_nav_obstacle(command.node_id));
        succeed(
            "nav_obstacle component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_set_off_mesh_link: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_off_mesh_link_component(command.off_mesh_link)) {
            fail("off_mesh_link component values are outside engine bounds");
            return;
        }
        const OffMeshLinkComponent sanitized =
            sanitize_off_mesh_link_component(command.off_mesh_link);
        if (const auto existing = scene_.off_mesh_link(command.node_id);
            existing && existing->get() == sanitized) {
            succeed(
                "off_mesh_link component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_off_mesh_link(command.node_id, sanitized)) {
            fail("unable to attach off_mesh_link component");
            return;
        }
        succeed(
            "off_mesh_link component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_off_mesh_link:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_off_mesh_link(command.node_id)) {
            succeed(
                "node has no off_mesh_link component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_off_mesh_link(command.node_id));
        succeed(
            "off_mesh_link component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_set_npc_ai: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!valid_npc_ai_component(command.npc_ai)) {
            fail("npc_ai component values are outside engine bounds");
            return;
        }
        const NpcAiComponent sanitized =
            sanitize_npc_ai_component(command.npc_ai);
        if (const auto existing = scene_.npc_ai(command.node_id);
            existing && existing->get() == sanitized) {
            succeed(
                "npc_ai component already matches",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.set_npc_ai(command.node_id, sanitized)) {
            fail("unable to attach npc_ai component");
            return;
        }
        succeed(
            "npc_ai component updated",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_remove_npc_ai:
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if (!scene_.has_npc_ai(command.node_id)) {
            succeed(
                "node has no npc_ai component",
                Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.remove_npc_ai(command.node_id));
        succeed(
            "npc_ai component removed",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)},
                 {"changed", true}});
        return;
    case McpCommandType::editor_navigation_control: {
        const McpNavigationControlPayload& nav = command.navigation;
        std::string error;
        std::string saved_path;
        Json extra = Json::object();
        switch (nav.action) {
        case McpNavigationAction::bake: {
            if (ui_.play_state() != EditorPlayState::edit) {
                fail("NavMesh baking requires Edit mode");
                return;
            }
            NavMeshBakeSettings merged =
                ui_.editor_navmesh() != nullptr
                    ? ui_.editor_navmesh()->settings
                    : NavMeshBakeSettings{};
            if ((nav.flags & McpNavigationControlPayload::flag_has_cell_size) != 0U) {
                merged.cell_size = nav.bake_settings.cell_size;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_agent_radius) != 0U) {
                merged.agent_radius = nav.bake_settings.agent_radius;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_agent_height) != 0U) {
                merged.agent_height = nav.bake_settings.agent_height;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_max_slope) != 0U) {
                merged.max_slope_degrees = nav.bake_settings.max_slope_degrees;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_max_step) != 0U) {
                merged.max_step_height = nav.bake_settings.max_step_height;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_include_terrain_supplied) != 0U) {
                merged.include_terrain =
                    (nav.flags & McpNavigationControlPayload::flag_include_terrain) != 0U;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_use_custom_bounds_supplied) != 0U) {
                merged.use_custom_bounds =
                    (nav.flags & McpNavigationControlPayload::flag_use_custom_bounds) != 0U;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_custom_bounds_min) != 0U) {
                merged.custom_bounds_min = nav.bake_settings.custom_bounds_min;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_custom_bounds_max) != 0U) {
                merged.custom_bounds_max = nav.bake_settings.custom_bounds_max;
            }
            if ((nav.flags & McpNavigationControlPayload::flag_has_max_grid_cells) != 0U) {
                merged.max_grid_cells_per_axis = nav.bake_settings.max_grid_cells_per_axis;
            }
            if (!ui_.mcp_navigation_bake(
                    scene_,
                    renderer_,
                    nav.flags != 0U ? &merged : nullptr,
                    error)) {
                fail(std::move(error));
                return;
            }
            break;
        }
        case McpNavigationAction::clear:
            ui_.mcp_navigation_clear();
            break;
        case McpNavigationAction::save:
            if (!ui_.mcp_navigation_save(
                    scene_, command.text.data(), saved_path, error)) {
                fail(std::move(error));
                return;
            }
            extra["saved_path"] = saved_path;
            break;
        case McpNavigationAction::load:
            if (ui_.play_state() != EditorPlayState::edit) {
                fail("Loading editor NavMesh requires Edit mode");
                return;
            }
            if (!ui_.mcp_navigation_load(command.text.data(), error)) {
                fail(std::move(error));
                return;
            }
            break;
        case McpNavigationAction::test_path: {
            if ((nav.flags & McpNavigationControlPayload::flag_has_start) == 0U ||
                (nav.flags & McpNavigationControlPayload::flag_has_goal) == 0U) {
                fail("test_path requires both start and goal vec3 positions");
                return;
            }
            NavPath path{};
            if (ui_.play_state() != EditorPlayState::edit &&
                gameplay_.active() &&
                gameplay_.navigation().has_navmesh()) {
                gameplay_.navigation_mut().sync_dynamic_obstacles(
                    scene_, &gameplay_.physics_world());
                if (!gameplay_.navigation_mut().find_path(
                        nav.start_pos, nav.goal_pos, path, NavPathQueryOptions{})) {
                    fail("No navigable path found between start and goal.");
                    return;
                }
            } else if (!ui_.mcp_navigation_test_path(
                           scene_, nav.start_pos, nav.goal_pos, path, error)) {
                fail(std::move(error));
                return;
            }
            Json wp_arr = Json::array();
            for (const NavPathWaypoint& wp : path.points()) {
                wp_arr.push_back(Json{
                    {"position", vec3_json(wp.position)},
                    {"poly_id", wp.poly_id},
                    {"is_off_mesh_traversal", wp.is_off_mesh_traversal},
                    {"traversal_kind", to_token(wp.traversal_kind)},
                });
            }
            extra["waypoints"] = std::move(wp_arr);
            extra["waypoint_count"] = path.waypoint_count;
            extra["total_cost"] = path.total_cost;
            extra["complete"] = path.complete;
            extra["partial"] = path.partial;
            extra["used_off_mesh_link"] = path.used_off_mesh_link;
            break;
        }
        case McpNavigationAction::create_default_bt: {
            const std::string_view packed{command.secondary_text.data()};
            const std::size_t nl = packed.find('\n');
            const std::string_view bt_id =
                nl == std::string_view::npos ? packed : packed.substr(0U, nl);
            const std::string_view bt_title =
                nl == std::string_view::npos ? std::string_view{} : packed.substr(nl + 1U);
            if (!ui_.mcp_navigation_create_default_bt(
                    command.text.data(), bt_id, bt_title, saved_path, error)) {
                fail(std::move(error));
                return;
            }
            extra["saved_path"] = saved_path;
            break;
        }
        case McpNavigationAction::emit_noise: {
            if (ui_.play_state() == EditorPlayState::edit || !gameplay_.active()) {
                fail("emit_noise requires active Play mode");
                return;
            }
            const glm::vec3 pos =
                (nav.flags & McpNavigationControlPayload::flag_has_start) != 0U
                    ? nav.start_pos
                    : camera_.position();
            gameplay_.emit_ai_noise(pos, nav.loudness, nav.max_radius);
            extra["position"] = vec3_json(pos);
            extra["loudness"] = nav.loudness;
            extra["max_radius"] = nav.max_radius;
            break;
        }
        }
        extra["navigation"] = navigation_status_json(ui_.navigation_status(scene_));
        succeed("navigation state updated", extra);
        return;
    }
    case McpCommandType::editor_prefab_save: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        std::string saved_path;
        std::string error;
        if (!ui_.save_node_as_prefab(
                scene_,
                command.node_id,
                command.text.data(),
                command.enabled,
                command.prefab_attach_instance,
                saved_path,
                error)) {
            fail(error);
            return;
        }
        succeed(
            "prefab saved",
            Json{
                {"path", saved_path},
                {"root", scene_node_json(scene_, command.node_id)},
                {"attached_instance", command.prefab_attach_instance},
            });
        return;
    }
    case McpCommandType::editor_prefab_instantiate: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!valid_parent()) {
            fail("parent node handle is stale or invalid");
            return;
        }
        std::vector<PrefabNodeOverride> overrides;
        std::string error;
        if (!decode_mcp_prefab_overrides(
                command.secondary_text.data(), overrides, error)) {
            fail(error);
            return;
        }
        PrefabInstantiateOptions options{
            .parent = command.parent_supplied ? command.parent_id : SceneNodeId{},
            .overrides = overrides,
        };
        if ((command.edit_mask & McpCommand::edit_name) != 0U) {
            options.root_name = std::string(command.name.data());
        }
        if ((command.edit_mask & McpCommand::edit_translation) != 0U) {
            options.root_translation = command.transform.translation;
        }
        if ((command.edit_mask & McpCommand::edit_rotation) != 0U) {
            options.root_rotation_degrees = command.transform.rotation_degrees;
        }
        if ((command.edit_mask & McpCommand::edit_scale) != 0U) {
            options.root_scale = command.transform.scale;
        }
        PrefabInstantiateResult inst_result{};
        if (!ui_.instantiate_prefab_in_scene(
                scene_,
                renderer_,
                command.text.data(),
                options,
                inst_result,
                error)) {
            fail(error);
            return;
        }
        succeed(
            "prefab instantiated",
            Json{
                {"path", std::string(command.text.data())},
                {"instantiated_nodes", inst_result.instantiated_nodes},
                {"root", scene_node_json(scene_, inst_result.root_id)},
            });
        return;
    }
    case McpCommandType::editor_prefab_unpack: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        const SceneNodeId prefab_root =
            scene_.enclosing_prefab_root(command.node_id);
        if (!prefab_root) {
            succeed(
                "node is not part of a prefab instance",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"unpacked_nodes", 0U},
                     {"changed", false}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        const std::uint32_t unpacked =
            scene_.unpack_prefab_instance(prefab_root);
        succeed(
            "prefab instance unpacked",
            Json{
                {"root", scene_node_json(scene_, prefab_root)},
                {"unpacked_nodes", unpacked},
                {"changed", unpacked > 0U},
            });
        return;
    }
    case McpCommandType::editor_get_node:
        if (!scene_.valid(command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        succeed(
            "scene node",
            Json{{"node", scene_node_json(scene_, command.node_id, std::nullopt, &renderer_)}});
        return;
    case McpCommandType::editor_create_node: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        if (!valid_parent()) {
            fail("parent node handle is stale or invalid");
            return;
        }
        const std::string_view asset_path(command.text.data());
        const bool has_asset =
            (command.edit_mask & McpCommand::edit_asset_path) != 0U;
        if ((command.node_kind == SceneNodeKind::model &&
             (!has_asset || !valid_scene_asset_path(asset_path))) ||
            (command.node_kind != SceneNodeKind::model && has_asset)) {
            fail("model nodes require one valid .naneasset.json path; other kinds reject it");
            return;
        }
        if ((command.edit_mask & McpCommand::edit_scale) != 0U &&
            !valid_positive_scale(command.transform.scale)) {
            fail("scale components must be finite and at least 0.0001");
            return;
        }
        if ((command.edit_mask & material_edit_mask) != 0U &&
            !supports_authored_material(command.node_kind)) {
            fail("authored PBR factors are available only for cube and ground nodes");
            return;
        }
        const bool local_light = supports_punctual_light(command.node_kind);
        if ((command.edit_mask & light_edit_mask) != 0U && !local_light) {
            fail("photometric fields are available only for point and spot lights");
            return;
        }
        if (command.node_kind == SceneNodeKind::point_light &&
            (command.edit_mask & spot_edit_mask) != 0U) {
            fail("point lights reject spot cone fields");
            return;
        }
        if (local_light && scene_.local_light_count() >= maximum_local_lights) {
            fail("scene already contains the bounded maximum of 4096 local lights");
            return;
        }
        PunctualLight candidate_light{};
        apply_light_patch(candidate_light, command);
        if (local_light && !valid_punctual_light(
                candidate_light,
                command.node_kind == SceneNodeKind::spot_light
                    ? PunctualLightType::spot
                    : PunctualLightType::point)) {
            fail("local light fields violate the finite photometric/cone contract");
            return;
        }
        ui_.checkpoint_scene(scene_);
        const SceneNodeId id = scene_.create_node(
            command.name.data(), command.node_kind,
            command.parent_supplied ? command.parent_id : SceneNodeId{});
        if (!id) {
            fail("unable to create node; scene capacity may be exhausted");
            return;
        }
        const auto node = scene_.node(id);
        if (!node) {
            fail("new scene node became invalid");
            return;
        }
        SceneNode& value = node->get();
        if (has_asset) value.asset_path = asset_path;
        if ((command.edit_mask & McpCommand::edit_visible) != 0U) {
            value.visible = command.enabled;
        }
        if ((command.edit_mask & McpCommand::edit_translation) != 0U) {
            value.transform.translation = command.transform.translation;
        }
        if ((command.edit_mask & McpCommand::edit_rotation) != 0U) {
            value.transform.rotation_degrees = command.transform.rotation_degrees;
        }
        if ((command.edit_mask & McpCommand::edit_scale) != 0U) {
            value.transform.scale = command.transform.scale;
        }
        if ((command.edit_mask & McpCommand::edit_base_color) != 0U) {
            value.material.base_color = command.material.base_color;
        }
        if ((command.edit_mask & McpCommand::edit_metallic) != 0U) {
            value.material.metallic = command.material.metallic;
        }
        if ((command.edit_mask & McpCommand::edit_roughness) != 0U) {
            value.material.roughness = command.material.roughness;
        }
        if ((command.edit_mask & McpCommand::edit_ambient_occlusion) != 0U) {
            value.material.ambient_occlusion =
                command.material.ambient_occlusion;
        }
        if ((command.edit_mask & McpCommand::edit_ior) != 0U) {
            value.material.ior = command.material.ior;
        }
        if ((command.edit_mask & McpCommand::edit_material_model) != 0U) {
            value.material.model = command.material.model;
        }
        if ((command.edit_mask & McpCommand::edit_subsurface_profile) != 0U) {
            value.material.subsurface_profile = command.material.subsurface_profile;
        }
        if ((command.edit_mask & McpCommand::edit_subsurface_strength) != 0U) {
            value.material.subsurface_strength = command.material.subsurface_strength;
        }
        if (local_light) {
            value.light = candidate_light;
        }
        value.material = sanitize_pbr_material(value.material);
        scene_.mark_content_changed();
        succeed(
            "scene node created",
            Json{{"node", scene_node_json(scene_, id)}});
        return;
    }
    case McpCommandType::editor_update_node: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("scene editing is locked during Play");
            return;
        }
        auto node = scene_.node(command.node_id);
        if (!node) {
            fail("scene node handle is stale or invalid");
            return;
        }
        if ((command.edit_mask & McpCommand::edit_scale) != 0U &&
            !valid_positive_scale(command.transform.scale)) {
            fail("scale components must be finite and at least 0.0001");
            return;
        }
        const std::string_view asset_path(command.text.data());
        if ((command.edit_mask & McpCommand::edit_asset_path) != 0U &&
            (!uses_model_asset(node->get().kind) ||
             !valid_scene_asset_path(asset_path))) {
            fail("asset_path requires a model or vegetation layer and a .naneasset.json path");
            return;
        }
        if ((command.edit_mask & material_edit_mask) != 0U &&
            !supports_authored_material(node->get().kind)) {
            fail("authored PBR factors can patch only cube and ground nodes");
            return;
        }

        const bool local_light = supports_punctual_light(node->get().kind);
        if ((command.edit_mask & light_edit_mask) != 0U && !local_light) {
            fail("photometric fields can patch only point and spot lights");
            return;
        }
        if (node->get().kind == SceneNodeKind::point_light &&
            (command.edit_mask & spot_edit_mask) != 0U) {
            fail("point lights reject spot cone fields");
            return;
        }
        PunctualLight candidate_light = node->get().light;
        apply_light_patch(candidate_light, command);
        if (local_light && !valid_punctual_light(
                candidate_light,
                node->get().kind == SceneNodeKind::spot_light
                    ? PunctualLightType::spot
                    : PunctualLightType::point)) {
            fail("merged local light patch violates the photometric/cone contract");
            return;
        }

        const SceneNode& current = node->get();
        const bool name_changed =
            (command.edit_mask & McpCommand::edit_name) != 0U &&
            current.name != command.name.data();
        const bool light_changed = local_light && candidate_light != current.light;
        const bool content_changed =
            ((command.edit_mask & McpCommand::edit_visible) != 0U &&
             current.visible != command.enabled) ||
            ((command.edit_mask & McpCommand::edit_translation) != 0U &&
             !same_vec3(
                 current.transform.translation,
                 command.transform.translation)) ||
            ((command.edit_mask & McpCommand::edit_rotation) != 0U &&
             !same_vec3(
                 current.transform.rotation_degrees,
                 command.transform.rotation_degrees)) ||
            ((command.edit_mask & McpCommand::edit_scale) != 0U &&
             !same_vec3(current.transform.scale, command.transform.scale)) ||
            ((command.edit_mask & McpCommand::edit_asset_path) != 0U &&
             current.asset_path != asset_path) ||
            ((command.edit_mask & McpCommand::edit_base_color) != 0U &&
             !same_vec4(
                 current.material.base_color,
                 command.material.base_color)) ||
            ((command.edit_mask & McpCommand::edit_metallic) != 0U &&
             current.material.metallic != command.material.metallic) ||
            ((command.edit_mask & McpCommand::edit_roughness) != 0U &&
             current.material.roughness != command.material.roughness) ||
            ((command.edit_mask & McpCommand::edit_ambient_occlusion) != 0U &&
             current.material.ambient_occlusion !=
                 command.material.ambient_occlusion) ||
            ((command.edit_mask & McpCommand::edit_ior) != 0U &&
             current.material.ior != command.material.ior) ||
            ((command.edit_mask & McpCommand::edit_material_model) != 0U &&
             current.material.model != command.material.model) ||
            ((command.edit_mask & McpCommand::edit_subsurface_profile) != 0U &&
             current.material.subsurface_profile != command.material.subsurface_profile) ||
            ((command.edit_mask & McpCommand::edit_subsurface_strength) != 0U &&
             current.material.subsurface_strength != command.material.subsurface_strength) ||
            light_changed;
        if (!name_changed && !content_changed) {
            succeed(
                "scene node already matches the requested patch",
                Json{{"node", scene_node_json(scene_, command.node_id)},
                     {"changed", false}});
            return;
        }

        ui_.checkpoint_scene(scene_);
        if (name_changed &&
            !scene_.rename_node(command.node_id, command.name.data())) {
            fail("unable to rename scene node");
            return;
        }
        SceneNode& value = node->get();
        if ((command.edit_mask & McpCommand::edit_visible) != 0U) {
            value.visible = command.enabled;
        }
        if ((command.edit_mask & McpCommand::edit_translation) != 0U) {
            value.transform.translation = command.transform.translation;
        }
        if ((command.edit_mask & McpCommand::edit_rotation) != 0U) {
            value.transform.rotation_degrees = command.transform.rotation_degrees;
        }
        if ((command.edit_mask & McpCommand::edit_scale) != 0U) {
            value.transform.scale = command.transform.scale;
        }
        if ((command.edit_mask & McpCommand::edit_asset_path) != 0U) {
            value.asset_path = asset_path;
        }
        if ((command.edit_mask & McpCommand::edit_base_color) != 0U) {
            value.material.base_color = command.material.base_color;
        }
        if ((command.edit_mask & McpCommand::edit_metallic) != 0U) {
            value.material.metallic = command.material.metallic;
        }
        if ((command.edit_mask & McpCommand::edit_roughness) != 0U) {
            value.material.roughness = command.material.roughness;
        }
        if ((command.edit_mask & McpCommand::edit_ambient_occlusion) != 0U) {
            value.material.ambient_occlusion =
                command.material.ambient_occlusion;
        }
        if ((command.edit_mask & McpCommand::edit_ior) != 0U) {
            value.material.ior = command.material.ior;
        }
        if ((command.edit_mask & McpCommand::edit_material_model) != 0U) {
            value.material.model = command.material.model;
        }
        if ((command.edit_mask & McpCommand::edit_subsurface_profile) != 0U) {
            value.material.subsurface_profile = command.material.subsurface_profile;
        }
        if ((command.edit_mask & McpCommand::edit_subsurface_strength) != 0U) {
            value.material.subsurface_strength = command.material.subsurface_strength;
        }
        if (local_light) {
            value.light = candidate_light;
        }
        if (content_changed) {
            value.material = sanitize_pbr_material(value.material);
            scene_.mark_content_changed();
        }
        succeed(
            "scene node updated",
            Json{{"node", scene_node_json(scene_, command.node_id)},
                 {"changed", true}});
        return;
    }
    case McpCommandType::editor_delete_node:
        if (ui_.play_state() != EditorPlayState::edit ||
            !scene_.valid(command.node_id)) {
            fail("scene editing is locked or the node handle is invalid");
            return;
        }
        ui_.checkpoint_scene(scene_);
        if (!scene_.destroy_subtree(command.node_id)) {
            fail("unable to delete scene subtree");
            return;
        }
        ui_.prune_selection(scene_);
        succeed(
            "scene subtree deleted",
            Json{{"deleted", node_id_json(command.node_id)}});
        return;
    case McpCommandType::editor_reparent_node: {
        if (ui_.play_state() != EditorPlayState::edit ||
            !scene_.valid(command.node_id) || !valid_parent()) {
            fail("scene editing is locked or a node handle is invalid");
            return;
        }
        SceneDocument probe = scene_;
        if (!probe.reparent(command.node_id, command.parent_id)) {
            fail("reparent would create a cycle or violates hierarchy invariants");
            return;
        }
        ui_.checkpoint_scene(scene_);
        static_cast<void>(scene_.reparent(command.node_id, command.parent_id));
        succeed(
            "scene node reparented",
            Json{
                {"id", node_id_json(command.node_id)},
                {"parent", node_id_json(command.parent_id)},
            });
        return;
    }
    case McpCommandType::editor_duplicate_node: {
        if (!scene_.valid(command.node_id) ||
            !ui_.select_node(scene_, command.node_id)) {
            fail("scene node handle is stale or invalid");
            return;
        }
        std::uint32_t duplicated_nodes = 0U;
        std::string error;
        if (!ui_.duplicate_selection(
                scene_, duplicated_nodes, error)) {
            fail(std::move(error));
            return;
        }
        succeed(
            "scene subtree duplicated",
            Json{
                {"node", scene_node_json(scene_, ui_.selected_node())},
                {"duplicated_nodes", duplicated_nodes},
            });
        return;
    }
    case McpCommandType::editor_focus_selection:
        if (!ui_.focus_selection(scene_, renderer_, camera_)) {
            fail("select a valid scene node before focusing the editor camera");
            return;
        }
        succeed(
            "editor camera focused on selection",
            Json{{"selection", node_id_json(ui_.selected_node())}});
        return;
    case McpCommandType::editor_save_scene: {
        std::string error;
        if (!ui_.save_scene_external(scene_, error)) {
            fail(std::move(error));
            return;
        }
        succeed(
            "canonical scene saved",
            Json{{"saved", true}, {"dirty", false}});
        return;
    }
    case McpCommandType::editor_undo:
        if (!ui_.undo_scene(scene_)) {
            fail("undo history is empty or scene editing is locked");
            return;
        }
        succeed("scene edit undone", Json{{"undone", true}});
        return;
    case McpCommandType::editor_redo:
        if (!ui_.redo_scene(scene_)) {
            fail("redo history is empty or scene editing is locked");
            return;
        }
        succeed("scene edit redone", Json{{"redone", true}});
        return;
    case McpCommandType::editor_list_assets: {
        AssetBrowser browser;
        std::string error;
        if (!browser.initialize(ui_.asset_root(), error) ||
            !browser.navigate_to(path_from_utf8(command.text.data()), error)) {
            fail(std::move(error));
            return;
        }
        const auto entries = browser.entries();
        const std::size_t begin = std::min<std::size_t>(command.value, entries.size());
        const std::size_t end = std::min<std::size_t>(
            entries.size(), begin + command.count);
        Json assets = Json::array();
        for (std::size_t index = begin; index < end; ++index) {
            const AssetEntry& entry = entries[index];
            assets.push_back(Json{
                {"path", entry.relative_display},
                {"name", entry.display_name},
                {"kind", asset_kind_name(entry.kind)},
                {"bytes", entry.size},
            });
        }
        succeed(
            "asset directory page",
            Json{
                {"directory", browser.current_directory_display()},
                {"assets", std::move(assets)},
                {"offset", begin},
                {"returned", end - begin},
                {"total", entries.size()},
                {"next_offset", end < entries.size() ? Json(end) : Json(nullptr)},
                {"truncated", browser.truncated()},
            });
        return;
    }
    case McpCommandType::editor_import_asset: {
        std::string error;
        if (!ui_.queue_import_external(
                path_from_utf8(command.text.data()),
                path_from_utf8(command.secondary_text.data()),
                error)) {
            fail(std::move(error));
            return;
        }
        succeed(
            "asset import queued",
            Json{
                {"queued", true},
                {"source_path", command.text.data()},
                {"destination_directory", command.secondary_text.data()},
            });
        return;
    }
#ifdef NANE_EDITOR_WHITEBOX
    case McpCommandType::editor_place_white_box: {
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("White Box placement requires Edit mode.");
            return;
        }
        std::string error;
        const WhiteBoxOptions options{
            .shape = command.name.data(),
            .size = (command.edit_mask & McpCommand::edit_scale) ? std::optional{command.transform.scale} : std::nullopt,
            .tint = (command.edit_mask & McpCommand::edit_base_color)
                ? std::optional{glm::vec3(command.material.base_color)} : std::nullopt,
            .rotation_degrees = static_cast<int>(command.value),
            .steps = static_cast<int>(command.count),
        };
        const auto brush = WhiteBoxTool::from_preset(options, error);
        if (!brush) {
            fail(std::move(error));
            return;
        }
        const auto root = ui_.place_white_box(scene_, *brush, command.transform.translation);
        if (!root) {
            fail("White Box could not allocate the requested scene nodes.");
            return;
        }
        succeed("White Box piece placed", Json{{"node", scene_node_json(scene_, root)}});
        return;
    }
#else
    case McpCommandType::editor_place_white_box:
        fail("The White Box editor plugin is disabled.");
        return;
#endif
    case McpCommandType::editor_create_flat_ground: {
        if (ui_.play_state() != EditorPlayState::edit || !valid_parent()) {
            fail("scene editing is locked or parent handle is invalid");
            return;
        }
        ui_.checkpoint_scene(scene_);
        std::string error;
        const SceneNodeId id = create_flat_ground(
            scene_,
            FlatGroundOptions{
                .name = command.name.data(),
                .parent = command.parent_supplied
                    ? command.parent_id : SceneNodeId{},
                .center_x = command.transform.translation.x,
                .height = command.transform.translation.y,
                .center_z = command.transform.translation.z,
                .width = command.extent_x,
                .depth = command.extent_z,
            },
            error);
        if (!id) {
            fail(std::move(error));
            return;
        }
        succeed(
            "flat terrain created",
            Json{{"node", scene_node_json(scene_, id)}});
        return;
    }
    case McpCommandType::editor_scatter_model: {
        if (ui_.play_state() != EditorPlayState::edit || !valid_parent()) {
            fail("scene editing is locked or parent handle is invalid");
            return;
        }
        SceneTransform base_transform{};
        std::string error;
        if (!renderer_.prepare_editor_model(
                ui_.asset_root(), command.text.data(), base_transform, error)) {
            fail(error.empty()
                ? "model preparation started; retry scatter after assets_pending clears"
                : std::move(error));
            return;
        }
        if (command.node_kind == SceneNodeKind::vegetation_layer) {
            VegetationLayer layer{.candidates = command.count, .seed = command.seed, .width = command.extent_x,
                .depth = command.extent_z, .minimum_scale = command.minimum_scale, .maximum_scale = command.maximum_scale,
                .tile_pitch = command.tile_pitch};
            if (command.secondary_text.front()) {
                const auto relative = path_from_utf8(command.secondary_text.data());
                const auto& root = ui_.asset_root();
                std::error_code ec;
                const auto file = std::filesystem::canonical(root / relative, ec);
                const auto within = file.lexically_relative(root);
                if (ec || relative.has_root_path() || within.empty() || *within.begin() == "..") {
                    fail("mask_path must name a PNG under the project assets directory");
                    return;
                }
                if (!import_density_mask(file, layer.mask, error)) { fail(std::move(error)); return; }
            }
            ui_.checkpoint_scene(scene_);
            const auto id = create_vegetation_layer(scene_, command.name.data(), command.text.data(),
                command.parent_id, command.transform.translation, std::move(layer), error);
            if (!id) { fail(std::move(error)); return; }
            static_cast<void>(ui_.select_node(scene_, id));
            succeed("vegetation layer created", Json{{"node", scene_node_json(scene_, id)}});
            return;
        }
        ui_.checkpoint_scene(scene_);
        std::vector<SceneNodeId> created;
        created.reserve(command.count);
        if (!scatter_model_instances(
                scene_,
                ModelScatterOptions{
                    .asset_path = command.text.data(),
                    .name_prefix = command.name.data(),
                    .parent = command.parent_supplied
                        ? command.parent_id : SceneNodeId{},
                    .base_transform = base_transform,
                    .center_x = command.transform.translation.x,
                    .height = command.transform.translation.y,
                    .center_z = command.transform.translation.z,
                    .width = command.extent_x,
                    .depth = command.extent_z,
                    .minimum_scale = command.minimum_scale,
                    .maximum_scale = command.maximum_scale,
                    .count = command.count,
                    .seed = command.seed,
                },
                created,
                error)) {
            fail(std::move(error));
            return;
        }
        Json ids = Json::array();
        for (const SceneNodeId id : created) {
            ids.push_back(node_id_json(id));
        }
        succeed(
            "model instances scattered",
            Json{
                {"created", created.size()},
                {"seed", command.seed},
                {"ids", std::move(ids)},
            });
        return;
    }
    case McpCommandType::capture_screenshot: {
        if (pending_screenshot_token_ != 0U || renderer_.screenshot_pending()) {
            fail("a screenshot capture is already pending");
            return;
        }
        if (!renderer_.screenshot_supported() || !renderer_.request_screenshot()) {
            fail("editor swapchain screenshot capture is unavailable");
            return;
        }
        pending_screenshot_token_ = command.token;
        return;
    }
    case McpCommandType::render_set_exposure: {
        if (!renderer_.set_exposure_settings(command.exposure)) {
            fail("Invalid exposure settings");
            return;
        }
        renderer_.reset_metrics();
        scene_.exposure = command.exposure;
        scene_.mark_content_changed();
        succeed("Exposure settings applied", Json{
            {"mode_requested", to_token(renderer_.exposure_settings().mode)},
            {"mode_actual", to_token(renderer_.exposure_mode_actual())},
            {"metering", to_token(renderer_.exposure_settings().metering)},
            {"compensation_ev", renderer_.exposure_settings().compensation_ev},
            {"minimum_ev", renderer_.exposure_settings().minimum_ev},
            {"maximum_ev", renderer_.exposure_settings().maximum_ev},
            {"low_percentile", renderer_.exposure_settings().low_percentile},
            {"high_percentile", renderer_.exposure_settings().high_percentile},
            {"brighten_seconds", renderer_.exposure_settings().brighten_seconds},
            {"darken_seconds", renderer_.exposure_settings().darken_seconds},
        });
        return;
    }
    case McpCommandType::render_set_color_grading: {
        if (!renderer_.set_color_grading(
                command.color_grading, command.color_grading_lut_size)) {
            fail("Invalid color grading settings");
            return;
        }
        renderer_.reset_metrics();
        succeed("Color grading settings applied", Json{
            {"mode_requested", to_token(renderer_.color_grading())},
            {"mode_actual", to_token(renderer_.color_grading_actual())},
            {"lut", "identity"},
            {"size", grading_lut_size(renderer_.color_grading_lut_size())},
            {"format", "rgba16f"},
            {"domain", "linear-rec709-[0,1]"},
        });
        return;
    }
    case McpCommandType::render_set_subsurface: {
        if (!renderer_.set_subsurface_mode(command.subsurface)) {
            fail("Invalid subsurface mode");
            return;
        }
        scene_.subsurface = command.subsurface;
        renderer_.reset_metrics();
        succeed("Subsurface mode requested; lazy resources apply at the next rendered frame", Json{
            {"mode_requested", to_token(renderer_.subsurface_mode())},
            {"mode_actual", to_token(renderer_.subsurface_mode_actual())},
            {"provisioned", renderer_.subsurface_resources_provisioned()},
            {"resident_bytes", renderer_.subsurface_resident_bytes()},
        });
        return;
    }
    case McpCommandType::team_open:
#ifdef NANE_TEAM_UI
        if (ui_.team_ui.enabled()) {
            const std::string_view action(command.text.data());
            ui_.team_ui.seed = command.secondary_text.data();
            ui_.show_team(action == "record" ? team::Action::record : action == "board" ? team::Action::board :
                          action == "notes" ? team::Action::notes : action == "canvas" ? team::Action::canvas :
                          team::Action::annotate);
            succeed("Team action queued",Json{{"action",action}});
            return;
        }
#endif
        fail("Team is not enabled in this project");
        return;
#ifdef _WIN32
    case McpCommandType::project_plugins:
        try {
            if (ui_.plugin_context.root.empty()) return fail("Open a project first");
            ui_.plugin_panel.submit(ui_.plugin_context, Json::parse(command.secondary_text.data()), command.token);
        } catch (const std::exception& e) { fail(e.what()); }
        return;
#endif
    case McpCommandType::editor_weather_preview:
        if (!renderer_.weather().available()) {
            fail("Weather preview requires an active Weather provider");
            return;
        }
        if (ui_.play_state() != EditorPlayState::edit) {
            fail("Weather preview requires Edit mode");
            return;
        }
        ui_.set_weather_preview(command.enabled, renderer_);
        succeed("Weather preview updated", weather_state(scene_, renderer_, ui_.snow_controls));
        return;
    case McpCommandType::weather_simulate:
        if (!renderer_.weather().available() || !renderer_.weather().channels().clouds ||
            !renderer_.thunderstorm().available()) {
            fail("Thunderstorm simulation requires active Weather, Clouds and Storm providers");
            return;
        }
        if (command.enabled && ui_.play_state() == EditorPlayState::edit)
            ui_.set_weather_preview(true, renderer_);
        renderer_.thunderstorm().set_override(command.enabled);
        if (!command.enabled) audio_engine_.stop_thunder();
        succeed("Weather simulation updated", weather_state(scene_, renderer_, ui_.snow_controls));
        return;
    case McpCommandType::weather_get: {
        auto state = weather_state(scene_, renderer_, ui_.snow_controls);
        state["editor_panel_open"] = ui_.weather_panel_visible();
        state["snow_cover_preview"] = snow_active_;
        if (ui_.preview_snow_amount) state["ground_snow"] = *ui_.preview_snow_amount;
        succeed("Weather", std::move(state));
        return;
    }
    case McpCommandType::weather_set: {
        std::string error;
        const auto patch = Json::parse(command.text.data());
        if (!apply_weather_command(patch, scene_, renderer_, [&] {
                if (ui_.play_state() == EditorPlayState::edit) {
                    ui_.checkpoint_scene(scene_);
                    scene_.mark_content_changed();
                }
            }, error, ui_.snow_controls)) {
            fail(std::move(error));
            return;
        }
        succeed("Weather updated", weather_state(scene_, renderer_, ui_.snow_controls));
        return;
    }
    case McpCommandType::render_set_motion_blur: {
        if (!renderer_.set_motion_blur_settings(command.motion_blur)) {
            fail("Motion blur settings are invalid or incompatible with the active AA mode");
            return;
        }
        renderer_.reset_metrics();
        const auto settings = renderer_.motion_blur_settings();
        succeed("Motion blur settings applied", Json{
            {"mode_requested", to_token(settings.mode)},
            {"mode_actual", to_token(renderer_.motion_blur_mode_actual())},
            {"quality", to_token(settings.quality)},
            {"shutter", to_token(settings.shutter)},
            {"angle_degrees", settings.shutter_angle_degrees},
            {"maximum_radius_pixels", settings.maximum_radius_pixels},
            {"camera_fade_start", settings.camera_fade_start},
            {"camera_fade_end", settings.camera_fade_end},
        });
        return;
    }
    case McpCommandType::render_set_foliage_alpha: {
        auto settings = renderer_.visibility_settings();
        settings.foliage_alpha.mode = command.foliage_alpha_mode;
        if (command.foliage_alpha_distance_m) settings.foliage_alpha.distance_m = *command.foliage_alpha_distance_m;
        renderer_.set_visibility_settings(settings);
        ui_.commit_foliage_alpha(scene_, settings.foliage_alpha);
        succeed("Leaf alpha mask updated", Json{{"mode", to_token(settings.foliage_alpha.mode)}, {"distance_m", settings.foliage_alpha.distance_m}});
        return;
    }
    case McpCommandType::render_set_impostors:
    case McpCommandType::render_set_spherical_impostors: {
        auto settings = renderer_.visibility_settings();
        if (command.type == McpCommandType::render_set_spherical_impostors)
            settings.impostor_type = command.enabled ? ImpostorType::spherical : ImpostorType::off;
        if (command.impostor_type) settings.impostor_type = *command.impostor_type;
        if (command.impostor_debug) settings.impostor_debug = *command.impostor_debug;
        if (command.impostor_quality) settings.impostor_quality = *command.impostor_quality;
        settings.spherical_impostors = settings.impostor_type == ImpostorType::spherical;
        if (command.impostor_diameter_pixels) settings.impostor_diameter_pixels = *command.impostor_diameter_pixels;
        renderer_.set_visibility_settings(settings);
        ui_.commit_tree_impostors(scene_, settings);
        succeed("Impostor setting applied", Json{{"enabled", settings.impostor_type != ImpostorType::off},
                                                     {"type", impostor_names[static_cast<unsigned>(settings.impostor_type)]},
                                                     {"debug", impostor_debug_names[static_cast<unsigned>(settings.impostor_debug)]},
                                                     {"quality", impostor_quality_names[static_cast<unsigned>(settings.impostor_quality)]},
                                                     {"diameter_pixels", settings.impostor_diameter_pixels}});
        return;
    }
    case McpCommandType::render_set_mesh_shaders:
        renderer_.set_mesh_shader_drawing(command.enabled);
        succeed("Mesh drawing updated", Json{{"enabled", renderer_.mesh_shader_stats().enabled},
                                            {"mode", to_token(renderer_.mesh_shader_stats().mode)}});
        return;
    case McpCommandType::render_set_vegetation_aa:
        ui_.set_vegetation_aa(scene_, renderer_, command.enabled);
        succeed("Vegetation AA applied", Json{{"enabled", renderer_.vegetation_aa_enabled()},
                                               {"active", renderer_.vegetation_aa_active()}});
        return;
    case McpCommandType::render_set_anti_aliasing: {
        const auto method = static_cast<AntiAliasingMethod>(command.value);
        if (!renderer_.set_anti_aliasing(method)) {
            fail("Anti-aliasing method is unsupported or incompatible with full SSS");
            return;
        }
        if (command.smaa_mode_supplied &&
            !renderer_.set_smaa_mode(command.smaa_mode)) {
            fail("Invalid SMAA mode");
            return;
        }
        renderer_.reset_metrics();
        succeed("Anti-aliasing applied", Json{
            {"requested_method", to_token(renderer_.anti_aliasing_requested_method())},
            {"method", to_token(renderer_.anti_aliasing().method)},
            {"smaa_mode", to_string(renderer_.anti_aliasing().smaa_mode)},
            {"smaa_temporal", is_temporal_smaa(renderer_.anti_aliasing())},
            {"smaa_history_valid", renderer_.smaa_history_valid()},
            {"smaa_history_resident_bytes", is_temporal_smaa(renderer_.anti_aliasing())
                ? renderer_.smaa_history_resident_bytes() : 0U},
            {"smaa_history_width", is_temporal_smaa(renderer_.anti_aliasing())
                ? renderer_.render_extent().width : 0U},
            {"smaa_history_height", is_temporal_smaa(renderer_.anti_aliasing())
                ? renderer_.render_extent().height : 0U},
            {"smaa_history_incremental_bytes", 0U},
            {"smaa_history_reuses_fsr_output", is_temporal_smaa(renderer_.anti_aliasing())},
            {"sample_count", renderer_.anti_aliasing_sample_count_actual()},
            {"sample_shading", false},
            {"color_resolve", is_msaa(renderer_.anti_aliasing().method) ? "average" : "none"},
            {"depth_resolve", "none"},
            {"resident_bytes", renderer_.msaa_resident_bytes()},
        });
        return;
    }
    case McpCommandType::engine_request_quit:
        succeed("editor shutdown accepted", Json{{"shutting_down", true}});
        return;
    case McpCommandType::engine_commit_quit:
        running_ = false;
        return;
    case McpCommandType::debug_get_capabilities:
    case McpCommandType::debug_get_state:
    case McpCommandType::test_run_self_check:
    case McpCommandType::render_set_mode:
    case McpCommandType::render_set_instances:
    case McpCommandType::render_set_gpu_workload:
    case McpCommandType::lighting_set:
    case McpCommandType::render_set_shadow_resolution:
    case McpCommandType::render_set_shadow_cache:
    case McpCommandType::render_set_tone_mapper:
    case McpCommandType::render_set_depth_prepass:
    case McpCommandType::render_set_hair:
    case McpCommandType::render_set_lod_fade:
    case McpCommandType::test_set_roof:
    case McpCommandType::render_set_present_mode:
    case McpCommandType::window_set_size:
    case McpCommandType::window_set_mouse_capture:
    case McpCommandType::input_key:
    case McpCommandType::input_mouse_move:
    case McpCommandType::input_mouse_button:
    case McpCommandType::input_release_all:
        fail("runtime-only MCP command is unavailable in the editor profile");
        return;
    }
}

void EditorApplication::complete_mcp_result(
    const std::uint64_t token,
    const bool success,
    std::string message,
    std::string structured_json) {
    if (!mcp_control_.complete(McpCommandResult{
            .token = token,
            .success = success,
            .message = std::move(message),
            .structured_json = std::move(structured_json),
        })) {
        std::cerr << "Editor MCP response queue overflow\n";
        running_ = false;
    }
}

void EditorApplication::complete_mcp_screenshot() {
    if (pending_screenshot_token_ == 0U) {
        return;
    }
    std::optional<ScreenshotCapture> capture =
        renderer_.take_completed_screenshot();
    if (!capture) {
        return;
    }
    McpCommandResult result{
        .token = pending_screenshot_token_,
        .success = static_cast<bool>(*capture),
        .message = static_cast<bool>(*capture)
            ? "editor window captured" : capture->error,
        .structured_json = Json{
            {"captured", static_cast<bool>(*capture)},
        }.dump(),
    };
    if (*capture) {
        result.image = McpImage{
            .rgba = std::move(capture->rgba),
            .width = capture->width,
            .height = capture->height,
        };
    }
    pending_screenshot_token_ = 0U;
    if (!mcp_control_.complete(std::move(result))) {
        std::cerr << "Editor MCP screenshot response queue overflow\n";
        running_ = false;
    }
}

void EditorApplication::update_scene_snapshot() {
    if (submitted_scene_instance_id_ == scene_.instance_id() &&
        submitted_scene_revision_ ==
            scene_.content_revision() &&
        !renderer_.editor_scene_needs_sync()) {
        return;
    }
    const SceneRenderView view =
        scene_.build_render_view(
            scene_instances_, scene_models_, scene_lights_, plugins_->services());
    std::string asset_error;
    if (!renderer_.update_editor_scene(
            view, ui_.asset_root(), asset_error)) {
        ui_.report_asset_error(std::move(asset_error));
    }
    ui_.set_scene_sky_visible(view.sky_visible);
    submitted_scene_instance_id_ = scene_.instance_id();
    submitted_scene_revision_ = view.revision;
    if (ui_.play_state() != EditorPlayState::edit) return;
    // A new snapshot replaces the renderer's light list. Rebuild from the
    // visible world transforms while the model spans are still valid.
    if (preview_load_pending_) {
        preview_load_pending_ = false;
        const auto project = inspect_project_directory(ui_.asset_root().parent_path());
        const auto& manifest = project.manifest;
        const bool snow = manifest.editor_snow_preview &&
            nane_service<WeatherChannelV1>(ui_.project_services, "nane.weather.snow");
        ui_.project_snow_enabled = snow;
        if (project.state == ProjectDiskState::ready && (manifest.editor_light_preview || snow)) {
            std::string error;
            if (!loaded_game_module_.load_editor_preview(resolve_project_game_module_path(project),
                                                        manifest.editor_light_preview, snow, error))
                ui_.report_asset_error(std::move(error));
        }
        ui_.has_snow_preview = loaded_game_module_.snow_preview() != nullptr;
        ui_.snow_controls.clear();
        if (const auto* provider = loaded_game_module_.snow_preview())
            ui_.snow_controls.assign(provider->controls.begin(), provider->controls.end());
    }
    snow_ready_ = false;
    if (const auto* preview = loaded_game_module_.snow_preview();
        preview && scene_.snow_cover.enabled && !scene_.snow_surface.enabled) {
        snow_ready_ = preview->sync(loaded_game_module_.snow_instance(), ui_.asset_root(),
                                    view.models, scene_.instance_id());
        if (!snow_ready_) ui_.report_asset_error("Cannot prepare snow preview for the visible scene geometry.");
    }
    dynamic_lights_ready_ = false;
    // Size on snapshot changes only. The preview shares the local light
    // buffer with authored nodes, including lights currently off by day.
    if (loaded_game_module_.dynamic_lighting_preview() || loaded_game_module_.lighting_preview()) {
        const auto used = std::min<std::size_t>(view.local_lights.size(), maximum_local_lights);
        preview_lights_.resize(maximum_local_lights - used);
    }
    if (const auto* dynamic = loaded_game_module_.dynamic_lighting_preview()) {
        preview_light_scale_.reset();
        preview_light_count_ = 0;
        dynamic_lights_ready_ = dynamic->sync(loaded_game_module_.lighting_instance(), ui_.asset_root(), scene_, view.models);
        if (!dynamic_lights_ready_) {
            static_cast<void>(renderer_.set_runtime_lights({}, 0.F));
            ui_.report_asset_error("Cannot prepare project lighting preview for this scene.");
        }
    } else if (const auto* preview = loaded_game_module_.lighting_preview()) {
        preview_light_scale_.reset();
        preview_light_count_ = preview->collect(view.models, preview_lights_);
        if (preview_light_count_ > preview_lights_.size()) {
            preview_light_count_ = 0;
            ui_.report_asset_error("Project lighting preview exceeds the runtime light budget.");
        }
    }
}

void EditorApplication::update_snow_preview(float delta_seconds) {
    const auto* preview = loaded_game_module_.snow_preview();
    if (snow_ready_ && preview && scene_.snow_cover.enabled && !scene_.snow_surface.enabled) {
        const auto& clock = renderer_.lighting_settings();
        const auto& weather = renderer_.weather();
        const auto pos = camera_.position();
        const bool animate = ui_.weather_playback_enabled();
        SnowPreviewFrame input{clock.hour, clock.day_seconds, animate ? delta_seconds : 0.F,
            static_cast<float>(pos.x), static_cast<float>(pos.z), weather.snowfall(),
            weather.snow().enabled ? weather.snow().blizzard : 0.F,
            weather.rain().enabled ? weather.rain().intensity : 0.F, animate};
        SurfaceData map{};
        SnowTile tile{};
        const auto result = preview->frame(loaded_game_module_.snow_instance(), scene_.snow_cover, input, map, tile);
        if ((!result.map_changed || renderer_.set_surface_data(map)) &&
            (!result.tile_changed || renderer_.set_snow_tile(tile))) {
            ui_.preview_snow_amount = result.ground;
            snow_active_ = true;
            return;
        }
        snow_ready_ = false;
        ui_.report_asset_error("Cannot display the project snow surface.");
    } else if (!snow_active_) return;
    (void)renderer_.set_surface_data({});
    snow_active_ = false;
    ui_.preview_snow_amount.reset();
}

void EditorApplication::update_light_preview() {
    const double hour = renderer_.lighting_settings().hour;
    float scale = 1.F;
    if (const auto* dynamic = loaded_game_module_.dynamic_lighting_preview()) {
        if (!dynamic_lights_ready_) return;
        const auto pos = camera_.position();
        const auto forward = camera_.forward();
        const LightingPreviewFrame frame{hour, static_cast<float>(pos.x), static_cast<float>(pos.y),
            static_cast<float>(pos.z), forward.x, forward.y, forward.z, renderer_.weather().snowfall()};
        preview_light_count_ = dynamic->frame(loaded_game_module_.lighting_instance(), frame, preview_lights_, scale);
    } else {
        const auto* preview = loaded_game_module_.lighting_preview();
        if (!preview) return;
        scale = preview_light_count_ ? preview->scale(hour) : 0.F;
        if (preview_light_scale_ == scale) return;
    }
    if (preview_light_count_ > preview_lights_.size() ||
        !renderer_.set_runtime_lights(std::span{preview_lights_}.first(preview_light_count_), scale)) {
        dynamic_lights_ready_ = false;
        static_cast<void>(renderer_.set_runtime_lights({}, 0.F));
        preview_light_count_ = 0;
        preview_light_scale_ = 0.F;
        ui_.report_asset_error("Project lighting preview returned invalid lights or exceeded the scene budget.");
        return;
    }
    preview_light_scale_ = scale;
}

void EditorApplication::update_window_title() {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (now - last_title_update_ <
        std::chrono::milliseconds(500)) {
        return;
    }
    last_title_update_ = now;
    const auto& stats = ui_metrics_;
    const RenderExtent scene_extent =
        renderer_.editor_viewport_extent();
    const char* play_state = "EDIT";
    switch (ui_.play_state()) {
    case EditorPlayState::edit:
        play_state = "EDIT";
        break;
    case EditorPlayState::playing:
        play_state = "PLAY";
        break;
    case EditorPlayState::paused:
        play_state = "PAUSE";
        break;
    }
    char title[512]{};
    const char* const app_prefix =
        project_name_.empty() ? "nane Editor" : project_name_.c_str();
    std::snprintf(
        title,
        sizeof(title),
        "%s | %s%s | %.0f FPS | CPU %.3f ms | "
        "GPU %.3f ms | %llu tris | %u nodes | Scene %ux%u",
        app_prefix,
        play_state,
        ui_.external_game_window_open() ? " / WINDOW" : "",
        stats.one_second_average_fps,
        stats.latest.cpu_frame_ms,
        stats.latest.gpu_frame_ms,
        static_cast<unsigned long long>(renderer_.triangle_count()),
        scene_.size(),
        scene_extent.width,
        scene_extent.height);
    SDL_SetWindowTitle(window_.get(), title);
}

void EditorApplication::shutdown() noexcept {
    running_ = false;
    mcp_server_.stop();
    pending_screenshot_token_ = 0U;
    edit_animator_preview_.clear(nullptr);
    gameplay_.stop(
        audio_engine_.initialized() ? &audio_engine_ : nullptr,
        gameplay_renderer_bridge_.context != nullptr
            ? &gameplay_renderer_bridge_
            : nullptr);
    loaded_game_module_.unload(&gameplay_);
    ui_.shutdown();
    ui_.project_services = {};
    renderer_.bind_project_services({});
    plugins_.reset();
    audio_engine_.shutdown();
    input_actions_.set_hardware_polling_enabled(false);
    renderer_.shutdown();
    window_.reset();
    main_window_id_ = 0U;
    SDL_Quit();
    if (original_stdout_buffer_) {
        try {
            std::cout.rdbuf(&original_stdout_buffer_->get());
        } catch (...) {
            std::fputs("Unable to restore stdout stream state\n", stderr);
        }
        original_stdout_buffer_.reset();
    }
}

} // namespace nane
