#pragma once

#include <glm/glm.hpp>
#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace nane {

struct Bounds {
    glm::vec3 center{0.0F};
    glm::vec3 extent{0.5F};
};
struct LodProjection {
    float nearest_depth = 0, pixels = 0;
};
[[nodiscard]] LodProjection lod_projection(const Bounds &bounds, const glm::mat4 &vp,
                                           glm::vec2 resolution) noexcept;

[[nodiscard]] Bounds transform_bounds(const Bounds &bounds, const glm::vec4 &row0,
                                      const glm::vec4 &row1, const glm::vec4 &row2) noexcept;

// Upper bound on the maximum stretch of the linear transform. Tight for TRS
// (including reflections), conservative for hierarchy-induced shear.
[[nodiscard]] float lod_transform_scale(const glm::vec4 &row0, const glm::vec4 &row1,
                                        const glm::vec4 &row2) noexcept;

// Returns the nearest non-negative distance along a normalized ray.
[[nodiscard]] std::optional<float> ray_bounds_intersection(
    glm::vec3 origin,
    glm::vec3 direction,
    const Bounds& bounds) noexcept;

// Vulkan clip volume: -w <= x,y <= w, 0 <= z <= w. Bounds tests are
// conservative, including nonuniform scale/shear and the near plane.
class ViewFrustum final {
  public:
    explicit ViewFrustum(const glm::mat4 &view_projection) noexcept;
    [[nodiscard]] bool intersects(const Bounds &bounds) const noexcept;
    // Tighten the reverse-Z far plane only if a genuine opaque parallelogram
    // covers the entire guarded viewport between its near and current far planes.
    bool clip_to_opaque_quad(glm::vec3 origin, glm::vec3 u, glm::vec3 v,
                             const glm::mat4& vp, glm::vec3 eye) noexcept;
    [[nodiscard]] const auto& covered_region() const noexcept { return covered_region_; }
    [[nodiscard]] const auto &planes() const noexcept {
        return planes_;
    }

  private:
    std::array<glm::vec4, 6> planes_{};
    std::optional<Bounds> covered_region_{};
};

// A cell is filled only when ALL four corners lie inside the silhouette of
// a real opaque convex occluder. Its stored depth is the FARTHEST box depth.
// Partially covered cells remain visible. No temporal data or GPU readback.
// Matrices and the uploaded grid use reverse-Z (near=1, far/unknown=0).
class OcclusionGrid final {
  public:
    static constexpr unsigned width = 32, height = 18;
    void clear() noexcept;
    [[nodiscard]] const auto &depths() const noexcept {
        return depths_;
    }
    [[nodiscard]] bool has_coverage() const noexcept;
    void add_box(const std::array<glm::vec3, 8> &world_corners, const glm::mat4 &view_projection,
                 glm::vec2 pixel_guard) noexcept;
    [[nodiscard]] bool occluded(const Bounds &world_bounds, const glm::mat4 &view_projection,
                                glm::vec2 pixel_guard) const noexcept;

  private:
    std::array<float, width * height> depths_{};
};

[[nodiscard]] std::array<glm::vec3, 8> bounds_corners(const Bounds &bounds) noexcept;
[[nodiscard]] unsigned select_lod(std::span<const float> errors, float world_scale,
                                  float nearest_distance, float projection_pixels,
                                  unsigned previous_lod, float pixel_error = 1.0F) noexcept;

} // namespace nane
