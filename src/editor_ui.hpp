#pragma once

#include "asset_browser.hpp"
#include "audio_engine.hpp"
#include "cooked_model_asset.hpp"
#include <nane/ui_kit.hpp>
#include "editor_workspace.hpp"
#include "fly_camera.hpp"
#include "gameplay_session.hpp"
#include "input_actions.hpp"
#include "performance_metrics.hpp"
#ifdef _WIN32
#include "plugin_panel.hpp"
#ifdef NANE_TEAM_UI
#include "host.hpp"
#endif
#endif
#include "prefab_io.hpp"
#include "scene_document.hpp"
#include "scene_history.hpp"
#include "world_surface.hpp"
#ifdef NANE_EDITOR_WHITEBOX
#include "white_box.hpp"
#endif
#include "render_gui.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nane {

class Renderer;
struct ViewportPick;
struct VisibilitySettings;
class EditorAgents;
class AssetImportWorker;
struct AssetImportUiState;
struct ExternalAssetDropState;
struct MaterialEditorUiState;
struct AudioInputUiState;
struct SequencerEditorUiState;
struct NavigationEditorUiState;

struct NavigationStatusSnapshot {
    bool has_navmesh = false;
    std::string relative_path{};
    std::size_t polygon_count = 0U;
    std::size_t portal_count = 0U;
    std::size_t off_mesh_link_count = 0U;
    std::size_t scene_obstacle_count = 0U;
    std::size_t scene_off_mesh_count = 0U;
    std::size_t scene_npc_count = 0U;
    std::size_t runtime_agent_count = 0U;
    std::size_t active_noise_count = 0U;
    bool has_test_path = false;
    std::uint32_t test_path_waypoints = 0U;
    float test_path_cost = 0.0F;
    bool test_path_complete = false;
    bool test_path_used_off_mesh = false;
};

struct SequencerStatusSnapshot {
    bool has_sequence = false;
    std::string relative_path{};
    std::string sequence_id{};
    std::string title{};
    bool dirty = false;
    bool preview_active = false;
    bool preview_playing = false;
    bool lock_camera = true;
    bool looping = false;
    float playhead_seconds = 0.0F;
    float duration_seconds = 0.0F;
    float frame_rate = 30.0F;
    std::size_t camera_cut_count = 0U;
    std::size_t camera_shake_count = 0U;
    std::size_t property_track_count = 0U;
    std::size_t animation_clip_count = 0U;
    std::size_t audio_clip_count = 0U;
    std::size_t subtitle_count = 0U;
    std::size_t event_key_count = 0U;
};

enum class EditorPlayState : std::uint8_t {
    edit,
    playing,
    paused,
};

struct SavedMaterialUpdate {
    std::string relative_path{};
    PbrMaterial material{};
    MaterialTessellation tessellation{};
    std::optional<std::uint32_t> coverage{};
};

struct MaterialEditorSnapshot {
    std::string relative_path{};
    std::string name{};
    std::string displacement_texture{};
    PbrMaterial material{};
    MaterialTessellation tessellation{};
    std::optional<std::uint32_t> coverage{};
};

class EditorUi final {
public:
    EditorUi();
    NaneServices project_services{};
#ifdef NANE_TEAM_UI
    team::Host team_ui;
    void show_team(team::Action action) noexcept {
        workspace_.panels.team = true;
        team_ui.show(action);
    }
#endif
#ifdef _WIN32
    plugins::Panel plugin_panel;
    plugins::Context plugin_context;
#endif
    ~EditorUi() noexcept;

    EditorUi(const EditorUi&) = delete;
    EditorUi& operator=(const EditorUi&) = delete;

    void initialize(
        SDL_Window* main_window,
        Renderer& renderer,
        AudioEngine* audio_engine = nullptr,
        InputActionSystem* input_actions = nullptr,
        std::string_view explicit_project_path = {},
        GameplaySession* gameplay_session = nullptr,
        AnimatorRuntimeSystem* edit_animator_preview = nullptr);
    void load_workspace(bool restore_placement, bool automation);
    void toggle_wireframe(Renderer& renderer);
    void shutdown() noexcept;
    void process_event(const SDL_Event& event);
    [[nodiscard]] bool set_scene_fullscreen(bool enabled);
    void synchronize_renderer(Renderer& renderer);
    void request_quit() noexcept {
        quit_requested_ = true;
    }

