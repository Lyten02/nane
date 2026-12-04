#pragma once

#include "scene_uuid.hpp"

#include <glm/vec3.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace nane {

enum class ColliderShape : std::uint8_t {
    auto_bounds = 0U,
    box = 1U,
    sphere = 2U,
    capsule = 3U,
    convex_hull = 4U,
    triangle_mesh = 5U,
};

struct ColliderComponent {
    glm::vec3 center_offset{0.0F};
    glm::vec3 half_extents{1.0F, 1.0F, 1.0F};
    float radius = 0.5F;
    float half_height = 0.5F;
    std::uint32_t collision_layer = 1U;
    std::uint32_t collision_mask = 0xFFFFFFFFU;
    ColliderShape shape = ColliderShape::auto_bounds;
    bool enabled = true;
    bool is_trigger = false;

    friend bool operator==(
        const ColliderComponent&,
        const ColliderComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<ColliderComponent>);

inline constexpr float minimum_collider_dimension = 0.001F;
inline constexpr float maximum_collider_dimension = 100'000.0F;
inline constexpr float maximum_collider_offset = 100'000.0F;

[[nodiscard]] constexpr std::string_view to_token(
    const ColliderShape shape) noexcept {
    switch (shape) {
    case ColliderShape::auto_bounds: return "auto_bounds";
    case ColliderShape::box: return "box";
    case ColliderShape::sphere: return "sphere";
    case ColliderShape::capsule: return "capsule";
    case ColliderShape::convex_hull: return "convex_hull";
    case ColliderShape::triangle_mesh: return "triangle_mesh";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<ColliderShape> parse_collider_shape(
    const std::string_view token) noexcept {
    if (token == "auto_bounds") return ColliderShape::auto_bounds;
    if (token == "box") return ColliderShape::box;
    if (token == "sphere") return ColliderShape::sphere;
    if (token == "capsule") return ColliderShape::capsule;
    if (token == "convex_hull") return ColliderShape::convex_hull;
    if (token == "triangle_mesh") return ColliderShape::triangle_mesh;
    return std::nullopt;
}

enum class RigidBodyMotionType : std::uint8_t {
    dynamic = 0U,
    kinematic = 1U,
};

struct RigidBodyComponent {
    float mass = 10.0F;
    float linear_damping = 0.2F;
    float angular_damping = 0.4F;
    float restitution = 0.15F;
    float friction = 0.6F;
    float gravity_scale = 1.0F;
    RigidBodyMotionType motion_type = RigidBodyMotionType::dynamic;
    bool lock_rotation = false;
    bool enabled = true;

    friend bool operator==(
        const RigidBodyComponent&,
        const RigidBodyComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<RigidBodyComponent>);

inline constexpr float minimum_rigid_body_mass = 0.01F;
inline constexpr float maximum_rigid_body_mass = 1'000'000.0F;
inline constexpr float maximum_rigid_body_damping = 50.0F;
inline constexpr float maximum_rigid_body_friction = 4.0F;
inline constexpr float maximum_rigid_body_gravity_scale = 10.0F;

[[nodiscard]] constexpr std::string_view to_token(
    const RigidBodyMotionType motion_type) noexcept {
    switch (motion_type) {
    case RigidBodyMotionType::dynamic: return "dynamic";
    case RigidBodyMotionType::kinematic: return "kinematic";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<RigidBodyMotionType>
parse_rigid_body_motion_type(const std::string_view token) noexcept {
    if (token == "dynamic") return RigidBodyMotionType::dynamic;
    if (token == "kinematic") return RigidBodyMotionType::kinematic;
    return std::nullopt;
}

[[nodiscard]] inline bool valid_rigid_body_component(
    const RigidBodyComponent& body) noexcept {
    if (to_token(body.motion_type) == "unknown") {
        return false;
    }
    return std::isfinite(body.mass) &&
           body.mass >= minimum_rigid_body_mass &&
           body.mass <= maximum_rigid_body_mass &&
           std::isfinite(body.linear_damping) &&
           body.linear_damping >= 0.0F &&
           body.linear_damping <= maximum_rigid_body_damping &&
           std::isfinite(body.angular_damping) &&
           body.angular_damping >= 0.0F &&
           body.angular_damping <= maximum_rigid_body_damping &&
           std::isfinite(body.restitution) &&
           body.restitution >= 0.0F &&
           body.restitution <= 1.0F &&
           std::isfinite(body.friction) &&
           body.friction >= 0.0F &&
           body.friction <= maximum_rigid_body_friction &&
           std::isfinite(body.gravity_scale) &&
           body.gravity_scale >= -maximum_rigid_body_gravity_scale &&
           body.gravity_scale <= maximum_rigid_body_gravity_scale;
}

[[nodiscard]] inline RigidBodyComponent sanitize_rigid_body_component(
    RigidBodyComponent body) noexcept {
    if (to_token(body.motion_type) == "unknown") {
        body.motion_type = RigidBodyMotionType::dynamic;
    }
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        if (!std::isfinite(v)) return fallback;
        return std::clamp(v, lo, hi);
    };
    body.mass = clamp_or(
        body.mass, minimum_rigid_body_mass, maximum_rigid_body_mass, 10.0F);
    body.linear_damping = clamp_or(
        body.linear_damping, 0.0F, maximum_rigid_body_damping, 0.2F);
    body.angular_damping = clamp_or(
        body.angular_damping, 0.0F, maximum_rigid_body_damping, 0.4F);
    body.restitution = clamp_or(body.restitution, 0.0F, 1.0F, 0.15F);
    body.friction = clamp_or(
        body.friction, 0.0F, maximum_rigid_body_friction, 0.6F);
    body.gravity_scale = clamp_or(
        body.gravity_scale,
        -maximum_rigid_body_gravity_scale,
        maximum_rigid_body_gravity_scale,
        1.0F);
    return body;
}

inline constexpr std::size_t max_prefab_path_bytes = 255U;

namespace component_detail {

[[nodiscard]] inline bool valid_utf8_text(
    const std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t continuation_count = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            continuation_count = 1U;
            code_point = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            continuation_count = 2U;
            code_point = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            continuation_count = 3U;
            code_point = first & 0x07U;
        } else {
            return false;
        }
        if (continuation_count > text.size() - index - 1U) {
            return false;
        }
        for (std::size_t offset = 1U; offset <= continuation_count; ++offset) {
            const auto continuation =
                static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) |
                static_cast<std::uint32_t>(continuation & 0x3FU);
        }
        const bool overlong =
            (continuation_count == 1U && code_point < 0x80U) ||
            (continuation_count == 2U && code_point < 0x800U) ||
            (continuation_count == 3U && code_point < 0x10000U);
        if (overlong || code_point > 0x10FFFFU ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
            return false;
        }
        index += continuation_count + 1U;
    }
    return true;
}

} // namespace component_detail

[[nodiscard]] inline bool valid_prefab_asset_path(
    const std::string_view path) noexcept {
    constexpr std::string_view extension = ".naneprefab.json";
    if (path.empty() ||
        path.size() > max_prefab_path_bytes ||
        !path.ends_with(extension) ||
        !component_detail::valid_utf8_text(path) ||
        path.front() == '/' ||
        path.front() == '\\') {
        return false;
    }
    std::size_t segment_begin = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        const bool at_end = index == path.size();
        if (!at_end) {
            const auto value = static_cast<unsigned char>(path[index]);
            if (value == 0U || value < 0x20U ||
                path[index] == '\\' || path[index] == ':') {
                return false;
            }
        }
        if (!at_end && path[index] != '/') {
            continue;
        }
        const std::string_view segment =
            path.substr(segment_begin, index - segment_begin);
        if (segment.empty() || segment == "." || segment == "..") {
            return false;
        }
        segment_begin = index + 1U;
    }
    return true;
}

struct PrefabInstanceComponent {
    std::array<char, max_prefab_path_bytes + 1U> prefab_path{};
    SceneUuid source_node_uuid{};
    bool is_prefab_root = false;

    [[nodiscard]] std::string_view path_view() const noexcept {
        std::size_t length = 0U;
        while (length < max_prefab_path_bytes && prefab_path[length] != '\0') {
            ++length;
        }
        return std::string_view(prefab_path.data(), length);
    }

    [[nodiscard]] bool set_path(const std::string_view path) noexcept {
        if (!valid_prefab_asset_path(path)) {
            return false;
        }
        prefab_path.fill('\0');
        std::memcpy(prefab_path.data(), path.data(), path.size());
        return true;
    }

