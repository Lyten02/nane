#pragma once
#include <glm/geometric.hpp>
#include <cmath>

namespace nane::audio_detail {
[[nodiscard]] inline float sanitize_finite(
    const float value,
    const float fallback = 0.0F) noexcept {
    return std::isfinite(value) ? value : fallback;
}

[[nodiscard]] inline glm::vec3 safe_normalize(
    const glm::vec3& v,
    const glm::vec3& fallback) noexcept {
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) {
        return fallback;
    }
    const float len_sq = glm::dot(v, v);
    if (len_sq <= 1.0e-8F) {
        return fallback;
    }
    return v * (1.0F / std::sqrt(len_sq));
}

} // namespace nane::audio_detail