    void begin_frame(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera,
        const PerformanceSnapshot& performance,
        std::chrono::steady_clock::time_point now);
    [[nodiscard]] ImDrawData* end_frame() noexcept;
    void finish_platform_windows(bool ui_updated, bool render, PresentPreference scene_mode);
    [[nodiscard]] const char* scene_present_mode(const Renderer& renderer) const noexcept;
    [[nodiscard]] bool main_has_scene() const noexcept;
    [[nodiscard]] bool has_visible_scene() const noexcept { return scene_window_ || game_window_; }
    void update_camera_input();

    [[nodiscard]] std::optional<RenderExtent>
        consume_viewport_resize(
            std::chrono::steady_clock::time_point now) noexcept;
    void update_edit_camera(FlyCamera& camera, float delta_seconds) const noexcept {
        camera.update(camera_input_, delta_seconds, workspace_.camera_speed_multiplier);
    }
    [[nodiscard]] GameplayFrameInput gameplay_input(
        float delta_seconds) noexcept;
    [[nodiscard]] bool wants_quit() const noexcept {
        return wants_quit_;
    }
    [[nodiscard]] bool separate_window_supported() const noexcept {
        return platform_windows_enabled_;
    }
    void set_scene_sky_visible(bool visible) noexcept { scene_sky_visible_ = visible; }
    [[nodiscard]] EditorPlayState play_state() const noexcept {
        return play_state_;
    }
    void start_play(SceneDocument& scene);
    [[nodiscard]] bool weather_playback_enabled() const noexcept {
        return play_state_ != EditorPlayState::edit || weather_preview_;
    }
    [[nodiscard]] bool weather_panel_visible() const noexcept;
    void set_weather_preview(bool enabled, Renderer& renderer);
    bool has_snow_preview = false, project_snow_enabled = false;
    std::vector<SnowControl> snow_controls;
    std::optional<float> preview_snow_amount{};
    void stop_play(SceneDocument& scene);
    [[nodiscard]] SceneNodeId selected_node() const noexcept {
        return selected_node_;
    }
    [[nodiscard]] EditorGizmoOperation gizmo_operation() const noexcept {
        return workspace_.operation;
    }
    [[nodiscard]] EditorGizmoSpace gizmo_space() const noexcept {
        return workspace_.space;
    }
    [[nodiscard]] bool gizmo_snap_enabled() const noexcept {
        return workspace_.snap;
    }
    [[nodiscard]] std::span<const SceneNodeId> additional_selection() const noexcept {
        return group_anchor_ == selected_node_ ? std::span<const SceneNodeId>(additional_selection_)
                                               : std::span<const SceneNodeId>{};
    }
    void prune_selection(SceneDocument& scene);
    void update_selection_highlight(const SceneDocument& scene, Renderer& renderer) const;
    void pick_node(SceneDocument& scene, SceneNodeId id, bool extend);
    [[nodiscard]] bool request_viewport_pick(const SceneDocument& scene, Renderer& renderer, glm::vec2 uv,
                                             bool extend, SceneNodeId restrict_to = {}, std::uint64_t token = 0) const;
    [[nodiscard]] bool apply_viewport_pick(SceneDocument& scene, const ViewportPick& pick);
    [[nodiscard]] bool select_node(
        SceneDocument& scene,
        SceneNodeId id, PlacementId placement = 0) noexcept;
    [[nodiscard]] bool duplicate_selection(
        SceneDocument& scene,
        std::uint32_t& duplicated_nodes,
        std::string& error);
    [[nodiscard]] bool focus_selection(
        const SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera) const noexcept;
    [[nodiscard]] bool external_game_window_open() const noexcept {
        return external_game_window_open_;
    }
    [[nodiscard]] bool consume_scene_replaced() noexcept {
        const bool replaced = scene_replaced_;
        scene_replaced_ = false;
        return replaced;
    }
    [[nodiscard]] bool consume_startup_camera_requested() noexcept {
        return std::exchange(startup_camera_requested_, false);
    }
    [[nodiscard]] std::optional<SavedMaterialUpdate>
        consume_saved_material_update() noexcept {
        return std::exchange(saved_material_update_, std::nullopt);
    }
    [[nodiscard]] std::optional<std::string> consume_quick_save_request() {
        return std::exchange(pending_quick_save_path_, std::nullopt);
    }
    [[nodiscard]] std::optional<std::string> consume_quick_load_request() {
        return std::exchange(pending_quick_load_path_, std::nullopt);
    }
    void report_save_load_feedback(
        std::string status,
        std::string error) {
        save_load_status_ = std::move(status);
        save_load_error_ = std::move(error);
    }
    [[nodiscard]] const std::filesystem::path&
        asset_root() const noexcept {
        return asset_browser_.root();
    }
    void report_asset_error(std::string error) {
        asset_error_ = std::move(error);
    }
    [[nodiscard]] bool scene_is_dirty(
        const SceneDocument& scene) const noexcept;
    void checkpoint_scene(const SceneDocument& scene);
    void commit_foliage_alpha(SceneDocument& scene, FoliageAlphaSettings settings);
    void commit_tree_impostors(SceneDocument& scene, const VisibilitySettings& settings);
    void set_vegetation_aa(SceneDocument& scene, Renderer& renderer, bool enabled);
    void start_agent_host();
    void tick_agents(SceneDocument& scene);
    [[nodiscard]] bool agent_host_active() const noexcept { return agents_ != nullptr; }
    [[nodiscard]] bool agent_edit_in_progress() const noexcept;
    [[nodiscard]] bool agent_scope_busy(const SceneDocument& scene, SceneNodeId root, bool subtree) const;
    [[nodiscard]] bool agent_selection_valid(const SceneDocument& document) const noexcept;
    void checkpoint_agent_transaction(const SceneDocument& scene);
    void agent_scene_committed() noexcept {
        name_buffer_node_ = {};
        hierarchy_revision_ = 0;
        // A selective undo may restore a revision number already used on a
        // different history branch. Keep the document dirty until the next save.
        saved_content_revision_ = 0;
    }
    [[nodiscard]] bool agent_reserved(const SceneDocument& scene, SceneNodeId id, bool subtree = false) const noexcept;
#ifdef NANE_EDITOR_WHITEBOX
    [[nodiscard]] SceneNodeId place_white_box(SceneDocument& scene, const WhiteBoxTool& brush, glm::vec3 base);
#endif
    [[nodiscard]] bool undo_scene(SceneDocument& scene);
    [[nodiscard]] bool redo_scene(SceneDocument& scene);
    [[nodiscard]] bool can_undo() const noexcept {
        return history_baseline_.has_value() || !undo_history_.empty();
    }
    [[nodiscard]] bool can_redo() const noexcept {
        return !redo_history_.empty();
    }
    [[nodiscard]] bool save_scene_external(
        SceneDocument& scene,
        std::string& error);
    [[nodiscard]] bool queue_import_external(
        const std::filesystem::path& source,
        const std::filesystem::path& destination_directory,
        std::string& error);
    [[nodiscard]] bool asset_import_pending() const noexcept {
        return import_activity_pending();
    }
    [[nodiscard]] std::string_view asset_import_status() const noexcept;
    void refresh_asset_browser() noexcept;
    [[nodiscard]] bool save_node_as_prefab(
        SceneDocument& scene,
        SceneNodeId root_id,
        std::string_view custom_relative_path,
        bool zero_root_translation,
        bool attach_instance,
        std::string& saved_relative_path,
        std::string& error);
    [[nodiscard]] bool instantiate_prefab_in_scene(
        SceneDocument& scene,
        Renderer& renderer,
        std::string_view relative_path,
        const PrefabInstantiateOptions& options,
        PrefabInstantiateResult& result,
        std::string& error);
    [[nodiscard]] bool inspect_material(
        const std::filesystem::path& relative_path,
        MaterialEditorSnapshot& snapshot,
        std::string& error) const;
    [[nodiscard]] bool set_material_tessellation(
        const std::filesystem::path& relative_path,
        MaterialTessellation tessellation,
        MaterialEditorSnapshot& snapshot,
        std::string& error);

