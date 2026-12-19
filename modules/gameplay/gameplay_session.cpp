#include "gameplay_session.hpp"

#include "fly_camera.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include <glm/geometric.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_access.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/trigonometric.hpp>

namespace nane {
namespace {

constexpr glm::vec3 player_half_extents{0.45F, 0.9F, 0.3F};
constexpr float radians_to_degrees = 57.2957795131F;
constexpr float maximum_session_delta_seconds = 0.1F;

void flush_cutscene_events(
    const CutsceneRuntimePlayer& player,
    GameplayWorld& world,
    const SceneDocument& scene,
    const CollisionWorld* const collision_world,
    const PhysicsWorld* const physics_world,
    AnimatorRuntimeSystem* const animators,
    AudioEngine* const audio_engine) {
    const auto& events = player.sequence().event_keys;
    for (const std::size_t ev_idx : player.frame_fired_event_indices()) {
        if (ev_idx >= events.size()) {
            continue;
        }
        const SequencerEventKey& ev = events[ev_idx];
        std::array<char, 160U> msg{};
        std::snprintf(
            msg.data(),
            msg.size(),
            "seq:%.*s (%.*s)",
            static_cast<int>(std::min<std::size_t>(ev.event_name.size(), 48U)),
            ev.event_name.data(),
            static_cast<int>(std::min<std::size_t>(ev.payload.size(), 80U)),
            ev.payload.data());
        world.push_event_log(msg.data());
        if (ev.target_node_uuid) {
            const bool is_interact =
                (ev.event_name != "trigger" &&
                 ev.event_name != "trigger_enter");
            static_cast<void>(world.trigger_entity_event(
                ev.target_node_uuid,
                is_interact,
                scene,
                collision_world,
                physics_world,
                animators,
                audio_engine));
        }
    }
}

[[nodiscard]] TransformRows mat4_to_rows(const glm::mat4& m) noexcept {
    return TransformRows{
        glm::row(m, 0),
        glm::row(m, 1),
        glm::row(m, 2),
    };
}

void restore_cutscene_node_overrides(
    std::vector<SceneNodeId>& overridden_nodes,
    const std::span<const SceneWorldNode> world_nodes,
    const RuntimeTransformSink& sink) noexcept {
    if (sink.apply == nullptr) {
        overridden_nodes.clear();
        return;
    }
    for (const SceneNodeId id : overridden_nodes) {
        for (const SceneWorldNode& wn : world_nodes) {
            if (wn.id != id) {
                continue;
            }
            if (wn.world_visible) {
                static_cast<void>(
                    sink.apply(sink.context, id, mat4_to_rows(wn.world_matrix)));
            } else {
                const glm::vec3 p = glm::vec3(wn.world_matrix[3]);
                const TransformRows hidden_rows{
                    glm::vec4{0.0F, 0.0F, 0.0F, p.x},
                    glm::vec4{0.0F, 0.0F, 0.0F, p.y},
                    glm::vec4{0.0F, 0.0F, 0.0F, p.z},
                };
                static_cast<void>(sink.apply(sink.context, id, hidden_rows));
            }
            break;
        }
    }
    overridden_nodes.clear();
}

[[nodiscard]] glm::vec3 compute_desired_planar_velocity(
    const CharacterInput& input,
    glm::vec3 planar_forward,
    const CharacterConfig& cfg) noexcept {
    planar_forward.y = 0.0F;
    const float f_sq = glm::dot(planar_forward, planar_forward);
    if (!std::isfinite(f_sq) || f_sq <= 1.0e-8F) {
        planar_forward = {0.0F, 0.0F, -1.0F};
    } else {
        planar_forward *= 1.0F / std::sqrt(f_sq);
    }
    const glm::vec3 planar_right{-planar_forward.z, 0.0F, planar_forward.x};
    const float analog_rgt =
        std::isfinite(input.move_axis.x) ? input.move_axis.x : 0.0F;
    const float analog_fwd =
        std::isfinite(input.move_axis.y) ? input.move_axis.y : 0.0F;
    const float fwd =
        (static_cast<float>(input.forward) - static_cast<float>(input.backward)) +
        analog_fwd;
    const float rgt =
        (static_cast<float>(input.right) - static_cast<float>(input.left)) +
        analog_rgt;
    const glm::vec3 raw = planar_forward * fwd + planar_right * rgt;
    const float raw_sq = glm::dot(raw, raw);
    if (raw_sq <= 1.0e-8F) {
        return glm::vec3(0.0F);
    }
    const float raw_len = std::sqrt(raw_sq);
    const float clamped_mag = std::min(raw_len, 1.0F);
    const float speed = input.run ? cfg.run_speed : cfg.walk_speed;
    return raw * ((speed * clamped_mag) / raw_len);
}

[[nodiscard]] glm::mat4 player_cube_matrix(
    const glm::vec3 feet_position,
    const float facing_yaw) noexcept {
    glm::mat4 model = glm::translate(
        glm::mat4(1.0F),
        feet_position + glm::vec3(0.0F, player_half_extents.y, 0.0F));
    model = glm::rotate(model, facing_yaw, glm::vec3(0.0F, 1.0F, 0.0F));
    model = glm::scale(model, player_half_extents);
    return model;
}

[[nodiscard]] glm::mat4 trs_matrix(
    const glm::vec3 position,
    const float yaw_radians,
    const glm::vec3 scale) noexcept {
    glm::mat4 model = glm::translate(glm::mat4(1.0F), position);
    model = glm::rotate(model, yaw_radians, glm::vec3(0.0F, 1.0F, 0.0F));
    model = glm::scale(model, scale);
    return model;
}

[[nodiscard]] glm::mat4 rows_to_mat4(const TransformRows& r) noexcept {
    glm::mat4 m(1.0F);
    m[0] = {r.x.x, r.y.x, r.z.x, 0.0F};
    m[1] = {r.x.y, r.y.y, r.z.y, 0.0F};
    m[2] = {r.x.z, r.y.z, r.z.z, 0.0F};
    m[3] = {r.x.w, r.y.w, r.z.w, 1.0F};
    return m;
}

struct NpcTransformDispatchContext {
    RuntimeTransformRegistry* registry = nullptr;
    RuntimeTransformSink caller_sink{};
};

bool dispatch_npc_transform(
    void* const ctx_ptr,
    const SceneNodeId id,
    const TransformRows rows) noexcept {
    auto* const ctx = static_cast<NpcTransformDispatchContext*>(ctx_ptr);
    if (ctx == nullptr) {
        return false;
    }
    if (ctx->registry != nullptr && ctx->registry->has_node(id)) {
        if (!ctx->registry->is_attached(id)) {
            return ctx->registry->set_world_matrix(id, rows_to_mat4(rows));
        }
        return true;
    }
    if (ctx->caller_sink.apply != nullptr) {
        return ctx->caller_sink.apply(ctx->caller_sink.context, id, rows);
    }
    return true;
}

void forward_to_yaw_pitch(
    glm::vec3 forward,
    float& out_yaw_radians,
    float& out_pitch_radians) noexcept {
    const float len_sq = glm::dot(forward, forward);
    if (!std::isfinite(len_sq) || len_sq <= 1.0e-8F) {
        out_yaw_radians = -1.57079632679F;
        out_pitch_radians = 0.0F;
        return;
    }
    forward *= 1.0F / std::sqrt(len_sq);
    out_yaw_radians = std::atan2(forward.z, forward.x);
    out_pitch_radians = std::asin(std::clamp(forward.y, -0.999F, 0.999F));
}

void extract_matrix_basis(
    const glm::mat4& m,
    glm::vec3& out_pos,
    glm::vec3& out_fwd,
    glm::vec3& out_up) noexcept {
    out_pos = glm::vec3(m[3]);
    glm::vec3 raw_fwd = -glm::vec3(m[2]);
    glm::vec3 raw_up = glm::vec3(m[1]);
    if (const float f_sq = glm::dot(raw_fwd, raw_fwd); f_sq > 1.0e-8F) {
        raw_fwd *= 1.0F / std::sqrt(f_sq);
    } else {
        raw_fwd = {0.0F, 0.0F, -1.0F};
    }
    if (const float u_sq = glm::dot(raw_up, raw_up); u_sq > 1.0e-8F) {
        raw_up *= 1.0F / std::sqrt(u_sq);
    } else {
        raw_up = {0.0F, 1.0F, 0.0F};
    }
    out_fwd = raw_fwd;
    out_up = raw_up;
}

} // namespace

double GameplayUpdateContext::lighting_hour() const noexcept {
    return renderer_bridge && renderer_bridge->lighting_hour
        ? renderer_bridge->lighting_hour(renderer_bridge->context)
        : (scene.lighting ? scene.lighting->hour : LightingSettings{}.hour);
}

Precipitation GameplayUpdateContext::precipitation() const noexcept {
    if (renderer_bridge && renderer_bridge->precipitation)
        return renderer_bridge->precipitation(renderer_bridge->context);
    const auto& w = scene.weather;
    return {w.snow.enabled ? w.snow.intensity : 0.F, w.snow.blizzard,
            w.rain.enabled ? w.rain.intensity : 0.F};
}

bool GameplayUpdateContext::set_surface_data(SurfaceData map) const noexcept {
    return renderer_bridge && renderer_bridge->set_surface_data &&
        renderer_bridge->set_surface_data(renderer_bridge->context, map);
}

bool GameplayUpdateContext::set_snow_tile(SnowTile tile) const noexcept {
    return renderer_bridge && renderer_bridge->set_snow_tile &&
        renderer_bridge->set_snow_tile(renderer_bridge->context, tile);
}

bool GameplayUpdateContext::set_runtime_lights(
    std::span<const RuntimePointLight> lights, float scale) const noexcept {
    return renderer_bridge && renderer_bridge->set_runtime_lights &&
        renderer_bridge->set_runtime_lights(renderer_bridge->context, lights, scale);
}

void GameplayUpdateContext::set_camera_pose(
    const glm::vec3& position,
    const glm::vec3& forward) noexcept {
    camera_override_position = position;
    forward_to_yaw_pitch(
        forward,
        camera_override_yaw_radians,
        camera_override_pitch_radians);
    has_camera_override = true;
}

const GameVideoControls* GameplayUpdateContext::video_controls() const noexcept {
    if (!renderer_bridge || !renderer_bridge->video.query || !renderer_bridge->video.apply) return nullptr;
    return &renderer_bridge->video;
}

void GameplayUpdateContext::set_camera_angles(
    const glm::vec3& position,
    const float yaw_radians,
    const float pitch_radians) noexcept {
    camera_override_position = position;
    camera_override_yaw_radians = yaw_radians;
    camera_override_pitch_radians = pitch_radians;
    has_camera_override = true;
}

bool GameplaySession::relocate_player(const glm::vec3 feet, const float facing_yaw) noexcept {
    if (!active_ || !player_node_ || transform_registry_.is_attached(player_node_) ||
        !std::isfinite(feet.x) || !std::isfinite(feet.y) || !std::isfinite(feet.z) ||
        !std::isfinite(facing_yaw)) {
        return false;
    }
    character_.reset(feet, facing_yaw);
    animated_player_.teleport(character_.position(), facing_yaw);
    has_prev_listener_position_ = false;
    return true;
}

void GameplaySession::set_player_setup(const GameplayPlayerSetup& setup) {
    player_setup_ = setup;
}

void GameplaySession::set_extension_callbacks(
    const GameplayExtensionCallbacks& callbacks) noexcept {
    extensions_ = callbacks;
}

void GameplaySession::set_startup_navmesh(NavMeshData navmesh) {
    if (navmesh.empty()) {
        startup_navmesh_.reset();
    } else {
        startup_navmesh_ = std::move(navmesh);
    }
}

void GameplaySession::set_startup_navmesh_path(
    const std::string_view relative_path) {
    startup_navmesh_path_.assign(relative_path);
}

void GameplaySession::emit_ai_noise(
    const glm::vec3 position,
    const float loudness,
    const float max_radius,
    const SceneNodeId instigator_node,
    const SceneUuid instigator_uuid) noexcept {
    npc_ai_.perception_mut().emit_noise(
        position, loudness, max_radius, instigator_node, instigator_uuid);
}

void GameplaySession::rebuild_world_node_index() noexcept {
    if (cached_world_nodes_.empty()) {
        cached_world_node_index_by_id_.clear();
        return;
    }
    std::uint32_t max_index = 0U;
    bool has_valid = false;
    for (const SceneWorldNode& wn : cached_world_nodes_) {
        if (wn.id && wn.id.index < max_scene_nodes) {
            if (!has_valid || wn.id.index > max_index) {
                max_index = wn.id.index;
            }
            has_valid = true;
        }
    }
    if (!has_valid) {
        cached_world_node_index_by_id_.clear();
        return;
    }
    cached_world_node_index_by_id_.assign(
        static_cast<std::size_t>(max_index) + 1U, UINT32_MAX);
    for (std::size_t idx = 0U; idx < cached_world_nodes_.size(); ++idx) {
        const SceneNodeId id = cached_world_nodes_[idx].id;
        if (id && id.index <= max_index) {
            cached_world_node_index_by_id_[id.index] =
                static_cast<std::uint32_t>(idx);
        }
    }
}

bool GameplaySession::start(
    SceneDocument& scene,
    const SceneRenderView& initial_view,
    const FlyCamera& startup_camera,
    FlyCamera& output_camera,
    std::string& error,
    const GameplayRendererBridge* const renderer_bridge,
    AudioEngine* const audio_engine,
    InputActionSystem* const input_actions) {
    error.clear();
    if (active_) {
        error = "Gameplay session is already active.";
        return false;
    }
    player_node_ = {};
    owns_player_cube_ = false;
    player_initial_scale_ = glm::vec3(1.0F);
    collision_world_.clear();
    physics_world_.clear();
    trigger_tracker_.reset();
    gameplay_world_.clear();
    animator_runtime_.clear(nullptr);
    transform_registry_.clear();
    transform_registry_.reserve(scene.size() + 16U);
    overlay_canvas_.clear();
    runtime_audio_nodes_.clear();
    cached_world_nodes_.clear();
    cached_world_node_index_by_id_.clear();
    has_prev_listener_position_ = false;
    default_camera_look_enabled_ = true;

    glm::vec3 movement_forward = startup_camera.forward();
    movement_forward.y = 0.0F;
    const float direction_length_squared =
        glm::dot(movement_forward, movement_forward);
    if (!std::isfinite(direction_length_squared) ||
        direction_length_squared <= 1.0e-8F) {
        movement_forward = {0.0F, 0.0F, -1.0F};
    } else {
        movement_forward *= 1.0F / std::sqrt(direction_length_squared);
    }

    if (player_setup_.custom_player_node &&
        scene.valid(player_setup_.custom_player_node)) {
        player_node_ = player_setup_.custom_player_node;
        owns_player_cube_ = false;
        if (const auto custom_node = scene.node(player_node_)) {
            player_initial_scale_ = custom_node->get().transform.scale;
        }
    } else if (!player_setup_.disable_default_player_cube) {
        player_node_ = scene.create_node("Runtime Player", SceneNodeKind::cube);
        if (!player_node_) {
            error = "Scene has no capacity for the runtime player.";
            return false;
        }
        const auto player_node = scene.node(player_node_);
        if (!player_node) {
            static_cast<void>(scene.destroy_subtree(player_node_));
            player_node_ = {};
            error = "Runtime player handle was not retained by the scene.";
            return false;
        }
        owns_player_cube_ = true;
        player_initial_scale_ = player_half_extents;
    }

    const ModelBoundsProvider bounds_provider =
        renderer_bridge != nullptr
            ? renderer_bridge->bounds_provider
            : ModelBoundsProvider{};
    const ModelCollisionProvider collision_provider =
        renderer_bridge != nullptr
            ? renderer_bridge->collision_provider
            : ModelCollisionProvider{};
    collision_world_.rebuild_from_scene(
        scene,
        player_node_,
        bounds_provider,
        collision_provider,
        true);
    physics_world_.rebuild_from_scene(
        scene,
        player_node_,
        bounds_provider,
        collision_provider);

    const float fallback_ground = initial_view.has_ground
        ? initial_view.ground.model_row_1.w
        : 0.0F;

    glm::vec3 spawn{0.0F};
    if (player_setup_.spawn_position.has_value()) {
        spawn = *player_setup_.spawn_position;
    } else {
        spawn = startup_camera.position() + movement_forward * 5.0F;
        auto sampled_ground = collision_world_.sample_supporting_height(
            spawn.x,
            spawn.z,
            startup_camera.position().y,
            200.0F);
        if (!sampled_ground) {
            sampled_ground = collision_world_.sample_supporting_height(
                spawn.x,
                spawn.z,
                startup_camera.position().y + 24.0F,
                224.0F);
        }
        spawn.y = sampled_ground.value_or(fallback_ground);
    }

    CharacterConfig base_cfg = player_setup_.use_animated_character
        ? player_setup_.animated_character_config.movement
        : CharacterConfig{};
    if (!player_setup_.spawn_position.has_value() ||
        base_cfg.ground_height == 0.0F) {
        base_cfg.ground_height = fallback_ground;
    }
    character_ = CharacterController(base_cfg);
    if (!collision_world_.empty()) {
        const float walkable_cos = std::cos(
            glm::radians(character_.config().max_slope_degrees));
        spawn = collision_world_
                    .resolve_capsule(
                        spawn,
                        character_.config().capsule_radius,
                        character_.config().capsule_height,
                        walkable_cos,
                        0xFFFFFFFFU,
                        player_node_)
                    .resolved_feet;
    }

    const float default_yaw = player_setup_.use_animated_character
        ? std::atan2(movement_forward.x, movement_forward.z)
        : std::atan2(movement_forward.x, movement_forward.z);
    const float facing_yaw =
        player_setup_.spawn_yaw_radians.value_or(default_yaw);

    character_.reset(spawn, facing_yaw);
    physics_world_.resolve_character_post_step(
        character_,
        collision_world_,
        0.0F);

    AnimatedCharacterConfig anim_cfg = player_setup_.animated_character_config;
    anim_cfg.movement = character_.config();
    anim_cfg.spawn_position = character_.position();
    anim_cfg.spawn_yaw_radians = facing_yaw;
    if (!anim_cfg.character_node) {
        anim_cfg.character_node = player_node_;
    }
    animated_player_.initialize(anim_cfg);

    if (owns_player_cube_ && player_node_) {
        SceneNode& player = scene.node(player_node_)->get();
        player.transform.translation =
            character_.position() + glm::vec3(0.0F, player_half_extents.y, 0.0F);
        player.transform.rotation_degrees.y = facing_yaw * radians_to_degrees;
        player.transform.scale = player_half_extents;
        player.material = PbrMaterial{
            .base_color = glm::vec4(0.12F, 0.42F, 0.95F, 1.0F),
            .metallic = 0.0F,
            .roughness = 0.55F,
            .ambient_occlusion = 1.0F,
        };
        scene.mark_content_changed();
    }

    if (player_node_) {
        const glm::mat4 init_player_mat = owns_player_cube_
            ? player_cube_matrix(character_.position(), facing_yaw)
            : (player_setup_.use_animated_character
                   ? animated_player_.model_matrix()
                   : trs_matrix(
                         character_.position(),
                         facing_yaw,
                         player_initial_scale_));
        static_cast<void>(transform_registry_.register_node(
            player_node_, init_player_mat));
        if (!anim_cfg.animation.root_motion_bone.empty()) {
            animator_runtime_.set_root_motion_bone(
                player_node_, anim_cfg.animation.root_motion_bone);
        }
    }

    scene.build_world_nodes(cached_world_nodes_, world_ancestor_scratch_);
    rebuild_world_node_index();
    cached_scene_instance_id_ = scene.instance_id();
    cached_content_revision_ = scene.content_revision();
    cached_structure_revision_ = scene.structure_revision();
    runtime_audio_nodes_.reserve(scene.audio_sources().size() + 8U);
    reverb_scratch_.reserve(scene.reverb_zones().size() + 4U);

    trigger_tracker_.update(
        collision_world_,
        character_.position(),
        character_.config().capsule_radius,
        character_.config().capsule_height);
    gameplay_world_.start(
        scene,
        &collision_world_,
        &physics_world_,
        &animator_runtime_,
        audio_engine);

    player_noise_cooldown_ = 0.0F;
    npc_ai_.clear();
    if (startup_navmesh_.has_value()) {
        navigation_.set_navmesh(std::move(*startup_navmesh_));
        startup_navmesh_.reset();
    } else {
        navigation_.clear();
        if (!content_asset_root_.empty()) {
            NavMeshData loaded_nav;
            std::string nav_err;
            const std::string candidate_rel = !startup_navmesh_path_.empty()
                ? startup_navmesh_path_
                : make_default_navmesh_relative_path("scene_navmesh");
            if (load_navmesh_file(
                    content_asset_root_, candidate_rel, loaded_nav, nav_err)) {
                navigation_.set_navmesh(std::move(loaded_nav));
            }
        }
        if (!navigation_.has_navmesh() &&
            (!scene.npc_ais().empty() || !scene.off_mesh_links().empty() ||
             !scene.nav_obstacles().empty())) {
            NavMeshData auto_nav;
            if (bake_navmesh_from_scene(
                    scene,
                    NavMeshBakeSettings{},
                    auto_nav,
                    nullptr,
                    bounds_provider,
                    collision_provider)) {
                navigation_.set_navmesh(std::move(auto_nav));
            }
        }
    }
    navigation_.sync_dynamic_obstacles(
        scene,
        &physics_world_,
        cached_world_nodes_,
        cached_world_node_index_by_id_);
    npc_ai_.preload_behavior_trees(scene, content_asset_root_);
    npc_ai_.sync_agents_from_scene(scene, gameplay_world_);

    const glm::vec3 startup_forward = startup_camera.forward();
    camera_.reset(std::atan2(startup_forward.z, startup_forward.x));
    const glm::vec3 initial_cam_pos = camera_.position(
        character_.position(),
        collision_world_,
        physics_world_);
    output_camera = FlyCamera(initial_cam_pos, camera_.yaw(), camera_.pitch());

    if (input_actions != nullptr) {
        input_actions->set_context(player_setup_.initial_input_context);
    }

    active_ = true;
    if (extensions_.on_start != nullptr) {
        if (!extensions_.on_start(extensions_.user_data, *this, scene, error)) {
            if (error.empty()) {
                error = "Project extension on_start callback failed.";
            }
            stop(audio_engine, renderer_bridge);
            return false;
        }
        transform_registry_.propagate_hierarchy();
        scene.build_world_nodes(cached_world_nodes_, world_ancestor_scratch_);
        rebuild_world_node_index();
        cached_scene_instance_id_ = scene.instance_id();
        cached_content_revision_ = scene.content_revision();
        cached_structure_revision_ = scene.structure_revision();
    }

    if (!content_asset_root_.empty()) {
        const std::string saved_locale(localization_.locale());
        localization_.reset_to_builtins();
        localization_.load_directory(content_asset_root_ / "localization", nullptr);
        if (!saved_locale.empty()) {
            static_cast<void>(localization_.set_locale(saved_locale));
        }
        game_ui_.clear_dialogues();
        game_ui_.load_dialogue_directory(content_asset_root_ / "dialogues", nullptr);
    }

    if (!game_ui_configured_ &&
        (extensions_.on_input_ai != nullptr ||
         extensions_.on_camera_audio_overlay != nullptr)) {
        GameUiConfig custom_cfg = game_ui_.config();
        custom_cfg.auto_pause_enabled = false;
        custom_cfg.show_default_hud = false;
        game_ui_.configure(custom_cfg);
    }
    game_ui_.reset_session_state();
    ui_audio_paused_ = false;
    camera_shake_.reset();
    cutscene_player_.stop(audio_engine);
    cutscene_overridden_nodes_.clear();
    cutscene_overridden_nodes_.reserve(64U);
    pending_cutscene_scratch_.clear();
    pending_cutscene_scratch_.reserve(256U);
    current_lens_fov_ = camera_vertical_fov;
    current_lens_exposure_ev_ = 0.0F;
    current_lens_focus_ = CameraFocusState{};
    cutscene_was_active_ = false;
    lens_cut_pending_ = false;

    if (renderer_bridge != nullptr) {
        if (renderer_bridge->set_vertical_fov_degrees != nullptr) {
            renderer_bridge->set_vertical_fov_degrees(
                renderer_bridge->context, current_lens_fov_);
        }
        if (renderer_bridge->set_camera_exposure_offset_ev != nullptr) {
            renderer_bridge->set_camera_exposure_offset_ev(
                renderer_bridge->context, 0.0F);
        }
        if (renderer_bridge->set_camera_focus_state != nullptr) {
            renderer_bridge->set_camera_focus_state(
                renderer_bridge->context, CameraFocusState{});
        }
    }

    if (audio_engine != nullptr && audio_engine->initialized()) {
        audio_engine->set_gameplay_paused(false);
        sync_scene_audio(scene, output_camera, 0.0F, true, *audio_engine);
    }

    if (!startup_cutscene_id_.empty()) {
        if (!play_cutscene(
                startup_cutscene_id_,
                scene,
                output_camera,
                audio_engine,
                &error)) {
            stop(audio_engine, renderer_bridge);
            return false;
        }
        if (cutscene_player_.captures_input() && input_actions != nullptr) {
            input_actions->set_context(InputContext::cutscene);
        }
    }
    return true;
}

void GameplaySession::set_startup_cutscene(
    const std::string_view cutscene_id_or_path) {
    startup_cutscene_id_.assign(cutscene_id_or_path);
}

bool GameplaySession::play_cutscene(
    const std::string_view cutscene_id_or_path,
    const SceneDocument& scene,
    const FlyCamera& current_camera,
    AudioEngine* const audio_engine,
    std::string* const out_error) {
    if (cutscene_id_or_path.empty()) {
        if (out_error != nullptr) {
            *out_error = "Cutscene identifier or path is empty.";
        }
        return false;
    }
    if (content_asset_root_.empty()) {
        if (out_error != nullptr) {
            *out_error = "Content asset root is not configured.";
        }
        return false;
    }
    std::string rel_path;
    if (!resolve_cutscene_relative_path(
            content_asset_root_, cutscene_id_or_path, rel_path)) {
        if (out_error != nullptr) {
            *out_error = "Cutscene asset not found: " +
                         std::string(cutscene_id_or_path);
        }
        return false;
    }
    CutsceneSequence sequence;
    std::string load_error;
    if (!load_cutscene_sequence_file(
            content_asset_root_, rel_path, sequence, load_error)) {
        if (out_error != nullptr) {
            *out_error = std::move(load_error);
        }
        return false;
    }
    const CinematicCameraPose entry_pose = pose_from_fly_camera(
        current_camera,
        current_lens_fov_,
        current_lens_exposure_ev_,
        current_lens_focus_);
    if (!cutscene_player_.start(
            std::move(sequence),
            scene,
            entry_pose,
            content_asset_root_,
            audio_engine)) {
        if (out_error != nullptr) {
            *out_error = "Failed to initialize cutscene runtime player.";
        }
        return false;
    }
    cutscene_overridden_nodes_.clear();
    cutscene_was_active_ = true;
    lens_cut_pending_ =
        cutscene_player_.last_frame().camera_cut_discontinuity;
    return true;
}

void GameplaySession::stop_cutscene(
    const GameplayRendererBridge* const renderer_bridge,
    AudioEngine* const audio_engine) noexcept {
    cutscene_player_.stop(audio_engine);
    cutscene_overridden_nodes_.clear();
    cutscene_was_active_ = false;
    current_lens_fov_ = camera_vertical_fov;
    current_lens_exposure_ev_ = 0.0F;
    current_lens_focus_ = CameraFocusState{};
    lens_cut_pending_ = false;
    if (renderer_bridge != nullptr) {
        if (renderer_bridge->set_vertical_fov_degrees != nullptr) {
            renderer_bridge->set_vertical_fov_degrees(
                renderer_bridge->context, camera_vertical_fov);
        }
        if (renderer_bridge->set_camera_exposure_offset_ev != nullptr) {
            renderer_bridge->set_camera_exposure_offset_ev(
                renderer_bridge->context, 0.0F);
        }
        if (renderer_bridge->set_camera_focus_state != nullptr) {
            renderer_bridge->set_camera_focus_state(
                renderer_bridge->context, CameraFocusState{});
        }
        if (renderer_bridge->notify_camera_cut != nullptr) {
            renderer_bridge->notify_camera_cut(renderer_bridge->context);
        }
    }
}

bool GameplaySession::update(
    const GameplayFrameInput& input,
    const float delta_seconds,
    const SceneDocument& scene,
    const GameplayRendererBridge& renderer_bridge,
    FlyCamera& output_camera,
    AudioEngine* const audio_engine,
    InputActionSystem* const input_actions) noexcept {
    const glm::uvec2 raw_extent =
        renderer_bridge.query_output_extent != nullptr
            ? renderer_bridge.query_output_extent(renderer_bridge.context)
            : glm::uvec2{1280U, 720U};
    const glm::uvec2 viewport{
        std::max(1U, raw_extent.x),
        std::max(1U, raw_extent.y),
    };
    const bool ok = update_internal(
        input,
        delta_seconds,
        scene,
        &renderer_bridge,
        output_camera,
        renderer_bridge.transform_sink,
        renderer_bridge.skeletal_provider,
        viewport,
        audio_engine,
        input_actions);
    if (renderer_bridge.submit_overlay_vertices != nullptr) {
        renderer_bridge.submit_overlay_vertices(
            renderer_bridge.context, overlay_canvas_.vertices());
    }
    return ok;
}

bool GameplaySession::update_headless(
    const GameplayFrameInput& input,
    const float delta_seconds,
    const SceneDocument& scene,
    FlyCamera& output_camera,
    const RuntimeTransformSink& transform_sink,
    const SkeletalAssetProvider& skeletal_provider,
    const glm::uvec2 viewport_extent,
    AudioEngine* const audio_engine,
    InputActionSystem* const input_actions) noexcept {
    return update_internal(
        input,
        delta_seconds,
        scene,
        nullptr,
        output_camera,
        transform_sink,
        skeletal_provider,
        viewport_extent,
        audio_engine,
        input_actions);
}

bool GameplaySession::update_internal(
    const GameplayFrameInput& input,
    const float delta_seconds,
    const SceneDocument& scene,
    const GameplayRendererBridge* const renderer_bridge,
    FlyCamera& output_camera,
    const RuntimeTransformSink& transform_sink,
    const SkeletalAssetProvider& skeletal_provider,
    const glm::uvec2 viewport_extent,
    AudioEngine* const audio_engine,
    InputActionSystem* const input_actions) noexcept {
    if (!active_) {
        return false;
    }

    float dt = std::clamp(
        std::isfinite(delta_seconds) ? delta_seconds : 0.0F,
        0.0F,
        maximum_session_delta_seconds);

    if (scene.instance_id() != cached_scene_instance_id_ ||
        scene.content_revision() != cached_content_revision_ ||
        scene.structure_revision() != cached_structure_revision_) {
        const ModelBoundsProvider bounds_provider =
            renderer_bridge != nullptr
                ? renderer_bridge->bounds_provider
                : ModelBoundsProvider{};
        const ModelCollisionProvider collision_provider =
            renderer_bridge != nullptr
                ? renderer_bridge->collision_provider
                : ModelCollisionProvider{};
        collision_world_.rebuild_from_scene(
            scene,
            player_node_,
            bounds_provider,
            collision_provider,
            true);
        if (scene.sublevels.empty()) {
            physics_world_.rebuild_from_scene(scene, player_node_, bounds_provider, collision_provider);
        } else {
            physics_world_.refresh_streamed_scene(scene, player_node_, bounds_provider, collision_provider);
            // Publishing the authored snapshot replaces renderer and collision transforms.
            // Restore the live poses of persistent actors, and release retired generations.
            for (const auto& old : cached_world_nodes_) {
                if (!scene.valid(old.id)) static_cast<void>(transform_registry_.unregister_node(old.id));
            }
            transform_registry_.propagate_hierarchy();
            const auto& live = transform_registry_.live_world_nodes();
            for (std::size_t i = 0; i < live.size(); ++i) {
                const auto id = live.owners()[i];
                collision_world_.update_collider_transform(id, live.values()[i]);
                if (transform_sink.apply)
                    transform_sink.apply(transform_sink.context, id, mat4_to_rows(live.values()[i]));
            }
        }
        scene.build_world_nodes(cached_world_nodes_, world_ancestor_scratch_);
        rebuild_world_node_index();
        gameplay_world_.sync_scene(
            scene,
            &collision_world_,
            &physics_world_,
            &animator_runtime_,
            audio_engine);
        cached_scene_instance_id_ = scene.instance_id();
        cached_content_revision_ = scene.content_revision();
        cached_structure_revision_ = scene.structure_revision();
    }

    const std::uint32_t vp_w = std::max(1U, viewport_extent.x);
    const std::uint32_t vp_h = std::max(1U, viewport_extent.y);
    const glm::vec3 ui_player_pos = player_setup_.use_animated_character
        ? animated_player_.world_position()
        : character_.position();
    const GameUiUpdateInput ui_in{
        .delta_seconds = dt,
        .viewport_extent = glm::uvec2(vp_w, vp_h),
        .mouse_pos_px = input.mouse_pos_px,
        .mouse_left_pressed = input.mouse_left_pressed,
        .mouse_left_down = input.mouse_left_down,
        .display_fps = input.display_fps,
        .camera_pos = output_camera.position(),
        .camera_forward = output_camera.forward(),
        .camera_up = glm::vec3{0.0F, 1.0F, 0.0F},
        .player_pos = ui_player_pos,
        .player_health = gameplay_world_.player_health(),
        .player_max_health = gameplay_world_.player_max_health(),
        .scene = &scene,
        .world_nodes = cached_world_nodes_,
        .gameplay_world = &gameplay_world_,
        .input_actions = input_actions,
        .audio_engine = audio_engine,
        .localization = &localization_,
    };
    game_ui_.update(ui_in);
    if (game_ui_.blocks_gameplay_simulation()) {
        if (audio_engine != nullptr && audio_engine->initialized()) {
            if (!ui_audio_paused_) {
                audio_engine->set_gameplay_paused(true);
                ui_audio_paused_ = true;
            }
            audio_engine->update(dt);
        }
        overlay_canvas_.set_viewport(
            static_cast<float>(vp_w),
            static_cast<float>(vp_h));
        overlay_canvas_.clear();
        game_ui_.render(overlay_canvas_, ui_in);
        if (input_actions != nullptr && game_ui_.wants_mouse_cursor() &&
            input_actions->context() != InputContext::ui) {
            input_actions->set_context(InputContext::ui);
        }
        return true;
    }
    if (ui_audio_paused_) {
        if (audio_engine != nullptr && audio_engine->initialized()) {
            audio_engine->set_gameplay_paused(false);
        }
        ui_audio_paused_ = false;
    }

    if (gameplay_world_.consume_cutscene_request(pending_cutscene_scratch_)) {
        if (!play_cutscene(
                pending_cutscene_scratch_,
                scene,
                output_camera,
                audio_engine,
                nullptr)) {
            std::array<char, 160U> msg{};
            std::snprintf(
                msg.data(),
                msg.size(),
                "cutscene_load_failed: %s",
                pending_cutscene_scratch_.c_str());
            gameplay_world_.push_event_log(msg.data());
        }
    }

    if (cutscene_player_.active() && cutscene_player_.skippable() &&
        input_actions != nullptr &&
        input_actions->action_pressed(InputAction::cutscene_skip)) {
        cutscene_player_.skip(audio_engine);
        flush_cutscene_events(
            cutscene_player_,
            gameplay_world_,
            scene,
            &collision_world_,
            &physics_world_,
            &animator_runtime_,
            audio_engine);
    }

    camera_shake_.update(dt);
    const bool cutscene_pauses_sim =
        cutscene_player_.pauses_gameplay_simulation();

    GameplayUpdateContext ctx{
        .input = input,
        .scene = scene,
        .skeletal_provider = skeletal_provider,
        .renderer_bridge = renderer_bridge,
        .audio_engine = audio_engine,
        .input_actions = input_actions,
        .delta_seconds = dt,
    };
    if (game_ui_.blocks_player_control() || cutscene_player_.captures_input()) {
        ctx.input.character = CharacterInput{};
        ctx.input.mouse_delta_x = 0.0F;
        ctx.input.mouse_delta_y = 0.0F;
        ctx.input.mouse_left_down = false;
        ctx.input.mouse_left_pressed = false;
        ctx.suppress_default_camera_look = true;
    }

    if (!cutscene_pauses_sim) {
    // Stage 1: Input & AI.
    if (extensions_.on_input_ai != nullptr) {
        extensions_.on_input_ai(extensions_.user_data, *this, ctx);
    }
    dt = std::clamp(ctx.delta_seconds, 0.0F, maximum_session_delta_seconds);
    if (default_camera_look_enabled_ && !ctx.suppress_default_camera_look) {
        camera_.rotate(ctx.input.mouse_delta_x, ctx.input.mouse_delta_y);
    }

    // Stage 2: Movement & Physics.
    const glm::vec3 cam_forward = camera_.planar_forward();
    if (player_setup_.use_animated_character) {
        const CookedSkeletonAsset* skel = nullptr;
        const std::vector<AnimationClip>* clips_ptr = nullptr;
        if (const auto pnode = scene.node(player_node_);
            pnode && !pnode->get().asset_path.empty()) {
            skel = skeletal_provider.skeleton(pnode->get().asset_path);
            clips_ptr = skeletal_provider.animations(pnode->get().asset_path);
        }
        const std::span<const AnimationClip> clips = clips_ptr != nullptr
            ? std::span<const AnimationClip>(*clips_ptr)
            : std::span<const AnimationClip>{};
        if (const auto anim_comp = scene.animator(player_node_)) {
            player_anim_scratch_ = anim_comp->get();
        }
        const float anim_cam_yaw = std::atan2(cam_forward.x, cam_forward.z);
        animated_player_.update(
            ctx.input.character,
            anim_cam_yaw,
            dt,
            &collision_world_,
            &player_anim_scratch_,
            skel,
            clips);
        if (animated_player_.movement_enabled()) {
            character_.reset(
                animated_player_.world_position(),
                animated_player_.world_yaw_radians());
            const auto state = animated_player_.locomotion_state();
            const bool match_ground_motion = player_anim_scratch_.mode == AnimatorBlendMode::motion_matching &&
                (state == CharacterLocomotionState::idle || state == CharacterLocomotionState::walk ||
                 state == CharacterLocomotionState::run || state == CharacterLocomotionState::turn_left ||
                 state == CharacterLocomotionState::turn_right);
            if (scene.has_animator(player_node_) && match_ground_motion) {
                if (animator_runtime_.has_active_preview(player_node_)) animator_runtime_.clear_preview(player_node_);
                animator_runtime_.set_param_override(player_node_, animated_player_.planar_speed(),
                                                     animated_player_.turn_rate_rad_s());
            } else if (scene.has_animator(player_node_)) {
                animator_runtime_.set_preview(
                    player_node_,
                    player_anim_scratch_.clip_name_view(),
                    false,
                    animated_player_.current_animation_time(),
                    player_anim_scratch_.looping);
            }
        }
    } else if (player_node_) {
        const glm::vec3 before = character_.position();
        const float heading = character_.facing_yaw();
        character_.update(
            ctx.input.character,
            cam_forward,
            dt,
            collision_world_);
        if (const auto anim = scene.animator(player_node_); dt > 0.0F && anim &&
            anim->get().mode == AnimatorBlendMode::motion_matching) {
            const glm::vec3 travel = character_.position() - before;
            const float turn = std::remainder(character_.facing_yaw() - heading, glm::two_pi<float>());
            animator_runtime_.set_param_override(player_node_, glm::length(glm::vec2(travel.x, travel.z)) / dt,
                                                 turn / dt);
        }
    }

    if (extensions_.on_movement_physics != nullptr) {
        extensions_.on_movement_physics(extensions_.user_data, *this, ctx);
    }

    if (!physics_world_.empty()) {
        if (player_node_ &&
            (!player_setup_.use_animated_character ||
             animated_player_.movement_enabled())) {
            const glm::vec3 desired_vel = compute_desired_planar_velocity(
                ctx.input.character,
                cam_forward,
                character_.config());
            physics_world_.apply_character_push(character_, desired_vel, dt);
        }
        physics_world_.step(dt, collision_world_);
        if (player_node_ &&
            (!player_setup_.use_animated_character ||
             animated_player_.movement_enabled())) {
            physics_world_.resolve_character_post_step(
                character_, collision_world_, dt);
            if (player_setup_.use_animated_character) {
                animated_player_.apply_external_resolution(character_.position());
            }
        }

        const std::size_t body_count = physics_world_.body_count();
        for (std::size_t i = 0U; i < body_count; ++i) {
            const SceneNodeId id = physics_world_.body_node_id(i);
            if (!id) {
                continue;
            }
            const TransformRows rows = physics_world_.body_transform_rows(i);
            if (transform_registry_.has_node(id)) {
                if (!transform_registry_.is_attached(id)) {
                    static_cast<void>(transform_registry_.set_world_matrix(
                        id, rows_to_mat4(rows)));
                }
            } else if (transform_sink.apply != nullptr) {
                static_cast<void>(transform_sink.apply(
                    transform_sink.context, id, rows));
            }
        }
    }

    const glm::vec3 active_player_pos =
        player_setup_.use_animated_character
            ? animated_player_.world_position()
            : character_.position();

    trigger_tracker_.update(
        collision_world_,
        active_player_pos,
        character_.config().capsule_radius,
        character_.config().capsule_height);

    gameplay_world_.update(
        dt,
        scene,
        active_player_pos,
        ctx.input.character.interact,
        trigger_tracker_.events(),
        &collision_world_,
        &physics_world_,
        &animator_runtime_,
        audio_engine,
        transform_sink);

    if (player_noise_cooldown_ > 0.0F) {
        player_noise_cooldown_ = std::max(0.0F, player_noise_cooldown_ - dt);
    }
    if (player_node_ ||
        !scene.npc_ais().empty()) {
        if (character_.just_jumped()) {
            emit_ai_noise(active_player_pos, 1.0F, 16.0F, player_node_);
            player_noise_cooldown_ = 0.25F;
        } else if (character_.landing_impact_speed() > 2.5F) {
            emit_ai_noise(active_player_pos, 1.25F, 20.0F, player_node_);
            player_noise_cooldown_ = 0.25F;
        } else if (ctx.input.character.run &&
                   player_noise_cooldown_ <= 0.0F &&
                   (ctx.input.character.forward ||
                    ctx.input.character.backward ||
                    ctx.input.character.left ||
                    ctx.input.character.right ||
                    glm::dot(ctx.input.character.move_axis,
                             ctx.input.character.move_axis) > 0.1F)) {
            emit_ai_noise(active_player_pos, 0.85F, 14.0F, player_node_);
            player_noise_cooldown_ = 0.35F;
        }
    }

    if (navigation_.has_navmesh() ||
        !scene.npc_ais().owners().empty() ||
        !scene.nav_obstacles().owners().empty()) {
        navigation_.sync_dynamic_obstacles(
            scene,
            &physics_world_,
            cached_world_nodes_,
            cached_world_node_index_by_id_);
    }
    NpcTransformDispatchContext npc_sink_ctx{
        .registry = &transform_registry_,
        .caller_sink = transform_sink,
    };
    const RuntimeTransformSink npc_sink{
        .context = &npc_sink_ctx,
        .apply = &dispatch_npc_transform,
    };
    npc_ai_.update(
        dt,
        scene,
        navigation_,
        &collision_world_,
        &physics_world_,
        gameplay_world_,
        &animator_runtime_,
        audio_engine,
        active_player_pos,
        gameplay_world_.player_health() > 0.0F,
        npc_sink);

    // Stage 3: Authoritative Runtime Transforms & Child Attachments.
    if (player_node_ && transform_registry_.has_node(player_node_) &&
        !transform_registry_.is_attached(player_node_)) {
        if (owns_player_cube_) {
            static_cast<void>(transform_registry_.set_world_matrix(
                player_node_,
                player_cube_matrix(
                    character_.position(), character_.facing_yaw())));
        } else if (player_setup_.use_animated_character) {
            if (animated_player_.movement_enabled()) {
                static_cast<void>(transform_registry_.set_world_matrix(
                    player_node_, animated_player_.model_matrix()));
            }
        } else {
            static_cast<void>(transform_registry_.set_world_matrix(
                player_node_,
                trs_matrix(
                    character_.position(),
                    character_.facing_yaw(),
                    player_initial_scale_)));
        }
    }

    RuntimeTransformSink mutable_sink = transform_sink;
    transform_registry_.sync_outputs(
        &collision_world_,
        mutable_sink.apply != nullptr ? &mutable_sink : nullptr);

    if (player_node_ && !transform_registry_.has_node(player_node_) &&
        mutable_sink.apply != nullptr) {
        const TransformRows rows = owns_player_cube_
            ? mat4_to_rows(player_cube_matrix(
                  character_.position(), character_.facing_yaw()))
            : mat4_to_rows(trs_matrix(
                  character_.position(),
                  character_.facing_yaw(),
                  player_initial_scale_));
        if (!mutable_sink.apply(mutable_sink.context, player_node_, rows) &&
            owns_player_cube_) {
            return false;
        }
    } else if (owns_player_cube_ && mutable_sink.apply != nullptr && player_node_) {
        if (const auto wm = transform_registry_.world_matrix(player_node_)) {
            if (!mutable_sink.apply(
                    mutable_sink.context, player_node_, mat4_to_rows(*wm))) {
                return false;
            }
        }
    }

    if (extensions_.on_post_transforms != nullptr) {
        extensions_.on_post_transforms(extensions_.user_data, *this, ctx);
        // Publish project-driven transform updates in this submission.
        transform_registry_.sync_outputs(
            &collision_world_, mutable_sink.apply != nullptr ? &mutable_sink : nullptr);
    }
    } // if (!cutscene_pauses_sim)

    const glm::vec3 active_player_pos =
        player_setup_.use_animated_character
            ? animated_player_.world_position()
            : character_.position();
    RuntimeTransformSink mutable_sink = transform_sink;

    if (cutscene_player_.active()) {
        cutscene_was_active_ = true;
        const float aspect =
            static_cast<float>(vp_w) / static_cast<float>(vp_h);
        const glm::vec3 fb_pos = camera_.position(
            active_player_pos, collision_world_, physics_world_);
        const FlyCamera fb_fly(fb_pos, camera_.yaw(), camera_.pitch());
        const CinematicCameraPose fb_pose = pose_from_fly_camera(
            fb_fly, camera_vertical_fov, 0.0F, {});

        cutscene_player_.update(dt, scene, fb_pose, aspect, audio_engine);

        for (const SequencerGameplayVarSample& var :
             cutscene_player_.gameplay_vars()) {
            gameplay_world_.set_variable(var.name, var.value);
        }
        flush_cutscene_events(
            cutscene_player_,
            gameplay_world_,
            scene,
            &collision_world_,
            &physics_world_,
            &animator_runtime_,
            audio_engine);

        for (const CutsceneEvaluatedNodePose& pose :
             cutscene_player_.evaluated_nodes()) {
            if (!pose.node_id) {
                continue;
            }
            if (pose.visibility_modified && !pose.visible) {
                if (mutable_sink.apply != nullptr) {
                    const glm::vec3 p = glm::vec3(pose.world_matrix[3]);
                    const TransformRows hidden_rows{
                        glm::vec4{0.0F, 0.0F, 0.0F, p.x},
                        glm::vec4{0.0F, 0.0F, 0.0F, p.y},
                        glm::vec4{0.0F, 0.0F, 0.0F, p.z},
                    };
                    static_cast<void>(mutable_sink.apply(
                        mutable_sink.context, pose.node_id, hidden_rows));
                }
                if (!transform_registry_.has_node(pose.node_id) &&
                    std::ranges::find(
                        cutscene_overridden_nodes_, pose.node_id) ==
                        cutscene_overridden_nodes_.end()) {
                    cutscene_overridden_nodes_.push_back(pose.node_id);
                }
            } else if (pose.transform_modified) {
                if (transform_registry_.has_node(pose.node_id)) {
                    static_cast<void>(transform_registry_.set_world_matrix(
                        pose.node_id, pose.world_matrix));
                } else if (std::ranges::find(
                               cutscene_overridden_nodes_, pose.node_id) ==
                           cutscene_overridden_nodes_.end()) {
                    cutscene_overridden_nodes_.push_back(pose.node_id);
                }
                if (mutable_sink.apply != nullptr) {
                    static_cast<void>(mutable_sink.apply(
                        mutable_sink.context,
                        pose.node_id,
                        mat4_to_rows(pose.world_matrix)));
                }
            }
            if (pose.has_anim_clip || pose.animator_modified) {
                animator_runtime_.set_preview(
                    pose.node_id,
                    pose.active_anim_clip_name,
                    false,
                    pose.anim_eval_time,
                    pose.animator.looping);
            }
        }
    }

    if (cutscene_was_active_ && !cutscene_player_.active()) {
        restore_cutscene_node_overrides(
            cutscene_overridden_nodes_, cached_world_nodes_, mutable_sink);
        cutscene_was_active_ = false;
        if (cutscene_player_.sequence().blend_out_seconds <= 1.0e-4F) {
            lens_cut_pending_ = true;
        }
    }

    // Stage 4: Animation & IK (uses updated live world matrices).
    const auto& live_pool = transform_registry_.live_world_nodes();
    const std::span<const SceneNodeId> live_owners = live_pool.owners();
    const std::span<const glm::mat4> live_mats = live_pool.values();
    const std::size_t live_count =
        std::min(live_owners.size(), live_mats.size());
    for (std::size_t i = 0U; i < live_count; ++i) {
        const SceneNodeId id = live_owners[i];
        if (!id || id.index >= cached_world_node_index_by_id_.size()) {
            continue;
        }
        const std::uint32_t widx =
            cached_world_node_index_by_id_[id.index];
        if (widx < cached_world_nodes_.size() &&
            cached_world_nodes_[widx].id == id) {
            cached_world_nodes_[widx].world_matrix = live_mats[i];
        }
    }

    animator_runtime_.update(
        dt,
        scene,
        &collision_world_,
        &physics_world_,
        skeletal_provider,
        audio_engine,
        cached_world_nodes_,
        false,
        mutable_sink.apply != nullptr ? &mutable_sink : nullptr,
        cached_world_node_index_by_id_);

    for (const SceneNodeId anim_id : scene.animators().owners()) {
        if (const auto anim_comp = scene.animator(anim_id);
            anim_comp && anim_comp->get().root_motion_enabled) {
            const AnimatorNodeRuntime* rt =
                animator_runtime_.node_runtime(anim_id);
            GameplayEntityState* entity =
                gameplay_world_.find_entity(anim_id);
            if (rt != nullptr && entity != nullptr) {
                entity->runtime_position = rt->root_motion_position;
                entity->runtime_rotation_degrees =
                    rt->root_motion_rotation_degrees;
            }
        }
    }

    if (extensions_.on_post_animation != nullptr && !cutscene_pauses_sim) {
        extensions_.on_post_animation(extensions_.user_data, *this, ctx);
    }

    // Stage 5: Camera, Spatial Audio & UI Overlay.
    const glm::vec3 cam_focus =
        player_setup_.use_animated_character
            ? animated_player_.world_position()
            : character_.position();
    const glm::vec3 on_foot_cam_pos = camera_.position(
        cam_focus, collision_world_, physics_world_);
    output_camera = FlyCamera(on_foot_cam_pos, camera_.yaw(), camera_.pitch());

    overlay_canvas_.set_viewport(
        static_cast<float>(vp_w),
        static_cast<float>(vp_h));
    overlay_canvas_.clear();

    if (extensions_.on_camera_audio_overlay != nullptr && !cutscene_pauses_sim) {
        extensions_.on_camera_audio_overlay(extensions_.user_data, *this, ctx);
        if (ctx.has_camera_override) {
            output_camera = FlyCamera(
                ctx.camera_override_position,
                ctx.camera_override_yaw_radians,
                ctx.camera_override_pitch_radians);
        }
    }

    CinematicCameraPose lens_pose = pose_from_fly_camera(
        output_camera, camera_vertical_fov, 0.0F, {});
    bool camera_cut_discontinuity = false;

    if (cutscene_player_.active()) {
        const CutsceneFrameResult& cframe = cutscene_player_.last_frame();
        camera_cut_discontinuity = cframe.camera_cut_discontinuity;
        if (cframe.has_camera) {
            lens_pose = cframe.camera_pose;
            if (camera_shake_.has_active_shake()) {
                camera_shake_.apply_to_pose(lens_pose);
            }
            pose_to_fly_camera(lens_pose, output_camera);
        } else if (camera_shake_.has_active_shake()) {
            camera_shake_.apply_to_pose(lens_pose);
            pose_to_fly_camera(lens_pose, output_camera);
        }
    } else if (camera_shake_.has_active_shake()) {
        camera_shake_.apply_to_pose(lens_pose);
        pose_to_fly_camera(lens_pose, output_camera);
    }

    current_lens_fov_ = lens_pose.vertical_fov_degrees;
    current_lens_exposure_ev_ = lens_pose.exposure_offset_ev;
    current_lens_focus_ = lens_pose.focus;

    if (renderer_bridge != nullptr) {
        if (renderer_bridge->set_vertical_fov_degrees != nullptr) {
            renderer_bridge->set_vertical_fov_degrees(
                renderer_bridge->context, current_lens_fov_);
        }
        if (renderer_bridge->set_camera_exposure_offset_ev != nullptr) {
            renderer_bridge->set_camera_exposure_offset_ev(
                renderer_bridge->context, current_lens_exposure_ev_);
        }
        if (renderer_bridge->set_camera_focus_state != nullptr) {
            renderer_bridge->set_camera_focus_state(
                renderer_bridge->context, current_lens_focus_);
        }
        if ((camera_cut_discontinuity || lens_cut_pending_) &&
            renderer_bridge->notify_camera_cut != nullptr) {
            renderer_bridge->notify_camera_cut(renderer_bridge->context);
        }
        lens_cut_pending_ = false;
    }

    const GameUiUpdateInput ui_final_input{
        .delta_seconds = 0.0F,
        .viewport_extent = glm::uvec2(vp_w, vp_h),
        .mouse_pos_px = input.mouse_pos_px,
        .mouse_left_pressed = input.mouse_left_pressed,
        .mouse_left_down = input.mouse_left_down,
        .display_fps = input.display_fps,
        .camera_pos = output_camera.position(),
        .camera_forward = output_camera.forward(),
        .camera_up = glm::vec3{0.0F, 1.0F, 0.0F},
        .player_pos = active_player_pos,
        .player_health = gameplay_world_.player_health(),
        .player_max_health = gameplay_world_.player_max_health(),
        .scene = &scene,
        .world_nodes = cached_world_nodes_,
        .gameplay_world = &gameplay_world_,
        .input_actions = input_actions,
        .audio_engine = audio_engine,
        .localization = &localization_,
    };
    if (!cutscene_player_.hides_hud()) {
        game_ui_.refresh_markers(ui_final_input);
        game_ui_.render(overlay_canvas_, ui_final_input);
    }
    if (cutscene_player_.active()) {
        render_cutscene_overlay(
            cutscene_player_.last_frame(), localization_, overlay_canvas_);
    }

    if (input_actions != nullptr) {
        if (player_setup_.use_animated_character) {
            if (animated_player_.just_jumped()) {
                input_actions->trigger_rumble(0.18F, 0.35F, 0.08F);
            } else if (animated_player_.just_landed()) {
                input_actions->trigger_rumble(0.40F, 0.25F, 0.12F);
            }
        } else {
            if (character_.just_jumped()) {
                input_actions->trigger_rumble(0.18F, 0.35F, 0.08F);
            } else if (character_.landing_impact_speed() >= 3.5F) {
                const float intensity = std::clamp(
                    (character_.landing_impact_speed() - 3.5F) / 10.0F,
                    0.15F,
                    0.85F);
                input_actions->trigger_rumble(
                    intensity, intensity * 0.6F, 0.12F);
            }
        }
        if (game_ui_.wants_mouse_cursor()) {
            if (input_actions->context() != InputContext::ui) {
                input_actions->set_context(InputContext::ui);
            }
        } else if (cutscene_player_.captures_input()) {
            if (input_actions->context() != InputContext::cutscene) {
                input_actions->set_context(InputContext::cutscene);
            }
        } else if (input_actions->context() == InputContext::ui ||
                   input_actions->context() == InputContext::cutscene) {
            input_actions->set_context(player_setup_.initial_input_context);
        }
    }

    if (audio_engine != nullptr && audio_engine->initialized()) {
        sync_scene_audio(scene, output_camera, dt, false, *audio_engine);
        audio_engine->update(dt);
    }
    return true;
}

void GameplaySession::sync_scene_audio(
    const SceneDocument& scene,
    const FlyCamera& output_camera,
    const float delta_seconds,
    const bool initial_frame,
    AudioEngine& audio_engine) noexcept {
    const auto find_world_node =
        [this](const SceneNodeId id) noexcept -> const SceneWorldNode* {
        if (!cached_world_node_index_by_id_.empty()) {
            if (id && id.index < cached_world_node_index_by_id_.size()) {
                const std::uint32_t idx =
                    cached_world_node_index_by_id_[id.index];
                if (idx < cached_world_nodes_.size() &&
                    cached_world_nodes_[idx].id == id) {
                    return &cached_world_nodes_[idx];
                }
            }
            return nullptr;
        }
        for (const auto& wn : cached_world_nodes_) {
            if (wn.id == id) {
                return &wn;
            }
        }
        return nullptr;
    };

    const auto resolve_world_pose =
        [this, &find_world_node](
            const SceneNodeId id,
            glm::vec3& out_pos,
            glm::vec3& out_fwd,
            glm::vec3& out_up,
            bool& out_visible) noexcept -> bool {
        const SceneWorldNode* const wn = find_world_node(id);
        if (const auto live_wm = transform_registry_.world_matrix(id)) {
            out_visible = wn != nullptr ? wn->world_visible : true;
            extract_matrix_basis(*live_wm, out_pos, out_fwd, out_up);
            return true;
        }
        if (wn == nullptr) {
            out_visible = false;
            return false;
        }
        out_visible = wn->world_visible;
        extract_matrix_basis(wn->world_matrix, out_pos, out_fwd, out_up);

        // If this node is driven by PhysicsWorld, prefer its live dynamic pose.
        const std::size_t body_count = physics_world_.body_count();
        for (std::size_t b = 0U; b < body_count; ++b) {
            if (physics_world_.body_node_id(b) == id) {
                const TransformRows rows = physics_world_.body_transform_rows(b);
                out_pos = {rows.x.w, rows.y.w, rows.z.w};
                break;
            }
        }
        return true;
    };

    // 1. Listener pose + velocity (explicit AudioListenerComponent or camera).
    AudioListenerState listener{};
    listener.position = output_camera.position();
    listener.forward = output_camera.forward();
    listener.up = glm::vec3{0.0F, 1.0F, 0.0F};
    listener.volume_scale = 1.0F;
    listener.doppler_scale = 1.0F;

    const auto listener_owners = scene.audio_listeners().owners();
    const auto listener_values = scene.audio_listeners().values();
    for (std::size_t i = 0U; i < listener_owners.size(); ++i) {
        if (!listener_values[i].enabled) {
            continue;
        }
        glm::vec3 pos{};
        glm::vec3 fwd{};
        glm::vec3 up{};
        bool visible = false;
        if (resolve_world_pose(
                listener_owners[i], pos, fwd, up, visible) &&
            visible) {
            listener.position = pos;
            listener.forward = fwd;
            listener.up = up;
            listener.volume_scale = listener_values[i].volume_scale;
            listener.doppler_scale = listener_values[i].doppler_scale;
            break;
        }
    }
    if (!initial_frame && has_prev_listener_position_ &&
        delta_seconds > 1.0e-4F) {
        listener.velocity =
            (listener.position - prev_listener_position_) *
            (1.0F / delta_seconds);
    }
    prev_listener_position_ = listener.position;
    has_prev_listener_position_ = true;
    audio_engine.set_listener(listener);

    // 2. Active reverb zone blend.
    reverb_scratch_.clear();
    const auto zone_owners = scene.reverb_zones().owners();
    const auto zone_values = scene.reverb_zones().values();
    for (std::size_t i = 0U; i < zone_owners.size(); ++i) {
        if (!zone_values[i].enabled) {
            continue;
        }
        glm::vec3 pos{};
        glm::vec3 fwd{};
        glm::vec3 up{};
        bool visible = false;
        if (resolve_world_pose(zone_owners[i], pos, fwd, up, visible) &&
            visible) {
            reverb_scratch_.emplace_back(pos, zone_values[i]);
        }
    }
    audio_engine.set_reverb_state(
        evaluate_reverb_zones_at_listener(listener.position, reverb_scratch_));

    // 3. Scene spatial/ambient AudioSourceComponents.
    const auto source_owners = scene.audio_sources().owners();
    const auto source_values = scene.audio_sources().values();

    for (std::size_t idx = 0U; idx < runtime_audio_nodes_.size();) {
        RuntimeAudioNode& entry = runtime_audio_nodes_[idx];
        const auto comp = scene.audio_source(entry.id);
        if (!comp || !comp->get().enabled || comp->get().path_view().empty()) {
            if (entry.voice) {
                audio_engine.stop_voice(entry.voice, 0.03F);
            }
            entry = runtime_audio_nodes_.back();
            runtime_audio_nodes_.pop_back();
            continue;
        }
        ++idx;
    }

    const float occ_blend = delta_seconds > 0.0F
        ? std::clamp(1.0F - std::exp(-delta_seconds * 10.0F), 0.05F, 1.0F)
        : 1.0F;

    for (std::size_t i = 0U; i < source_owners.size(); ++i) {
        const SceneNodeId id = source_owners[i];
        const AudioSourceComponent& src = source_values[i];
        if (!src.enabled || src.path_view().empty()) {
            continue;
        }

        glm::vec3 pos{};
        glm::vec3 fwd{};
        glm::vec3 up{};
        bool visible = false;
        if (!resolve_world_pose(id, pos, fwd, up, visible) || !visible) {
            continue;
        }

        RuntimeAudioNode* tracked = nullptr;
        for (auto& existing : runtime_audio_nodes_) {
            if (existing.id == id) {
                tracked = &existing;
                break;
            }
        }
        if (tracked == nullptr) {
            runtime_audio_nodes_.push_back(RuntimeAudioNode{.id = id});
            tracked = &runtime_audio_nodes_.back();
        }

        glm::vec3 src_velocity{0.0F};
        if (!initial_frame && tracked->has_prev_position &&
            delta_seconds > 1.0e-4F) {
            src_velocity =
                (pos - tracked->prev_position) * (1.0F / delta_seconds);
        }
        tracked->prev_position = pos;
        tracked->has_prev_position = true;

        float target_occlusion = 0.0F;
        if (src.spatial && src.occlusion) {
            const glm::vec3 to_src = pos - listener.position;
            const float dist_sq = glm::dot(to_src, to_src);
            if (dist_sq > 0.09F &&
                dist_sq <= src.max_distance * src.max_distance) {
                const float dist = std::sqrt(dist_sq);
                const glm::vec3 ray_dir = to_src * (1.0F / dist);
                const float probe_dist = std::max(dist - 0.15F, 0.05F);
                bool hit_blocker = false;
                if (!collision_world_.empty() &&
                    collision_world_.raycast(
                        listener.position,
                        ray_dir,
                        probe_dist,
                        0xFFFFFFFFU,
                        false).has_value()) {
                    hit_blocker = true;
                }
                if (!hit_blocker && !physics_world_.empty() &&
                    physics_world_.raycast(
                        listener.position,
                        ray_dir,
                        probe_dist,
                        0xFFFFFFFFU).has_value()) {
                    hit_blocker = true;
                }
                target_occlusion = hit_blocker ? 1.0F : 0.0F;
            }
        }
        tracked->smoothed_occlusion +=
            occ_blend * (target_occlusion - tracked->smoothed_occlusion);

        AudioSpatialParams spatial{};
        spatial.position = pos;
        spatial.forward = fwd;
        spatial.velocity = src_velocity;
        spatial.min_distance = src.min_distance;
        spatial.max_distance = src.max_distance;
        spatial.rolloff = src.rolloff;
        spatial.doppler_factor = src.doppler_factor;
        spatial.inner_cone_degrees = src.inner_cone_degrees;
        spatial.outer_cone_degrees = src.outer_cone_degrees;
        spatial.outer_cone_gain = src.outer_cone_gain;
        spatial.occlusion = tracked->smoothed_occlusion;
        spatial.attenuation = src.attenuation;

        if (!tracked->started_once && src.play_on_start) {
            tracked->started_once = true;
            AudioPlayParams params{};
            params.bus = src.bus;
            params.volume = src.volume;
            params.pitch = src.pitch;
            params.loop = src.loop;
            params.spatial = src.spatial;
            params.streaming = src.streaming;
            params.spatial_params = spatial;
            std::string play_error;
            tracked->voice =
                audio_engine.play_asset(src.path_view(), params, play_error);
        } else if (tracked->voice && audio_engine.is_voice_active(tracked->voice)) {
            audio_engine.update_voice(
                tracked->voice, src.volume, src.pitch, spatial);
        }
    }
}

bool GameplaySession::save_game_state(
    const std::filesystem::path& path,
    std::string& error) const {
    if (!active_) {
        error = "Gameplay session is not active.";
        return false;
    }
    const glm::vec3 player_pos =
        player_setup_.use_animated_character
            ? animated_player_.world_position()
            : character_.position();
    const float player_yaw =
        player_setup_.use_animated_character
            ? animated_player_.world_yaw_radians()
            : character_.facing_yaw();
    GameStateSnapshot snap{};
    gameplay_world_.capture_snapshot(
        player_pos,
        player_yaw,
        camera_.yaw(),
        camera_.pitch(),
        &physics_world_,
        &animator_runtime_,
        snap);
    npc_ai_.capture_save_entries(snap.npc_agents);
    if (extensions_.on_save_project_state != nullptr) {
        extensions_.on_save_project_state(
            extensions_.user_data, *this, snap.custom_project_json);
    }
    return save_game_state_file(path, snap, error);
}

bool GameplaySession::load_game_state(
    const std::filesystem::path& path,
    const SceneDocument& scene,
    const GameplayRendererBridge& renderer_bridge,
    FlyCamera& output_camera,
    std::string& error) {
    return load_game_state_headless(
        path, scene, output_camera, error, renderer_bridge.transform_sink);
}

bool GameplaySession::load_game_state_headless(
    const std::filesystem::path& path,
    const SceneDocument& scene,
    FlyCamera& output_camera,
    std::string& error,
    const RuntimeTransformSink& transform_sink) {
    return load_checked_game_state(path, scene, output_camera, error, nullptr, transform_sink);
}

bool GameplaySession::load_checked_game_state(
    const std::filesystem::path& path,
    const SceneDocument& scene,
    FlyCamera& output_camera,
    std::string& error,
    const ProjectSaveValidator validate,
    const RuntimeTransformSink& transform_sink) {
    if (!active_) {
        error = "Gameplay session is not active.";
        return false;
    }
    GameStateSnapshot snap{};
    if (!load_game_state_file(path, snap, error)) {
        return false;
    }
    if (validate != nullptr && !validate(snap.custom_project_json, error)) {
        if (error.empty()) error = "The game module rejected this save.";
        return false;
    }
    character_.reset(snap.player_position, snap.player_facing_yaw);
    animated_player_.teleport(snap.player_position, snap.player_facing_yaw);
    camera_.set_angles(snap.camera_yaw, snap.camera_pitch);
    gameplay_world_.restore_snapshot(
        snap, scene, &physics_world_, &animator_runtime_, transform_sink);

    navigation_.sync_dynamic_obstacles(scene, &physics_world_);
    NpcTransformDispatchContext npc_restore_ctx{
        .registry = &transform_registry_,
        .caller_sink = transform_sink,
    };
    const RuntimeTransformSink npc_restore_sink{
        .context = &npc_restore_ctx,
        .apply = &dispatch_npc_transform,
    };
    npc_ai_.restore_save_entries(
        scene, snap.npc_agents, npc_restore_sink, &collision_world_);
    RuntimeTransformSink mutable_load_sink = transform_sink;
    transform_registry_.sync_outputs(
        &collision_world_,
        mutable_load_sink.apply != nullptr ? &mutable_load_sink : nullptr);

    if (extensions_.on_load_project_state != nullptr) {
        extensions_.on_load_project_state(
            extensions_.user_data, *this, snap.custom_project_json);
    }

    if (player_node_) {
        const glm::mat4 player_mat = owns_player_cube_
            ? player_cube_matrix(
                  character_.position(), character_.facing_yaw())
            : (player_setup_.use_animated_character
                   ? animated_player_.model_matrix()
                   : trs_matrix(
                         character_.position(),
                         character_.facing_yaw(),
                         player_initial_scale_));
        if (transform_registry_.has_node(player_node_)) {
            if (!transform_registry_.is_attached(player_node_)) {
                static_cast<void>(transform_registry_.set_world_matrix(
                    player_node_, player_mat));
            }
            RuntimeTransformSink mutable_sink = transform_sink;
            transform_registry_.sync_outputs(
                &collision_world_,
                mutable_sink.apply != nullptr ? &mutable_sink : nullptr);
        } else if (transform_sink.apply != nullptr) {
            static_cast<void>(transform_sink.apply(
                transform_sink.context,
                player_node_,
                mat4_to_rows(player_mat)));
        }
    }

    output_camera = FlyCamera(
        camera_.position(
            character_.position(),
            collision_world_,
            physics_world_),
        camera_.yaw(),
        camera_.pitch());
    return true;
}

void GameplaySession::stop(
    AudioEngine* const audio_engine,
    const GameplayRendererBridge* const renderer_bridge) noexcept {
    if (active_ && extensions_.on_stop != nullptr) {
        extensions_.on_stop(extensions_.user_data, *this);
    }
    if (audio_engine != nullptr && audio_engine->initialized()) {
        if (ui_audio_paused_) {
            audio_engine->set_gameplay_paused(false);
        }
        audio_engine->stop_gameplay_audio(0.03F);
    }
    ui_audio_paused_ = false;
    camera_shake_.reset();
    stop_cutscene(renderer_bridge, audio_engine);
    pending_cutscene_scratch_.clear();
    game_ui_.reset_session_state();
    const SkeletalAssetProvider skeletal_provider =
        renderer_bridge != nullptr
            ? renderer_bridge->skeletal_provider
            : SkeletalAssetProvider{};
    animator_runtime_.clear(
        skeletal_provider.remove_pose != nullptr ? &skeletal_provider : nullptr);
    if (renderer_bridge != nullptr) {
        if (renderer_bridge->clear_skinned_poses != nullptr) {
            renderer_bridge->clear_skinned_poses(renderer_bridge->context);
        }
        if (renderer_bridge->set_runtime_lights)
            renderer_bridge->set_runtime_lights(renderer_bridge->context, {}, 0.F);
        if (renderer_bridge->set_surface_data)
            renderer_bridge->set_surface_data(renderer_bridge->context, {});
        if (renderer_bridge->clear_particle_bursts != nullptr) {
            renderer_bridge->clear_particle_bursts(renderer_bridge->context);
        }
        if (renderer_bridge->submit_overlay_vertices != nullptr) {
            renderer_bridge->submit_overlay_vertices(renderer_bridge->context, {});
        }
    }
    gameplay_world_.clear();
    npc_ai_.clear();
    navigation_.clear();
    startup_navmesh_.reset();
    player_noise_cooldown_ = 0.0F;
    transform_registry_.clear();
    overlay_canvas_.clear();
    runtime_audio_nodes_.clear();
    cached_world_nodes_.clear();
    cached_world_node_index_by_id_.clear();
    has_prev_listener_position_ = false;
    collision_world_.clear();
    physics_world_.clear();
    trigger_tracker_.reset();
    player_node_ = {};
    owns_player_cube_ = false;
    player_initial_scale_ = glm::vec3(1.0F);
    cached_scene_instance_id_ = 0U;
    cached_content_revision_ = 0U;
    cached_structure_revision_ = 0U;
    default_camera_look_enabled_ = true;
    active_ = false;
}

void GameplaySession::query_project_debug_state(
    std::string& out_json_object) const {
    out_json_object.clear();
    if (active_ && extensions_.on_query_debug_state != nullptr) {
        extensions_.on_query_debug_state(
            extensions_.user_data, *this, out_json_object);
    }
}

} // namespace nane
