#include "editor_hierarchy.hpp"
#include "editor_panels.hpp"
#include "editor_thumbnails.hpp"
#include <nane/ui_kit.hpp>
#include <algorithm>
#include <cstdio>

namespace {
bool hierarchy_clicks(const nane::EditorUiKit& kit) {
    auto& io = ImGui::GetIO();
    ImVec2 eye{}, label{}, arrow{};
    bool visible = true;
    const auto frame = [&](ImVec2 mouse, bool down) {
        io.AddMousePosEvent(mouse.x, mouse.y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({450, 40});
        ImGui::SetNextWindowSize({280, 120});
        ImGui::Begin("Hierarchy input");
        const auto input = nane::hierarchy_row_input(kit.hierarchy_row(
            "node", nane::EditorIcon::folder, "Folder", 0, true, true, false, visible));
        const auto left = ImGui::GetItemRectMin();
        const float y = left.y + ImGui::GetItemRectSize().y * 0.5F;
        eye = {ImGui::GetItemRectMax().x - 10.F, y};
        label = {left.x + 55.F, y};
        arrow = {left.x + 12.F, y};
        if (input.visibility_toggled) visible = !visible;
        ImGui::End();
        ImGui::Render();
        return input;
    };

    frame({}, false);
    for (const bool expected : {false, true}) {
        const auto press = frame(eye, true);
        const auto release = frame(eye, false);
        if (!press.eye_hovered || press.allow_drag || press.visibility_toggled ||
            !release.visibility_toggled || release.selected || release.expansion_toggled ||
            visible != expected) return false;
    }
    frame(eye, true);
    if (frame(label, true).allow_drag || frame(label, false).selected) return false;
    if (!frame(label, true).allow_drag || frame(eye, false).visibility_toggled) return false;
    frame(label, true);
    const auto select = frame(label, false);
    frame(arrow, true);
    const auto expand = frame(arrow, false);
    return select.selected && !select.expansion_toggled && !expand.selected &&
           expand.expansion_toggled && !select.visibility_toggled && !expand.visibility_toggled;
}

bool extensions() {
    int count = 0;
    const auto draw = [](void* user,const NaneEditorUiV1* ui) {
        ++*static_cast<int*>(user);
        ui->heading("Plugin settings");
        int value = 0;
        ui->toggle("Enabled",&value);
    };
    const NaneEditorPanelV1 a{"Weather",nullptr,&count,draw}, b{"Inspector","Physics",&count,draw};
    const NaneService services[]{
        {NANE_EDITOR_PANEL_PREFIX "test.a",1,sizeof(a),&a},
        {NANE_EDITOR_PANEL_PREFIX "test.b",1,sizeof(b),&b},
        {NANE_EDITOR_PANEL_PREFIX "bad",2,sizeof(a),&a},
        {NANE_EDITOR_PANEL_PREFIX "short",1,1,&a}};
    const NaneServices plugin{services,nullptr,[](const void* tables,uint32_t i) {
        return i < 4 ? static_cast<const NaneService*>(tables)+i : nullptr;
    }};
    ImGui::NewFrame();
    {
        nane::editor_panels::Scope scope(plugin,plugin);
        nane::editor_panels::begin("Weather");
        ImGui::End();
        if (nane::editor_panels::begin("Inspector") && ImGui::BeginTabBar("Components")) {
            if (nane::editor_panels::begin_tab("Inspector","Physics")) ImGui::EndTabItem();
            ImGui::EndTabBar();
        }
        ImGui::End();
        nane::editor_panels::begin("Unrelated");
        ImGui::End();
    }
    ImGui::Render();
    return count == 4 && !ImGui::GetIO().UserData;
}

bool widgets() {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {800, 600};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    nane::EditorUiKit kit;
    kit.initialize();
    const float regular = ImGui::GetStyle().FramePadding.y;
    bool valid = extensions();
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
        valid &= hierarchy_clicks(kit);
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
