#pragma once
#include "runtime_scene.hpp"
#include "lighting_settings.hpp"
#include "solar_day.hpp"
#include "punctual_light.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>

namespace nane {
inline constexpr float sun_direction_x = 0.447F;
inline constexpr float sun_direction_y = 0.707F;
inline constexpr float sun_direction_z = -0.548F;

// Fixed equatorial frame for a repeating local day. The default retains
// the original solar track for projects without geographic coordinates.
struct SolarOrbit {
    double noon_hour = 12;
    glm::vec3 pole{0, 0, -1};
    float declination_tangent = 0.35F;
    glm::vec2 right_ascension{}; // cosine, sine
    SolarOrbit() noexcept;
    explicit SolarOrbit(const SolarDay& day) noexcept;
};
struct SunState {
    glm::vec4 direction_intensity{};
    glm::vec4 color{};
    // RGB: visible sky radiance; w: sky illumination multiplier.
    glm::vec4 sky_zenith{};
    glm::vec4 sky_horizon{};
};
[[nodiscard]] double wrap_day_hour(double hour) noexcept;
[[nodiscard]] SunState evaluate_sun(double hour, const SolarOrbit& orbit = {}) noexcept;
struct MoonSettings;
struct alignas(16) MoonUniforms {
    glm::vec4 direction_radius{}; // World direction, sine of angular radius (zero when hidden).
    glm::vec4 radiance_sun_height{}; // RGB reflected light, true solar elevation for sky and stars.
    glm::vec4 disc_right{}; // World tangent, sun component along it.
    glm::vec4 disc_up{}; // Orbit normal, sun component toward the observer.
    [[nodiscard]] float illuminated_fraction() const noexcept { return 0.5F * (1.0F + disc_up.w); }
    [[nodiscard]] float night_weight() const noexcept;
};
[[nodiscard]] MoonUniforms evaluate_moon(const MoonSettings& moon, glm::vec3 sun_direction,
                                         const SolarOrbit& orbit = {}) noexcept;
struct MoonObservation {
    float azimuth{}, elevation{}, illuminated_fraction{};
};
[[nodiscard]] MoonObservation observe_moon(const MoonSettings& moon, const LightingSettings& clock,
                                            const SolarOrbit& orbit = {}) noexcept;
struct alignas(16) StarSkyUniforms {
    // World-to-galactic rotation rows. W holds visibility of bright stars,
    // visibility of the diffuse band, and scattered moonlight respectively.
    glm::vec4 center_stars{};
    glm::vec4 longitude90_band{};
    glm::vec4 pole_moonlight{};
};
[[nodiscard]] StarSkyUniforms evaluate_star_sky(glm::vec3 sun_direction, const MoonUniforms& moon,
                                               float precipitation, const SolarOrbit& orbit = {}) noexcept;
[[nodiscard]] float starlight_gain(const SunState& sun, const StarSkyUniforms& stars,
                                   const glm::vec4& cloud_layer) noexcept;
void advance_lighting_clock(LightingSettings &settings, double seconds, bool paused) noexcept;
inline constexpr unsigned gi_resolution = 64, gi_brick_size = 8;
inline constexpr unsigned gi_geometry_resolution = 128, gi_radiance_resolution = 96, gi_radiance_mips = 3;
inline constexpr unsigned gi_bricks_axis = gi_geometry_resolution / gi_brick_size;
inline constexpr unsigned gi_brick_count = gi_bricks_axis * gi_bricks_axis * gi_bricks_axis;
inline constexpr unsigned gi_probe_resolution = gi_resolution / 2;
inline constexpr unsigned gi_probe_lobes = 7; // Six diffuse hemispheres and filtered leaf transmission.
inline constexpr unsigned gi_max_triangles = 1'000'000;
inline constexpr unsigned gi_triangle_cache_limit = 16'000'000;
struct alignas(16) GiTriangle {
    glm::vec4 a{}, b{}, c{};
};
// Cold asset publication grows the cache; steady-state frames never resize it.
// Zero means the requested geometry exceeds the bounded cache/device range.
[[nodiscard]] constexpr std::uint32_t gi_cache_capacity(
    std::uint32_t current, std::uint64_t required, std::uint64_t storage_range) noexcept {
    const auto device_limit = storage_range / sizeof(GiTriangle);
    const auto limit = device_limit < gi_triangle_cache_limit
        ? device_limit : gi_triangle_cache_limit;
    if (required > limit || current > limit) return 0;
    std::uint64_t capacity = current;
    if (capacity == 0) capacity = limit < gi_max_triangles ? limit : gi_max_triangles;
    while (capacity < required) capacity = capacity > limit / 2 ? limit : capacity * 2;
    return static_cast<std::uint32_t>(capacity);
}
inline constexpr std::size_t max_sky_occluders = 16;
struct SkyOccluderFace {
    std::uint32_t instance{}, axis{};
    float plane{};
    glm::vec2 center{}, half_extent{};
};
struct SkyOccluderGroups {
    std::array<std::uint8_t, max_sky_occluders> order{};
    std::uint32_t ends = 0;
};
[[nodiscard]] SkyOccluderGroups group_sky_occluders(std::span<const SkyOccluderFace> faces) noexcept;

struct alignas(16) LightingUniforms {
    std::array<glm::mat4, 4> shadow_matrices{};
    glm::mat4 camera_view{1.0F};
    glm::vec4 shadow_splits{12, 32, 80, 192};
    glm::vec4 shadow_texel_depth{};
    glm::vec4 sun_direction_intensity{};
    glm::vec4 sun_color{};
    glm::vec4 sky_zenith{};
    glm::vec4 sky_horizon{};
    glm::vec4 volume_origin_cell{}; // Grid selected for the shared relight pass.
    // dynamic, GI enabled/ready, strength, exposure
    glm::vec4 options{};
    glm::vec4 volume_parameters{}; // Camera position and GI cutoff in metres.
    // x: active point/spot light count. Remaining lanes are reserved for the
    // clustered-lighting backend without changing the scene light ABI.
    glm::uvec4 local_light_counts{};
    // x/y: signed projection scales, z/w: near/far view distances.
    glm::vec4 cluster_projection{};
    // xy: output extent, zw: inverse output extent.
    glm::vec4 cluster_viewport{};
    // xyz: cluster dimensions, w: fixed per-cluster list capacity.
    glm::uvec4 cluster_dimensions{};
    glm::vec4 cloud_layer{}; // base, thickness, coverage, density
    glm::vec4 cloud_wind_shadow{}; // advected world X/Z, shadow strength
    glm::vec4 cloud_variation{}; // affected fraction, signed deviation range, vertical bounds in metres (min/max)
    glm::vec4 cloud_storm{}; // rain buildup, inverse squared glow radius, front blending, opaque deck
    glm::vec4 cloud_flash{}; // world-space discharge center, radiant strength
    glm::vec4 rain{}; // intensity, accumulated wetness, splash gain, seconds
    glm::vec4 rain_motion{}; // displacement in the wrapping local volume, shelter count
    glm::vec4 rain_velocity{}; // XYZ velocity, upper bound on horizontal sheltered travel in metres
    std::array<TransformRows, 8> rain_shelters{}; // world to unit box
    glm::vec4 cloud_cache{}; // world X/Z center, tile width, reference height for shadows
    glm::vec4 cloud_gradient{}; // normal / width, front offset / width in wind space, strength
    glm::vec4 gi_focus{}; // Continuous world-space center of the receiver falloff.
    glm::vec4 sky_occluder_info{}; // x: selected boxes; y: 16-bit mask of group ends.
    std::array<TransformRows, max_sky_occluders> sky_occluder_rows{}; // World to [-1,1]; Z is thinnest.
    glm::vec4 snow_motion{}; // wrapping world offset XYZ, periodic flutter phase
    glm::vec4 snowfall{}; // intensity, blizzard strength, horizontal wind direction X/Z
    MoonUniforms moon{};
    StarSkyUniforms stars{};
    std::array<glm::vec4, gi_cascade_count> gi_grids{}; // Probe origin and cell size, zero until published.
    glm::vec4 snow_flakes{1.F, 1.F, 1.F, 0.F}; // Diameter scale, size spread, turbulence, reserved
    glm::vec4 cluster_log{}; // log2 depth to slice scale, bias and inverse scale
};
static_assert(offsetof(LightingUniforms, snow_motion) == 1872);
static_assert(offsetof(LightingUniforms, gi_focus) == 1072);
static_assert(offsetof(LightingUniforms, sky_occluder_info) == 1088);
static_assert(offsetof(LightingUniforms, sky_occluder_rows) == 1104);
static_assert(offsetof(LightingUniforms, moon) == 1904);
static_assert(offsetof(LightingUniforms, stars) == 1968);
static_assert(offsetof(LightingUniforms, gi_grids) == 2016);
static_assert(offsetof(LightingUniforms, snow_flakes) == 2096);
static_assert(gi_cascade_count == 5 && sizeof(LightingUniforms) == 2128);
static_assert(sizeof(GiTriangle) == 48);
[[nodiscard]] SunState evaluate_sun(double hour, const SolarOrbit& orbit,
                                    const LightingUniforms& weather, glm::vec3 eye) noexcept;
[[nodiscard]] glm::vec3 fog_illumination(const LightingUniforms& lighting) noexcept;
// True when the continuous overcast cloud deck analytically extinguishes
// direct sunlight/moonlight (optical depth > 6.22 -> transmittance == 0)
// for every receiver in [min_y, max_y].
[[nodiscard]] bool cloud_deck_blocks_range(const LightingUniforms& lighting,
                                           float min_y, float max_y) noexcept;
struct LightingStatistics {
    std::uint64_t shadow_passes = 0, shadow_tiles = 0;
    std::uint32_t last_shadow_mask = 0;
    std::uint64_t geometry_updates = 0, radiance_updates = 0;
    std::uint64_t cloud_density_bakes = 0, cloud_shadow_bakes = 0;
    std::uint32_t ready_cascades = 0;
    std::uint32_t pending_bricks = 0, processed_triangles = 0;
    double oldest_geometry_ms = 0.0;
    std::uint64_t mesh_bytes = 0;
};
class DirtyVoxelBricks {
  public:
    void reset(glm::vec3 origin, float cell) noexcept;
    void scroll(glm::vec3 brick_aligned_origin) noexcept;
    [[nodiscard]] std::uint32_t storage_offset() const noexcept {
        return offset_.x | (offset_.y << 7U) | (offset_.z << 14U);
    }
    // Ignore a surface only if its entire diameter fits inside half a cell.
    // Geometry collection and both ends of a move must use the same rule.
    [[nodiscard]] bool resolves(const Bounds& b) const noexcept {
        return glm::dot(b.extent, b.extent) >= 0.0625F * cell_ * cell_;
    }
    void mark(const Bounds &bounds) noexcept;
    // Revisit any parent cells that were derived from a previous child snapshot.
    void propagate_to(DirtyVoxelBricks &parent) const noexcept;
    [[nodiscard]] bool intersects_dirty(const Bounds &bounds) const noexcept;
    void mark_all() noexcept { rows_.fill(0xffffU); count_ = gi_brick_count; }
    [[nodiscard]] std::array<std::uint32_t, gi_brick_count> take() noexcept;
    [[nodiscard]] std::size_t count() const noexcept { return count_; }
    [[nodiscard]] glm::vec3 origin() const noexcept { return origin_; }
    [[nodiscard]] float cell() const noexcept { return cell_; }

