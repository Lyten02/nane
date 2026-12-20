#include "editor_thumbnails.hpp"
#include <nane/ui_kit.hpp>
#include <algorithm>
#include <cstdio>

namespace {
bool widgets() {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {800, 600};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    nane::EditorUiKit kit;
    kit.initialize();
    const float regular = ImGui::GetStyle().FramePadding.y;
    bool valid = true;
    for (const bool compact : {false, true, false}) {
        kit.set_compact(compact);
        valid &= kit.compact() == compact;
        valid &= (ImGui::GetStyle().FramePadding.y < regular) == compact;
        ImGui::NewFrame();
        ImGui::SetNextWindowSize({380, 440});
        if (ImGui::Begin("Widget test")) {
            kit.brand_lockup("Studio");
            const float width = ImGui::GetContentRegionAvail().x;
            valid &= !kit.action_button("button", nane::EditorIcon::play, "Play",
                nane::EditorButtonStyle::primary, false, false, {-1, 0});
            valid &= ImGui::GetItemRectSize().x == width;
            const auto entry = kit.asset_row("tile", nane::EditorIcon::model, "Model", "Mesh", true, 112);
            valid &= !entry.activated && ImGui::GetItemRectSize().x == 112;
            const auto folder = kit.hierarchy_row("tree", nane::EditorIcon::folder,
                "Hierarchy", 0, true, true, false, true);
            valid &= !folder.selected && !folder.expansion_toggled;
        }
        ImGui::End();
        ImGui::Render();
        valid &= ImGui::GetDrawData()->TotalVtxCount > 0;
    }
#ifdef NANE_UI_KIT_DESKTOP
    kit.use_desktop_style();
    valid &= kit.compact() && ImGui::GetStyle().FrameRounding == 0.F;
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({400, 320});
    if (ImGui::Begin("Studio widgets")) {
        int count = 3;
        float length = 1.5F;
        valid &= !kit.parameter("Count", count, 1, 8);
        valid &= !kit.parameter("Length", length, .5F, 4.F);
        valid &= !kit.parameter("Fixed", count, 3, 3);
        valid &= count == 3 && length == 1.5F;
        kit.orientation_marker({130.F, 160.F}, {{{1,0},{0,-1},{0,0}}});
    }
    ImGui::End();
    ImGui::Render();
    valid &= ImGui::GetDrawData()->TotalVtxCount > 0;
#endif
    kit.shutdown();
    ImGui::DestroyContext();
    return valid;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2 || !widgets()) {
        std::fputs("UI kit widget contract failed\n", stderr);
        return 1;
    }
    const nane::thumbnails::Request request{12, argv[1],
        {{0, "missing.naneasset.json"}, {63, "lighting-submeshes/triangles.naneasset.json"}}};
    const auto atlas = nane::thumbnails::prepare(request, {});
    if (atlas.revision != 12 || !atlas.pixels.valid() || atlas.populated != (std::uint64_t{1} << 63)) {
        std::fputs("Model thumbnail preparation failed\n", stderr);
        return 1;
    }
    std::stop_source stop;
    stop.request_stop();
    return nane::thumbnails::prepare(request, stop.get_token()).populated != 0;
}