    void open_cutscene_in_sequencer(
        SceneDocument& scene,
        std::string_view relative_path);
    void update_sequencer_edit_preview(
        float delta_seconds,
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void stop_sequencer_preview(
        SceneDocument& scene,
        Renderer* renderer = nullptr,
        FlyCamera* camera = nullptr) noexcept;
    [[nodiscard]] bool sequencer_preview_active() const noexcept;
    [[nodiscard]] bool sequencer_locks_edit_camera() const noexcept;
    [[nodiscard]] SequencerStatusSnapshot sequencer_status() const;
    [[nodiscard]] bool mcp_sequencer_new(
        SceneDocument& scene,
        std::string_view id,
        std::string_view title,
        float duration_seconds,
        float frame_rate,
        bool looping,
        std::string& error);
    [[nodiscard]] bool mcp_sequencer_open(
        SceneDocument& scene,
        std::string_view relative_path,
        std::string& error);
    [[nodiscard]] bool mcp_sequencer_save(
        std::string_view custom_relative_path,
        std::string& out_saved_path,
        std::string& error);
    [[nodiscard]] bool mcp_sequencer_set_playback(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera,
        bool active,
        bool playing,
        std::optional<float> scrub_time_seconds,
        std::optional<bool> lock_camera,
        std::string& error);
    [[nodiscard]] const NavMeshData* editor_navmesh() const noexcept;
    [[nodiscard]] std::string_view editor_navmesh_relative_path() const noexcept;
    [[nodiscard]] NavigationStatusSnapshot navigation_status(
        const SceneDocument& scene) const;
    void open_navmesh_in_panel(std::string_view relative_path);
    void open_behavior_tree_in_panel(
        SceneDocument& scene,
        std::string_view relative_path);
    [[nodiscard]] bool mcp_navigation_bake(
        const SceneDocument& scene,
        Renderer& renderer,
        const NavMeshBakeSettings* override_settings,
        std::string& error);
    void mcp_navigation_clear() noexcept;
    [[nodiscard]] bool mcp_navigation_save(
        const SceneDocument& scene,
        std::string_view custom_relative_path,
        std::string& out_saved_path,
        std::string& error);
    [[nodiscard]] bool mcp_navigation_load(
        std::string_view relative_path,
        std::string& error);
    [[nodiscard]] bool mcp_navigation_test_path(
        const SceneDocument& scene,
        glm::vec3 start,
        glm::vec3 goal,
        NavPath& out_path,
        std::string& error);
    [[nodiscard]] bool mcp_navigation_create_default_bt(
        std::string_view custom_relative_path,
        std::string_view id,
        std::string_view title,
        std::string& out_saved_path,
        std::string& error);

private:
    void initialize_render_gui(Renderer& renderer);
    void shutdown_render_gui() noexcept;
    void register_scene_texture(Renderer& renderer);
    void unregister_scene_texture() noexcept;
    void build_main_menu(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void build_toolbar(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void handle_scene_delete_shortcut(const SceneDocument& scene);
    void build_hierarchy(SceneDocument& scene);
    void build_inspector(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void build_workspace(
        SceneDocument& scene, Renderer& renderer, FlyCamera& camera,
        const PerformanceSnapshot& performance, std::chrono::steady_clock::time_point now);
    void draw_viewport_content(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera,
        const PerformanceSnapshot& performance,
        std::chrono::steady_clock::time_point now,
        bool fullscreen);
    void draw_scene_image(
        const SceneDocument& scene, Renderer& renderer, const PerformanceSnapshot& performance,
        std::chrono::steady_clock::time_point now, bool fullscreen);
    void build_external_game_window(
        std::chrono::steady_clock::time_point now);
    void build_assets(
        SceneDocument& scene,
        Renderer& renderer);
    void build_landscape(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void build_import_window();
    void build_import_results();
    void build_material_editor();
    void build_audio_input_panel();
    void build_animation_gameplay_panel(
        SceneDocument& scene,
        Renderer& renderer);
    void build_ui_localization_panel(
        SceneDocument& scene,
        Renderer& renderer);
    void build_weather_panel(SceneDocument& scene, Renderer& renderer, FlyCamera& camera);
    void build_sequencer_panel(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void build_navigation_ai_panel(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void build_performance(
        SceneDocument& scene,
        Renderer& renderer,
        const PerformanceSnapshot& performance);
    void process_file_commands(
        SceneDocument& scene,
        Renderer& renderer,
        FlyCamera& camera);
    void process_import_pipeline();
    void queue_import_sources(
        std::vector<std::filesystem::path> sources);
    void open_material_editor(
        const std::filesystem::path& relative_path);
    [[nodiscard]] bool add_model_asset_to_scene(
        SceneDocument& scene,
        Renderer& renderer,
        std::string_view relative_path,
        std::string_view display_name);
    [[nodiscard]] bool import_activity_pending() const noexcept;
    void save_scene(SceneDocument& scene);
    void open_scene(SceneDocument& scene);
    void push_undo_snapshot(SceneDocument snapshot);
    void apply_deferred_scene_commands(SceneDocument& scene);
    void set_game_mouse_capture(SDL_Window* window) noexcept;
    void update_game_mouse_capture(bool viewport_clicked);
    void update_play_viewport_mouse(
        ImVec2 rect_min,
        ImVec2 rect_max,
        bool clicked_left,
        bool hovered) noexcept;
    void request_viewport_extent(
        RenderExtent extent,
        std::chrono::steady_clock::time_point now) noexcept;

    // Non-owning observers. EditorApplication owns both objects and shuts
    // EditorUi down before either lifetime ends.
    Renderer* renderer_ = nullptr;
    SDL_Window* main_window_ = nullptr;
    AudioEngine* audio_engine_ = nullptr;
    InputActionSystem* input_actions_ = nullptr;
    GameplaySession* gameplay_session_ = nullptr;
    AnimatorRuntimeSystem* edit_animator_preview_ = nullptr;
    bool scene_sky_visible_ = false;
    [[nodiscard]] bool grid_visible() const noexcept {
        return workspace_.backdrop == EditorBackdrop::grid ||
            (workspace_.backdrop == EditorBackdrop::automatic && !scene_sky_visible_);
    }
    EditorWorkspace workspace_{};
    EditorWorkspace previous_workspace_{};
    std::string workspace_filename_{};
    bool track_window_ = false;
    std::unique_ptr<EditorAgents> agents_;
    [[nodiscard]] bool selection_reserved(const SceneDocument& scene, bool subtree = false) const;
    bool weather_preview_ = false;
#ifdef NANE_EDITOR_WHITEBOX
    WhiteBoxTool white_box_{};
#endif
    bool weather_editing_ = false;
    std::array<char, 64U> ui_test_speaker_buf_{"Narrator"};
    std::array<char, 256U> ui_test_text_buf_{"ui.dialogue.greeting"};
    std::array<char, 64U> ui_test_dialogue_id_buf_{};
    std::string ui_loc_status_{};
    glm::vec2 play_mouse_pos_px_{-1.0F, -1.0F};
    bool play_mouse_left_down_ = false;
    bool play_mouse_left_pressed_ = false;
    float play_display_fps_ = 0.0F;
    bool prev_ui_wants_cursor_ = false;
    std::array<char, 256U> save_slot_path_buf_{};
    std::optional<std::string> pending_quick_save_path_{};
    std::optional<std::string> pending_quick_load_path_{};
    std::string save_load_status_{};
    std::string save_load_error_{};
    std::vector<SkeletonDebugSegment> skeleton_wireframe_scratch_{};
    RenderGui gui_{};
    ImTextureID scene_texture_ = 0;
    std::uint64_t known_viewport_generation_ = 0U;
    std::uint64_t known_swapchain_generation_ = 0U;
    bool platform_windows_enabled_ = false;
    bool default_layout_initialized_ = false;
    bool reset_layout_requested_ = false;
    bool wants_quit_ = false;
    bool quit_requested_ = false;
    bool quit_confirmation_requested_ = false;
    bool save_requested_ = false;
    bool save_as_requested_ = false;
    std::array<char, 192> save_as_name_{};
    std::string save_as_error_{};
    bool open_requested_ = false;
    bool open_confirmation_requested_ = false;
    bool import_dialog_requested_ = false;
    bool scene_replaced_ = false;
    bool startup_camera_requested_ = false;
    std::optional<SavedMaterialUpdate> saved_material_update_{};

    std::vector<SceneNodeId> additional_selection_{};
    SceneNodeId group_anchor_{};
    [[nodiscard]] std::vector<SceneNodeId> selection_roots(const SceneDocument& scene) const;
    void snap_selection(SceneDocument& scene, Renderer& renderer);
    SceneNodeId selected_node_{};
    ScenePick placement_pick_{};
    std::uint64_t selection_epoch_ = 0;
    bool focus_inspector_ = false;
    bool focus_default_tabs_ = false;
    // Preserve the tab selected in each saved dock during initial submission.
    // A panel subsequently opened from Window should take focus as usual.
    [[nodiscard]] ImGuiWindowFlags panel_flags() const noexcept {
        return default_layout_initialized_ ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoFocusOnAppearing;
    }
    SceneNodeId pending_delete_{};
    SceneNodeId pending_duplicate_{};
    SceneNodeId delete_confirmation_{};
    SceneNodeId pending_reparent_child_{};
    SceneNodeId pending_reparent_parent_{};
    std::optional<SceneDocument> edit_scene_snapshot_{};
    std::optional<SceneDocument> inspector_edit_snapshot_{};
    std::optional<SceneDocument> gizmo_edit_snapshot_{};
    static constexpr std::size_t maximum_history_entries = 32U;
    std::optional<SceneDocument> history_baseline_{};
    std::vector<SceneHistoryDelta> undo_history_{}, redo_history_{};
    void finish_history_entry(const SceneDocument& current);
    bool apply_history(SceneDocument& scene, bool redo);
    EditorPlayState play_state_ = EditorPlayState::edit;
    // Resolve the ID on use: ImGui owns and may destroy platform windows.
    SDL_WindowID game_mouse_window_id_ = 0U;
    ImGuiConfigFlags game_mouse_saved_config_ = 0;
    float pending_mouse_delta_x_ = 0.0F;
    float pending_mouse_delta_y_ = 0.0F;
    bool game_mouse_capture_requested_ = false;
    bool external_game_window_open_ = false;
    ImVec2 main_scene_min_{}, main_scene_max_{};
    ImGuiID scene_window_ = 0;
    ImGuiID game_window_ = 0;
    const char* detached_present_mode_ = "FIFO"; // Static backend mode name.
    bool viewport_hovered_ = false;
    bool viewport_focused_ = false;
    bool external_viewport_hovered_ = false;
    bool external_viewport_focused_ = false;
    bool toggle_play_requested_ = false;
    bool toggle_external_window_requested_ = false;
    bool delete_popup_requested_ = false;
    bool focus_selection_requested_ = false;
    FlyCameraInput camera_input_{};
    std::vector<SceneHierarchyRow> hierarchy_rows_{};
    std::uint64_t hierarchy_revision_ = 0U;
    std::array<char, 128> hierarchy_filter_{};
    std::array<char, 128> previous_hierarchy_filter_{};
    std::array<char, 256> selected_name_buffer_{};
    SceneNodeId name_buffer_node_{};

    RenderExtent pending_viewport_extent_{1280U, 720U};
    RenderExtent requested_viewport_extent_{1280U, 720U};
    std::chrono::steady_clock::time_point
        viewport_extent_changed_at_{};

    AssetBrowser asset_browser_{};
    RenderPreview thumbnail_atlas_{};
    std::uint64_t thumbnail_revision_ = 0;
    std::uint64_t thumbnail_mask_ = 0;
    bool thumbnails_dirty_ = true;
    std::unique_ptr<AssetImportWorker> import_worker_;
    std::unique_ptr<AssetImportUiState> import_ui_;
    std::unique_ptr<ExternalAssetDropState> external_drop_;
    std::unique_ptr<MaterialEditorUiState> material_editor_;
    std::unique_ptr<AudioInputUiState> audio_input_ui_;
    std::unique_ptr<SequencerEditorUiState> sequencer_ui_;
    std::unique_ptr<NavigationEditorUiState> navigation_ui_;
    std::string asset_error_{};
    std::string pending_model_path_{}, pending_model_name_{};
    SceneNodeId pending_model_parent_{};
    std::optional<std::filesystem::path>
        pending_asset_directory_{};
    std::optional<AssetEntry> selected_asset_{};
    std::array<char, 128> scatter_name_prefix_{};
    std::vector<SceneNodeId> scatter_created_{};
    std::uint32_t scatter_count_ = 100U;
    std::uint32_t scatter_seed_ = 1U;
    float scatter_center_[3]{0.0F, 0.0F, 0.0F};
    float scatter_size_[2]{32.0F, 32.0F};
    float scatter_scale_[2]{0.8F, 1.2F};
    TerrainCanvas terrain_canvas_{};
    SceneUuid terrain_edit_target_{};
    int terrain_brush_mode_ = 0, terrain_layer_ = 0;
    float terrain_radius_ = 3.F, terrain_strength_ = 4.F, ribbon_width_ = 4.F;
    bool draw_vegetation_layer(SceneNode& node);
    bool draw_vegetation_preset(SceneDocument& scene, SceneNode& node);
    void draw_surface_tools(SceneDocument& scene, Renderer& renderer, FlyCamera& camera);
    void draw_open_level_tool();
    float flat_ground_size_[2]{64.0F, 64.0F};
    float flat_ground_height_ = 0.0F;
    std::filesystem::path project_root_{};
    std::string project_name_{};
    std::filesystem::path scene_path_{};
    std::filesystem::path pending_open_scene_path_{};
    std::array<char, 513> sublevel_path_{};
    float sublevel_radius_ = 64.F;
    std::string scene_file_name_{"editor_scene.json"};
    std::string scene_file_status_{};
    std::uint64_t saved_content_revision_ = 0U;
    std::uint64_t saved_structure_revision_ = 0U;
    bool asset_import_enabled_ = false;
    EditorUiKit ui_kit_{};
};

} // namespace nane
