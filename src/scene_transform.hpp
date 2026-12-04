#pragma once

#include "scene_document.hpp"
#include <glm/mat4x4.hpp>
#include <optional>

namespace nane {
[[nodiscard]] bool finite_scene_transform(const SceneTransform& transform) noexcept;

[[nodiscard]] glm::mat4 scene_transform_matrix(
    const SceneTransform& transform) noexcept;

// Computes authored world space without relying on renderer-owned caches.
// The hierarchy is bounded by max_scene_nodes, so a corrupt chain cannot loop.
[[nodiscard]] std::optional<glm::mat4> scene_world_matrix(
    const SceneDocument& scene,
    SceneNodeId id) noexcept;

// Converts a manipulated world matrix back to the selected node's local TRS.
[[nodiscard]] std::optional<SceneTransform>
    scene_local_transform_from_world(
        const SceneDocument& scene,
        SceneNodeId id,
        const glm::mat4& world_matrix) noexcept;

} // namespace nane
