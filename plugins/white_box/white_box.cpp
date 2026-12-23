#include "white_box.hpp"
#include "editor_panels.hpp"

#include <glm/trigonometric.hpp>

#include <array>
#include <algorithm>
#include <cmath>
#include <string>

namespace nane {
namespace {
constexpr std::array shapes{"Block", "Floor", "Wall", "Ramp", "Stairs"};
constexpr std::array<std::string_view, 5> tokens{"block", "floor", "wall", "ramp", "stairs"};
constexpr auto presets = std::to_array<glm::vec3>({{2, 2, 2}, {8, 0.25F, 8}, {6, 3, 0.25F}, {3, 2, 5}, {3, 2, 4}});
constexpr std::array increments{0.0F, 0.25F, 0.5F, 1.0F, 2.0F};
constexpr std::array snap_labels{"Off", "0.25 m", "0.5 m", "1 m", "2 m"};
constexpr std::array rotations{"0 deg", "90 deg", "180 deg", "270 deg"};
}

std::optional<WhiteBoxTool> WhiteBoxTool::from_preset(
    const WhiteBoxOptions& options, std::string& error) {
    const auto it = std::ranges::find(tokens, options.shape);
    if (it == tokens.end()) {
        error = "Unknown White Box shape.";
        return std::nullopt;
    }
    WhiteBoxTool brush;
    brush.shape_ = static_cast<int>(it - tokens.begin());
    brush.dimensions_ = options.size.value_or(presets.at(brush.shape_));
    brush.tint_ = options.tint.value_or(brush.tint_);
    for (int axis = 0; axis < 3; ++axis) {
        if (!(brush.dimensions_[axis] >= 0.05F && brush.dimensions_[axis] <= 512.0F)) {
            error = "Each size must be between 0.05 and 512 metres.";
            return std::nullopt;
        }
        if (!(brush.tint_[axis] >= 0 && brush.tint_[axis] <= 1)) {
            error = "Tint channels must be between zero and one.";
            return std::nullopt;
        }
    }
    if (options.rotation_degrees < 0 || options.rotation_degrees > 270 || options.rotation_degrees % 90 != 0 ||
        options.steps < 2 || options.steps > 32) {
        error = "Use a quarter-turn rotation and a step count between 2 and 32.";
        return std::nullopt;
    }
    brush.quarter_turns_ = options.rotation_degrees / 90;
    brush.steps_ = options.steps;
    return brush;
}

void WhiteBoxTool::draw_panel(bool editable) {
    if (!open) return;
    if (!editable || (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape))) cancel();
    ImGui::SetNextWindowSize({320, 310}, ImGuiCond_FirstUseEver);
    if (editor_panels::begin("White Box", &open)) {
        ImGui::BeginDisabled(!editable);
        if (ImGui::Combo("Shape", &shape_, shapes.data(), static_cast<int>(shapes.size())))
            dimensions_ = presets.at(shape_);
        ImGui::DragFloat3("Size (X/Y/Z, m)", &dimensions_.x, 0.25F, 0.05F, 512.0F,
                          "%.2f", ImGuiSliderFlags_AlwaysClamp);
        if (shape_ == stairs)
            ImGui::SliderInt("Steps", &steps_, 2, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
        ImGui::Combo("Rotation", &quarter_turns_, rotations.data(), static_cast<int>(rotations.size()));
        ImGui::ColorEdit3("Surface tint", &tint_.x, ImGuiColorEditFlags_NoInputs);
        ImGui::Separator();
        ImGui::Combo("Placement snap", &snap_, snap_labels.data(), static_cast<int>(snap_labels.size()));
        ImGui::DragFloat("Base height (m)", &elevation_, 0.25F, -10000, 10000, "%.2f",
                         ImGuiSliderFlags_AlwaysClamp);
        ImGui::Checkbox("Place in Scene View", &placing_);
        if (placing_) ImGui::TextWrapped("Click the work plane to place a piece. Press Esc to finish.");
        ImGui::EndDisabled();
    }
    ImGui::End();
    if (!open) cancel();
}

std::optional<glm::vec3> WhiteBoxTool::placement(glm::vec3 origin, glm::vec3 direction,
                                                  float max_distance) const noexcept {
    if (std::abs(direction.y) < 0.00001F) return std::nullopt;
    const float distance = (elevation_ - origin.y) / direction.y;
    if (!(distance > 0 && distance <= max_distance)) return std::nullopt;
    glm::vec3 base = origin + distance * direction;
    base.y = elevation_;
    const float step = increments.at(snap_);
    if (step > 0) {
        // Snap the footprint edges so pieces with even and odd widths meet exactly.
        const float half_x = 0.5F * (quarter_turns_ % 2 ? dimensions_.z : dimensions_.x);
        const float half_z = 0.5F * (quarter_turns_ % 2 ? dimensions_.x : dimensions_.z);
        base.x = std::round((base.x - half_x) / step) * step + half_x;
        base.z = std::round((base.z - half_z) / step) * step + half_z;
    }
    return base;
}

SceneTransform WhiteBoxTool::part(int index) const noexcept {
    const float width = dimensions_.x, height = dimensions_.y, depth = dimensions_.z;
    SceneTransform result{};
    result.translation.y = height * 0.5F;
    result.scale = dimensions_ * 0.5F; // The engine cube extends from -1 to +1.
    if (shape_ == stairs) {
        const float run = depth / static_cast<float>(steps_);
        const float rise = height * static_cast<float>(index + 1) / static_cast<float>(steps_);
        result.scale = {width * 0.5F, rise * 0.5F, run * 0.5F};
        result.translation = {0, result.scale.y, depth * 0.5F - (static_cast<float>(index) + 0.5F) * run};
    } else if (shape_ == ramp) {
        const float length = std::hypot(height, depth);
        const float half_thickness = std::min(0.12F, height * 0.25F);
        result.rotation_degrees.x = glm::degrees(std::atan2(height, depth));
        result.scale = {width * 0.5F, half_thickness, length * 0.5F};
        // The walkable top starts at the work plane and ends exactly one rise above it.
        result.translation -= glm::vec3(0, depth / length, height / length) * half_thickness;
    }
    return result;
}

SceneTransform WhiteBoxTool::world_part(glm::vec3 base, SceneTransform local) const noexcept {
    for (int i = 0; i < quarter_turns_; ++i)
        local.translation = {local.translation.z, local.translation.y, -local.translation.x};
    local.translation += base;
    local.rotation_degrees.y = 90.0F * static_cast<float>(quarter_turns_);
    return local;
}

void WhiteBoxTool::preview(glm::vec3 base, const glm::mat4& view_projection, ImVec2 min, ImVec2 max) const {
    auto* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(min, max, true);
    for (int i = 0; i < part_count(); ++i) {
        const auto mvp = view_projection * scene_transform_matrix(world_part(base, part(i)));
        std::array<ImVec2, 8> pixels{};
        std::array<bool, 8> visible{};
        for (int k = 0; k < 8; ++k) {
            const glm::vec4 clip = mvp * glm::vec4(k & 1 ? 1 : -1, k & 2 ? 1 : -1, k & 4 ? 1 : -1, 1);
            if (clip.w <= 0.01F) continue;
            visible.at(k) = true;
            pixels.at(k) = {min.x + (max.x - min.x) * (0.5F + 0.5F * clip.x / clip.w),
                         min.y + (max.y - min.y) * (0.5F - 0.5F * clip.y / clip.w)};
        }
        for (int k = 0; k < 8; ++k) {
            for (int axis : {1, 2, 4}) {
                const int end = k | axis;
                if (end != k && visible.at(k) && visible.at(end))
                    draw->AddLine(pixels.at(k), pixels.at(end), IM_COL32(70, 218, 207, 220), 1.6F);
            }
        }
    }
    draw->PopClipRect();
}

SceneNodeId WhiteBoxTool::create(SceneDocument& scene, glm::vec3 base) const {
    const bool group = shape_ == stairs;
    if (static_cast<unsigned>(part_count() + int(group)) > max_scene_nodes - scene.size()) return {};
    const std::string name = std::string("White Box ") + shapes.at(shape_);
    const auto root = scene.create_node(name, group ? SceneNodeKind::folder : SceneNodeKind::cube);
    if (const auto root_node = scene.node(root); !root_node) {
        return {};
    } else if (group) {
        root_node->get().transform = world_part(base, {});
    }
    for (int i = 0; i < part_count(); ++i) {
        const auto id = group ? scene.create_node("Step " + std::to_string(i + 1), SceneNodeKind::cube, root) : root;
        const auto part_node = scene.node(id);
        if (!part_node) {
            static_cast<void>(scene.destroy_subtree(root));
            return {};
        }
        auto& node = part_node->get();
        node.transform = group ? part(i) : world_part(base, part(i));
        node.material.model = MaterialModel::prototype_grid;
        node.material.base_color = glm::vec4(tint_, 1);
        node.material.roughness = 0.87F;
    }
    scene.mark_content_changed();
    return root;
}
} // namespace nane
