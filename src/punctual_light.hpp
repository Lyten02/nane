#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

namespace nane {

inline constexpr std::uint32_t maximum_local_lights = 4'096U;
inline constexpr float punctual_light_minimum_distance = 0.1F;

enum class PunctualLightType : std::uint8_t { point, spot };

enum class LocalLightBackend : std::uint8_t { off, forward, clustered, automatic };

[[nodiscard]] constexpr std::string_view to_token(LocalLightBackend backend) noexcept {
    switch (backend) {
    case LocalLightBackend::off: return "off";
    case LocalLightBackend::forward: return "forward";
    case LocalLightBackend::clustered: return "clustered";
    case LocalLightBackend::automatic: return "auto";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<LocalLightBackend> parse_local_light_backend(
    std::string_view value) noexcept {
    if (value == "off") return LocalLightBackend::off;
    if (value == "forward") return LocalLightBackend::forward;
    if (value == "clustered") return LocalLightBackend::clustered;
    if (value == "auto") return LocalLightBackend::automatic;
    return std::nullopt;
}

inline constexpr std::uint32_t local_light_cluster_x = 32U;
inline constexpr std::uint32_t local_light_cluster_y = 18U;
// Long views down streets can place many small lights in a distant
// logarithmic slice. An overflowing list costs a full scan per fragment.
inline constexpr std::uint32_t local_light_cluster_z = 32U;
inline constexpr std::uint32_t local_light_cluster_capacity = 160U;
inline constexpr std::uint32_t local_light_cluster_count =
    local_light_cluster_x * local_light_cluster_y * local_light_cluster_z;

struct LocalLightStatistics {
    std::uint32_t assignments = 0U;
    std::uint32_t overflow_clusters = 0U;
    std::uint32_t maximum_list_length = 0U;
    std::uint32_t dropped_lights = 0U;
};

// An optional game-supplied batch, independent of authored scene lights.
// Only points with a shadow near plane occupy the six-face atlas.
// Both kinds share maximum_local_lights with the authored scene.
inline constexpr std::uint32_t max_shadowed_runtime_lights = 96;
// Existing clients size their arrays for a fully shadowed batch.
inline constexpr std::uint32_t max_runtime_point_lights = max_shadowed_runtime_lights;
struct RuntimePointLight {
    // A zero near plane explicitly opts out of shadows and volume integration.
    // Keep the existing aggregate layout for compiled game modules.
    static constexpr float unshadowed = 0.F;
    [[nodiscard]] bool casts_shadow() const noexcept { return source_radius != unshadowed; }

    glm::vec3 position{};
    float range = 5.F;
    glm::vec3 color{1.F};
    float intensity_candela = 12.F;
    float source_radius = 0.15F;
    float scattering = 0.F;
    bool voxel_gi = true;
};

struct PunctualLight {
    glm::vec3 color{1.0F};
    float intensity_candela = 100.0F;
    float range = 10.0F;
    float inner_cone_degrees = 20.0F;
    float outer_cone_degrees = 30.0F;
    bool night_only = false;
    bool cast_shadows = false; // Project-visible tag for spot shadow selection.
    bool voxel_gi = true;

    friend bool operator==(const PunctualLight&, const PunctualLight&) = default;
};

// std430 record. Range and photometric properties are independent of node scale.
struct alignas(16) GpuPunctualLight {
    glm::vec4 position_range{};
    // W > 0.5 always means spot. Values outside [0,1] opt out of indirect
    // lighting without changing the direct shader or the std430 layout.
    static constexpr float type_tag(bool spot, bool indirect) noexcept {
        return spot ? (indirect ? 1.F : 2.F) : (indirect ? 0.F : -1.F);
    }
    // XYZ is the normalized world direction.
    glm::vec4 direction_type{};
    glm::vec4 color_intensity{};
    // Authored: XY spot angular scale/offset, Z night-only, W zero or -2 for a shadow candidate (CPU).
    // Runtime: X near plane, Y scattering, Z zero, W cube index + 1 or -1 without a cube.
    glm::vec4 spot_scale_offset{};

    [[nodiscard]] bool contributes_to_voxel_gi() const noexcept {
        return direction_type.w >= 0.F && direction_type.w <= 1.F && color_intensity.w > 0.F;
    }
};

static_assert(sizeof(GpuPunctualLight) == 64U);

// One frame, synchronous borrowing only. The project writes indices into the
// candidates span, in priority order. The renderer owns projection and storage.
struct SpotShadowCandidate {
    glm::vec3 position{};
    float range{};
    float intensity{};
    bool marked{};
    bool night_only{};
};
struct SpotShadowView {
    glm::vec3 eye{}, forward{};
    bool night{};
    std::span<const SpotShadowCandidate> candidates;
};
using SelectSpotShadowsFn = std::size_t (*)(std::uint64_t instance, bool preview,
    const SpotShadowView& view, std::span<std::uint32_t> output) noexcept;
// Optional view of authored spots, independent of shadow selection. The
// project opts individual lights in using indices from the borrowed span.
// Distances are camera-to-emitter metres. Zero disables that component.
struct alignas(16) SpotVisibility {
    float detail_m{}, cone_m{}, halo_m{}, halo_gain{};
    std::array<std::uint32_t, (maximum_local_lights + 31U) / 32U> mask{};

    void enable(std::size_t index) noexcept {
        if (index < maximum_local_lights) mask[index / 32U] |= 1U << (index % 32U);
    }
};
using SpotVisibilityFn = void (*)(std::uint64_t instance, bool preview,
    std::span<const GpuPunctualLight> authored, SpotVisibility& output) noexcept;
struct SpotLightHooks {
    SelectSpotShadowsFn select{};
    std::uint64_t instance{};
    bool preview{};
    SpotVisibilityFn visibility{};
};
using SpotShadowSelector = SpotLightHooks;

[[nodiscard]] glm::vec2 clustered_light_depth_range(
    std::span<const GpuPunctualLight> lights, const glm::mat4& view) noexcept;

[[nodiscard]] bool valid_punctual_light(
    const PunctualLight& light,
    PunctualLightType type) noexcept;
[[nodiscard]] float punctual_distance_attenuation(
    float distance,
    float range) noexcept;
[[nodiscard]] float punctual_spot_attenuation(
    float cosine,
    float inner_cone_degrees,
    float outer_cone_degrees) noexcept;
[[nodiscard]] bool set_punctual_light_pose(
    GpuPunctualLight& light, glm::vec3 position, glm::vec3 forward) noexcept;
[[nodiscard]] bool make_gpu_punctual_light(
    const PunctualLight& light,
    PunctualLightType type,
    const glm::mat4& world_transform,
    GpuPunctualLight& output) noexcept;

} // namespace nane
