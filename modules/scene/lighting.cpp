#include "lighting.hpp"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <tuple>

namespace nane {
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
SunState evaluate_sun(double hour) noexcept {
    const float angle = static_cast<float>((wrap_day_hour(hour) - 6.0) * 3.141592653589793 / 12.0);
    const glm::vec3 d = glm::normalize(glm::vec3(std::cos(angle), std::sin(angle), -0.35F));
    const float day = glm::smoothstep(-0.08F, 0.18F, d.y);
    const float high = glm::smoothstep(0.0F, 0.5F, d.y);
    SunState result;
    result.direction_intensity = glm::vec4(d, 1.6F * glm::smoothstep(-0.015F, 0.12F, d.y));
    result.color =
        glm::vec4(glm::mix(glm::vec3(1.0F, 0.28F, 0.08F), glm::vec3(1.0F, 0.94F, 0.82F), high), 1);
    result.sky_zenith = glm::vec4(
        glm::mix(glm::vec3(0.001F, 0.002F, 0.006F), glm::vec3(0.12F, 0.32F, 0.72F), day), 1);
    result.sky_horizon = glm::vec4(
        glm::mix(glm::vec3(0.003F, 0.005F, 0.012F),
                 glm::mix(glm::vec3(0.8F, 0.24F, 0.06F), glm::vec3(0.52F, 0.67F, 0.82F), high),
                 day),
        1);
    return result;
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
    return surface_key(a) == surface_key(b) && a.transform == b.transform && a.color == b.color &&
           a.local_bounds.center == b.local_bounds.center &&
           a.local_bounds.extent == b.local_bounds.extent;
}
} // namespace
void VoxelSceneTracker::finish_snapshot(DirtyVoxelBricks &dirty) {
    std::sort(next_.begin(), next_.end(),
              [](const auto &a, const auto &b) { return surface_key(a) < surface_key(b); });
    std::size_t old = 0, next = 0;
    while (old < current_.size() || next < next_.size()) {
        if (next == next_.size() ||
            (old < current_.size() && surface_key(current_[old]) < surface_key(next_[next])))
            dirty.mark(current_[old++].world_bounds());
        else if (old == current_.size() || surface_key(next_[next]) < surface_key(current_[old]))
            dirty.mark(next_[next++].world_bounds());
        else {
            if (!same_surface(current_[old], next_[next])) {
                dirty.mark(current_[old].world_bounds());
                dirty.mark(next_[next].world_bounds());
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
void VoxelSceneTracker::set_transform(SceneNodeId id, TransformRows transform,
                                      DirtyVoxelBricks &dirty) noexcept {
    auto it = std::lower_bound(
        current_.begin(), current_.end(), id.index,
        [](const auto &surface, unsigned index) { return surface.id.index < index; });
    for (; it != current_.end() && it->id.index == id.index; ++it)
        if (it->id == id && it->transform != transform) {
            auto &bounds = world_bounds_[static_cast<std::size_t>(it - current_.begin())];
            dirty.mark(bounds);
            it->transform = transform;
            bounds = it->world_bounds();
            coverage_min_ = glm::min(coverage_min_, bounds.center - bounds.extent);
            coverage_max_ = glm::max(coverage_max_, bounds.center + bounds.extent);
            dirty.mark(bounds);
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
    constexpr std::array<float, 5> splits{0.1F, 12, 32, 80, 192};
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
            glm::vec4(-light_center.x, -light_center.y, -light_center.z - radius - 192.0F, 1);
        auto projection =
            glm::ortho(-radius, radius, -radius, radius, 0.1F, 2.0F * radius + 384.0F);
        projection[1][1] *= -1;
        result[cascade] = projection * light_view;
    }
    return result;
}
} // namespace nane
