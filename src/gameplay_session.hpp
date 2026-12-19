#pragma once

#include "animated_character.hpp"
#include "anti_aliasing.hpp"
#include "audio_engine.hpp"
#include "camera_projection.hpp"
#include "cinematic_camera.hpp"
#include "collision.hpp"
#include "cutscene_sequencer.hpp"
#include "game_overlay.hpp"
#include "game_ui_runtime.hpp"
#include "gameplay.hpp"
#include "gameplay_framework.hpp"
#include "input_actions.hpp"
#include "localization.hpp"
#include "navigation.hpp"
#include "npc_ai.hpp"
#include "physics_world.hpp"
#include "runtime_transform_registry.hpp"
#include "project_surface.hpp"
#include "scene_document.hpp"
#include "punctual_light.hpp"

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nane {

class FlyCamera;
class GameplaySession;

// Window dimensions are in SDL window coordinates. A zero size leaves the
// windowed size alone when switching back from desktop fullscreen.
struct GameVideoSettings {
    glm::ivec2 window_size{};
    bool fullscreen = false;
    bool vsync = false;
    AntiAliasingMethod anti_aliasing = AntiAliasingMethod::off;
    SmaaMode smaa_mode = SmaaMode::x1;
    std::uint32_t shadow_resolution = 2048;
    bool bloom = false;
};

struct GameVideoControls {
    void* context = nullptr;
    GameVideoSettings (*query)(void*) noexcept = nullptr;
    bool (*apply)(void*, const GameVideoSettings&) = nullptr;
};

struct GameplayRendererBridge {
    void* context = nullptr;
    ModelBoundsProvider bounds_provider{};
    ModelCollisionProvider collision_provider{};
    RuntimeTransformSink transform_sink{};
    SkeletalAssetProvider skeletal_provider{};
    glm::uvec2 (*query_output_extent)(const void* context) noexcept = nullptr;
    void (*submit_overlay_vertices)(
        void* context,
        std::span<const GameUiVertex> vertices) = nullptr;
    void (*clear_skinned_poses)(void* context) noexcept = nullptr;
    void (*set_vertical_fov_degrees)(
        void* context,
        float degrees) noexcept = nullptr;
    void (*set_camera_exposure_offset_ev)(
        void* context,
        float offset_ev) noexcept = nullptr;
    void (*set_camera_focus_state)(
        void* context,
        const CameraFocusState& state) noexcept = nullptr;
    void (*notify_camera_cut)(void* context) noexcept = nullptr;
    bool (*emit_particle_burst)(void* context, const ParticleLayer&, const glm::mat4& world) noexcept = nullptr;
    void (*clear_particle_bursts)(void* context) noexcept = nullptr;
    // Samples the displaced snow top in world coordinates. Contact is the sole centre; forward is world XZ.
    std::optional<float> (*snow_height)(const void*, glm::vec2) noexcept = nullptr;
    bool (*press_snow)(void*, glm::vec3, glm::vec2, float) noexcept = nullptr;
    GameVideoControls video{};
    double (*lighting_hour)(const void*) noexcept = nullptr;
    bool (*set_runtime_lights)(void*, std::span<const RuntimePointLight>, float) noexcept = nullptr;
    Precipitation (*precipitation)(const void*) noexcept = nullptr;
    bool (*set_surface_data)(void*, SurfaceData) noexcept = nullptr;
    bool (*set_snow_tile)(void*, SnowTile) noexcept = nullptr;
};

struct GameplayFrameInput {
    CharacterInput character{};
    float mouse_delta_x = 0.0F;
    float mouse_delta_y = 0.0F;
    glm::vec2 mouse_pos_px{-1.0F, -1.0F};
    bool mouse_left_down = false;
    bool mouse_left_pressed = false;
    float display_fps = 0.0F;
};

struct GameplayPlayerSetup {
    SceneNodeId custom_player_node{};
    bool disable_default_player_cube = false;
    bool use_animated_character = false;
    AnimatedCharacterConfig animated_character_config{};
    std::optional<glm::vec3> spawn_position{};
    std::optional<float> spawn_yaw_radians{};
    InputContext initial_input_context = InputContext::gameplay;
};

struct GameplayUpdateContext {
    GameplayFrameInput input{};
    const SceneDocument& scene;
    SkeletalAssetProvider skeletal_provider{};
    const GameplayRendererBridge* renderer_bridge = nullptr;
    AudioEngine* audio_engine = nullptr;
    InputActionSystem* input_actions = nullptr;
    float delta_seconds = 0.0F;
    glm::vec3 camera_override_position{0.0F};
    float camera_override_yaw_radians = -1.57079632679F;
    float camera_override_pitch_radians = -0.20943951023F;
    bool has_camera_override = false;
    bool suppress_default_camera_look = false;

    [[nodiscard]] double lighting_hour() const noexcept;
    [[nodiscard]] Precipitation precipitation() const noexcept;
    [[nodiscard]] bool set_surface_data(SurfaceData map) const noexcept;
    [[nodiscard]] bool set_snow_tile(SnowTile tile) const noexcept;
    // Replaces the game's emitters and the scale of opt-in emissive materials.
    [[nodiscard]] bool set_runtime_lights(std::span<const RuntimePointLight> lights, float scale) const noexcept;
    [[nodiscard]] const GameVideoControls* video_controls() const noexcept;

    [[nodiscard]] bool emit_particle_burst(const ParticleLayer& layer, const glm::mat4& world) const noexcept {
        return renderer_bridge && renderer_bridge->emit_particle_burst &&
            renderer_bridge->emit_particle_burst(renderer_bridge->context, layer, world);
    }

    void set_camera_pose(
        const glm::vec3& position,
        const glm::vec3& forward) noexcept;
    void set_camera_angles(
        const glm::vec3& position,
        float yaw_radians,
        float pitch_radians) noexcept;
};

struct GameplayExtensionCallbacks {
    void* user_data = nullptr;
    bool (*on_start)(
        void* user_data,
        GameplaySession& session,
        SceneDocument& scene,
        std::string& out_error) = nullptr;
    void (*on_stop)(
        void* user_data,
        GameplaySession& session) noexcept = nullptr;
    void (*on_input_ai)(
        void* user_data,
        GameplaySession& session,
        GameplayUpdateContext& ctx) noexcept = nullptr;
    void (*on_movement_physics)(
        void* user_data,
        GameplaySession& session,
        GameplayUpdateContext& ctx) noexcept = nullptr;
    void (*on_post_transforms)(
        void* user_data,
        GameplaySession& session,
        GameplayUpdateContext& ctx) noexcept = nullptr;
    void (*on_post_animation)(
        void* user_data,
        GameplaySession& session,
        GameplayUpdateContext& ctx) noexcept = nullptr;
    void (*on_camera_audio_overlay)(
        void* user_data,
        GameplaySession& session,
        GameplayUpdateContext& ctx) noexcept = nullptr;
    void (*on_save_project_state)(
        void* user_data,
        const GameplaySession& session,
        std::string& out_json) = nullptr;
    void (*on_load_project_state)(
        void* user_data,
        GameplaySession& session,
        std::string_view json) = nullptr;
    void (*on_query_debug_state)(
        void* user_data,
        const GameplaySession& session,
        std::string& out_json_object) = nullptr;
};

class GameplaySession final {
public:
    void set_player_setup(const GameplayPlayerSetup& setup);
    [[nodiscard]] const GameplayPlayerSetup& player_setup() const noexcept {
        return player_setup_;
    }

    void set_extension_callbacks(
        const GameplayExtensionCallbacks& callbacks) noexcept;
    [[nodiscard]] const GameplayExtensionCallbacks& extension_callbacks()
        const noexcept {
        return extensions_;
    }

    [[nodiscard]] bool start(
        SceneDocument& scene,
        const SceneRenderView& initial_view,
        const FlyCamera& startup_camera,
        FlyCamera& output_camera,
        std::string& error,
        const GameplayRendererBridge* renderer_bridge = nullptr,
        AudioEngine* audio_engine = nullptr,
        InputActionSystem* input_actions = nullptr);

    [[nodiscard]] bool update(
        const GameplayFrameInput& input,
        float delta_seconds,
        const SceneDocument& scene,
        const GameplayRendererBridge& renderer_bridge,
        FlyCamera& output_camera,
        AudioEngine* audio_engine = nullptr,
        InputActionSystem* input_actions = nullptr) noexcept;

    [[nodiscard]] bool update_headless(
        const GameplayFrameInput& input,
        float delta_seconds,
        const SceneDocument& scene,
        FlyCamera& output_camera,
        const RuntimeTransformSink& transform_sink = {},
        const SkeletalAssetProvider& skeletal_provider = {},
        glm::uvec2 viewport_extent = {1280U, 720U},
        AudioEngine* audio_engine = nullptr,
        InputActionSystem* input_actions = nullptr) noexcept;

    void stop(
        AudioEngine* audio_engine = nullptr,
        const GameplayRendererBridge* renderer_bridge = nullptr) noexcept;

    void query_project_debug_state(std::string& out_json_object) const;

    [[nodiscard]] bool save_game_state(
        const std::filesystem::path& path,
        std::string& error) const;
    [[nodiscard]] bool load_game_state(
        const std::filesystem::path& path,
        const SceneDocument& scene,
        const GameplayRendererBridge& renderer_bridge,
        FlyCamera& output_camera,
        std::string& error);
    [[nodiscard]] bool load_game_state_headless(
        const std::filesystem::path& path,
        const SceneDocument& scene,
        FlyCamera& output_camera,
        std::string& error,
        const RuntimeTransformSink& transform_sink = {});
    using ProjectSaveValidator = bool (*)(std::string_view, std::string&);
    [[nodiscard]] bool load_checked_game_state(
        const std::filesystem::path& path,
        const SceneDocument& scene,
        FlyCamera& output_camera,
        std::string& error,
        ProjectSaveValidator validate,
        const RuntimeTransformSink& transform_sink = {});

    [[nodiscard]] GameplayWorld& gameplay_world() noexcept {
        return gameplay_world_;
    }
    [[nodiscard]] const GameplayWorld& gameplay_world() const noexcept {
        return gameplay_world_;
    }
    [[nodiscard]] NavigationRuntime& navigation_mut() noexcept {
        return navigation_;
    }
    [[nodiscard]] const NavigationRuntime& navigation() const noexcept {
        return navigation_;
    }
    [[nodiscard]] NpcAiRuntimeSystem& npc_ai_mut() noexcept {
        return npc_ai_;
    }
    [[nodiscard]] const NpcAiRuntimeSystem& npc_ai() const noexcept {
        return npc_ai_;
    }
    void set_startup_navmesh(NavMeshData navmesh);
    void set_startup_navmesh_path(std::string_view relative_path);
    void emit_ai_noise(
        glm::vec3 position,
        float loudness = 1.0F,
        float max_radius = 18.0F,
        SceneNodeId instigator_node = {},
        SceneUuid instigator_uuid = {}) noexcept;
    [[nodiscard]] AnimatorRuntimeSystem& animator_runtime() noexcept {
        return animator_runtime_;
    }
    [[nodiscard]] const AnimatorRuntimeSystem& animator_runtime()
        const noexcept {
        return animator_runtime_;
    }
    [[nodiscard]] RuntimeTransformRegistry& transform_registry() noexcept {
        return transform_registry_;
    }
    [[nodiscard]] const RuntimeTransformRegistry& transform_registry()
        const noexcept {
        return transform_registry_;
    }
    [[nodiscard]] GameOverlayCanvas& overlay_canvas() noexcept {
        return overlay_canvas_;
    }
    [[nodiscard]] const GameOverlayCanvas& overlay_canvas() const noexcept {
        return overlay_canvas_;
    }
    [[nodiscard]] AnimatedCharacterController& animated_player() noexcept {
        return animated_player_;
    }
    [[nodiscard]] const AnimatedCharacterController& animated_player()
        const noexcept {
        return animated_player_;
    }
    void set_default_camera_look_enabled(const bool enabled) noexcept {
        default_camera_look_enabled_ = enabled;
    }
    [[nodiscard]] bool default_camera_look_enabled() const noexcept {
        return default_camera_look_enabled_;
    }

    void set_content_asset_root(std::filesystem::path asset_root) {
        content_asset_root_ = std::move(asset_root);
    }
    [[nodiscard]] const std::filesystem::path& content_asset_root() const noexcept {
        return content_asset_root_;
    }

    void configure_game_ui(const GameUiConfig& config) {
        game_ui_.configure(config);
        game_ui_configured_ = true;
    }
    [[nodiscard]] GameUiRuntime& game_ui() noexcept {
        return game_ui_;
    }
    [[nodiscard]] const GameUiRuntime& game_ui() const noexcept {
        return game_ui_;
    }
    [[nodiscard]] LocalizationSystem& localization() noexcept {
        return localization_;
    }
    [[nodiscard]] const LocalizationSystem& localization() const noexcept {
        return localization_;
    }
    [[nodiscard]] ThirdPersonCamera& third_person_camera() noexcept {
        return camera_;
    }
    [[nodiscard]] const ThirdPersonCamera& third_person_camera()
        const noexcept {
        return camera_;
    }
    [[nodiscard]] CollisionWorld& collision_world_mut() noexcept {
        return collision_world_;
    }
    [[nodiscard]] const CollisionWorld& collision_world() const noexcept {
        return collision_world_;
    }
    [[nodiscard]] PhysicsWorld& physics_world_mut() noexcept {
        return physics_world_;
    }
    [[nodiscard]] const PhysicsWorld& physics_world() const noexcept {
        return physics_world_;
    }

    [[nodiscard]] CameraShakeSystem& camera_shake() noexcept {
        return camera_shake_;
    }
    [[nodiscard]] const CameraShakeSystem& camera_shake() const noexcept {
        return camera_shake_;
    }
    [[nodiscard]] CutsceneRuntimePlayer& cutscene_player() noexcept {
        return cutscene_player_;
    }
    [[nodiscard]] const CutsceneRuntimePlayer& cutscene_player()
        const noexcept {
        return cutscene_player_;
    }
    void set_startup_cutscene(std::string_view cutscene_id_or_path);
    [[nodiscard]] std::string_view startup_cutscene() const noexcept {
        return startup_cutscene_id_;
    }
    [[nodiscard]] bool play_cutscene(
        std::string_view cutscene_id_or_path,
        const SceneDocument& scene,
        const FlyCamera& current_camera,
        AudioEngine* audio_engine = nullptr,
        std::string* out_error = nullptr);
    void stop_cutscene(
        const GameplayRendererBridge* renderer_bridge = nullptr,
        AudioEngine* audio_engine = nullptr) noexcept;

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] SceneNodeId player_node() const noexcept {
        return player_node_;
    }
    // Call during input to put an unattached player at a new world-space spawn.
    [[nodiscard]] bool relocate_player(glm::vec3 feet, float facing_yaw) noexcept;
    [[nodiscard]] const CharacterController& character() const noexcept {
        return character_;
    }
    [[nodiscard]] std::span<const TriggerOverlap> active_triggers()
        const noexcept {
        return trigger_tracker_.active_overlaps();
    }
    [[nodiscard]] std::span<const TriggerEvent> trigger_events()
        const noexcept {
        return trigger_tracker_.events();
    }

private:
    struct RuntimeAudioNode {
        SceneNodeId id{};
        AudioVoiceHandle voice{};
        glm::vec3 prev_position{0.0F};
        float smoothed_occlusion = 0.0F;
        bool has_prev_position = false;
        bool started_once = false;
    };

    [[nodiscard]] bool update_internal(
        const GameplayFrameInput& input,
        float delta_seconds,
        const SceneDocument& scene,
        const GameplayRendererBridge* renderer_bridge,
        FlyCamera& output_camera,
        const RuntimeTransformSink& transform_sink,
        const SkeletalAssetProvider& skeletal_provider,
        glm::uvec2 viewport_extent,
        AudioEngine* audio_engine,
        InputActionSystem* input_actions) noexcept;

    void rebuild_world_node_index() noexcept;

    void sync_scene_audio(
        const SceneDocument& scene,
        const FlyCamera& output_camera,
        float delta_seconds,
        bool initial_frame,
        AudioEngine& audio_engine) noexcept;

    GameplayPlayerSetup player_setup_{};
    GameplayExtensionCallbacks extensions_{};

    CharacterController character_{};
    AnimatedCharacterController animated_player_{};
    ThirdPersonCamera camera_{};
    CollisionWorld collision_world_{};
    PhysicsWorld physics_world_{};
    TriggerOverlapTracker trigger_tracker_{};
    GameplayWorld gameplay_world_{};
    AnimatorRuntimeSystem animator_runtime_{};
    NavigationRuntime navigation_{};
    NpcAiRuntimeSystem npc_ai_{};
    std::optional<NavMeshData> startup_navmesh_{};
    std::string startup_navmesh_path_{};
    float player_noise_cooldown_ = 0.0F;
    RuntimeTransformRegistry transform_registry_{};
    GameOverlayCanvas overlay_canvas_{};
    LocalizationSystem localization_{};
    GameUiRuntime game_ui_{};
    std::filesystem::path content_asset_root_{};
    bool game_ui_configured_ = false;
    bool ui_audio_paused_ = false;
    AnimatorComponent player_anim_scratch_{};
    CameraShakeSystem camera_shake_{};
    CutsceneRuntimePlayer cutscene_player_{};
    std::string startup_cutscene_id_{};
    std::string pending_cutscene_scratch_{};
    std::vector<SceneNodeId> cutscene_overridden_nodes_{};
    float current_lens_fov_ = camera_vertical_fov;
    float current_lens_exposure_ev_ = 0.0F;
    CameraFocusState current_lens_focus_{};
    bool cutscene_was_active_ = false;
    bool lens_cut_pending_ = false;

    std::vector<SceneWorldNode> cached_world_nodes_{};
    std::vector<std::uint32_t> cached_world_node_index_by_id_{};
    std::vector<std::uint32_t> world_ancestor_scratch_{};
    std::vector<RuntimeAudioNode> runtime_audio_nodes_{};
    std::vector<std::pair<glm::vec3, AudioReverbZoneComponent>> reverb_scratch_{};
    glm::vec3 prev_listener_position_{0.0F};
    glm::vec3 player_initial_scale_{1.0F};
    bool has_prev_listener_position_ = false;
    SceneNodeId player_node_{};
    bool owns_player_cube_ = false;
    std::uint64_t cached_scene_instance_id_ = 0U;
    std::uint64_t cached_content_revision_ = 0U;
    std::uint64_t cached_structure_revision_ = 0U;
    bool default_camera_look_enabled_ = true;
    bool active_ = false;
};

} // namespace nane
