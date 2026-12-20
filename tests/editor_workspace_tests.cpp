#include "editor_workspace.hpp"

#include <imgui.h>

#include <iostream>
#include <string>

namespace {

struct Session {
    nane::EditorWorkspace workspace;
    Session() {
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        workspace.register_settings();
    }
    ~Session() { ImGui::DestroyContext(); }
};

bool check_workspace() {
    constexpr auto legacy = "[Window][Weather]\nSize=422,860\nDockId=0x00000001,1\n\n"
                            "[Window][Material Editor]\nDockId=0x00000004\n\n";
    std::string settings;
    nane::EditorWorkspace expected;
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(legacy);
        auto& w = editor.workspace;
        if (w.camera_speed_multiplier != 1.0F) return false;
        if (!w.panels.weather || w.panels.material || !w.panels.audio_input) return false;

        // Loading a previously docked Weather window with no provider hides it
        // without discarding the preference for the next enabled session.
        if (w.weather_panel_visible(false) || !w.weather_panel_visible(true)) return false;
        w.panels.weather = false;
        if (w.weather_panel_visible(true)) return false;
        w.panels.weather = true;
        w.panels.animation_gameplay = w.panels.ui_localization = false;
        w.panels.participants = w.panels.material = w.panels.white_box = true;
        w.panels.sequencer = w.panels.navigation_ai = w.panels.audio_input = false;
        w.skeleton = w.splines = w.navigation = w.viewport_stats = false;
        w.camera_speed_multiplier = 37.25F;
        w.wireframe = w.weather_preview = true;
        w.asset_grid = false;
        w.compact_ui = false;
        w.viewport_stats = true;
        w.backdrop = nane::EditorBackdrop::grid;
        w.operation = nane::EditorGizmoOperation::scale;
        w.space = nane::EditorGizmoSpace::local;
        w.snap = true;
        w.translation_snap = 1.25F;
        w.rotation_snap = 45.F;
        w.scale_snap = 0.025F;
        w.lock_camera = false;
        w.curves = w.sequencer_settings = true;
        w.timeline_zoom = 3.5F;
        w.terrain_tools = w.level_generator = w.streaming = true;
        w.ocean = w.navmesh = w.pathfinder = false;
        w.snow = w.behavior = true;
        w.x = -1500;
        w.y = 90;
        w.width = 1280;
        w.height = 800;
        w.maximized = true;
        expected = w;
        expected.has_section = true;
        settings = ImGui::SaveIniSettingsToMemory();
    }
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(settings.c_str());
        if (editor.workspace != expected) return false;
        editor.workspace.panels.weather = false;
        settings = ImGui::SaveIniSettingsToMemory();
        if (!settings.contains("[Window][Weather]")) return false;
    }
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(settings.c_str());
        expected.panels.weather = false;
        if (editor.workspace != expected) return false;
        ImGui::LoadIniSettingsFromMemory("[Nane][Workspace]\nWeather=2\nBackdrop=999\nOperation=-1\nSpace=9\n"
            "CameraSpeedMultiplier=0\nCameraSpeedMultiplier=101\nCameraSpeedMultiplier=nan\n"
            "TranslationSnap=nan\nScaleSnap=0\nRotationSnap=1000\nTimelineZoom=2oops\n"
            "WindowWidth=99999999999999999\nUnknown=3\nSequencer=0\n");
        expected = {};
        expected.has_section = true;
        expected.panels.sequencer = false;
        if (editor.workspace != expected) return false;
    }
    return true;
}

} // namespace

int main() {
    if (check_workspace()) return 0;
    std::cerr << "Editor workspace migration or persistence failed\n";
    return 1;
}
