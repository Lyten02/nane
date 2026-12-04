#include "audio_engine.hpp"
#include "audio_math.hpp"
#include <algorithm>
#include <numbers>

namespace nane {
using audio_detail::safe_normalize;
using audio_detail::sanitize_finite;

float compute_distance_attenuation(
    const AudioAttenuationModel model,
    const float distance,
    const float min_distance,
    const float max_distance,
    const float rolloff) noexcept {
    const float min_d = std::max(sanitize_finite(min_distance, 1.0F), 0.05F);
    const float max_d = std::max(sanitize_finite(max_distance, 35.0F), min_d);
    const float dist = std::max(sanitize_finite(distance, 0.0F), 0.0F);
    const float roll = std::clamp(sanitize_finite(rolloff, 1.0F), 0.01F, 16.0F);

    if (dist <= min_d) {
        return 1.0F;
    }
    if (dist >= max_d) {
        return 0.0F;
    }
    const float span = std::max(max_d - min_d, 1.0e-4F);
    const float u = std::clamp((dist - min_d) / span, 0.0F, 1.0F);
    const float boundary_taper = 1.0F - (u * u);

    switch (model) {
    case AudioAttenuationModel::linear:
        return std::clamp(1.0F - roll * u, 0.0F, 1.0F);
    case AudioAttenuationModel::exponential: {
        const float ratio = dist / min_d;
        return std::clamp(std::pow(ratio, -roll) * boundary_taper, 0.0F, 1.0F);
    }
    case AudioAttenuationModel::inverse_clamped:
    default: {
        const float inv = min_d / (min_d + roll * (dist - min_d));
        return std::clamp(inv * boundary_taper, 0.0F, 1.0F);
    }
    }
}

float compute_cone_attenuation(
    const glm::vec3& source_position,
    const glm::vec3& source_forward,
    const glm::vec3& listener_position,
    const float inner_cone_degrees,
    const float outer_cone_degrees,
    const float outer_cone_gain) noexcept {
    const float inner_deg =
        std::clamp(sanitize_finite(inner_cone_degrees, 360.0F), 0.0F, 360.0F);
    const float outer_deg = std::clamp(
        sanitize_finite(outer_cone_degrees, 360.0F), inner_deg, 360.0F);
    const float outer_gain =
        std::clamp(sanitize_finite(outer_cone_gain, 0.25F), 0.0F, 1.0F);
    if (inner_deg >= 359.9F) {
        return 1.0F;
    }
    const glm::vec3 to_listener = listener_position - source_position;
    const float len_sq = glm::dot(to_listener, to_listener);
    if (!std::isfinite(len_sq) || len_sq <= 1.0e-8F) {
        return 1.0F;
    }
    const glm::vec3 dir = to_listener * (1.0F / std::sqrt(len_sq));
    const glm::vec3 fwd =
        safe_normalize(source_forward, glm::vec3{0.0F, 0.0F, -1.0F});
    const float cos_theta = std::clamp(glm::dot(fwd, dir), -1.0F, 1.0F);
    const float angle_deg =
        std::acos(cos_theta) * (180.0F / std::numbers::pi_v<float>);
    const float half_inner = inner_deg * 0.5F;
    const float half_outer = outer_deg * 0.5F;
    if (angle_deg <= half_inner) {
        return 1.0F;
    }
    if (angle_deg >= half_outer) {
        return outer_gain;
    }
    const float t =
        (angle_deg - half_inner) / std::max(half_outer - half_inner, 1.0e-4F);
    return 1.0F + (outer_gain - 1.0F) * t;
}

float compute_doppler_pitch(
    const glm::vec3& source_position,
    const glm::vec3& source_velocity,
    const glm::vec3& listener_position,
    const glm::vec3& listener_velocity,
    const float doppler_scale) noexcept {
    const float scale =
        std::clamp(sanitize_finite(doppler_scale, 1.0F), 0.0F, 5.0F);
    if (scale <= 1.0e-4F) {
        return 1.0F;
    }
    const glm::vec3 src_to_listener = listener_position - source_position;
    const float dist_sq = glm::dot(src_to_listener, src_to_listener);
    if (!std::isfinite(dist_sq) || dist_sq <= 1.0e-6F) {
        return 1.0F;
    }
    const glm::vec3 axis = src_to_listener * (1.0F / std::sqrt(dist_sq));
    const glm::vec3 s_vel{
        sanitize_finite(source_velocity.x),
        sanitize_finite(source_velocity.y),
        sanitize_finite(source_velocity.z)};
    const glm::vec3 l_vel{
        sanitize_finite(listener_velocity.x),
        sanitize_finite(listener_velocity.y),
        sanitize_finite(listener_velocity.z)};

    constexpr float speed_of_sound_mps = 343.0F;
    const float max_radial = speed_of_sound_mps * 0.48F;
    const float v_l = std::clamp(glm::dot(l_vel, axis) * scale, -max_radial, max_radial);
    const float v_s = std::clamp(glm::dot(s_vel, axis) * scale, -max_radial, max_radial);
    const float shifted =
        (speed_of_sound_mps - v_l) / (speed_of_sound_mps - v_s);
    return std::clamp(shifted, 0.5F, 2.0F);
}

AudioReverbState evaluate_reverb_zones_at_listener(
    const glm::vec3& listener_position,
    const std::span<const std::pair<glm::vec3, AudioReverbZoneComponent>> zones) noexcept {
    AudioReverbState blended{};
    float total_weight = 0.0F;
    float weighted_decay = 0.0F;
    float weighted_damping = 0.0F;
    float max_wet = 0.0F;

    for (const auto& [center, raw_zone] : zones) {
        const AudioReverbZoneComponent zone =
            sanitize_audio_reverb_zone_component(raw_zone);
        if (!zone.enabled || zone.wet_level <= 0.0F) {
            continue;
        }
        const glm::vec3 delta = listener_position - center;
        const float dist_sq = glm::dot(delta, delta);
        if (!std::isfinite(dist_sq)) {
            continue;
        }
        const float dist = std::sqrt(std::max(dist_sq, 0.0F));
        if (dist >= zone.outer_radius) {
            continue;
        }
        float weight = 1.0F;
        if (dist > zone.inner_radius) {
            const float span =
                std::max(zone.outer_radius - zone.inner_radius, 1.0e-4F);
            const float t = std::clamp((dist - zone.inner_radius) / span, 0.0F, 1.0F);
            const float smooth = t * t * (3.0F - 2.0F * t);
            weight = 1.0F - smooth;
        }
        const float effective_wet = zone.wet_level * weight;
        if (effective_wet <= 1.0e-4F) {
            continue;
        }
        max_wet = std::max(max_wet, effective_wet);
        total_weight += effective_wet;
        weighted_decay += zone.decay_seconds * effective_wet;
        weighted_damping += zone.damping * effective_wet;
    }

    if (total_weight > 1.0e-4F) {
        blended.enabled = true;
        blended.wet_level = std::clamp(max_wet, 0.0F, 1.0F);
        blended.decay_seconds =
            std::clamp(weighted_decay / total_weight, 0.1F, 20.0F);
        blended.damping =
            std::clamp(weighted_damping / total_weight, 0.0F, 1.0F);
    }
    return blended;
}

} // namespace nane
