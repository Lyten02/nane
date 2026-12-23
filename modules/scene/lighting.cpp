#include "lighting.hpp"
#include "shadow_coverage.hpp"
#include "weather.hpp"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <numbers>
#include <tuple>

namespace nane {
SkyOccluderGroups group_sky_occluders(std::span<const SkyOccluderFace> faces) noexcept {
    SkyOccluderGroups groups;
    assert(faces.size() <= max_sky_occluders);
    if (faces.size() > max_sky_occluders) return groups;
    std::uint32_t used = 0;
    std::size_t written = 0;
    for (std::size_t first = 0; first < faces.size(); ++first) {
        if (used & (1U << first)) continue;
        const auto start = written;
        const auto& plane = faces[first];
        groups.order[written++] = static_cast<std::uint8_t>(first);
        used |= 1U << first;
        for (auto i = first + 1; i < faces.size(); ++i) {
            const auto& face = faces[i];
            if ((used & (1U << i)) || face.instance != plane.instance || face.axis != plane.axis ||
                face.plane != plane.plane) continue;
            bool disjoint = true;
            for (auto k = start; k < written; ++k) {
                const auto& other = faces[groups.order[k]];
                // Compare the original float coordinates in double; touching edges have zero overlap.
                if (std::abs(double(face.center.x) - other.center.x) < double(face.half_extent.x) + other.half_extent.x &&
                    std::abs(double(face.center.y) - other.center.y) < double(face.half_extent.y) + other.half_extent.y) {
                    disjoint = false;
                    break;
                }
            }
            if (disjoint) {
                groups.order[written++] = static_cast<std::uint8_t>(i);
                used |= 1U << i;
            }
        }
        groups.ends |= 1U << (written - 1);
    }
    return groups;
}

double wrap_day_hour(double hour) noexcept {
    if (!std::isfinite(hour))
        return 12.0;
    hour = std::fmod(hour, 24.0);
    return hour < 0 ? hour + 24.0 : hour;
}
void advance_lighting_clock(LightingSettings &settings, double seconds, bool paused) noexcept {
    if (!paused && settings.dynamic && settings.cycle && std::isfinite(seconds) && seconds > 0)
        settings.hour = wrap_day_hour(settings.hour + seconds * 24.0 / settings.day_seconds);
}
namespace {
constexpr float obliquity = glm::radians(23.44F);
}

SolarOrbit::SolarOrbit() noexcept {
    const float sine = declination_tangent / std::tan(obliquity);
    right_ascension = {std::sqrt(1.0F - sine * sine), sine};
}

SolarOrbit::SolarOrbit(const SolarDay& day) noexcept : SolarOrbit() {
    if (!day.valid()) return;
    // USNO approximate solar coordinates, https://aa.usno.navy.mil/faq/sun_approx
    // Freeze the ephemeris at local mean noon so midnight wraps continuously.
    using namespace std::chrono;
    const auto elapsed = sys_days{day.date} - sys_days{year{2000}/January/1};
    const double days_since_epoch = static_cast<double>(elapsed.count()) - day.longitude / 360.0;
    const double anomaly = glm::radians(357.529 + 0.98560028 * days_since_epoch);
    const double mean = 280.459 + 0.98564736 * days_since_epoch;
    const double longitude = glm::radians(mean + 1.915 * std::sin(anomaly) + 0.020 * std::sin(2 * anomaly));
    const double tilt = glm::radians(23.439 - 0.00000036 * days_since_epoch);
    const double ra = std::atan2(std::cos(tilt) * std::sin(longitude), std::cos(longitude));
    const double correction = std::remainder(mean - glm::degrees(ra), 360.0);
    noon_hour = wrap_day_hour(12 + day.utc_offset_hours - (day.longitude + correction) / 15.0);
    const double latitude = glm::radians(day.latitude);
    pole = {0, static_cast<float>(std::sin(latitude)), -static_cast<float>(std::cos(latitude))};
    declination_tangent = static_cast<float>(std::tan(tilt) * std::sin(ra));
    right_ascension = {static_cast<float>(std::cos(ra)), static_cast<float>(std::sin(ra))};
}

namespace {
// Estimate the fraction of the sky obscured above the observer. Use the
// advected front and the effective (rain-adjusted) layer sent to cloud_density.glsl.
float cloud_opacity(const LightingUniforms& weather, glm::vec3 eye) noexcept {
    const auto& layer = weather.cloud_layer;
    if (layer.z <= 0 || layer.w <= 0 || layer.y <= 0) return 0;
    float cover = layer.z;
    const auto& front = weather.cloud_gradient;
    if (front.w > 0) {
        const glm::vec2 position = glm::vec2(eye.x, eye.z) - glm::vec2(weather.cloud_wind_shadow);
        const float distance = glm::dot(position, glm::vec2(front)) - front.z;
        cover *= 1.0F - front.w * glm::smoothstep(-0.5F, 0.5F, distance);
    }
    // The continuous deck has a triangular density profile, centered at
    // 0.60 with half-width 0.30 and peak 1.50. Integrate only the part above us.
    const float h = std::clamp(((eye.y - layer.x) / layer.y - 0.60F) / 0.30F, -1.0F, 1.0F);
    const float edge = 1.0F - std::abs(h);
    const float above = h < 0 ? 1.0F - 0.5F * edge * edge : 0.5F * edge * edge;
    const float depth = 12.0F * 0.30F * 1.50F * layer.w * above;
    return cover * (1.0F - std::exp(-depth));
}

SunState solar_lighting(double hour, const SolarOrbit& orbit, float obscured) noexcept {
    // +X east, +Y up, -Z north. At transit the equator faces due south
    // in the northern hemisphere and the pole is elevated by the latitude.
    const float angle = static_cast<float>((wrap_day_hour(hour) - orbit.noon_hour + 6.0) * std::numbers::pi / 12.0);
    const float meridian = std::sin(angle);
    const glm::vec3 equator{std::cos(angle), -orbit.pole.z * meridian, orbit.pole.y * meridian};
    const glm::vec3 d = glm::normalize(equator + orbit.pole * orbit.declination_tangent);
    const float day = glm::smoothstep(-0.08F, 0.18F, d.y);
    const float high = glm::smoothstep(0.0F, 0.5F, d.y);
    // Suppress the low-sun contribution shared by the disk, cloud scattering,
    // fog and surface lighting. The normal daylight and night endpoints stay fixed.
    const float blocked = obscured * (1.0F - high);
    const glm::vec3 zenith = glm::mix(glm::vec3(0.12F, 0.32F, 0.72F), glm::vec3(0.19F, 0.21F, 0.24F), blocked);
    const glm::vec3 horizon = glm::mix(glm::vec3(0.8F, 0.24F, 0.06F), glm::vec3(0.31F, 0.32F, 0.34F), obscured);
    SunState result;
    result.direction_intensity = glm::vec4(d, 1.6F * glm::smoothstep(-0.015F, 0.12F, d.y) * (1.0F - blocked));
    result.color =
        glm::vec4(glm::mix(glm::vec3(1.0F, 0.28F, 0.08F), glm::vec3(1.0F, 0.94F, 0.82F), high + blocked * obscured), 1);
    result.sky_zenith = glm::vec4(
        glm::mix(glm::vec3(0.001F, 0.002F, 0.006F), zenith, day), 1);
    result.sky_horizon = glm::vec4(
        glm::mix(glm::vec3(0.003F, 0.005F, 0.012F),
                 glm::mix(horizon, glm::vec3(0.52F, 0.67F, 0.82F), high),
                 day),
        1);
    return result;
}
} // namespace

SunState evaluate_sun(double hour, const SolarOrbit& orbit) noexcept {
    return solar_lighting(hour, orbit, 0);
}
SunState evaluate_sun(double hour, const SolarOrbit& orbit, const LightingUniforms& weather, glm::vec3 eye) noexcept {
    return solar_lighting(hour, orbit, cloud_opacity(weather, eye));
}
MoonUniforms evaluate_moon(const MoonSettings& moon, glm::vec3 sun_direction, const SolarOrbit& orbit) noexcept {
    MoonUniforms result;
    result.radiance_sun_height.w = sun_direction.y;
    if (!moon.enabled) return result;

    // The ecliptic tangent reverses its northward component after the June solstice.
    const float sin_tilt = std::sin(obliquity) * orbit.right_ascension.x;
    const float cos_tilt = std::sqrt(1.0F - sin_tilt * sin_tilt);
    const glm::vec3 east = glm::normalize(glm::cross(orbit.pole, sun_direction));
    const glm::vec3 tangent = east * cos_tilt + glm::cross(sun_direction, east) * sin_tilt;
    const double angle = moon.phase * (2.0 * std::numbers::pi);
    const glm::vec3 axis = glm::normalize(sun_direction * static_cast<float>(std::cos(angle)) +
                                          tangent * static_cast<float>(std::sin(angle)));
    // Use the orbital frame even at conjunction and opposition, where
    // normalizing the projected sun vector would give an undefined tilt.
    const glm::vec3 up = glm::normalize(glm::cross(sun_direction, tangent));
    const glm::vec3 right = glm::cross(axis, up);
    result.disc_right = {right, glm::dot(sun_direction, right)};
    result.disc_up = {up, std::clamp(-glm::dot(sun_direction, axis), -1.0F, 1.0F)};
    const float radius = std::sin(glm::radians(moon.diameter_degrees * 0.5F));
    const bool visible = moon.intensity > 0 && moon.phase > 0 && moon.phase < 1 && axis.y > -radius;
    result.direction_radius = {axis, visible ? radius : 0.0F};
    const auto& [red, green, blue] = moon.color;
    result.radiance_sun_height = {glm::vec3(red, green, blue) * moon.intensity, sun_direction.y};
    return result;
}

MoonObservation observe_moon(const MoonSettings& moon, const LightingSettings& clock, const SolarOrbit& orbit) noexcept {
    if (!moon.enabled) return {};
    const glm::vec3 sun = clock.dynamic ? glm::vec3(evaluate_sun(clock.hour, orbit).direction_intensity)
        : glm::normalize(glm::vec3(sun_direction_x, sun_direction_y, sun_direction_z));
    const auto state = clock.dynamic ? evaluate_moon(moon, sun, orbit) : evaluate_moon(moon, sun);
    const auto& d = state.direction_radius;
    return {std::fmod(glm::degrees(std::atan2(d.z, d.x)) + 360.0F, 360.0F),
            glm::degrees(std::asin(std::clamp(d.y, -1.0F, 1.0F))), state.illuminated_fraction()};
}

float MoonUniforms::night_weight() const noexcept {
    if (direction_radius.w == 0 || glm::vec3(radiance_sun_height) == glm::vec3(0)) return 0;
    // The one shadow atlas changes owner only once the sun has faded to zero.
    const float night = 1.0F - glm::smoothstep(-0.16F, -0.015F, radiance_sun_height.w);
    return night * illuminated_fraction() * glm::smoothstep(0.0F, 0.12F, direction_radius.y);
}

StarSkyUniforms evaluate_star_sky(glm::vec3 sun_direction, const MoonUniforms& moon,
                                  float precipitation, const SolarOrbit& orbit) noexcept {
    if (sun_direction.y >= 0.0F) return {};

    // Project the sun onto the equator to share its clock, even at midnight.
    const glm::vec3 equator = glm::normalize(sun_direction - orbit.pole * glm::dot(orbit.pole, sun_direction));
    const glm::vec3 vernal = orbit.right_ascension.x * equator -
                             orbit.right_ascension.y * glm::cross(orbit.pole, equator);
    const glm::vec3 east = glm::cross(orbit.pole, vernal);
    const auto local = [&](float x, float y, float z) {
        return x * vernal + y * east + z * orbit.pole;
    };

    // The diffuse band needs a darker sky than the brightest individual stars.
    // Clouds obscure each ray later, so clear gaps stay clear even in a large bank.
    const float clear = 1.0F - glm::smoothstep(0.0F, 0.85F, precipitation);
    const float brightness = glm::dot(glm::vec3(moon.radiance_sun_height), glm::vec3(0.2126F, 0.7152F, 0.0722F));
    const float glare = glm::smoothstep(0.0F, 0.85F, brightness * moon.night_weight());
    const float stars = glm::smoothstep(0.0F, 0.21F, -sun_direction.y) * clear;
    const float band = glm::smoothstep(0.12F, 0.309017F, -sun_direction.y) * clear * (1.0F - glare);
    // ICRS to Galactic, ESA Gaia astrometry transformation (Hipparcos Vol. 1, Eq. 1.5.11).
    return {{local(-0.05487556F, -0.87343709F, -0.48383502F), stars},
            {local( 0.49410943F, -0.44482963F,  0.74698224F), band},
            {local(-0.86766615F, -0.19807637F,  0.45598378F), glare}};
}

float starlight_gain(const SunState& sun, const StarSkyUniforms& stars, const glm::vec4& cloud_layer) noexcept {
    if (stars.center_stars.w <= 0.0F) return 1.0F;
    // Half of the galactic great circle is always above the horizon. Use its
    // mean contribution so rotation alone does not invalidate voxel radiance.
    const float open_sky = 1.0F - cloud_layer.z * glm::smoothstep(0.0F, 1.0F, cloud_layer.w);
    const float fill = open_sky * (0.014F * stars.center_stars.w + 0.006F * stars.longitude90_band.w);
    // Normalize against the untinted dome so twilight never gets the deep-night
    // multiplier. Sky tint and intensity still control the whole indirect term.
    const float dome = 0.5F * (sun.sky_horizon.g + sun.sky_zenith.g);
    return 1.0F + fill / std::max(0.0035F, dome);
}

glm::vec3 fog_illumination(const LightingUniforms& lighting) noexcept {
    // Fog color is a daylight tint. Extinction stays independent of incoming
    // light, including when the medium absorbs light in complete darkness.
    // A fixed panorama has no measured sky color. Treat its authored
    // intensities as daylight-relative so the default tint stays intact.
    const bool dynamic = lighting.options.x > 0.5F;
    const glm::vec3 sky = dynamic ? 0.5F * (glm::vec3(lighting.sky_horizon) + glm::vec3(lighting.sky_zenith))
                                  : glm::vec3(1.0F);
    const glm::vec3 key = dynamic ? glm::vec3(lighting.sun_color) : glm::vec3(1.0F);
    // Calibrated to the default noon sky and directional light. The separate
    // shadowed scattering term remains directional and may exceed this ceiling.
    return glm::clamp(sky * (0.45F * lighting.sky_zenith.w) +
                      key * (0.55F * lighting.sun_direction_intensity.w), 0.0F, 1.0F);
}

bool cloud_deck_blocks_range(const LightingUniforms& lighting, float min_y, float max_y) noexcept {
    const float sun_y = lighting.sun_direction_intensity.y;
    if (lighting.cloud_wind_shadow.w <= 0.5F || lighting.cloud_layer.z <= 0.92F ||
        lighting.cloud_gradient.w > 0.0F || sun_y <= 0.0F || min_y > max_y) {
        return false;
    }
    const float deck_bottom = lighting.cloud_layer.x + 0.30F * lighting.cloud_layer.y;
    const float deck_top = lighting.cloud_layer.x + 0.90F * lighting.cloud_layer.y;
    if (max_y > deck_bottom || min_y + 150000.0F * sun_y < deck_top) {
        return false;
    }
    const float deck_weight = glm::smoothstep(0.92F, 1.0F, lighting.cloud_layer.z);
    // cloudDeckIntegral area = 2 * 0.30 * 1.50 * 0.5 = 0.45; extinction factor = 12 * 0.45 = 5.4.
    return (5.4F * lighting.cloud_layer.w * deck_weight) > 6.22F * sun_y;
}

void DirtyVoxelBricks::reset(glm::vec3 origin, float cell) noexcept {
    origin_ = origin;
    cell_ = cell;
    offset_ = {};
    mark_all();
}
namespace {
constexpr std::size_t brick_row(std::size_t y, std::size_t z) noexcept {
    assert(y < gi_bricks_axis && z < gi_bricks_axis);
    return z * gi_bricks_axis + y;
}
} // namespace
void DirtyVoxelBricks::scroll(glm::vec3 origin) noexcept {
    const glm::vec3 steps = (origin - origin_) / (gi_brick_size * cell_);
    const glm::vec3 rounded{std::round(steps.x), std::round(steps.y), std::round(steps.z)};
    // A teleport has no overlap. Also rebuild if float precision no longer
    // describes a whole-brick displacement accurately enough to reuse surfaces.
    if (!glm::all(glm::lessThan(glm::abs(rounded), glm::vec3(gi_bricks_axis))) ||
        !glm::all(glm::lessThan(glm::abs(steps - rounded), glm::vec3(0.0001F)))) {
        reset(origin, cell_);
        return;
    }
    const glm::ivec3 shift(rounded);
    const auto old = rows_;
    count_ = 0;
    for (int z = 0; z < static_cast<int>(gi_bricks_axis); ++z) {
        const int old_z = z + shift.z;
        for (int y = 0; y < static_cast<int>(gi_bricks_axis); ++y) {
            const int old_y = y + shift.y;
            unsigned mask = 0xffffU;
            if (old_z >= 0 && old_z < 16 && old_y >= 0 && old_y < 16) {
                const unsigned source = old[brick_row(static_cast<unsigned>(old_y), static_cast<unsigned>(old_z))];
                // Shift clean bits: uncovered X columns automatically remain dirty.
                const unsigned clean = (~source) & 0xffffU;
                mask = ~(shift.x < 0 ? clean << -shift.x : clean >> shift.x) & 0xffffU;
            }
            rows_[brick_row(static_cast<unsigned>(y), static_cast<unsigned>(z))] = static_cast<std::uint16_t>(mask);
            count_ += static_cast<unsigned>(std::popcount(mask));
        }
    }
    offset_ = (offset_ + glm::uvec3(shift) * gi_brick_size) & (gi_geometry_resolution - 1U);
    origin_ = origin;
}
namespace {
struct BrickRange {
    unsigned columns{}, first_y{}, end_y{}, first_z{}, end_z{};
};
BrickRange brick_range(const Bounds &b, glm::vec3 origin, float cell) noexcept {
    for (glm::length_t axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(b.center[axis]) || !std::isfinite(b.extent[axis]))
            return {0xffffU, 0, gi_bricks_axis, 0, gi_bricks_axis};
    }
    const auto lo = (b.center - b.extent - origin - cell * 0.002F) / (cell * gi_brick_size);
    const auto hi = (b.center + b.extent - origin + cell * 0.002F) / (cell * gi_brick_size);
    if (glm::any(glm::lessThan(hi, glm::vec3(0))) ||
        glm::any(glm::greaterThanEqual(lo, glm::vec3(gi_bricks_axis)))) return {};
    const auto first = glm::uvec3(glm::clamp(lo, glm::vec3(0), glm::vec3(gi_bricks_axis - 1)));
    const auto last = glm::uvec3(glm::clamp(hi, glm::vec3(0), glm::vec3(gi_bricks_axis - 1)));
    return {(2U << last.x) - (1U << first.x), first.y, last.y + 1, first.z, last.z + 1};
}
} // namespace
void DirtyVoxelBricks::mark(const Bounds &b) noexcept {
    const auto range = brick_range(b, origin_, cell_);
    for (unsigned z = range.first_z; z < range.end_z; ++z) {
        for (unsigned y = range.first_y; y < range.end_y; ++y) {
            auto &row = rows_[brick_row(y, z)];
            count_ += static_cast<unsigned>(std::popcount(range.columns & ~static_cast<unsigned>(row)));
            row |= static_cast<std::uint16_t>(range.columns);
        }
    }
}
void DirtyVoxelBricks::propagate_to(DirtyVoxelBricks &parent) const noexcept {
    const float width = cell_ * gi_brick_size;
    for (unsigned z = 0; z < gi_bricks_axis; ++z) {
        for (unsigned y = 0; y < gi_bricks_axis; ++y) {
            const auto row = rows_[brick_row(y, z)];
            if (!row) continue;
            const float first = static_cast<float>(std::countr_zero(row));
            const float end = static_cast<float>(std::bit_width(row));
            const glm::vec3 center{(first + end) * 0.5F, static_cast<float>(y) + 0.5F,
                                   static_cast<float>(z) + 0.5F};
            parent.mark({origin_ + center * width, glm::vec3(end - first, 1, 1) * (0.5F * width)});
        }
    }
}
VoxelOverlap voxel_overlap(const DirtyVoxelBricks &parent, glm::vec4 child_grid,
                           std::uint32_t child_offset) noexcept {
    if (child_grid.w * 2 != parent.cell()) return {};
    constexpr float inset = (gi_geometry_resolution - gi_resolution) * 0.5F;
    const auto start = (glm::vec3(child_grid) - inset * child_grid.w - parent.origin()) / parent.cell();
    const auto first = glm::round(start);
    if (!glm::all(glm::lessThanEqual(glm::abs(first - start), glm::vec3(0.0001F))) ||
        !glm::all(glm::greaterThanEqual(first, glm::vec3(0))) ||
        !glm::all(glm::lessThanEqual(first, glm::vec3(gi_geometry_resolution * 0.5F)))) return {};
    return {glm::uvec3(first), child_offset};
}
bool VoxelOverlap::contains(const Bounds &bounds, const DirtyVoxelBricks &parent) const noexcept {
    if (first.x == gi_geometry_resolution) return false;
    const auto center = (bounds.center - parent.origin()) / parent.cell() - glm::vec3(first);
    const auto radius = bounds.extent / parent.cell() + 0.002F;
    return glm::all(glm::greaterThanEqual(center - radius, glm::vec3(0))) &&
           glm::all(glm::lessThanEqual(center + radius, glm::vec3(gi_geometry_resolution * 0.5F)));
}
bool DirtyVoxelBricks::intersects_dirty(const Bounds &b) const noexcept {
    const auto range = brick_range(b, origin_, cell_);
    for (unsigned z = range.first_z; z < range.end_z; ++z)
        for (unsigned y = range.first_y; y < range.end_y; ++y)
            if ((rows_[brick_row(y, z)] & range.columns) != 0) return true;
    return false;
}
std::array<std::uint32_t, gi_brick_count> DirtyVoxelBricks::take() noexcept {
    std::array<std::uint32_t, gi_brick_count> result{};
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = (rows_[i / gi_bricks_axis] >> (i % gi_bricks_axis)) & 1U;
    rows_.fill(0);
    count_ = 0;
    return result;
}
void VoxelSceneTracker::reserve() {
    current_.reserve(max_scene_nodes + 2ULL);
    next_.reserve(max_scene_nodes + 2ULL);
    world_bounds_.reserve(max_scene_nodes + 2ULL);
}
void VoxelSceneTracker::append(VoxelSurface surface) {
    assert(next_.size() < next_.capacity());
    next_.push_back(surface);
}
namespace {
auto surface_key(const VoxelSurface &s) noexcept {
    return std::tuple(s.id.index, s.id.generation, s.first, s.count);
}
bool same_surface(const VoxelSurface &a, const VoxelSurface &b) noexcept {
    return surface_key(a) == surface_key(b) && a.coarse_count == b.coarse_count &&
           a.transform == b.transform && a.color == b.color &&
           a.local_bounds.center == b.local_bounds.center &&
           a.local_bounds.extent == b.local_bounds.extent;
}
} // namespace
void VoxelSceneTracker::finish_snapshot(std::span<DirtyVoxelBricks> grids) {
    const auto mark = [&](const Bounds &bounds) {
        for (auto &grid : grids) if (grid.resolves(bounds)) grid.mark(bounds);
    };
    std::sort(next_.begin(), next_.end(),
              [](const auto &a, const auto &b) { return surface_key(a) < surface_key(b); });
    std::size_t old = 0, next = 0;
    while (old < current_.size() || next < next_.size()) {
        if (next == next_.size() ||
            (old < current_.size() && surface_key(current_[old]) < surface_key(next_[next])))
            mark(current_[old++].world_bounds());
        else if (old == current_.size() || surface_key(next_[next]) < surface_key(current_[old]))
            mark(next_[next++].world_bounds());
        else {
            if (!same_surface(current_[old], next_[next])) {
                mark(current_[old].world_bounds());
                mark(next_[next].world_bounds());
            }
            ++old;
            ++next;
        }
    }
    current_.swap(next_);
    world_bounds_.clear();
    coverage_min_ = glm::vec3(std::numeric_limits<float>::max());
    coverage_max_ = -coverage_min_;
    for (const auto &surface : current_) {
        const Bounds b = surface.world_bounds();
        world_bounds_.push_back(b);
        coverage_min_ = glm::min(coverage_min_, b.center - b.extent);
        coverage_max_ = glm::max(coverage_max_, b.center + b.extent);
    }
}
glm::vec3 VoxelSceneTracker::grid_center(glm::vec3 eye, float cell) const noexcept {
    if (world_bounds_.empty()) return eye;
    // Padding for cone filtering plus half a brick for snapping. Short axes
    // remain anchored to the geometry even when it is viewed from far away.
    const float interior = (gi_resolution * 0.5F - gi_brick_size * 1.5F) * cell;
    const glm::vec3 middle = coverage_min_ * 0.5F + coverage_max_ * 0.5F;
    return glm::clamp(eye, glm::min(middle, coverage_min_ + interior),
                           glm::max(middle, coverage_max_ - interior));
}
float VoxelSceneTracker::coverage_radius(glm::vec3 focus) const noexcept {
    if (world_bounds_.empty()) return 0;
    const auto radius = glm::max(focus - coverage_min_, coverage_max_ - focus);
    return std::max({radius.x, radius.y, radius.z});
}
void VoxelSceneTracker::set_transform(SceneNodeId id, TransformRows transform,
                                      std::span<DirtyVoxelBricks> grids) noexcept {
    auto it = std::lower_bound(
        current_.begin(), current_.end(), id.index,
        [](const auto &surface, unsigned index) { return surface.id.index < index; });
    for (; it != current_.end() && it->id.index == id.index; ++it)
        if (it->id == id && it->transform != transform) {
            auto &bounds = world_bounds_[static_cast<std::size_t>(it - current_.begin())];
            for (auto &grid : grids) if (grid.resolves(bounds)) grid.mark(bounds);
            it->transform = transform;
            bounds = it->world_bounds();
            coverage_min_ = glm::min(coverage_min_, bounds.center - bounds.extent);
            coverage_max_ = glm::max(coverage_max_, bounds.center + bounds.extent);
            for (auto &grid : grids) if (grid.resolves(bounds)) grid.mark(bounds);
        }
}
std::array<glm::mat4, 4> shadow_cascades(const glm::mat4 &view, float aspect, glm::vec3 direction,
                                         unsigned tile_resolution) noexcept {
    return shadow_cascades(view, aspect, direction, tile_resolution, 65.0F);
}
std::array<glm::mat4, 4> shadow_cascades(const glm::mat4 &view, float aspect, glm::vec3 direction,
                                         unsigned tile_resolution,
                                         float vertical_fov_degrees) noexcept {
    assert(tile_resolution > 8);
    const glm::mat4 inverse = glm::inverse(view);
    constexpr auto& splits = shadow_split_depths;
    std::array<glm::mat4, 4> result{};
    const glm::vec3 up = std::abs(direction.y) > 0.98F ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0);
    const float clamped_fov = std::isfinite(vertical_fov_degrees)
        ? std::clamp(vertical_fov_degrees, 10.0F, 140.0F)
        : 65.0F;
    const float tangent = std::tan(glm::radians(clamped_fov) * 0.5F);
    // The light basis must not depend on subtraction of two large world positions.
    const auto light_rotation = glm::lookAt(glm::vec3(0), -direction, up);
    for (std::size_t cascade = 0; cascade < result.size(); ++cascade) {
        // The shader starts blending before the preceding split. Both maps must
        // cover that receiver band, including their complete PCF footprints.
        const float near_depth = cascade == 0 ? splits[0] : splits[cascade] * 0.9F;
        const float far_depth = splits[cascade + 1];
        const auto center = inverse * glm::vec4(0, 0, -(near_depth + far_depth) * 0.5F, 1);
        // Compute the radius in camera space so translation/rotation cannot change it.
        float radius = glm::length(glm::vec3(far_depth * tangent * aspect, far_depth * tangent,
                                             (far_depth - near_depth) * 0.5F));
        radius = std::ceil(radius * 16.0F) / 16.0F;
        const float resolution = static_cast<float>(tile_resolution);
        radius *= resolution / (resolution - 6.0F);
        const float texel = 2.0F * radius / resolution;
        auto light_center = glm::vec3(light_rotation * center);
        light_center = glm::round(light_center / texel) * texel;
        auto light_view = light_rotation;
        light_view[3] =
            glm::vec4(-light_center.x, -light_center.y, -light_center.z - radius - shadow_caster_padding, 1);
        auto projection =
            glm::ortho(-radius, radius, -radius, radius, 0.1F, 2.0F * radius + 2.0F * shadow_caster_padding);
        projection[1][1] *= -1;
        result[cascade] = projection * light_view;
    }
    return result;
}
} // namespace nane
