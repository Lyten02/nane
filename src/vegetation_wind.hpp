#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>

namespace nane {

// Coefficients live in the existing material wind lanes. A tree has one local
// height interval for the trunk, cutouts, all geometry LODs and the far shell.
[[nodiscard]] inline glm::vec4 canopy_profile(float low, float high) noexcept {
    const float height = high - low;
    if (!std::isfinite(height) || height < 0.1F) return {};
    const float base = std::clamp(0.F, low, low + height * 0.15F);
    const float span = high - base;
    const float flex = std::lerp(0.105F, 0.043F, glm::smoothstep(1.F, 6.F, span));
    return {base, 1.F / span, span * flex, 2.F};
}

// Integrate speed rather than multiplying elapsed session time by a new
// frequency. The provider's periodic clock remains continuous on speed edits.
[[nodiscard]] inline float wind_clock_rate(float speed) noexcept {
    return std::sqrt(std::clamp(speed * (1.F / 16.F), 0.F, 4.F));
}

[[nodiscard]] inline float wind_force(float speed) noexcept {
    return std::clamp(speed * (1.F / 32.F), 0.F, 1.F);
}

// Dot with a world-space root to get world metres per render pixel. This
// projection includes camera zoom and render scale and excludes temporal jitter.
[[nodiscard]] inline glm::vec4 wind_pixel_plane(
    const glm::mat4& vp, float projection_y, float height) noexcept {
    const float focal = std::max(0.5F * height * std::abs(projection_y), 1.e-5F);
    return glm::vec4(vp[0].w, vp[1].w, vp[2].w, vp[3].w) / focal;
}

[[nodiscard]] inline float wind_shadow_texel(const glm::mat4& light, float clip_texel) noexcept {
    const glm::vec3 row(light[0].x, light[1].x, light[2].x);
    return clip_texel / std::max(glm::length(row), 1.e-6F);
}

// World-space upper bounds, accumulated only when rebuilding a scene.
// The velocity budget is per second of the integrated, unwrapped wind clock.
struct WindBounds {
    float canopy = 0.F;
    float grass = 0.F;
    float grass_velocity = 0.F;

    [[nodiscard]] bool shadow_due(float force, float texel, double age) const noexcept {
        if (force <= 0.F || age <= 0.) return false;
        const float blades = std::min(force * 2.F, 1.F);
        const float reach = std::max(canopy * force, grass * blades);
        // Same dead zone as shadow geometry. A static tile is never invalidated
        // for a wave which cannot move a caster on this grid.
        if (reach <= texel * 0.35F) return false;
        // Canopy gusts and branch ripple together change by < 1.4 amplitudes/s.
        const float velocity = std::max(canopy * force * 1.4F, grass_velocity * blades);
        return age * velocity >= 0.20 * texel;
    }
};

} // namespace nane
