#include "editor_workspace.hpp"

#include <SDL3/SDL.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <string_view>

namespace nane {
namespace {

// Use the same names and bounds when reading and writing the editor section.
template<class Visit>
void fields(EditorWorkspace& w, Visit visit) {
    visit("AnimationGameplay", w.panels.animation_gameplay);
    visit("UiLocalization", w.panels.ui_localization);
    visit("Weather", w.panels.weather);
    visit("Participants", w.panels.participants);
    visit("Sequencer", w.panels.sequencer);
    visit("NavigationAI", w.panels.navigation_ai);
    visit("MaterialEditor", w.panels.material);
    visit("AudioInput", w.panels.audio_input);
    visit("WhiteBox", w.panels.white_box);
    visit("Team", w.panels.team);
    visit("Skeleton", w.skeleton);
    visit("Splines", w.splines);
    visit("NavigationOverlay", w.navigation);
    visit("ViewportStats", w.viewport_stats);
    visit("Backdrop", w.backdrop, 0, static_cast<int>(EditorBackdrop::grid));
    visit("CameraSpeedMultiplier", w.camera_speed_multiplier,
          EditorWorkspace::min_camera_speed_multiplier, EditorWorkspace::max_camera_speed_multiplier);
    visit("CompactUi", w.compact_ui);
    visit("AssetGrid", w.asset_grid);
    visit("Wireframe", w.wireframe);
    visit("WeatherPreview", w.weather_preview);
    visit("Operation", w.operation, 0, static_cast<int>(EditorGizmoOperation::scale));
    visit("Space", w.space, 0, static_cast<int>(EditorGizmoSpace::local));
    visit("Snap", w.snap);
    visit("TranslationSnap", w.translation_snap, 0.01F, 100.F);
    visit("RotationSnap", w.rotation_snap, 0.01F, 100.F);
    visit("ScaleSnap", w.scale_snap, 0.01F, 100.F);
    visit("LockCamera", w.lock_camera);
    visit("Curves", w.curves);
    visit("SequencerSettings", w.sequencer_settings);
    visit("TimelineZoom", w.timeline_zoom, 0.25F, 8.F);
    visit("TerrainTools", w.terrain_tools);
    visit("LevelGenerator", w.level_generator);
    visit("Streaming", w.streaming);
    visit("Ocean", w.ocean);
    visit("Snow", w.snow);
    visit("NavMesh", w.navmesh);
    visit("Pathfinder", w.pathfinder);
    visit("Behavior", w.behavior);
    visit("WindowX", w.x, -100000, 100000);
    visit("WindowY", w.y, -100000, 100000);
    visit("WindowWidth", w.width, 0, 32768);
    visit("WindowHeight", w.height, 0, 32768);
    visit("Maximized", w.maximized);
}

void read_field(EditorWorkspace& workspace, std::string_view line) {
    const auto separator = line.find('=');
    if (separator == line.npos) return;
    const auto key = line.substr(0, separator);
    const auto value = line.substr(separator + 1);
    fields(workspace, [&]<class T, class Number = int>(
        const char* name, T& target, Number low = 0, Number high = 1) {
        if (key != name) return;
        Number number{};
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, number);
        if (result.ec == std::errc{} && result.ptr == end &&
            number >= low && number <= high)
            target = static_cast<T>(number);
    });
}

} // namespace

void EditorWorkspace::register_settings() {
    ImGuiSettingsHandler handler;
    handler.TypeName = "Nane";
    handler.TypeHash = ImHashStr(handler.TypeName);
    handler.UserData = this;
    handler.ReadInitFn = [](ImGuiContext*, ImGuiSettingsHandler* h) {
        *static_cast<EditorWorkspace*>(h->UserData) = {};
    };
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler* h, const char* name) -> void* {
        if (std::string_view(name) != "Workspace") return nullptr;
        static_cast<EditorWorkspace*>(h->UserData)->has_section = true;
        return h->UserData;
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void* entry, const char* line) {
        read_field(*static_cast<EditorWorkspace*>(entry), line);
    };
    handler.ApplyAllFn = [](ImGuiContext*, ImGuiSettingsHandler* h) {
        auto& w = *static_cast<EditorWorkspace*>(h->UserData);
        if (w.has_section) return;
        // Legacy layouts have no visibility flags. Only user-docked optional
        // panels are evidence of intent; Material Editor is docked by default.
        const auto docked = [](const char* name) {
            const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr(name));
            return settings && settings->DockId != 0;
        };
        w.panels.weather = docked("Weather");
        w.panels.participants = docked("Participants");
        w.panels.white_box = docked("White Box");
    };
    handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* h, ImGuiTextBuffer* out) {
        out->append("[Nane][Workspace]\n");
        auto& workspace = *static_cast<EditorWorkspace*>(h->UserData);
        fields(workspace, [out]<class T, class Number = int>(
            const char* name, T value, Number = 0, Number = 1) {
            std::array<char, 32> buffer{};
            const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), static_cast<Number>(value));
            if (result.ec != std::errc{}) return;
            out->append(name);
            out->append("=");
            out->append(buffer.data(), result.ptr);
            out->append("\n");
        });
        out->append("\n");
    };
    ImGui::AddSettingsHandler(&handler);
}

void EditorWorkspace::remember_window(SDL_Window* window) noexcept {
    const auto flags = SDL_GetWindowFlags(window);
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) return;
    maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    if (maximized) return;
    SDL_GetWindowPosition(window, &x, &y);
    SDL_GetWindowSize(window, &width, &height);
}

void EditorWorkspace::restore_window(SDL_Window* window) const noexcept {
    if (width > 0 && height > 0) {
        const SDL_Point center{x + width / 2, y + height / 2};
        SDL_Rect area{};
        auto display = SDL_GetDisplayForPoint(&center);
        if (!display) display = SDL_GetPrimaryDisplay();
        if (SDL_GetDisplayUsableBounds(display, &area)) {
            // Keep the title bar reachable after a display is disconnected.
            int top = 0, left = 0, bottom = 0, right = 0;
            SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right);
            const int w = std::min(width, area.w - left - right);
            const int h = std::min(height, area.h - top - bottom);
            if (w > 0 && h > 0) {
                SDL_SetWindowSize(window, w, h);
                SDL_SetWindowPosition(window,
                    std::clamp(x, area.x + left, area.x + area.w - w - right),
                    std::clamp(y, area.y + top, area.y + area.h - h - bottom));
            }
        }
    }
    if (maximized) SDL_MaximizeWindow(window);
}

} // namespace nane
