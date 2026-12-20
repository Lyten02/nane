#pragma once

#include <cstdint>

struct SDL_Window;

namespace nane {

enum class EditorGizmoOperation : std::uint8_t {
    translate,
    rotate,
    scale,
};

enum class EditorBackdrop : std::uint8_t { automatic, scene, grid };

enum class EditorGizmoSpace : std::uint8_t {
    world,
    local,
};

struct EditorPanels {
    bool animation_gameplay = true;
    bool ui_localization = true;
    bool weather = false;
    bool participants = false;
    bool sequencer = true;
    bool navigation_ai = true;
    bool material = false;
    bool audio_input = true;
    bool white_box = false;
    bool team = false;

    bool operator==(const EditorPanels&) const = default;
};

// Only workspace preferences belong here. Document data, active tools and
// operations (Play, sharing, imports, pending edits) have separate lifetimes.
struct EditorWorkspace {
    static constexpr float min_camera_speed_multiplier = 0.1F;
    static constexpr float max_camera_speed_multiplier = 100.0F;

    bool has_section = false;
    EditorPanels panels{};
    bool skeleton = true;
    bool splines = true;
    bool navigation = true;
    bool viewport_stats = false;
    EditorBackdrop backdrop = EditorBackdrop::automatic;
    float camera_speed_multiplier = 1.0F;
    bool compact_ui = true;
    bool asset_grid = true;
    bool wireframe = false;
    bool weather_preview = false;
    EditorGizmoOperation operation = EditorGizmoOperation::translate;
    EditorGizmoSpace space = EditorGizmoSpace::world;
    bool snap = false;
    float translation_snap = 0.5F;
    float rotation_snap = 15.0F;
    float scale_snap = 0.1F;
    bool lock_camera = true;
    bool curves = false;
    bool sequencer_settings = false;
    float timeline_zoom = 1.0F;
    bool terrain_tools = false;
    bool level_generator = false;
    bool streaming = false;
    bool ocean = true;
    bool snow = false;
    bool navmesh = true;
    bool pathfinder = true;
    bool behavior = false;

    int x = 0, y = 0, width = 0, height = 0;
    bool maximized = false;

    [[nodiscard]] bool weather_panel_visible(bool available) const noexcept {
        return available && panels.weather;
    }
    bool operator==(const EditorWorkspace&) const = default;
    // The workspace must outlive the ImGui context.
    void register_settings();
    void remember_window(SDL_Window* window) noexcept;
    void restore_window(SDL_Window* window) const noexcept;
};

} // namespace nane
