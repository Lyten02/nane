#pragma once
#include "renderer.hpp"
#include "icon_system.hpp"
#include <imgui.h>

namespace nane {

class RenderPreview final {
public:
    RenderPreview();
    ~RenderPreview();
    RenderPreview(RenderPreview&&) noexcept;
    RenderPreview& operator=(RenderPreview&&) noexcept;
    void destroy(bool gui_alive) noexcept;
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] ImTextureID imgui_id() const noexcept;
private:
    friend class RenderGui;
    friend class GuiWindow;
    struct State;
    std::unique_ptr<State> state_;
};

// One instance per ImGui context. The host releases registered textures before shutdown.
class RenderGui final {
public:
    RenderGui();
    ~RenderGui();
    [[nodiscard]] static bool initialize_platform(SDL_Window* window);
    [[nodiscard]] static bool supports_platform_viewports(const Renderer& renderer) noexcept;
    void initialize(Renderer& renderer, bool platform_viewports);
    void shutdown() noexcept;
    void new_frame();
    [[nodiscard]] bool requires_restart(const Renderer& renderer) const noexcept;
    [[nodiscard]] ImTextureID register_viewport(const Renderer& renderer);
    void unregister_texture(ImTextureID& texture) noexcept;
    [[nodiscard]] bool upload(RenderPreview& preview, const IconRgbaImage& image,
                              std::string_view label, std::string& error);
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace nane
