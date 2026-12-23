#include "punctual_light.hpp"
#include "camera_projection.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>

namespace nane {

glm::vec2 clustered_light_depth_range(
    std::span<const GpuPunctualLight> lights, const glm::mat4& view) noexcept {
    const glm::vec3 forward{-view[0][2], -view[1][2], -view[2][2]};
    const glm::vec3 abs_forward = glm::abs(forward);
    float nearest = camera_far;
    float farthest = camera_near;
    for (const auto& light : lights) {
        const glm::vec3 position{light.position_range};
        const float depth = glm::dot(forward, position) - view[3][2];
        // CPU and GPU can round the view transform differently at large world coordinates.
        const float magnitude = glm::dot(abs_forward, glm::abs(position)) + std::abs(view[3][2]);
        if (!std::isfinite(magnitude)) {
            return {camera_near, camera_far};
        }
        const float radius = light.position_range.w +
            8.0F * std::numeric_limits<float>::epsilon() * magnitude;
        if (depth + radius >= camera_near && depth - radius <= camera_far) {
            nearest = std::min(nearest, depth - radius);
            farthest = std::max(farthest, depth + radius);
        }
    }
    // Keep the logarithmic interval wide enough for small lights far from the camera.
    nearest = std::max(camera_near, nearest * 0.99F);
    farthest = std::min(camera_far, farthest * 1.01F);
    return nearest < farthest ? glm::vec2{nearest, farthest} : glm::vec2{camera_near, camera_far};
}

bool valid_punctual_light(const PunctualLight& light, const PunctualLightType type) noexcept {
    const bool color_valid = std::isfinite(light.color.x) && std::isfinite(light.color.y) &&
                             std::isfinite(light.color.z) &&
                             glm::all(glm::greaterThanEqual(light.color, glm::vec3(0.0F))) &&
                             glm::all(glm::lessThanEqual(light.color, glm::vec3(1.0F)));
    const bool shared_valid = color_valid && std::isfinite(light.intensity_candela) &&
                              light.intensity_candela >= 0.0F &&
                              light.intensity_candela <= 1'000'000.0F &&
                              std::isfinite(light.range) && light.range >= 0.05F &&
                              light.range <= 1'000.0F;
    if (!shared_valid || type == PunctualLightType::point) return shared_valid;
    return std::isfinite(light.inner_cone_degrees) &&
           std::isfinite(light.outer_cone_degrees) && light.inner_cone_degrees >= 0.0F &&
           light.inner_cone_degrees < light.outer_cone_degrees &&
           light.outer_cone_degrees <= 90.0F;
}

float punctual_distance_attenuation(const float distance, const float range) noexcept {
    if (!std::isfinite(distance) || !std::isfinite(range) || distance < 0.0F || range <= 0.0F ||
        distance >= range)
        return 0.0F;
    const float ratio = distance / range;
    const float ratio_squared = ratio * ratio;
    const float cutoff = std::max(1.0F - ratio_squared * ratio_squared, 0.0F);
    const float distance_squared = std::max(
        distance * distance, punctual_light_minimum_distance * punctual_light_minimum_distance);
    return cutoff / distance_squared;
}

float punctual_spot_attenuation(const float cosine, const float inner_cone_degrees,
                                const float outer_cone_degrees) noexcept {
    if (!std::isfinite(cosine) || !std::isfinite(inner_cone_degrees) ||
        !std::isfinite(outer_cone_degrees) || inner_cone_degrees < 0.0F ||
        inner_cone_degrees >= outer_cone_degrees || outer_cone_degrees > 90.0F)
        return 0.0F;
    const float inner = std::cos(glm::radians(inner_cone_degrees));
    const float outer = std::cos(glm::radians(outer_cone_degrees));
    const float scale = 1.0F / std::max(inner - outer, 0.001F);
    const float value = std::clamp(cosine * scale - outer * scale, 0.0F, 1.0F);
    return value * value;
}

bool set_punctual_light_pose(
    GpuPunctualLight& light, glm::vec3 position, glm::vec3 forward) noexcept {
    const float squared = glm::dot(forward, forward);
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z) ||
        !std::isfinite(squared) || squared <= 1.0e-12F) return false;
    light.position_range = glm::vec4(position, light.position_range.w);
    light.direction_type = glm::vec4(forward * glm::inversesqrt(squared), light.direction_type.w);
    return true;
}

bool make_gpu_punctual_light(
    const PunctualLight& light, const PunctualLightType type,
    const glm::mat4& world_transform, GpuPunctualLight& output) noexcept {
    if (!valid_punctual_light(light, type)) return false;
    for (glm::length_t column = 0; column < 4; ++column)
        for (glm::length_t row = 0; row < 4; ++row)
            if (!std::isfinite(world_transform[column][row])) return false;
    float scale = 0.0F, offset = 0.0F;
    if (type == PunctualLightType::spot) {
        const float inner = std::cos(glm::radians(light.inner_cone_degrees));
        const float outer = std::cos(glm::radians(light.outer_cone_degrees));
        scale = 1.0F / std::max(inner - outer, 0.001F);
        offset = -outer * scale;
    }
    GpuPunctualLight packed{
        .position_range = glm::vec4(0, 0, 0, light.range),
        .direction_type = glm::vec4(0, 0, 0, GpuPunctualLight::type_tag(type == PunctualLightType::spot, light.voxel_gi)),
        .color_intensity = glm::vec4(light.color, light.intensity_candela),
        .spot_scale_offset = glm::vec4(scale, offset, light.night_only ? 1.0F : 0.0F,
                                      type == PunctualLightType::spot && light.cast_shadows ? -2.F : 0.F),
    };
    if (!set_punctual_light_pose(packed, glm::vec3(world_transform[3]), -glm::vec3(world_transform[2]))) return false;
    output = packed;
    return true;
}

} // namespace nane
