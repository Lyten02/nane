#include "dev.hpp"
#include "game_host_path.hpp"
#include "project_plugins.hpp"
#include "runtime_assets.hpp"
#include <imgui_impl_sdl3.h>

namespace nane::team {
bool Dev::eligible(Renderer& renderer, const std::filesystem::path& root) {
    auto bin = game_host_directory();
    if (bin.empty()) bin = executable_directory().value_or(std::filesystem::path{});
    if (root.empty() || bin.empty() || std::filesystem::equivalent(bin, root)) return false;
    const auto packages = plugins::resolve(plugins::read_project(root), bin);
    if (!packages.contains("team") || !packages.at("team").value("standard", false) ||
        !packages.at("team").value("enabled", false))
        return false;
    RenderGui::request_pixel_picking(renderer);
    return true;
}
void Dev::start(SDL_Window* window, Renderer& renderer) {
    if (!gui) {
        gui = std::make_unique<RenderGui>();
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigDpiScaleFonts = true;
        const auto font =
            std::filesystem::path(SDL_getenv("WINDIR") ? SDL_getenv("WINDIR") : "C:/Windows") / "Fonts/segoeui.ttf";
        if (std::filesystem::is_regular_file(font)) io.Fonts->AddFontFromFileTTF(font.string().c_str(), 17);
        ImGui::GetStyle().WindowPadding = {14, 14};
        ImGui::GetStyle().FramePadding = {7, 5};
        ImGui::GetStyle().FrameRounding = 4;
        if (!RenderGui::initialize_platform(window)) throw std::runtime_error(SDL_GetError());
        gui->initialize(renderer, false);
    }
    active = true;
    clicked.reset();
}
void Dev::event(const SDL_Event& e) {
    ImGui_ImplSDL3_ProcessEvent(&e);
}
bool Dev::pick(Renderer& renderer, const SceneDocument& scene, glm::vec2 uv) {
    if (waiting || !active) return false;
    clicked = uv;
    waiting = renderer.request_viewport_pick(
        {.uv = uv, .document = scene.instance_id(), .revision = scene.content_revision(), .token = ++token});
    return waiting;
}
ImDrawData* Dev::draw(Renderer& renderer, SceneDocument& scene, FlyCamera& camera) {
    if (gui->requires_restart(renderer)) {
        if (!renderer.wait_idle()) throw std::runtime_error("Could not retire overlay swapchain");
        ui.image.reset();
        gui->shutdown();
        gui->initialize(renderer, false);
    }
    if (auto result = renderer.take_viewport_pick(); result && result->token == token) {
        waiting = false;
        if (result->document == scene.instance_id() && result->revision == scene.content_revision() &&
            result->result && (!result->result->node || scene.valid(result->result->node))) {
            selection = *result->result;
            ui.show(Action::annotate);
        }
    }
    gui->new_frame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    Frame frame;
    frame.mode = Mode::game;
    frame.picking = waiting;
    ui.viewport_click = clicked;
    ui.draw(frame, *gui, renderer, scene, camera, path, selection);
    const auto& io = ImGui::GetIO();
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !io.WantCaptureMouse &&
        !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) && io.DisplaySize.x > 0 && io.DisplaySize.y > 0) {
        const glm::vec2 uv{io.MousePos.x / io.DisplaySize.x, io.MousePos.y / io.DisplaySize.y};
        if (!waiting && !pick(renderer, scene, uv)) {
            // Devices without R32_UINT attachment transfer support use bounds.
            const float scale = std::tan(glm::radians(renderer.vertical_fov_degrees()) * .5F);
            const auto ray = camera.forward() +
                             camera.right() * ((2 * uv.x - 1) * scale * io.DisplaySize.x / io.DisplaySize.y) +
                             camera.up() * ((1 - 2 * uv.y) * scale);
            selection = renderer.pick_editor_instance(camera.position(), ray);
            ui.show(Action::annotate);
        }
    }
    if (clicked) {
        const ImVec2 at{clicked->x * io.DisplaySize.x, clicked->y * io.DisplaySize.y};
        auto* ink = ImGui::GetBackgroundDrawList();
        ink->AddCircle(at, 10, IM_COL32(0, 0, 0, 190), 24, 4);
        ink->AddCircle(at, 10, IM_COL32(70, 241, 196, 255), 24, 2);
        ink->AddCircleFilled(at, 2, IM_COL32_WHITE);
    }
    ImGui::Render();
    return ImGui::GetDrawData();
}
void Dev::shutdown(Renderer& renderer) noexcept {
    if (gui) static_cast<void>(renderer.wait_idle());
    ui.shutdown();
    if (gui) {
        gui.reset();
        if (ImGui::GetCurrentContext()) {
            if (ImGui::GetIO().BackendPlatformUserData) ImGui_ImplSDL3_Shutdown();
            ImGui::DestroyContext();
        }
    }
}
} // namespace nane::team
