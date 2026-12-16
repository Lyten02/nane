#pragma once

#include <array>
#include <cmath>
#include <glm/glm.hpp>

namespace nane {
inline constexpr std::array<float, 5> shadow_split_depths{0.1F, 12, 32, 80, 192};
inline constexpr float shadow_caster_padding = 192.0F;

// Preserve the exact texel grid while the previous ortho projection covers
// the whole receiver slice. This changes projection placement only. Casters,
// wind, animation and light changes still invalidate the atlas as usual.
inline void retain_covered_shadow_cascades(
    std::array<glm::mat4, 4>& next, const std::array<glm::mat4, 4>& previous,
    const glm::mat4& view, float aspect, float fov_degrees, unsigned tile_resolution) noexcept {
    if (!(fov_degrees >= 10 && fov_degrees <= 140 && aspect > 0) || tile_resolution <= 8)
        return;
    const auto camera = glm::inverse(view);
    const float tangent = std::tan(glm::radians(fov_degrees) * 0.5F);
    // The comparison filter requires two texels. Leave one more for jitter.
    const float edge = 1.0F - 6.0F / static_cast<float>(tile_resolution);
    for (unsigned i = 0; i < next.size(); ++i) {
        const auto& old = previous[i];
        if (next[i] == old || next[i][0] != old[0] || next[i][1] != old[1] || next[i][2] != old[2])
            continue;
        const auto m = old * camera;
        // Project the two frustum rectangles. Extremes of an affine map over
        // their convex hull occur on one of these rectangles' eight corners.
        const auto half_size = tangent * (aspect * glm::abs(glm::vec3(m[0])) + glm::abs(glm::vec3(m[1])));
        const float padding = shadow_caster_padding * glm::length(glm::vec3(old[0][2], old[1][2], old[2][2]));
        const auto covered = [&](float depth) {
            const auto center = glm::vec3(m[3]) - depth * glm::vec3(m[2]);
            const auto extent = depth * half_size;
            return std::abs(center.x) + extent.x <= edge && std::abs(center.y) + extent.y <= edge &&
                   center.z - extent.z >= padding && center.z + extent.z <= 1.0F - padding;
        };
        if (covered(i ? 0.9F * shadow_split_depths[i] : shadow_split_depths[0]) &&
            covered(shadow_split_depths[i + 1]))
            next[i] = old;
    }
}
} // namespace nane
