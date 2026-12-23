#pragma once

#include <nane/ui_kit.hpp>

namespace nane {

struct HierarchyRowInput {
    bool selected;
    bool expansion_toggled;
    bool eye_hovered;
    bool visibility_toggled;
    bool allow_drag;
};

[[nodiscard]] inline HierarchyRowInput hierarchy_row_input(const EditorTreeRowResult row) {
    // UI Kit 1.1 draws the eye in the last 18 px of one InvisibleButton.
    // Preserve that item's ID for drag/drop and the row context menu.
    const float eye_left = ImGui::GetItemRectMax().x - 18.0F;
    const auto& io = ImGui::GetIO();
    const bool hovered = io.MousePos.x >= eye_left && ImGui::IsItemHovered();
    const bool activated = row.selected || row.expansion_toggled;
    const bool from_eye = (activated || ImGui::IsItemActive()) &&
                          io.MouseClickedPos[ImGuiMouseButton_Left].x >= eye_left;
    return {
        .selected = row.selected && !from_eye && !hovered,
        .expansion_toggled = row.expansion_toggled && !from_eye && !hovered,
        .eye_hovered = hovered,
        .visibility_toggled = activated && from_eye && hovered,
        .allow_drag = !from_eye,
    };
}

} // namespace nane
