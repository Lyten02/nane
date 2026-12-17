#pragma once
#include "host.hpp"
namespace nane::team {
struct Dev {
    Host ui;
    std::filesystem::path path;
    std::unique_ptr<RenderGui> gui;
    ScenePick selection;
    std::optional<glm::vec2> clicked;
    std::uint64_t token{};
    bool active{}, captured{}, paused{}, waiting{};
    bool eligible(Renderer& renderer, const std::filesystem::path& root);
    void start(SDL_Window* window, Renderer& renderer);
    void event(const SDL_Event& e);
    bool pick(Renderer& renderer, const SceneDocument& scene, glm::vec2 uv);
    ImDrawData* draw(Renderer& renderer, SceneDocument& scene, FlyCamera& camera);
    void shutdown(Renderer& renderer) noexcept;
};
} // namespace nane::team
