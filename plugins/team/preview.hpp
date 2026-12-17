#pragma once
#include "render_gui.hpp"

namespace nane::team {
// One visible attachment per panel. Upload waits on a graphics queue fence,
// so all earlier uses of the previous texture have retired before replacement.
struct Preview {
    RenderPreview texture;
    std::string name;
    void reset() noexcept {
        texture.destroy(true);
        name.clear();
    }
    template <class Gui>
    ImTextureID get(Gui& gui, const char* key, int w, int h, const unsigned char* pixels) noexcept try {
        if (!pixels) return name == key ? texture.imgui_id() : 0;
        IconRgbaImage img;
        img.width = static_cast<unsigned>(w);
        img.height = static_cast<unsigned>(h);
        img.pixels.assign(pixels, pixels + std::size_t(w) * h * 4);
        RenderPreview next;
        std::string error;
        if (!gui.upload(next, img, "Team screenshot", error)) return 0;
        reset();
        texture = std::move(next);
        name = key;
        return texture.imgui_id();
    } catch (...) {
        return 0;
    }
};
} // namespace nane::team
