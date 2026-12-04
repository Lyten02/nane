#pragma once

#include "scene_transform.hpp"

#include <imgui.h>

namespace nane {

struct WhiteBoxOptions {
    std::string_view shape;
    std::optional<glm::vec3> size;
    std::optional<glm::vec3> tint;
    int rotation_degrees = 0;
    int steps = 8;
};

class WhiteBoxTool final {
public:
    [[nodiscard]] static std::optional<WhiteBoxTool> from_preset(
        const WhiteBoxOptions& options, std::string& error);
    bool open = false;
    void draw_panel(bool editable);
    [[nodiscard]] bool placing() const noexcept { return open && placing_; }
    void cancel() noexcept { placing_ = false; }
    [[nodiscard]] std::optional<glm::vec3> placement(
        glm::vec3 origin, glm::vec3 direction, float max_distance) const noexcept;
    void preview(glm::vec3 base, const glm::mat4& view_projection, ImVec2 min, ImVec2 max) const;
    [[nodiscard]] SceneNodeId create(SceneDocument& scene, glm::vec3 base) const;

private:
    enum Shape { block, floor, wall, ramp, stairs };
    [[nodiscard]] int part_count() const noexcept { return shape_ == stairs ? steps_ : 1; }
    [[nodiscard]] SceneTransform part(int index) const noexcept;
    [[nodiscard]] SceneTransform world_part(glm::vec3 base, SceneTransform local) const noexcept;

    int shape_ = block;
    glm::vec3 dimensions_{2, 2, 2};
    glm::vec3 tint_{0.76F, 0.80F, 0.81F};
    int steps_ = 8;
    int quarter_turns_ = 0;
    float elevation_ = 0.0F;
    int snap_ = 2;
    bool placing_ = false;
};

} // namespace nane