    friend bool operator==(
        const PrefabInstanceComponent&,
        const PrefabInstanceComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<PrefabInstanceComponent>);

[[nodiscard]] inline bool valid_prefab_instance_component(
    const PrefabInstanceComponent& instance) noexcept {
    if (!instance.source_node_uuid) {
        return false;
    }
    const std::string_view path = instance.path_view();
    if (!valid_prefab_asset_path(path)) {
        return false;
    }
    for (std::size_t idx = path.size(); idx < instance.prefab_path.size(); ++idx) {
        if (instance.prefab_path[idx] != '\0') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool valid_collider_component(
    const ColliderComponent& collider) noexcept {
    if (to_token(collider.shape) == "unknown") {
        return false;
    }
    const auto finite_offset = [](const float v) noexcept {
        return std::isfinite(v) &&
               std::abs(v) <= maximum_collider_offset;
    };
    const auto valid_dim = [](const float v) noexcept {
        return std::isfinite(v) &&
               v >= minimum_collider_dimension &&
               v <= maximum_collider_dimension;
    };
    if (!finite_offset(collider.center_offset.x) ||
        !finite_offset(collider.center_offset.y) ||
        !finite_offset(collider.center_offset.z)) {
        return false;
    }
    if (!valid_dim(collider.half_extents.x) ||
        !valid_dim(collider.half_extents.y) ||
        !valid_dim(collider.half_extents.z) ||
        !valid_dim(collider.radius) ||
        !std::isfinite(collider.half_height) ||
        collider.half_height < 0.0F ||
        collider.half_height > maximum_collider_dimension) {
        return false;
    }
    return true;
}

[[nodiscard]] inline ColliderComponent sanitize_collider_component(
    ColliderComponent collider) noexcept {
    if (to_token(collider.shape) == "unknown") {
        collider.shape = ColliderShape::auto_bounds;
    }
    const auto clamp_offset = [](const float v) noexcept {
        if (!std::isfinite(v)) return 0.0F;
        if (v < -maximum_collider_offset) return -maximum_collider_offset;
        if (v > maximum_collider_offset) return maximum_collider_offset;
        return v;
    };
    const auto clamp_dim = [](const float v, const float fallback) noexcept {
        if (!std::isfinite(v)) return fallback;
        if (v < minimum_collider_dimension) return minimum_collider_dimension;
        if (v > maximum_collider_dimension) return maximum_collider_dimension;
        return v;
    };
    collider.center_offset.x = clamp_offset(collider.center_offset.x);
    collider.center_offset.y = clamp_offset(collider.center_offset.y);
    collider.center_offset.z = clamp_offset(collider.center_offset.z);
    collider.half_extents.x = clamp_dim(collider.half_extents.x, 1.0F);
    collider.half_extents.y = clamp_dim(collider.half_extents.y, 1.0F);
    collider.half_extents.z = clamp_dim(collider.half_extents.z, 1.0F);
    collider.radius = clamp_dim(collider.radius, 0.5F);
    if (!std::isfinite(collider.half_height) || collider.half_height < 0.0F) {
        collider.half_height = 0.0F;
    } else if (collider.half_height > maximum_collider_dimension) {
        collider.half_height = maximum_collider_dimension;
    }
    return collider;
}

enum class AudioBusId : std::uint8_t {
    master = 0U,
    music = 1U,
    sfx = 2U,
    voice = 3U,
    ui = 4U,
    count = 5U,
};

inline constexpr std::size_t audio_bus_count =
    static_cast<std::size_t>(AudioBusId::count);

[[nodiscard]] constexpr std::string_view to_token(
    const AudioBusId bus) noexcept {
    switch (bus) {
    case AudioBusId::master: return "master";
    case AudioBusId::music: return "music";
    case AudioBusId::sfx: return "sfx";
    case AudioBusId::voice: return "voice";
    case AudioBusId::ui: return "ui";
    case AudioBusId::count: break;
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<AudioBusId> parse_audio_bus_id(
    const std::string_view token) noexcept {
    if (token == "master") return AudioBusId::master;
    if (token == "music") return AudioBusId::music;
    if (token == "sfx") return AudioBusId::sfx;
    if (token == "voice") return AudioBusId::voice;
    if (token == "ui") return AudioBusId::ui;
    return std::nullopt;
}

enum class AudioAttenuationModel : std::uint8_t {
    inverse_clamped = 0U,
    linear = 1U,
    exponential = 2U,
};

[[nodiscard]] constexpr std::string_view to_token(
    const AudioAttenuationModel model) noexcept {
    switch (model) {
    case AudioAttenuationModel::inverse_clamped: return "inverse_clamped";
    case AudioAttenuationModel::linear: return "linear";
    case AudioAttenuationModel::exponential: return "exponential";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<AudioAttenuationModel>
parse_audio_attenuation_model(const std::string_view token) noexcept {
    if (token == "inverse_clamped") {
        return AudioAttenuationModel::inverse_clamped;
    }
    if (token == "linear") return AudioAttenuationModel::linear;
    if (token == "exponential") return AudioAttenuationModel::exponential;
    return std::nullopt;
}

inline constexpr std::size_t max_audio_path_bytes = 255U;
inline constexpr std::size_t max_audio_asset_path_bytes = max_audio_path_bytes;
inline constexpr float maximum_audio_volume = 4.0F;
inline constexpr float minimum_audio_pitch = 0.25F;
inline constexpr float maximum_audio_pitch = 4.0F;
inline constexpr float minimum_audio_distance = 0.05F;
inline constexpr float maximum_audio_distance = 100'000.0F;
inline constexpr float minimum_audio_rolloff = 0.01F;
inline constexpr float maximum_audio_rolloff = 16.0F;
inline constexpr float maximum_audio_doppler_scale = 5.0F;
inline constexpr float minimum_reverb_decay_seconds = 0.1F;
inline constexpr float maximum_reverb_decay_seconds = 20.0F;

namespace component_detail {

[[nodiscard]] constexpr char ascii_lower(const char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z')
        ? static_cast<char>(ch - 'A' + 'a')
        : ch;
}

[[nodiscard]] constexpr bool ends_with_ascii_icase(
    const std::string_view text,
    const std::string_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::size_t start = text.size() - suffix.size();
    for (std::size_t i = 0U; i < suffix.size(); ++i) {
        if (ascii_lower(text[start + i]) != ascii_lower(suffix[i])) {
            return false;
        }
    }
    return true;
}

} // namespace component_detail

[[nodiscard]] inline bool valid_audio_asset_reference(
    const std::string_view path) noexcept {
    if (path.empty()) {
        return true;
    }
    if (path.size() > max_audio_path_bytes ||
        !component_detail::valid_utf8_text(path) ||
        path.front() == '/' ||
        path.front() == '\\') {
        return false;
    }
    const bool known_ext =
        path.ends_with(".naneaudio.json") ||
        path.ends_with(".nanecue.json") ||
        component_detail::ends_with_ascii_icase(path, ".wav") ||
        component_detail::ends_with_ascii_icase(path, ".ogg") ||
        component_detail::ends_with_ascii_icase(path, ".flac");
    if (!known_ext) {
        return false;
    }
    std::size_t segment_begin = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        const bool at_end = index == path.size();
        if (!at_end) {
            const auto value = static_cast<unsigned char>(path[index]);
            if (value == 0U || value < 0x20U ||
                path[index] == '\\' || path[index] == ':') {
                return false;
            }
        }
        if (!at_end && path[index] != '/') {
            continue;
        }
        const std::string_view segment =
            path.substr(segment_begin, index - segment_begin);
        if (segment.empty() || segment == "." || segment == "..") {
            return false;
        }
        segment_begin = index + 1U;
    }
    return true;
}

struct AudioSourceComponent {
    std::array<char, max_audio_path_bytes + 1U> asset_path{};
    float volume = 1.0F;
    float pitch = 1.0F;
    float volume_variance = 0.0F;
    float pitch_variance = 0.0F;
    float min_distance = 1.5F;
    float max_distance = 35.0F;
    float rolloff = 1.0F;
    float doppler_factor = 1.0F;
    float inner_cone_degrees = 360.0F;
    float outer_cone_degrees = 360.0F;
    float outer_cone_gain = 0.25F;
    AudioBusId bus = AudioBusId::sfx;
    AudioAttenuationModel attenuation =
        AudioAttenuationModel::inverse_clamped;
    bool enabled = true;
    bool spatial = true;
    bool loop = false;
    bool play_on_start = true;
    bool streaming = false;
    bool occlusion = true;

    [[nodiscard]] std::string_view path_view() const noexcept {
        std::size_t length = 0U;
        while (length < max_audio_path_bytes && asset_path[length] != '\0') {
            ++length;
        }
        return std::string_view(asset_path.data(), length);
    }

    [[nodiscard]] bool set_path(const std::string_view path) noexcept {
        if (!valid_audio_asset_reference(path)) {
            return false;
        }
        asset_path.fill('\0');
        if (!path.empty()) {
            std::memcpy(asset_path.data(), path.data(), path.size());
        }
        return true;
    }

    friend bool operator==(
        const AudioSourceComponent&,
        const AudioSourceComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<AudioSourceComponent>);

[[nodiscard]] inline bool valid_audio_source_component(
    const AudioSourceComponent& src) noexcept {
    if (to_token(src.bus) == "unknown" ||
        to_token(src.attenuation) == "unknown") {
        return false;
    }
    const std::string_view path = src.path_view();
    if (!valid_audio_asset_reference(path)) {
        return false;
    }
    for (std::size_t idx = path.size(); idx < src.asset_path.size(); ++idx) {
        if (src.asset_path[idx] != '\0') {
            return false;
        }
    }
    return std::isfinite(src.volume) && src.volume >= 0.0F && src.volume <= 4.0F &&
           std::isfinite(src.pitch) && src.pitch >= 0.25F && src.pitch <= 4.0F &&
           std::isfinite(src.volume_variance) &&
           src.volume_variance >= 0.0F && src.volume_variance <= 1.0F &&
           std::isfinite(src.pitch_variance) &&
           src.pitch_variance >= 0.0F && src.pitch_variance <= 1.0F &&
           std::isfinite(src.min_distance) &&
           src.min_distance >= 0.05F && src.min_distance <= 10'000.0F &&
           std::isfinite(src.max_distance) &&
           src.max_distance >= src.min_distance &&
           src.max_distance <= 100'000.0F &&
           std::isfinite(src.rolloff) &&
           src.rolloff >= 0.01F && src.rolloff <= 16.0F &&
           std::isfinite(src.doppler_factor) &&
           src.doppler_factor >= 0.0F && src.doppler_factor <= 5.0F &&
           std::isfinite(src.inner_cone_degrees) &&
           src.inner_cone_degrees >= 0.0F &&
           src.inner_cone_degrees <= 360.0F &&
           std::isfinite(src.outer_cone_degrees) &&
           src.outer_cone_degrees >= src.inner_cone_degrees &&
           src.outer_cone_degrees <= 360.0F &&
           std::isfinite(src.outer_cone_gain) &&
           src.outer_cone_gain >= 0.0F && src.outer_cone_gain <= 1.0F;
}

[[nodiscard]] inline AudioSourceComponent sanitize_audio_source_component(
    AudioSourceComponent src) noexcept {
    if (to_token(src.bus) == "unknown") {
        src.bus = AudioBusId::sfx;
    }
    if (to_token(src.attenuation) == "unknown") {
        src.attenuation = AudioAttenuationModel::inverse_clamped;
    }
    const std::string_view p = src.path_view();
    if (!valid_audio_asset_reference(p)) {
        src.asset_path.fill('\0');
    } else {
        for (std::size_t idx = p.size(); idx < src.asset_path.size(); ++idx) {
            src.asset_path[idx] = '\0';
        }
    }
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        if (!std::isfinite(v)) return fallback;
        return std::clamp(v, lo, hi);
    };
    src.volume = clamp_or(src.volume, 0.0F, 4.0F, 1.0F);
    src.pitch = clamp_or(src.pitch, 0.25F, 4.0F, 1.0F);
    src.volume_variance = clamp_or(src.volume_variance, 0.0F, 1.0F, 0.0F);
    src.pitch_variance = clamp_or(src.pitch_variance, 0.0F, 1.0F, 0.0F);
    src.min_distance = clamp_or(src.min_distance, 0.05F, 10'000.0F, 1.5F);
    src.max_distance = clamp_or(
        src.max_distance, src.min_distance, 100'000.0F,
        std::max(35.0F, src.min_distance));
    src.rolloff = clamp_or(src.rolloff, 0.01F, 16.0F, 1.0F);
    src.doppler_factor = clamp_or(src.doppler_factor, 0.0F, 5.0F, 1.0F);
    src.inner_cone_degrees =
        clamp_or(src.inner_cone_degrees, 0.0F, 360.0F, 360.0F);
    src.outer_cone_degrees = clamp_or(
        src.outer_cone_degrees, src.inner_cone_degrees, 360.0F, 360.0F);
    src.outer_cone_gain = clamp_or(src.outer_cone_gain, 0.0F, 1.0F, 0.25F);
    return src;
}

struct AudioListenerComponent {
    float volume_scale = 1.0F;
    float doppler_scale = 1.0F;
    bool enabled = true;

    friend bool operator==(
        const AudioListenerComponent&,
        const AudioListenerComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<AudioListenerComponent>);

[[nodiscard]] inline bool valid_audio_listener_component(
    const AudioListenerComponent& listener) noexcept {
    return std::isfinite(listener.volume_scale) &&
           listener.volume_scale >= 0.0F &&
           listener.volume_scale <= 4.0F &&
           std::isfinite(listener.doppler_scale) &&
           listener.doppler_scale >= 0.0F &&
           listener.doppler_scale <= 5.0F;
}

[[nodiscard]] inline AudioListenerComponent sanitize_audio_listener_component(
    AudioListenerComponent listener) noexcept {
    if (!std::isfinite(listener.volume_scale)) {
        listener.volume_scale = 1.0F;
    }
    listener.volume_scale = std::clamp(listener.volume_scale, 0.0F, 4.0F);
    if (!std::isfinite(listener.doppler_scale)) {
        listener.doppler_scale = 1.0F;
    }
    listener.doppler_scale = std::clamp(listener.doppler_scale, 0.0F, 5.0F);
    return listener;
}

struct AudioReverbZoneComponent {
    float inner_radius = 4.0F;
    float outer_radius = 12.0F;
    float wet_level = 0.35F;
    float decay_seconds = 1.8F;
    float damping = 0.45F;
    bool enabled = true;

    friend bool operator==(
        const AudioReverbZoneComponent&,
        const AudioReverbZoneComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<AudioReverbZoneComponent>);

[[nodiscard]] inline bool valid_audio_reverb_zone_component(
    const AudioReverbZoneComponent& zone) noexcept {
    return std::isfinite(zone.inner_radius) &&
           zone.inner_radius >= 0.1F &&
           zone.inner_radius <= 10'000.0F &&
           std::isfinite(zone.outer_radius) &&
           zone.outer_radius >= zone.inner_radius &&
           zone.outer_radius <= 100'000.0F &&
           std::isfinite(zone.wet_level) &&
           zone.wet_level >= 0.0F &&
           zone.wet_level <= 1.0F &&
           std::isfinite(zone.decay_seconds) &&
           zone.decay_seconds >= 0.1F &&
           zone.decay_seconds <= 20.0F &&
           std::isfinite(zone.damping) &&
           zone.damping >= 0.0F &&
           zone.damping <= 1.0F;
}

[[nodiscard]] inline AudioReverbZoneComponent sanitize_audio_reverb_zone_component(
    AudioReverbZoneComponent zone) noexcept {
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        if (!std::isfinite(v)) return fallback;
        return std::clamp(v, lo, hi);
    };
    zone.inner_radius = clamp_or(zone.inner_radius, 0.1F, 10'000.0F, 4.0F);
    zone.outer_radius = clamp_or(
        zone.outer_radius,
        zone.inner_radius,
        100'000.0F,
        std::max(12.0F, zone.inner_radius));
    zone.wet_level = clamp_or(zone.wet_level, 0.0F, 1.0F, 0.35F);
    zone.decay_seconds = clamp_or(zone.decay_seconds, 0.1F, 20.0F, 1.8F);
    zone.damping = clamp_or(zone.damping, 0.0F, 1.0F, 0.45F);
    return zone;
}

inline constexpr std::size_t max_animator_clip_name_bytes = 127U;
inline constexpr std::size_t max_animator_bone_name_bytes = 63U;
inline constexpr std::size_t max_gameplay_behavior_bytes = 63U;
inline constexpr std::size_t max_gameplay_tag_bytes = 63U;
inline constexpr std::size_t max_gameplay_sound_cue_bytes = 255U;

enum class AnimatorBlendMode : std::uint8_t {
    single_clip = 0U,
    blend_space_1d = 1U,
    blend_space_2d = 2U,
    state_machine = 3U,
    motion_matching = 4U,
};

[[nodiscard]] inline std::string_view to_token(
    const AnimatorBlendMode mode) noexcept {
    switch (mode) {
    case AnimatorBlendMode::single_clip: return "single_clip";
    case AnimatorBlendMode::blend_space_1d: return "blend_space_1d";
    case AnimatorBlendMode::blend_space_2d: return "blend_space_2d";
    case AnimatorBlendMode::state_machine: return "state_machine";
    case AnimatorBlendMode::motion_matching: return "motion_matching";
    }
    return "unknown";
}

[[nodiscard]] inline bool parse_animator_blend_mode(
    const std::string_view token,
    AnimatorBlendMode& out) noexcept {
    if (token == "single_clip") {
        out = AnimatorBlendMode::single_clip;
        return true;
    }
    if (token == "blend_space_1d") {
        out = AnimatorBlendMode::blend_space_1d;
        return true;
    }
    if (token == "blend_space_2d") {
        out = AnimatorBlendMode::blend_space_2d;
        return true;
    }
    if (token == "motion_matching") {
        out = AnimatorBlendMode::motion_matching;
        return true;
    }
    if (token == "state_machine") {
        out = AnimatorBlendMode::state_machine;
        return true;
    }
    return false;
}

namespace component_detail {

template <std::size_t N>
[[nodiscard]] inline std::string_view fixed_cstr_view(
    const std::array<char, N>& buffer) noexcept {
    const void* nul = std::memchr(buffer.data(), '\0', buffer.size());
    const std::size_t len = nul != nullptr
        ? static_cast<std::size_t>(
              static_cast<const char*>(nul) - buffer.data())
        : buffer.size();
    return std::string_view(buffer.data(), len);
}

template <std::size_t N>
[[nodiscard]] inline bool set_fixed_cstr(
    std::array<char, N>& buffer,
    const std::string_view value) noexcept {
    static_assert(N >= 2U);
    if (value.size() >= N ||
        value.find('\0') != std::string_view::npos ||
        !valid_utf8_text(value)) {
        return false;
    }
    buffer.fill('\0');
    if (!value.empty()) {
        std::memcpy(buffer.data(), value.data(), value.size());
    }
    return true;
}

template <std::size_t N>
[[nodiscard]] inline bool valid_fixed_cstr(
    const std::array<char, N>& buffer) noexcept {
    const void* nul = std::memchr(buffer.data(), '\0', buffer.size());
    if (nul == nullptr) {
        return false;
    }
    const auto len = static_cast<std::size_t>(
        static_cast<const char*>(nul) - buffer.data());
    return valid_utf8_text(std::string_view(buffer.data(), len));
}

} // namespace component_detail

struct AnimatorComponent {
    AnimatorBlendMode mode = AnimatorBlendMode::single_clip;
    std::array<char, 128U> clip_name{};
    std::array<char, 128U> secondary_clip_name{};
    std::array<char, 64U> upper_body_root_bone{};
    float upper_body_weight = 0.0F;
    bool upper_body_additive = false;
    float playback_speed = 1.0F;
    float start_time_seconds = 0.0F;
    bool looping = true;
    bool playing = true;
    bool root_motion_enabled = false;
    bool foot_ik_enabled = false;
    float foot_ik_weight = 1.0F;
    bool look_at_ik_enabled = false;
    float look_at_ik_weight = 1.0F;
    glm::vec3 look_at_target_world{0.0F, 1.5F, 2.0F};
    float param_x = 0.0F;
    float param_y = 0.0F;

    [[nodiscard]] std::string_view clip_name_view() const noexcept {
        return component_detail::fixed_cstr_view(clip_name);
    }
    [[nodiscard]] bool set_clip_name(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(clip_name, v);
    }
    [[nodiscard]] std::string_view secondary_clip_view() const noexcept {
        return component_detail::fixed_cstr_view(secondary_clip_name);
    }
    [[nodiscard]] bool set_secondary_clip_name(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(secondary_clip_name, v);
    }
    [[nodiscard]] std::string_view upper_body_bone_view() const noexcept {
        return component_detail::fixed_cstr_view(upper_body_root_bone);
    }
    [[nodiscard]] bool set_upper_body_bone(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(upper_body_root_bone, v);
    }

    friend bool operator==(
        const AnimatorComponent&,
        const AnimatorComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<AnimatorComponent>);

[[nodiscard]] inline bool valid_animator_component(
    const AnimatorComponent& anim) noexcept {
    return to_token(anim.mode) != "unknown" &&
           component_detail::valid_fixed_cstr(anim.clip_name) &&
           component_detail::valid_fixed_cstr(anim.secondary_clip_name) &&
           component_detail::valid_fixed_cstr(anim.upper_body_root_bone) &&
           std::isfinite(anim.upper_body_weight) &&
           anim.upper_body_weight >= 0.0F &&
           anim.upper_body_weight <= 1.0F &&
           std::isfinite(anim.playback_speed) &&
           anim.playback_speed >= -10.0F &&
           anim.playback_speed <= 10.0F &&
           std::isfinite(anim.start_time_seconds) &&
           anim.start_time_seconds >= 0.0F &&
           anim.start_time_seconds <= 100'000.0F &&
           std::isfinite(anim.foot_ik_weight) &&
           anim.foot_ik_weight >= 0.0F &&
           anim.foot_ik_weight <= 1.0F &&
           std::isfinite(anim.look_at_ik_weight) &&
           anim.look_at_ik_weight >= 0.0F &&
           anim.look_at_ik_weight <= 1.0F &&
           std::isfinite(anim.look_at_target_world.x) &&
           std::isfinite(anim.look_at_target_world.y) &&
           std::isfinite(anim.look_at_target_world.z) &&
           std::isfinite(anim.param_x) &&
           std::isfinite(anim.param_y);
}

[[nodiscard]] inline AnimatorComponent sanitize_animator_component(
    AnimatorComponent anim) noexcept {
    if (to_token(anim.mode) == "unknown") {
        anim.mode = AnimatorBlendMode::single_clip;
    }
    if (!component_detail::valid_fixed_cstr(anim.clip_name)) {
        anim.clip_name.fill('\0');
    }
    if (!component_detail::valid_fixed_cstr(anim.secondary_clip_name)) {
        anim.secondary_clip_name.fill('\0');
    }
    if (!component_detail::valid_fixed_cstr(anim.upper_body_root_bone)) {
        anim.upper_body_root_bone.fill('\0');
    }
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    anim.upper_body_weight = clamp_or(anim.upper_body_weight, 0.0F, 1.0F, 0.0F);
    anim.playback_speed = clamp_or(anim.playback_speed, -10.0F, 10.0F, 1.0F);
    anim.start_time_seconds =
        clamp_or(anim.start_time_seconds, 0.0F, 100'000.0F, 0.0F);
    anim.foot_ik_weight = clamp_or(anim.foot_ik_weight, 0.0F, 1.0F, 1.0F);
    anim.look_at_ik_weight =
        clamp_or(anim.look_at_ik_weight, 0.0F, 1.0F, 1.0F);
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(anim.look_at_target_world[i])) {
            anim.look_at_target_world[i] = i == 1 ? 1.5F : (i == 2 ? 2.0F : 0.0F);
        }
    }
    anim.param_x = clamp_or(anim.param_x, -1000.0F, 1000.0F, 0.0F);
    anim.param_y = clamp_or(anim.param_y, -1000.0F, 1000.0F, 0.0F);
    return anim;
}

struct GameplayComponent {
    std::array<char, 64U> behavior{};
    std::array<char, 64U> tag{};
    std::array<char, 256U> on_trigger_sound_cue{};
    bool enabled = true;
    bool persist_save_state = true;
    float health = 100.0F;
    float max_health = 100.0F;
    float move_speed = 2.5F;
    float interaction_radius = 2.0F;
    glm::vec3 patrol_point_a{0.0F};
    glm::vec3 patrol_point_b{0.0F, 0.0F, 4.0F};
    SceneUuid target_node_uuid{};
    float custom_param_0 = 0.0F;
    float custom_param_1 = 0.0F;

    [[nodiscard]] std::string_view behavior_view() const noexcept {
        return component_detail::fixed_cstr_view(behavior);
    }
    [[nodiscard]] bool set_behavior(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(behavior, v);
    }
    [[nodiscard]] std::string_view tag_view() const noexcept {
        return component_detail::fixed_cstr_view(tag);
    }
    [[nodiscard]] bool set_tag(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(tag, v);
    }
    [[nodiscard]] std::string_view on_trigger_sound_cue_view() const noexcept {
        return component_detail::fixed_cstr_view(on_trigger_sound_cue);
    }
    [[nodiscard]] bool set_on_trigger_sound_cue(
        const std::string_view v) noexcept {
        if (v.empty()) {
            on_trigger_sound_cue.fill('\0');
            return true;
        }
        return valid_audio_asset_reference(v) &&
               component_detail::set_fixed_cstr(on_trigger_sound_cue, v);
    }

    friend bool operator==(
        const GameplayComponent&,
        const GameplayComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<GameplayComponent>);

[[nodiscard]] inline bool valid_gameplay_component(
    const GameplayComponent& gp) noexcept {
    const std::string_view cue = gp.on_trigger_sound_cue_view();
    const bool cue_valid = cue.empty() || valid_audio_asset_reference(cue);
    return component_detail::valid_fixed_cstr(gp.behavior) &&
           component_detail::valid_fixed_cstr(gp.tag) &&
           component_detail::valid_fixed_cstr(gp.on_trigger_sound_cue) &&
           cue_valid &&
           std::isfinite(gp.max_health) &&
           gp.max_health >= 1.0F &&
           gp.max_health <= 1'000'000.0F &&
           std::isfinite(gp.health) &&
           gp.health >= 0.0F &&
           gp.health <= gp.max_health &&
           std::isfinite(gp.move_speed) &&
           gp.move_speed >= 0.0F &&
           gp.move_speed <= 1000.0F &&
           std::isfinite(gp.interaction_radius) &&
           gp.interaction_radius >= 0.05F &&
           gp.interaction_radius <= 1000.0F &&
           std::isfinite(gp.patrol_point_a.x) &&
           std::isfinite(gp.patrol_point_a.y) &&
           std::isfinite(gp.patrol_point_a.z) &&
           std::isfinite(gp.patrol_point_b.x) &&
           std::isfinite(gp.patrol_point_b.y) &&
           std::isfinite(gp.patrol_point_b.z) &&
           std::isfinite(gp.custom_param_0) &&
           std::isfinite(gp.custom_param_1);
}

[[nodiscard]] inline GameplayComponent sanitize_gameplay_component(
    GameplayComponent gp) noexcept {
    if (!component_detail::valid_fixed_cstr(gp.behavior)) {
        gp.behavior.fill('\0');
    }
    if (!component_detail::valid_fixed_cstr(gp.tag)) {
        gp.tag.fill('\0');
    }
    const std::string_view cue = gp.on_trigger_sound_cue_view();
    if (!cue.empty() && !valid_audio_asset_reference(cue)) {
        gp.on_trigger_sound_cue.fill('\0');
    }
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    gp.max_health = clamp_or(gp.max_health, 1.0F, 1'000'000.0F, 100.0F);
    gp.health = clamp_or(gp.health, 0.0F, gp.max_health, gp.max_health);
    gp.move_speed = clamp_or(gp.move_speed, 0.0F, 1000.0F, 2.5F);
    gp.interaction_radius =
        clamp_or(gp.interaction_radius, 0.05F, 1000.0F, 2.0F);
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(gp.patrol_point_a[i])) gp.patrol_point_a[i] = 0.0F;
        if (!std::isfinite(gp.patrol_point_b[i])) {
            gp.patrol_point_b[i] = (i == 2) ? 4.0F : 0.0F;
        }
    }
    if (!std::isfinite(gp.custom_param_0)) gp.custom_param_0 = 0.0F;
    if (!std::isfinite(gp.custom_param_1)) gp.custom_param_1 = 0.0F;
    return gp;
}

// Value-semantic sparse-set component storage keyed by generational SceneNodeId.
// Empty pools allocate zero heap memory until the first component is attached,
// and copying a SceneDocument duplicates all pools with value semantics.
template <typename Handle, typename Component, std::uint32_t MaxSlots>
class SparseComponentPool final {
public:
    static constexpr std::uint32_t invalid_dense = UINT32_MAX;

    [[nodiscard]] bool empty() const noexcept {
        return values_.empty();
    }

    [[nodiscard]] std::uint32_t size() const noexcept {
        return static_cast<std::uint32_t>(values_.size());
    }

    [[nodiscard]] bool contains(const Handle id) const noexcept {
        if (!id || id.index >= sparse_.size()) {
            return false;
        }
        const std::uint32_t dense = sparse_[id.index];
        return dense < owners_.size() && owners_[dense] == id;
    }

    [[nodiscard]] std::optional<std::reference_wrapper<const Component>>
    get(const Handle id) const noexcept {
        if (!contains(id)) {
            return std::nullopt;
        }
        return std::cref(values_[sparse_[id.index]]);
    }

    [[nodiscard]] std::optional<std::reference_wrapper<Component>>
    get_mut(const Handle id) noexcept {
        if (!contains(id)) {
            return std::nullopt;
        }
        return std::ref(values_[sparse_[id.index]]);
    }

    // Inserts or replaces the component for a valid slot index < MaxSlots.
    [[nodiscard]] bool upsert(const Handle id, Component value) {
        if (!id || id.index >= MaxSlots) {
            return false;
        }
        if (id.index >= sparse_.size()) {
            sparse_.resize(
                static_cast<std::size_t>(id.index) + 1U, invalid_dense);
        }
        const std::uint32_t existing = sparse_[id.index];
        if (existing < owners_.size() && owners_[existing].index == id.index) {
            owners_[existing] = id;
            values_[existing] = std::move(value);
            return true;
        }
        if (values_.size() >= MaxSlots) {
            return false;
        }
        const auto dense = static_cast<std::uint32_t>(values_.size());
        sparse_[id.index] = dense;
        owners_.push_back(id);
        values_.push_back(std::move(value));
        return true;
    }

    [[nodiscard]] bool remove(const Handle id) noexcept {
        if (!contains(id)) {
            return false;
        }
        remove_by_slot(id.index);
        return true;
    }

    void remove_slot(const std::uint32_t slot_index) noexcept {
        if (slot_index >= sparse_.size() ||
            sparse_[slot_index] == invalid_dense) {
            return;
        }
        remove_by_slot(slot_index);
    }

    void clear() noexcept {
        values_.clear();
        owners_.clear();
        std::fill(sparse_.begin(), sparse_.end(), invalid_dense);
    }

    [[nodiscard]] std::span<const Handle> owners() const noexcept {
        return owners_;
    }

    [[nodiscard]] std::span<const Component> values() const noexcept {
        return values_;
    }

private:
    void remove_by_slot(const std::uint32_t slot_index) noexcept {
        const std::uint32_t dense = sparse_[slot_index];
        sparse_[slot_index] = invalid_dense;
        const auto last = static_cast<std::uint32_t>(values_.size() - 1U);
        if (dense != last) {
            const Handle moved_owner = owners_[last];
            owners_[dense] = moved_owner;
            values_[dense] = std::move(values_[last]);
            sparse_[moved_owner.index] = dense;
        }
        owners_.pop_back();
        values_.pop_back();
    }

    std::vector<std::uint32_t> sparse_{};
    std::vector<Handle> owners_{};
    std::vector<Component> values_{};
};

enum class UiMarkerKind : std::uint8_t {
    objective = 0U,
    waypoint = 1U,
    interact = 2U,
    speaker = 3U,
    hazard = 4U,
    info = 5U,
};

[[nodiscard]] inline constexpr std::string_view to_string(
    const UiMarkerKind kind) noexcept {
    switch (kind) {
    case UiMarkerKind::objective:
        return "objective";
    case UiMarkerKind::waypoint:
        return "waypoint";
    case UiMarkerKind::interact:
        return "interact";
    case UiMarkerKind::speaker:
        return "speaker";
    case UiMarkerKind::hazard:
        return "hazard";
    case UiMarkerKind::info:
        return "info";
    }
    return "objective";
}

[[nodiscard]] inline std::optional<UiMarkerKind> parse_ui_marker_kind(
    const std::string_view name) noexcept {
    if (name == "objective") return UiMarkerKind::objective;
    if (name == "waypoint") return UiMarkerKind::waypoint;
    if (name == "interact") return UiMarkerKind::interact;
    if (name == "speaker") return UiMarkerKind::speaker;
    if (name == "hazard") return UiMarkerKind::hazard;
    if (name == "info") return UiMarkerKind::info;
    return std::nullopt;
}

struct UiMarkerComponent {
    UiMarkerKind kind = UiMarkerKind::objective;
    bool enabled = true;
    bool clamp_to_screen = true;
    bool show_distance = true;
    bool show_health_bar = false;
    glm::vec3 world_offset{0.0F, 1.8F, 0.0F};
    float max_distance = 120.0F;
    float fade_start_distance = 85.0F;
    std::uint32_t color_rgba8 = 0xFFFFE15CU;
    std::array<char, 128U> label{};
    std::array<char, 128U> subtitle_text{};
    std::array<char, 64U> dialogue_id{};

    [[nodiscard]] std::string_view label_view() const noexcept {
        return component_detail::fixed_cstr_view(label);
    }
    [[nodiscard]] bool set_label(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(label, v);
    }
    [[nodiscard]] std::string_view subtitle_text_view() const noexcept {
        return component_detail::fixed_cstr_view(subtitle_text);
    }
    [[nodiscard]] bool set_subtitle_text(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(subtitle_text, v);
    }
    [[nodiscard]] std::string_view dialogue_id_view() const noexcept {
        return component_detail::fixed_cstr_view(dialogue_id);
    }
    [[nodiscard]] bool set_dialogue_id(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(dialogue_id, v);
    }

    friend bool operator==(
        const UiMarkerComponent&,
        const UiMarkerComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<UiMarkerComponent>);

[[nodiscard]] inline bool valid_ui_marker_component(
    const UiMarkerComponent& marker) noexcept {
    return component_detail::valid_fixed_cstr(marker.label) &&
           component_detail::valid_fixed_cstr(marker.subtitle_text) &&
           component_detail::valid_fixed_cstr(marker.dialogue_id) &&
           std::isfinite(marker.world_offset.x) &&
           std::isfinite(marker.world_offset.y) &&
           std::isfinite(marker.world_offset.z) &&
           std::isfinite(marker.max_distance) &&
           marker.max_distance >= 1.0F &&
           marker.max_distance <= 10'000.0F &&
           std::isfinite(marker.fade_start_distance) &&
           marker.fade_start_distance >= 0.0F &&
           marker.fade_start_distance <= marker.max_distance;
}

[[nodiscard]] inline UiMarkerComponent sanitize_ui_marker_component(
    UiMarkerComponent marker) noexcept {
    const auto finite_or = [](const float v, const float fallback) noexcept {
        return std::isfinite(v) ? v : fallback;
    };
    const auto clamp_or = [](const float v, const float lo, const float hi, const float fallback) noexcept {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    marker.world_offset.x = std::clamp(finite_or(marker.world_offset.x, 0.0F), -1000.0F, 1000.0F);
    marker.world_offset.y = std::clamp(finite_or(marker.world_offset.y, 1.8F), -1000.0F, 1000.0F);
    marker.world_offset.z = std::clamp(finite_or(marker.world_offset.z, 0.0F), -1000.0F, 1000.0F);
    marker.max_distance = clamp_or(marker.max_distance, 1.0F, 10'000.0F, 120.0F);
    marker.fade_start_distance = clamp_or(
        marker.fade_start_distance, 0.0F, marker.max_distance, std::min(85.0F, marker.max_distance));
    if (marker.color_rgba8 == 0U) {
        marker.color_rgba8 = 0xFFFFE15CU;
    }
    return marker;
}

inline constexpr std::uint32_t max_spline_control_points = 16U;

enum class SplineBasis : std::uint8_t {
    linear = 0U,
    catmull_rom = 1U,
    cubic_hermite = 2U,
};

[[nodiscard]] constexpr std::string_view to_token(
    const SplineBasis basis) noexcept {
    switch (basis) {
    case SplineBasis::linear: return "linear";
    case SplineBasis::catmull_rom: return "catmull_rom";
    case SplineBasis::cubic_hermite: return "cubic_hermite";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<SplineBasis> parse_spline_basis(
    const std::string_view token) noexcept {
    if (token == "linear") return SplineBasis::linear;
    if (token == "catmull_rom") return SplineBasis::catmull_rom;
    if (token == "cubic_hermite") return SplineBasis::cubic_hermite;
    return std::nullopt;
}

struct SplineControlPoint {
    glm::vec3 position{0.0F};
    glm::vec3 tangent_in{0.0F, 0.0F, -1.0F};
    glm::vec3 tangent_out{0.0F, 0.0F, 1.0F};
    float roll_degrees = 0.0F;
    float speed_scale = 1.0F;

    friend bool operator==(
        const SplineControlPoint&,
        const SplineControlPoint&) = default;
};

static_assert(std::is_trivially_copyable_v<SplineControlPoint>);

struct SplineComponent {
    std::array<SplineControlPoint, max_spline_control_points> points{
        SplineControlPoint{.position = {0.0F, 0.0F, 0.0F}},
        SplineControlPoint{.position = {0.0F, 0.0F, 6.0F}},
    };
    std::uint32_t point_count = 2U;
    SplineBasis basis = SplineBasis::catmull_rom;
    bool closed_loop = false;
    float tension = 0.5F;

    friend bool operator==(
        const SplineComponent&,
        const SplineComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<SplineComponent>);

[[nodiscard]] inline bool valid_spline_component(
    const SplineComponent& spline) noexcept {
    if (to_token(spline.basis) == "unknown" ||
        spline.point_count < 2U ||
        spline.point_count > max_spline_control_points ||
        !std::isfinite(spline.tension) ||
        spline.tension < 0.0F ||
        spline.tension > 1.0F) {
        return false;
    }
    const auto finite_bounded_vec3 = [](const glm::vec3& v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
               std::abs(v.x) <= 100'000.0F &&
               std::abs(v.y) <= 100'000.0F &&
               std::abs(v.z) <= 100'000.0F;
    };
    for (std::uint32_t i = 0U; i < spline.point_count; ++i) {
        const SplineControlPoint& pt = spline.points[i];
        if (!finite_bounded_vec3(pt.position) ||
            !finite_bounded_vec3(pt.tangent_in) ||
            !finite_bounded_vec3(pt.tangent_out) ||
            !std::isfinite(pt.roll_degrees) ||
            pt.roll_degrees < -360.0F ||
            pt.roll_degrees > 360.0F ||
            !std::isfinite(pt.speed_scale) ||
            pt.speed_scale < 0.05F ||
            pt.speed_scale > 20.0F) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline SplineComponent sanitize_spline_component(
    SplineComponent spline) noexcept {
    if (to_token(spline.basis) == "unknown") {
        spline.basis = SplineBasis::catmull_rom;
    }
    spline.point_count = std::clamp(
        spline.point_count, 2U, max_spline_control_points);
    spline.tension = std::isfinite(spline.tension)
        ? std::clamp(spline.tension, 0.0F, 1.0F)
        : 0.5F;
    const auto clamp_vec3 = [](glm::vec3& v, const glm::vec3& fallback) noexcept {
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(v[axis])) {
                v[axis] = fallback[axis];
            } else {
                v[axis] = std::clamp(v[axis], -100'000.0F, 100'000.0F);
            }
        }
    };
    for (std::uint32_t i = 0U; i < spline.point_count; ++i) {
        SplineControlPoint& pt = spline.points[i];
        clamp_vec3(pt.position, glm::vec3{0.0F, 0.0F, static_cast<float>(i) * 3.0F});
        clamp_vec3(pt.tangent_in, glm::vec3{0.0F, 0.0F, -1.0F});
        clamp_vec3(pt.tangent_out, glm::vec3{0.0F, 0.0F, 1.0F});
        pt.roll_degrees = std::isfinite(pt.roll_degrees)
            ? std::clamp(pt.roll_degrees, -360.0F, 360.0F)
            : 0.0F;
        pt.speed_scale = std::isfinite(pt.speed_scale)
            ? std::clamp(pt.speed_scale, 0.05F, 20.0F)
            : 1.0F;
    }
    for (std::uint32_t i = spline.point_count; i < max_spline_control_points; ++i) {
        spline.points[i] = SplineControlPoint{};
    }
    return spline;
}

enum class NavObstacleShape : std::uint8_t {
    box = 0U,
    cylinder = 1U,
};

[[nodiscard]] constexpr std::string_view to_token(
    const NavObstacleShape shape) noexcept {
    switch (shape) {
    case NavObstacleShape::box: return "box";
    case NavObstacleShape::cylinder: return "cylinder";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<NavObstacleShape> parse_nav_obstacle_shape(
    const std::string_view token) noexcept {
    if (token == "box") return NavObstacleShape::box;
    if (token == "cylinder") return NavObstacleShape::cylinder;
    return std::nullopt;
}

struct NavObstacleComponent {
    glm::vec3 center_offset{0.0F};
    glm::vec3 half_extents{0.75F, 1.0F, 0.75F};
    float radius = 0.75F;
    float height = 2.0F;
    float margin = 0.25F;
    float cost_penalty = 8.0F;
    NavObstacleShape shape = NavObstacleShape::box;
    bool enabled = true;
    bool block_navigation = true;

    friend bool operator==(
        const NavObstacleComponent&,
        const NavObstacleComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<NavObstacleComponent>);

[[nodiscard]] inline bool valid_nav_obstacle_component(
    const NavObstacleComponent& obs) noexcept {
    if (to_token(obs.shape) == "unknown") {
        return false;
    }
    const auto finite_abs = [](const float v, const float max_abs) noexcept {
        return std::isfinite(v) && std::abs(v) <= max_abs;
    };
    return finite_abs(obs.center_offset.x, maximum_collider_offset) &&
           finite_abs(obs.center_offset.y, maximum_collider_offset) &&
           finite_abs(obs.center_offset.z, maximum_collider_offset) &&
           std::isfinite(obs.half_extents.x) &&
           obs.half_extents.x >= minimum_collider_dimension &&
           obs.half_extents.x <= maximum_collider_dimension &&
           std::isfinite(obs.half_extents.y) &&
           obs.half_extents.y >= minimum_collider_dimension &&
           obs.half_extents.y <= maximum_collider_dimension &&
           std::isfinite(obs.half_extents.z) &&
           obs.half_extents.z >= minimum_collider_dimension &&
           obs.half_extents.z <= maximum_collider_dimension &&
           std::isfinite(obs.radius) &&
           obs.radius >= minimum_collider_dimension &&
           obs.radius <= maximum_collider_dimension &&
           std::isfinite(obs.height) &&
           obs.height >= minimum_collider_dimension &&
           obs.height <= maximum_collider_dimension &&
           std::isfinite(obs.margin) &&
           obs.margin >= 0.0F && obs.margin <= 10.0F &&
           std::isfinite(obs.cost_penalty) &&
           obs.cost_penalty >= 1.0F && obs.cost_penalty <= 100.0F;
}

[[nodiscard]] inline NavObstacleComponent sanitize_nav_obstacle_component(
    NavObstacleComponent obs) noexcept {
    if (to_token(obs.shape) == "unknown") {
        obs.shape = NavObstacleShape::box;
    }
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    obs.center_offset.x = clamp_or(
        obs.center_offset.x, -maximum_collider_offset, maximum_collider_offset, 0.0F);
    obs.center_offset.y = clamp_or(
        obs.center_offset.y, -maximum_collider_offset, maximum_collider_offset, 0.0F);
    obs.center_offset.z = clamp_or(
        obs.center_offset.z, -maximum_collider_offset, maximum_collider_offset, 0.0F);
    obs.half_extents.x = clamp_or(
        obs.half_extents.x, minimum_collider_dimension, maximum_collider_dimension, 0.75F);
    obs.half_extents.y = clamp_or(
        obs.half_extents.y, minimum_collider_dimension, maximum_collider_dimension, 1.0F);
    obs.half_extents.z = clamp_or(
        obs.half_extents.z, minimum_collider_dimension, maximum_collider_dimension, 0.75F);
    obs.radius = clamp_or(
        obs.radius, minimum_collider_dimension, maximum_collider_dimension, 0.75F);
    obs.height = clamp_or(
        obs.height, minimum_collider_dimension, maximum_collider_dimension, 2.0F);
    obs.margin = clamp_or(obs.margin, 0.0F, 10.0F, 0.25F);
    obs.cost_penalty = clamp_or(obs.cost_penalty, 1.0F, 100.0F, 8.0F);
    return obs;
}

enum class OffMeshTraversalKind : std::uint8_t {
    jump = 0U,
    drop = 1U,
    climb = 2U,
    teleport = 3U,
};

[[nodiscard]] constexpr std::string_view to_token(
    const OffMeshTraversalKind kind) noexcept {
    switch (kind) {
    case OffMeshTraversalKind::jump: return "jump";
    case OffMeshTraversalKind::drop: return "drop";
    case OffMeshTraversalKind::climb: return "climb";
    case OffMeshTraversalKind::teleport: return "teleport";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<OffMeshTraversalKind> parse_off_mesh_traversal_kind(
    const std::string_view token) noexcept {
    if (token == "jump") return OffMeshTraversalKind::jump;
    if (token == "drop") return OffMeshTraversalKind::drop;
    if (token == "climb") return OffMeshTraversalKind::climb;
    if (token == "teleport") return OffMeshTraversalKind::teleport;
    return std::nullopt;
}

struct OffMeshLinkComponent {
    glm::vec3 start_offset{0.0F, 0.0F, 0.0F};
    glm::vec3 end_offset{0.0F, 0.0F, 4.0F};
    SceneUuid target_node_uuid{};
    float radius = 0.75F;
    float cost_multiplier = 1.25F;
    float jump_height = 1.25F;
    float traversal_speed = 4.5F;
    OffMeshTraversalKind traversal_kind = OffMeshTraversalKind::jump;
    bool enabled = true;
    bool bidirectional = true;

    friend bool operator==(
        const OffMeshLinkComponent&,
        const OffMeshLinkComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<OffMeshLinkComponent>);

[[nodiscard]] inline bool valid_off_mesh_link_component(
    const OffMeshLinkComponent& link) noexcept {
    if (to_token(link.traversal_kind) == "unknown") {
        return false;
    }
    const auto finite_abs = [](const float v, const float max_abs) noexcept {
        return std::isfinite(v) && std::abs(v) <= max_abs;
    };
    return finite_abs(link.start_offset.x, 100'000.0F) &&
           finite_abs(link.start_offset.y, 100'000.0F) &&
           finite_abs(link.start_offset.z, 100'000.0F) &&
           finite_abs(link.end_offset.x, 100'000.0F) &&
           finite_abs(link.end_offset.y, 100'000.0F) &&
           finite_abs(link.end_offset.z, 100'000.0F) &&
           std::isfinite(link.radius) &&
           link.radius >= 0.1F && link.radius <= 20.0F &&
           std::isfinite(link.cost_multiplier) &&
           link.cost_multiplier >= 0.1F && link.cost_multiplier <= 100.0F &&
           std::isfinite(link.jump_height) &&
           link.jump_height >= 0.0F && link.jump_height <= 25.0F &&
           std::isfinite(link.traversal_speed) &&
           link.traversal_speed >= 0.25F && link.traversal_speed <= 50.0F;
}

[[nodiscard]] inline OffMeshLinkComponent sanitize_off_mesh_link_component(
    OffMeshLinkComponent link) noexcept {
    if (to_token(link.traversal_kind) == "unknown") {
        link.traversal_kind = OffMeshTraversalKind::jump;
    }
    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    for (int axis = 0; axis < 3; ++axis) {
        link.start_offset[axis] = clamp_or(
            link.start_offset[axis], -100'000.0F, 100'000.0F, 0.0F);
        link.end_offset[axis] = clamp_or(
            link.end_offset[axis],
            -100'000.0F,
            100'000.0F,
            axis == 2 ? 4.0F : 0.0F);
    }
    link.radius = clamp_or(link.radius, 0.1F, 20.0F, 0.75F);
    link.cost_multiplier = clamp_or(link.cost_multiplier, 0.1F, 100.0F, 1.25F);
    link.jump_height = clamp_or(link.jump_height, 0.0F, 25.0F, 1.25F);
    link.traversal_speed = clamp_or(link.traversal_speed, 0.25F, 50.0F, 4.5F);
    return link;
}

enum class NpcAiControlMode : std::uint8_t {
    fsm = 0U,
    behavior_tree = 1U,
};

[[nodiscard]] constexpr std::string_view to_token(
    const NpcAiControlMode mode) noexcept {
    switch (mode) {
    case NpcAiControlMode::fsm: return "fsm";
    case NpcAiControlMode::behavior_tree: return "behavior_tree";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<NpcAiControlMode> parse_npc_ai_control_mode(
    const std::string_view token) noexcept {
    if (token == "fsm") return NpcAiControlMode::fsm;
    if (token == "behavior_tree") return NpcAiControlMode::behavior_tree;
    return std::nullopt;
}

[[nodiscard]] inline bool valid_behavior_tree_relative_path(
    const std::string_view path) noexcept {
    constexpr std::string_view ext = ".nanebt.json";
    if (path.empty() || path.size() >= 256U ||
        path.size() <= ext.size() || !path.ends_with(ext) ||
        !component_detail::valid_utf8_text(path) ||
        path.front() == '/' || path.front() == '\\') {
        return false;
    }
    std::size_t segment_start = 0U;
    for (std::size_t i = 0U; i <= path.size(); ++i) {
        const bool at_end = (i == path.size());
        if (!at_end) {
            const unsigned char byte = static_cast<unsigned char>(path[i]);
            if (byte < 0x20U || byte == ':' || byte == '\\' ||
                byte == '"' || byte == '*' || byte == '?' ||
                byte == '<' || byte == '>' || byte == '|') {
                return false;
            }
        }
        if (at_end || path[i] == '/') {
            const std::string_view segment =
                path.substr(segment_start, i - segment_start);
            if (segment.empty() || segment == "." || segment == "..") {
                return false;
            }
            segment_start = i + 1U;
        }
    }
    return true;
}

struct NpcAiComponent {
    static constexpr std::size_t bt_path_capacity = 256U;
    static constexpr std::size_t clip_name_capacity = 64U;

    std::array<char, bt_path_capacity> behavior_tree_path{};
    SceneUuid target_node_uuid{};
    SceneUuid patrol_spline_uuid{};
    glm::vec3 patrol_point_a{0.0F, 0.0F, 0.0F};
    glm::vec3 patrol_point_b{6.0F, 0.0F, 0.0F};
    float walk_speed = 2.4F;
    float run_speed = 4.8F;
    float agent_radius = 0.4F;
    float agent_height = 1.8F;
    float stopping_distance = 1.1F;
    float attack_range = 1.75F;
    float attack_damage = 12.0F;
    float attack_cooldown = 1.2F;
    float sight_range = 18.0F;
    float sight_fov_degrees = 110.0F;
    float eye_height = 1.55F;
    float lose_sight_seconds = 3.5F;
    float hearing_range = 20.0F;
    float hearing_threshold = 0.15F;
    float flee_health_fraction = 0.2F;
    std::array<char, clip_name_capacity> idle_clip{"idle"};
    std::array<char, clip_name_capacity> walk_clip{"walk"};
    std::array<char, clip_name_capacity> run_clip{"run"};
    std::array<char, clip_name_capacity> jump_clip{"jump"};
    std::array<char, clip_name_capacity> attack_clip{"attack"};
    NpcAiControlMode mode = NpcAiControlMode::fsm;
    bool enabled = true;
    bool patrol_enabled = true;
    bool can_traverse_off_mesh_links = true;

    [[nodiscard]] std::string_view behavior_tree_path_view() const noexcept {
        return component_detail::fixed_cstr_view(behavior_tree_path);
    }
    [[nodiscard]] bool set_behavior_tree_path(
        const std::string_view v) noexcept {
        if (!v.empty() && !valid_behavior_tree_relative_path(v)) {
            return false;
        }
        return component_detail::set_fixed_cstr(behavior_tree_path, v);
    }

    [[nodiscard]] std::string_view idle_clip_view() const noexcept {
        return component_detail::fixed_cstr_view(idle_clip);
    }
    [[nodiscard]] bool set_idle_clip(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(idle_clip, v);
    }

    [[nodiscard]] std::string_view walk_clip_view() const noexcept {
        return component_detail::fixed_cstr_view(walk_clip);
    }
    [[nodiscard]] bool set_walk_clip(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(walk_clip, v);
    }

    [[nodiscard]] std::string_view run_clip_view() const noexcept {
        return component_detail::fixed_cstr_view(run_clip);
    }
    [[nodiscard]] bool set_run_clip(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(run_clip, v);
    }

    [[nodiscard]] std::string_view jump_clip_view() const noexcept {
        return component_detail::fixed_cstr_view(jump_clip);
    }
    [[nodiscard]] bool set_jump_clip(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(jump_clip, v);
    }

    [[nodiscard]] std::string_view attack_clip_view() const noexcept {
        return component_detail::fixed_cstr_view(attack_clip);
    }
    [[nodiscard]] bool set_attack_clip(const std::string_view v) noexcept {
        return component_detail::set_fixed_cstr(attack_clip, v);
    }

    friend bool operator==(
        const NpcAiComponent&,
        const NpcAiComponent&) = default;
};

static_assert(std::is_trivially_copyable_v<NpcAiComponent>);

[[nodiscard]] inline bool valid_npc_ai_component(
    const NpcAiComponent& npc) noexcept {
    if (to_token(npc.mode) == "unknown") {
        return false;
    }
    if (!component_detail::valid_fixed_cstr(npc.behavior_tree_path) ||
        !component_detail::valid_fixed_cstr(npc.idle_clip) ||
        !component_detail::valid_fixed_cstr(npc.walk_clip) ||
        !component_detail::valid_fixed_cstr(npc.run_clip) ||
        !component_detail::valid_fixed_cstr(npc.jump_clip) ||
        !component_detail::valid_fixed_cstr(npc.attack_clip)) {
        return false;
    }
    const std::string_view bt = npc.behavior_tree_path_view();
    if (!bt.empty() && !valid_behavior_tree_relative_path(bt)) {
        return false;
    }
    const auto finite_abs = [](const float v, const float max_abs) noexcept {
        return std::isfinite(v) && std::abs(v) <= max_abs;
    };
    return finite_abs(npc.patrol_point_a.x, 100'000.0F) &&
           finite_abs(npc.patrol_point_a.y, 100'000.0F) &&
           finite_abs(npc.patrol_point_a.z, 100'000.0F) &&
           finite_abs(npc.patrol_point_b.x, 100'000.0F) &&
           finite_abs(npc.patrol_point_b.y, 100'000.0F) &&
           finite_abs(npc.patrol_point_b.z, 100'000.0F) &&
           std::isfinite(npc.walk_speed) &&
           npc.walk_speed >= 0.1F && npc.walk_speed <= 40.0F &&
           std::isfinite(npc.run_speed) &&
           npc.run_speed >= npc.walk_speed && npc.run_speed <= 60.0F &&
           std::isfinite(npc.agent_radius) &&
           npc.agent_radius >= 0.1F && npc.agent_radius <= 5.0F &&
           std::isfinite(npc.agent_height) &&
           npc.agent_height >= 0.3F && npc.agent_height <= 10.0F &&
           std::isfinite(npc.stopping_distance) &&
           npc.stopping_distance >= 0.1F && npc.stopping_distance <= 25.0F &&
           std::isfinite(npc.attack_range) &&
           npc.attack_range >= 0.2F && npc.attack_range <= 50.0F &&
           std::isfinite(npc.attack_damage) &&
           npc.attack_damage >= 0.0F && npc.attack_damage <= 10'000.0F &&
           std::isfinite(npc.attack_cooldown) &&
           npc.attack_cooldown >= 0.05F && npc.attack_cooldown <= 60.0F &&
           std::isfinite(npc.sight_range) &&
           npc.sight_range >= 0.0F && npc.sight_range <= 500.0F &&
           std::isfinite(npc.sight_fov_degrees) &&
           npc.sight_fov_degrees >= 5.0F && npc.sight_fov_degrees <= 360.0F &&
           std::isfinite(npc.eye_height) &&
           npc.eye_height >= 0.1F && npc.eye_height <= 8.0F &&
           std::isfinite(npc.lose_sight_seconds) &&
           npc.lose_sight_seconds >= 0.1F && npc.lose_sight_seconds <= 120.0F &&
           std::isfinite(npc.hearing_range) &&
           npc.hearing_range >= 0.0F && npc.hearing_range <= 500.0F &&
           std::isfinite(npc.hearing_threshold) &&
           npc.hearing_threshold >= 0.0F && npc.hearing_threshold <= 10.0F &&
           std::isfinite(npc.flee_health_fraction) &&
           npc.flee_health_fraction >= 0.0F && npc.flee_health_fraction <= 1.0F;
}

[[nodiscard]] inline NpcAiComponent sanitize_npc_ai_component(
    NpcAiComponent npc) noexcept {
    if (to_token(npc.mode) == "unknown") {
        npc.mode = NpcAiControlMode::fsm;
    }
    const auto sanitize_str = [](auto& arr, const std::string_view fallback) noexcept {
        if (!component_detail::valid_fixed_cstr(arr)) {
            static_cast<void>(component_detail::set_fixed_cstr(arr, fallback));
            return;
        }
        const std::string_view v = component_detail::fixed_cstr_view(arr);
        if (v.empty() && !fallback.empty()) {
            static_cast<void>(component_detail::set_fixed_cstr(arr, fallback));
            return;
        }
        for (std::size_t i = v.size(); i < arr.size(); ++i) {
            arr[i] = '\0';
        }
    };
    if (!component_detail::valid_fixed_cstr(npc.behavior_tree_path)) {
        npc.behavior_tree_path.fill('\0');
    } else {
        const std::string_view bt = npc.behavior_tree_path_view();
        if (!bt.empty() && !valid_behavior_tree_relative_path(bt)) {
            npc.behavior_tree_path.fill('\0');
        } else {
            for (std::size_t i = bt.size(); i < npc.behavior_tree_path.size(); ++i) {
                npc.behavior_tree_path[i] = '\0';
            }
        }
    }
    sanitize_str(npc.idle_clip, "idle");
    sanitize_str(npc.walk_clip, "walk");
    sanitize_str(npc.run_clip, "run");
    sanitize_str(npc.jump_clip, "jump");
    sanitize_str(npc.attack_clip, "attack");

    const auto clamp_or = [](const float v,
                             const float lo,
                             const float hi,
                             const float fallback) noexcept {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    };
    for (int axis = 0; axis < 3; ++axis) {
        npc.patrol_point_a[axis] = clamp_or(
            npc.patrol_point_a[axis], -100'000.0F, 100'000.0F, 0.0F);
        npc.patrol_point_b[axis] = clamp_or(
            npc.patrol_point_b[axis],
            -100'000.0F,
            100'000.0F,
            axis == 0 ? 6.0F : 0.0F);
    }
    npc.walk_speed = clamp_or(npc.walk_speed, 0.1F, 40.0F, 2.4F);
    npc.run_speed = clamp_or(
        npc.run_speed, npc.walk_speed, 60.0F, std::max(4.8F, npc.walk_speed));
    npc.agent_radius = clamp_or(npc.agent_radius, 0.1F, 5.0F, 0.4F);
    npc.agent_height = clamp_or(npc.agent_height, 0.3F, 10.0F, 1.8F);
    npc.stopping_distance = clamp_or(npc.stopping_distance, 0.1F, 25.0F, 1.1F);
    npc.attack_range = clamp_or(npc.attack_range, 0.2F, 50.0F, 1.75F);
    npc.attack_damage = clamp_or(npc.attack_damage, 0.0F, 10'000.0F, 12.0F);
    npc.attack_cooldown = clamp_or(npc.attack_cooldown, 0.05F, 60.0F, 1.2F);
    npc.sight_range = clamp_or(npc.sight_range, 0.0F, 500.0F, 18.0F);
    npc.sight_fov_degrees = clamp_or(npc.sight_fov_degrees, 5.0F, 360.0F, 110.0F);
    npc.eye_height = clamp_or(npc.eye_height, 0.1F, 8.0F, 1.55F);
    npc.lose_sight_seconds = clamp_or(npc.lose_sight_seconds, 0.1F, 120.0F, 3.5F);
    npc.hearing_range = clamp_or(npc.hearing_range, 0.0F, 500.0F, 20.0F);
    npc.hearing_threshold = clamp_or(npc.hearing_threshold, 0.0F, 10.0F, 0.15F);
    npc.flee_health_fraction = clamp_or(npc.flee_health_fraction, 0.0F, 1.0F, 0.2F);
    return npc;
}

} // namespace nane
