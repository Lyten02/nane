#pragma once
#include "nane_services.h"
#include <imgui.h>
#include <memory>
#include <array>
#include <span>
#include <string>

// Native UI extension, built against the host's pinned ImGui and MSVC runtime.
// No borrowed pointers survive a frame. Session destruction runs in its own DLL.
namespace nane::team {
struct Panel;
using Session = std::unique_ptr<Panel, void (*)(Panel*)>;
enum class Action {
    none,
    board,
    notes,
    selection_notes,
    canvas_list,
    annotate,
    asset,
    canvas,
    record,
    new_asset,
    open_asset,
    place_asset,
    center_asset,
    place_canvas,
    remove_placement,
    delete_asset,
    delete_canvas,
    refresh_assets
};
struct Pin {
    std::string id, scene, title;
    std::array<float, 3> anchor;
};
enum class Mode { editor, game, board };
struct Frame {
    Mode mode{};
    Action action{};
    const char* seed{};
    bool open{true};
    bool editable{};
    bool picking{};
    bool dialog{};
    bool assets_changed{};
    const char* current_folder{};
    const char* asset_path{}; // UTF-8, relative to assets
    std::array<float, 3> drop_point{};
    ImTextureID scene{};
    float eye[3]{}, angles[3]{}, fov{}; // yaw, pitch, roll (radians), vertical FOV (degrees)
    const char* scene_path{};
    ImGuiContext* imgui{ImGui::GetCurrentContext()};
    ImGuiMemAllocFunc alloc{};
    ImGuiMemFreeFunc free_memory{};
    void* allocator_data{};
    void* clipboard_bitmap{}; // optional borrowed HBITMAP for hosts with a private clipboard
    void* host{};             // observer, only within draw
    const char* (*snapshot)(void*, bool asset) noexcept {};
    bool (*restore)(void*, const char*) noexcept {};
    ImTextureID (*preview)(void*, const char* key, int width, int height, const unsigned char* rgba) noexcept {};
    // Passing null pixels queries the existing preview without decoding it.
    Frame() { ImGui::GetAllocatorFunctions(&alloc, &free_memory, &allocator_data); }
};
struct Service {
    int imgui_version;
    Session (*create)(const wchar_t* project) noexcept;
    void (*draw)(Panel&, Frame&) noexcept;
    bool (*flush)(Panel&) noexcept;
    int (*command)(const wchar_t* project, int argc, const wchar_t* const* argv) noexcept;
    // Borrowed until the next edit or refresh on this session.
    std::span<const Pin> (*pins)(Panel&) noexcept;
};
inline const Service* lookup(NaneServices services) noexcept {
    const auto* api = nane_service<Service>(services, "nane.team");
    return api && api->imgui_version == IMGUI_VERSION_NUM ? api : nullptr;
}
} // namespace nane::team
