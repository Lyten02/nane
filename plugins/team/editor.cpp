#include "host.hpp"
#include "drop.hpp"
#include <algorithm>
#include <cmath>

namespace nane::team {
void Host::pin_menu(const Pin& pin) {
    ImGui::TextDisabled("%s", pin.title.c_str());
    if (ImGui::MenuItem("Open Canvas")) {
        seed = pin.id;
        show(Action::record);
    }
    if (ImGui::MenuItem("Remove from scene")) {
        seed = pin.id;
        show(Action::remove_placement);
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Delete Canvas...")) {
        seed = pin.id;
        show(Action::delete_canvas);
    }
}
void Host::hierarchy(std::string_view filter) {
    bool first = true;
    for (const auto& pin : api->pins(*session)) {
        if (pin.scene != scene_name || !pin.title.contains(filter)) continue;
        if (first) {
            first = false;
            if (!ImGui::CollapsingHeader("Canvases", ImGuiTreeNodeFlags_DefaultOpen)) break;
        }
        ImGui::PushID(pin.id.c_str());
        if (ImGui::Selectable(pin.title.c_str())) {
            seed = pin.id;
            show(Action::record);
        }
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload(uid_payload, pin.id.c_str(), pin.id.size() + 1);
            ImGui::TextUnformatted(pin.title.c_str());
            ImGui::EndDragDropSource();
        }
        if (ImGui::BeginPopupContextItem()) {
            pin_menu(pin);
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
}
// A Canvas is editor metadata. Project its saved world anchor every frame without
// inserting a dummy game entity or holding any scene handles after a scene change.
bool Host::draw_pins(const glm::mat4& vp, ImVec2 lo, ImVec2 hi, bool hover) {
    const auto pins = api->pins(*session);
    if (pins.empty()) return false;
    auto* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(lo, hi, true);
    const auto mouse = ImGui::GetMousePos();
    bool hit = false;
    for (const auto& pin : pins) {
        if (pin.scene != scene_name) continue;
        const auto& a = pin.anchor;
        const auto clip = vp * glm::vec4(a[0], a[1], a[2], 1);
        if (!(clip.w > 0 && clip.z >= 0 && clip.z <= clip.w && std::abs(clip.x) <= clip.w &&
              std::abs(clip.y) <= clip.w))
            continue;
        const float x = lo.x + (hi.x - lo.x) * (.5F + .5F * clip.x / clip.w);
        const float y = lo.y + (hi.y - lo.y) * (.5F - .5F * clip.y / clip.w);
        const float height = ImGui::GetTextLineHeight() + 10;
        const float width = std::min(194.F, ImGui::CalcTextSize(pin.title.c_str()).x + 38);
        const float left = std::clamp(x - width * .5F, lo.x, std::max(lo.x, hi.x - width));
        const float top = y - height - 14 < lo.y ? y + 14 : y - height - 14;
        const ImVec2 min{left, top}, max{left + width, top + height};
        const bool over = hover && !hit &&
                          ((mouse.x >= min.x && mouse.x <= max.x && mouse.y >= min.y && mouse.y <= max.y) ||
                           (std::abs(mouse.x - x) <= 7 && std::abs(mouse.y - y) <= 7));
        const auto color = over ? IM_COL32(255, 223, 126, 255) : IM_COL32(87, 224, 200, 255);
        draw->AddLine({x, y}, {x, top < y ? max.y : min.y}, color, 1.5F);
        draw->AddCircleFilled({x, y}, 5, IM_COL32(10, 28, 39, 255));
        draw->AddCircle({x, y}, 5, color, 12, 2);
        draw->AddRectFilled(min, max, IM_COL32(15, 30, 39, 246), 5);
        draw->AddRect(min, max, color, 5);
        draw->AddRect({left + 8, top + 7}, {left + 21, top + height - 7}, color, 2);
        draw->AddLine({left + 11, top + height - 10}, {left + 18, top + 10}, color, 1.5F);
        draw->PushClipRect(min, max, true);
        draw->AddText({left + 28, top + 5}, IM_COL32_WHITE, pin.title.c_str());
        draw->PopClipRect();
        ImGui::PushID(pin.id.c_str());
        if (over) {
            hit = true;
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::SetTooltip("Canvas  /  %s\nClick to open   Right-click for options", pin.title.c_str());
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                seed = pin.id;
                show(Action::record);
            }
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("CanvasOptions");
        }
        if (ImGui::BeginPopup("CanvasOptions")) {
            pin_menu(pin);
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    draw->PopClipRect();
    return hit;
}
} // namespace nane::team
