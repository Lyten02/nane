#include "scene_transform.hpp"

#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

namespace nane {
bool finite_scene_transform(
    const SceneTransform& transform) noexcept {
    const auto finite_vec3 = [](const glm::vec3 value) noexcept {
        return std::isfinite(value.x) && std::isfinite(value.y) &&
            std::isfinite(value.z);
    };
    return finite_vec3(transform.translation) &&
        finite_vec3(transform.rotation_degrees) &&
        finite_vec3(transform.scale) &&
        transform.scale.x > 0.0F && transform.scale.y > 0.0F &&
        transform.scale.z > 0.0F;
}

namespace {
[[nodiscard]] bool finite_matrix(const glm::mat4& matrix) noexcept {
    for (glm::length_t column = 0; column < 4; ++column) {
        for (glm::length_t row = 0; row < 4; ++row) {
            if (!std::isfinite(matrix[column][row])) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] std::optional<SceneTransform> decompose_transform(
    const glm::mat4& matrix) noexcept {
    if (!finite_matrix(matrix)) {
        return std::nullopt;
    }
    constexpr float affine_epsilon = 1.0e-4F;
    if (std::abs(matrix[0][3]) > affine_epsilon ||
        std::abs(matrix[1][3]) > affine_epsilon ||
        std::abs(matrix[2][3]) > affine_epsilon ||
        std::abs(matrix[3][3] - 1.0F) > affine_epsilon) {
        return std::nullopt;
    }
    const glm::vec3 column_x(matrix[0]);
    const glm::vec3 column_y(matrix[1]);
    const glm::vec3 column_z(matrix[2]);
    glm::vec3 scale{
        glm::length(column_x),
        glm::length(column_y),
        glm::length(column_z),
    };
    constexpr float minimum_scale = 0.0001F;
    if (scale.x < minimum_scale || scale.y < minimum_scale ||
        scale.z < minimum_scale) {
        return std::nullopt;
    }
    const glm::vec3 axis_x = column_x / scale.x;
    const glm::vec3 raw_y = column_y / scale.y;
    const glm::vec3 orthogonal_y = raw_y - axis_x * glm::dot(axis_x, raw_y);
    const float orthogonal_y_length = glm::length(orthogonal_y);
    if (!std::isfinite(orthogonal_y_length) ||
        orthogonal_y_length <= affine_epsilon) {
        return std::nullopt;
    }
    const glm::vec3 axis_y = orthogonal_y / orthogonal_y_length;
    glm::vec3 axis_z = glm::cross(axis_x, axis_y);
    const float axis_z_length = glm::length(axis_z);
    if (!std::isfinite(axis_z_length) ||
        axis_z_length <= affine_epsilon) {
        return std::nullopt;
    }
    axis_z /= axis_z_length;
    if (glm::dot(axis_z, column_z) < 0.0F) {
        return std::nullopt;
    }
    const glm::mat3 rotation(axis_x, axis_y, axis_z);
    const glm::quat orientation = glm::normalize(glm::quat_cast(rotation));
    SceneTransform transform{
        .translation = glm::vec3(matrix[3]),
        .rotation_degrees = glm::degrees(glm::eulerAngles(orientation)),
        .scale = scale,
    };
    transform.rotation_degrees.x = std::remainder(
        transform.rotation_degrees.x, 360.0F);
    transform.rotation_degrees.y = std::remainder(
        transform.rotation_degrees.y, 360.0F);
    transform.rotation_degrees.z = std::remainder(
        transform.rotation_degrees.z, 360.0F);
    if (!finite_scene_transform(transform) ||
        transform.scale.x < minimum_scale ||
        transform.scale.y < minimum_scale ||
        transform.scale.z < minimum_scale) {
        return std::nullopt;
    }
    return transform;
}

} // namespace

glm::mat4 scene_transform_matrix(
    const SceneTransform& transform) noexcept {
    const glm::quat rotation = glm::normalize(
        glm::quat(glm::radians(transform.rotation_degrees)));
    return glm::translate(
               glm::mat4(1.0F), transform.translation) *
        glm::mat4_cast(rotation) *
        glm::scale(glm::mat4(1.0F), transform.scale);
}

std::optional<glm::mat4> scene_world_matrix(
    const SceneDocument& scene,
    SceneNodeId id) noexcept {
    if (!scene.valid(id)) {
        return std::nullopt;
    }
    glm::mat4 world(1.0F);
    std::uint32_t traversed = 0U;
    for (; id && traversed < max_scene_nodes;
         id = scene.parent(id), ++traversed) {
        const auto node = scene.node(id);
        if (!node || !finite_scene_transform(node->get().transform)) {
            return std::nullopt;
        }
        world = scene_transform_matrix(node->get().transform) * world;
    }
    if (id || !finite_matrix(world)) {
        return std::nullopt;
    }
    return world;
}

std::optional<SceneTransform> scene_local_transform_from_world(
    const SceneDocument& scene,
    const SceneNodeId id,
    const glm::mat4& world_matrix) noexcept {
    if (!scene.valid(id) || !finite_matrix(world_matrix)) {
        return std::nullopt;
    }
    glm::mat4 local = world_matrix;
    const SceneNodeId parent = scene.parent(id);
    if (parent) {
        const auto parent_world = scene_world_matrix(scene, parent);
        if (!parent_world) {
            return std::nullopt;
        }
        const float determinant = glm::determinant(*parent_world);
        if (!std::isfinite(determinant) ||
            std::abs(determinant) <= std::numeric_limits<float>::epsilon()) {
            return std::nullopt;
        }
        local = glm::inverse(*parent_world) * world_matrix;
    }
    return decompose_transform(local);
}

} // namespace nane
