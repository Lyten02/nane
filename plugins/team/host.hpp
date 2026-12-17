#pragma once
#include "team.hpp"
#include "preview.hpp"
#include "fly_camera.hpp"

namespace nane::team {
struct Host {
    const Service* api{}; // observer until project plugin shutdown
    Session session{nullptr, nullptr};
    Preview image;
    Action action{};
    ScenePick picked{};
    std::optional<glm::vec2> viewport_click;
    bool dialog{}, show_markers{true};
    void pin_menu(const Pin& pin);
    void hierarchy(std::string_view filter);
    std::array<float, 3> drop_point{};
    std::string canvas_path;
    void set_scene(const std::filesystem::path& path);
    bool draw_pins(const glm::mat4& view_projection, ImVec2 minimum, ImVec2 maximum, bool hover);
    std::filesystem::path project_root, previous_path;
    std::string scene_name, asset, snapshot_text, seed;
    bool enabled() const noexcept { return session != nullptr; }
    void bind(NaneServices services, const std::filesystem::path& root);
    void show(Action command) noexcept { action = command; }
    void draw(Frame& frame, RenderGui& gui, Renderer& renderer, SceneDocument& scene, FlyCamera& camera,
              const std::filesystem::path& scene_path, ScenePick selection);
    void shutdown() noexcept {
        session.reset();
        api = nullptr;
        image.reset();
    }
};
} // namespace nane::team
