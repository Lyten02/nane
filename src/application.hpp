#pragma once

#include "sublevel_streaming.hpp"
#include "audio_engine.hpp"
#include "cli_options.hpp"
#include "fly_camera.hpp"
#ifdef NANE_TEAM_UI
#include "dev.hpp"
#endif
#include "game_module_loader.hpp"
#include "gameplay_session.hpp"
#include "input_actions.hpp"
#include "mcp_server.hpp"
#include "renderer.hpp"
#include "renderer_gameplay_bridge.hpp"
#include "scene_document.hpp"

#include <SDL3/SDL.h>

#include <bitset>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nane {

class FramePlugins;

struct SdlWindowDeleter {
    void operator()(SDL_Window* window) const noexcept;
};

class Application final {
public:
    Application();
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    int run(int argc, char** argv);

private:
    void initialize(const CliOptions& options);
    void load_canonical_scene();
    void initialize_gameplay(const SceneRenderView& initial_view);
    void set_lighting_room_roof(bool enabled);
    SceneNodeId lighting_room_roof_{};
    void main_loop(FramePlugins& plugins);
    void service_assets();
    void process_event(const SDL_Event& event);
    void process_mcp_commands();
    void execute_mcp_command(const McpCommand& command);
    void complete_mcp_screenshot();
    void complete_mcp_result(
        std::uint64_t token,
        bool success,
        std::string message,
        std::string structured_json = "{}");
    void handle_key_action(McpInputKey key, bool allow_quit);
    void apply_mcp_key(
        McpInputKey key,
        McpInputAction action);
    void set_mouse_capture(bool enabled) noexcept;
    void bind_game_ui_callbacks() noexcept;
    void restart_gameplay_session();
    void update_camera(float delta_seconds);
    void update_window_title();
    void finish_benchmark();
    void shutdown() noexcept;

    std::unique_ptr<SDL_Window, SdlWindowDeleter> window_{};
    std::unique_ptr<FramePlugins> plugins_;
    Renderer renderer_{};
#ifdef NANE_TEAM_UI
    team::Dev team_;
    void toggle_team();
#endif
    SublevelStreaming sublevels_{};
    SceneDocument scene_{};
    std::vector<SceneGpuInstance> scene_instances_{};
    std::vector<SceneModelInstance> scene_models_{};
    std::vector<ScenePunctualLight> scene_lights_{};
    std::vector<SceneNodeId> stress_cube_ids_{};
    bool stream_asset_placed_ = false;
    double camera_animation_time_ = 0;
    FlyCamera camera_{};
    GameplayRendererBridge gameplay_renderer_bridge_{};
    std::filesystem::path loaded_module_project_root_{};
    std::filesystem::path loaded_module_asset_root_{};
    LoadedGameModule loaded_game_module_{};
    std::optional<GameUiFontAtlas> project_overlay_font_{};
    GameplaySession gameplay_{};
    InputActionSystem input_actions_{};
    AudioEngine audio_engine_{};
    CliOptions options_{};
    std::string project_name_{};
    BenchmarkController benchmark_{};
    BenchmarkFrameSamples benchmark_samples_{};
    std::chrono::steady_clock::time_point benchmark_measurement_begin_{};
    double benchmark_measurement_seconds_ = 0.0;
    SceneNodeId animated_node_{};
    TransformRows animation_origin_{};
    SceneNodeId secondary_animated_node_{};
    TransformRows secondary_animation_origin_{};
    double animation_time_ = 0;
    McpControlPlane mcp_control_{};
    McpServer mcp_server_{mcp_control_};
    std::bitset<32> mcp_keys_down_{};
    std::bitset<32> mcp_keys_pressed_{};
    bool running_ = false;
    bool offscreen_capture_ = false;
    bool fullscreen_ = false;
    bool mouse_captured_ = false;
    bool mouse_left_down_ = false;
    bool mouse_left_pressed_ = false;
    bool pending_gameplay_restart_ = false;
    bool project_keyboard_shortcuts_ = false;
    glm::vec2 mouse_pos_px_{-1.0F, -1.0F};
    SceneDocument initial_gameplay_scene_snapshot_{};
    std::vector<SceneHierarchyRow> ui_sky_rows_scratch_{};
    float pending_mouse_delta_x_ = 0.0F;
    float pending_mouse_delta_y_ = 0.0F;
    float pending_mcp_mouse_delta_x_ = 0.0F;
    float pending_mcp_mouse_delta_y_ = 0.0F;
    std::uint64_t pending_screenshot_token_ = 0;
    int exit_code_ = 0;
    std::optional<std::reference_wrapper<std::streambuf>>
        original_stdout_buffer_{};
    std::chrono::steady_clock::time_point last_camera_tick_{};
    std::chrono::steady_clock::time_point last_title_update_{};
};

} // namespace nane