  private:
    glm::vec3 origin_{};
    glm::uvec3 offset_{}; // Physical voxel holding logical cell (0,0,0).
    float cell_ = 1.0F;
    static_assert(gi_bricks_axis == 16);
    std::array<std::uint16_t, gi_bricks_axis * gi_bricks_axis> rows_{};
    std::size_t count_ = 0;
};
// One finer 128-cubed resident grid fits in 64 cubed cells of its parent.
// The sentinel is outside every valid cell and disables reuse after a teleport.
struct VoxelOverlap {
    glm::uvec3 first{gi_geometry_resolution};
    std::uint32_t offset = 0;
    [[nodiscard]] bool contains(const Bounds &bounds, const DirtyVoxelBricks &parent) const noexcept;
};
[[nodiscard]] VoxelOverlap voxel_overlap(const DirtyVoxelBricks &parent, glm::vec4 child_grid,
                                         std::uint32_t child_offset) noexcept;
// Stable source identity includes generation and mesh range, never visible draw order.
struct VoxelSurface {
    SceneNodeId id{};
    std::uint32_t first = 0, count = 0;
    TransformRows transform{};
    Bounds local_bounds{};
    glm::vec4 color{1};
    std::uint32_t coarse_count = 0; // Optional reduced triangles immediately following the full range.
    [[nodiscard]] Bounds world_bounds() const noexcept {
        return transform_bounds(local_bounds, transform.x, transform.y, transform.z);
    }
};
class VoxelSceneTracker {
  public:
    void reserve();
    void begin_snapshot() noexcept { next_.clear(); }
    void append(VoxelSurface surface);
    void finish_snapshot(std::span<DirtyVoxelBricks> grids);
    void set_transform(SceneNodeId id, TransformRows transform, std::span<DirtyVoxelBricks> grids) noexcept;
    [[nodiscard]] float coverage_radius(glm::vec3 focus) const noexcept;
    [[nodiscard]] std::span<const VoxelSurface> surfaces() const noexcept { return current_; }
    [[nodiscard]] std::span<const Bounds> world_bounds() const noexcept { return world_bounds_; }
    [[nodiscard]] glm::vec3 grid_center(glm::vec3 eye, float cell) const noexcept;
    void clear() noexcept {
        current_.clear();
        next_.clear();
        world_bounds_.clear();
        coverage_min_ = coverage_max_ = {};
    }

  private:
    std::vector<VoxelSurface> current_{}, next_{};
    // The candidate scan reads only these contiguous bounds, not full surface records.
    std::vector<Bounds> world_bounds_{};
    glm::vec3 coverage_min_{}, coverage_max_{};
};
[[nodiscard]] std::array<glm::mat4, 4> shadow_cascades(const glm::mat4 &view, float aspect,
                                                       glm::vec3 light_direction,
                                                       unsigned tile_resolution = 1024) noexcept;
[[nodiscard]] std::array<glm::mat4, 4> shadow_cascades(const glm::mat4 &view, float aspect,
                                                       glm::vec3 light_direction,
                                                       unsigned tile_resolution,
                                                       float vertical_fov_degrees) noexcept;
} // namespace nane
