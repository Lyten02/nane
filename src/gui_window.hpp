#pragma once
#include "render_gui.hpp"

namespace nane {

// Lightweight presentation for tools that draw only an ImGui frame.
class GuiWindow final {
public:
    enum class Resize { deferred, ready, format_changed };
    GuiWindow();
    ~GuiWindow();
    void initialize(SDL_Window* window, bool validation, PresentPreference mode);
    void initialize_gui();
    void shutdown_gui() noexcept;
    [[nodiscard]] bool wait_idle() const noexcept;
    void shutdown() noexcept;
    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] Resize resize();
    [[nodiscard]] bool begin_frame();
    // Returns true when presentation needs a resize.
    [[nodiscard]] bool end_frame(ImDrawData* draw_data, std::array<float, 4> clear);
    [[nodiscard]] bool upload(RenderPreview& preview, const IconRgbaImage& image,
                              std::string_view label, std::string& error);
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace nane
