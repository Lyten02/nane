#include "scene_visibility.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace nane {
namespace {
glm::vec4 row(const glm::mat4 &m, int i) noexcept {
    return {m[0][i], m[1][i], m[2][i], m[3][i]};
}
struct Projection {
    std::array<glm::vec2, 8> points{};
    glm::vec2 low{1.0F}, high{-1.0F};
    float near_depth = 0.0F, far_depth = 1.0F;
};
bool project(const std::array<glm::vec3, 8> &corners, const glm::mat4 &matrix,
             Projection &result) noexcept {
    for (std::size_t i = 0; i < corners.size(); ++i) {
        const glm::vec4 clip = matrix * glm::vec4(corners[i], 1.0F);
        // Clipping an occluder at the near plane requires new silhouette
        // vertices. Retain such objects instead of guessing that silhouette.
        if (!std::isfinite(clip.w) || clip.w <= 1.0e-5F ||
            clip.z >= clip.w || clip.z <= 0.0F) {
            return false;
        }
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        if (!std::isfinite(ndc.x) || !std::isfinite(ndc.y) || !std::isfinite(ndc.z)) {
            return false;
        }
        result.points[i] = glm::vec2(ndc) * 0.5F + 0.5F;
        result.low = glm::min(result.low, result.points[i]);
        result.high = glm::max(result.high, result.points[i]);
        result.near_depth = std::max(result.near_depth, ndc.z);
        result.far_depth = std::min(result.far_depth, ndc.z);
    }
    return true;
}
float cross(glm::vec2 a, glm::vec2 b) noexcept {
    return a.x * b.y - a.y * b.x;
}
} // namespace

Bounds transform_bounds(const Bounds &b, const glm::vec4 &x, const glm::vec4 &y,
                        const glm::vec4 &z) noexcept {
    const glm::vec4 c(b.center, 1.0F);
    return {{glm::dot(x, c), glm::dot(y, c), glm::dot(z, c)},
            {glm::dot(glm::abs(glm::vec3(x)), b.extent), glm::dot(glm::abs(glm::vec3(y)), b.extent),
             glm::dot(glm::abs(glm::vec3(z)), b.extent)}};
}

std::optional<float> ray_bounds_intersection(
    const glm::vec3 origin,
    const glm::vec3 direction,
    const Bounds& bounds) noexcept {
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) ||
        !std::isfinite(origin.z) || !std::isfinite(direction.x) ||
        !std::isfinite(direction.y) || !std::isfinite(direction.z) ||
        !std::isfinite(bounds.center.x) ||
        !std::isfinite(bounds.center.y) ||
        !std::isfinite(bounds.center.z) ||
        !std::isfinite(bounds.extent.x) ||
        !std::isfinite(bounds.extent.y) ||
        !std::isfinite(bounds.extent.z) ||
        bounds.extent.x < 0.0F || bounds.extent.y < 0.0F ||
        bounds.extent.z < 0.0F) {
        return std::nullopt;
    }
    float nearest = 0.0F;
    float farthest = std::numeric_limits<float>::infinity();
    constexpr float parallel_epsilon = 1.0e-7F;
    for (glm::length_t axis = 0; axis < 3; ++axis) {
        const float minimum = bounds.center[axis] - bounds.extent[axis];
        const float maximum = bounds.center[axis] + bounds.extent[axis];
        if (std::abs(direction[axis]) <= parallel_epsilon) {
            if (origin[axis] < minimum || origin[axis] > maximum) {
                return std::nullopt;
            }
            continue;
        }
        float entry = (minimum - origin[axis]) / direction[axis];
        float exit = (maximum - origin[axis]) / direction[axis];
        if (entry > exit) {
            std::swap(entry, exit);
        }
        nearest = std::max(nearest, entry);
        farthest = std::min(farthest, exit);
        if (nearest > farthest) {
            return std::nullopt;
        }
    }
    return farthest >= 0.0F
        ? std::optional<float>(nearest)
        : std::nullopt;
}
ViewFrustum::ViewFrustum(const glm::mat4 &m) noexcept {
    const auto w = row(m, 3);
    planes_ = {w + row(m, 0), w - row(m, 0), w + row(m, 1),
               w - row(m, 1), row(m, 2),     w - row(m, 2)};
}
bool ViewFrustum::clip_to_opaque_quad(glm::vec3 origin, glm::vec3 u, glm::vec3 v,
                                      const glm::mat4& vp, glm::vec3 eye) noexcept {
    glm::vec3 low(std::numeric_limits<float>::max()), high(std::numeric_limits<float>::lowest());
    const glm::vec4 a = vp * glm::vec4(origin, 1), du = vp * glm::vec4(u, 0), dv = vp * glm::vec4(v, 0);
    for (const float x : {-1.F, 1.F}) {
        for (const float y : {-1.F, 1.F}) {
            // Solve for the intersection of this viewport corner ray with the
            // quad directly in homogeneous coordinates, including near-plane crossings.
            const glm::vec2 ray(x,y);
            const glm::vec2 p = glm::vec2(a) - ray * a.w;
            const glm::vec2 s = glm::vec2(du) - ray * du.w;
            const glm::vec2 t = glm::vec2(dv) - ray * dv.w;
            const float det = s.x * t.y - t.x * s.y;
            if (std::abs(det) < 1.e-7F) return false;
            const float i = (t.x * p.y - p.x * t.y) / det, j = (p.x * s.y - s.x * p.y) / det;
            if (!(i > .00001F && i < .99999F && j > .00001F && j < .99999F)) return false;
            const auto hit = a + i * du + j * dv;
            const glm::vec3 p_world = origin + i * u + j * v;
            low = glm::min(low, p_world);
            high = glm::max(high, p_world);
            if (!(hit.z > 0 && hit.z < hit.w &&
                  glm::dot(planes_[4], glm::vec4(p_world, 1)) > 0)) return false;
        }
    }
    auto n = glm::cross(u,v);
    const float len = glm::length(n);
    if (!(len > 1.e-6F)) return false;
    n /= len;
    if (glm::dot(n, eye - origin) < 0) n = -n;
    // The six plane tests alone admit wide AABBs beyond the corners of a
    // short frustum. Its eight actual corners also bound the visible world axes.
    const auto inv_vp = glm::inverse(vp);
    for (const float x : {-1.F, 1.F}) {
        for (const float y : {-1.F, 1.F}) {
            const auto near = inv_vp * glm::vec4(x,y,1,1);
            if (!(near.w > 1.e-8F)) return false;
            const auto p = glm::vec3(near) / near.w;
            low = glm::min(low, p);
            high = glm::max(high, p);
        }
    }
    covered_region_ = Bounds{(low + high) * .5F, (high - low) * .5F + glm::vec3(.002F)};
    planes_[4] = glm::vec4(n, -glm::dot(n, origin) + .001F);
    return true;
}
bool ViewFrustum::intersects(const Bounds &b) const noexcept {
    if (covered_region_ && glm::any(glm::greaterThan(glm::abs(b.center - covered_region_->center),
                                                     b.extent + covered_region_->extent))) return false;
    for (const auto &p : planes_) {
        const float distance = glm::dot(glm::vec3(p), b.center) + p.w;
        const float radius = glm::dot(glm::abs(glm::vec3(p)), b.extent);
        if (distance + radius < -1.0e-4F) {
            return false;
        }
    }
    return true;
}
std::array<glm::vec3, 8> bounds_corners(const Bounds &b) noexcept {
    std::array<glm::vec3, 8> out{};
    for (unsigned i = 0; i < 8; ++i) {
        out[i] = b.center + b.extent * glm::vec3((i & 1U) ? 1.0F : -1.0F, (i & 2U) ? 1.0F : -1.0F,
                                                 (i & 4U) ? 1.0F : -1.0F);
    }
    return out;
}
void OcclusionGrid::clear() noexcept {
    depths_.fill(0.0F);
}
bool OcclusionGrid::has_coverage() const noexcept {
    return std::ranges::any_of(depths_, [](float depth) { return depth > 0.0F; });
}
void OcclusionGrid::add_box(const std::array<glm::vec3, 8> &corners, const glm::mat4 &vp,
                            const glm::vec2 guard) noexcept {
    Projection p;
    if (!project(corners, vp, p) || p.far_depth <= 0.0F) {
        return;
    }
    std::sort(p.points.begin(), p.points.end(),
              [](auto a, auto b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    std::array<glm::vec2, 16> hull{};
    unsigned count = 0;
    for (auto point : p.points) {
        while (count >= 2 &&
               cross(hull[count - 1] - hull[count - 2], point - hull[count - 1]) <= 0) {
            --count;
        }
        hull[count++] = point;
    }
    const unsigned lower = count + 1;
    for (int i = 6; i >= 0; --i) {
        const auto point = p.points[static_cast<std::size_t>(i)];
        while (count >= lower &&
               cross(hull[count - 1] - hull[count - 2], point - hull[count - 1]) <= 0) {
            --count;
        }
        hull[count++] = point;
    }
    if (count < 4) {
        return;
    }
    --count;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const glm::vec2 low = glm::vec2(x, y) / glm::vec2(width, height) - guard;
            const glm::vec2 high = glm::vec2(x + 1, y + 1) / glm::vec2(width, height) + guard;
            if (low.x < p.low.x || low.y < p.low.y || high.x > p.high.x || high.y > p.high.y) {
                continue;
            }
            bool inside = true;
            for (unsigned e = 0; e < count && inside; ++e) {
                const auto a = hull[e], edge = hull[(e + 1) % count] - a;
                for (const auto point :
                     std::array{low, high, glm::vec2(low.x, high.y), glm::vec2(high.x, low.y)}) {
                    if (cross(edge, point - a) <= 1.0e-6F) {
                        inside = false;
                        break;
                    }
                }
            }
            if (inside) {
                const auto cell = std::size_t(y) * width + x;
                depths_[cell] = std::max(depths_[cell], p.far_depth - 1.0e-5F);
            }
        }
    }
}
bool OcclusionGrid::occluded(const Bounds &bounds, const glm::mat4 &vp,
                             const glm::vec2 guard) const noexcept {
    // Project the 8 AABB corners incrementally in clip space (1 mat4*vec4 + 3 basis
    // scales instead of 8 full mat4*vec4 products) and avoid storing unused 2D points.
    const glm::vec4 c0 = vp * glm::vec4(bounds.center - bounds.extent, 1.0F);
    const glm::vec4 dx = vp[0] * (2.0F * bounds.extent.x);
    const glm::vec4 dy = vp[1] * (2.0F * bounds.extent.y);
    const glm::vec4 dz = vp[2] * (2.0F * bounds.extent.z);
    const glm::vec4 c100 = c0 + dx;
    const glm::vec4 c010 = c0 + dy;
    const glm::vec4 c110 = c100 + dy;
    const std::array<glm::vec4, 8> clips{
        c0, c100, c010, c110,
        c0 + dz, c100 + dz, c010 + dz, c110 + dz,
    };

    const bool non_negative_guard = guard.x >= 0.0F && guard.y >= 0.0F;
    glm::vec2 low{1.0F};
    glm::vec2 high{-1.0F};
    float near_depth = 0.0F;
    for (const glm::vec4 &clip : clips) {
        if (!std::isfinite(clip.w) || clip.w <= 1.0e-5F ||
            clip.z >= clip.w || clip.z <= 0.0F) {
            return false;
        }
        if (non_negative_guard &&
            (clip.x < -clip.w || clip.x >= clip.w || clip.y < -clip.w || clip.y >= clip.w)) {
            return false;
        }
        const float inv_w = 1.0F / clip.w;
        const float ndc_x = clip.x * inv_w;
        const float ndc_y = clip.y * inv_w;
        const float ndc_z = clip.z * inv_w;
        if (!std::isfinite(ndc_x) || !std::isfinite(ndc_y) || !std::isfinite(ndc_z)) {
            return false;
        }
        const glm::vec2 uv{ndc_x * 0.5F + 0.5F, ndc_y * 0.5F + 0.5F};
        low = glm::min(low, uv);
        high = glm::max(high, uv);
        near_depth = std::max(near_depth, ndc_z);
    }
    low -= guard;
    high += guard;
    if (low.x < 0.0F || low.y < 0.0F || high.x >= 1.0F || high.y >= 1.0F) {
        return false;
    }
    const auto x0 = static_cast<unsigned>(low.x * width),
               x1 = static_cast<unsigned>(high.x * width);
    const auto y0 = static_cast<unsigned>(low.y * height),
               y1 = static_cast<unsigned>(high.y * height);
    const float test_depth = near_depth + 1.0e-5F;
    for (auto y = y0; y <= y1; ++y) {
        const std::size_t row_offset = std::size_t(y) * width;
        for (auto x = x0; x <= x1; ++x) {
            if (depths_[row_offset + x] <= test_depth) {
                return false;
            }
        }
    }
    return true;
}
LodProjection lod_projection(const Bounds &bounds, const glm::mat4 &vp,
                             glm::vec2 resolution) noexcept {
    const auto x = row(vp, 0), y = row(vp, 1), w = row(vp, 3);
    const glm::vec4 center(bounds.center, 1);
    const float near_depth = glm::dot(w, center) - glm::dot(glm::abs(glm::vec3(w)), bounds.extent);
    if (near_depth <= 0) {
        return {};
    }
    const float focal = std::max(glm::length(glm::vec3(x)) * resolution.x * .5F,
                                 glm::length(glm::vec3(y)) * resolution.y * .5F);
    const float max_x =
        (std::abs(glm::dot(x, center)) + glm::dot(glm::abs(glm::vec3(x)), bounds.extent)) *
        resolution.x * .5F;
    const float max_y =
        (std::abs(glm::dot(y, center)) + glm::dot(glm::abs(glm::vec3(y)), bounds.extent)) *
        resolution.y * .5F;
    // Bound lateral and depth displacement, including off-axis perspective.
    return {near_depth, focal + std::max(max_x, max_y) / near_depth};
}
float lod_transform_scale(const glm::vec4 &row0, const glm::vec4 &row1,
                          const glm::vec4 &row2) noexcept {
    const glm::vec3 x(row0.x, row1.x, row2.x);
    const glm::vec3 y(row0.y, row1.y, row2.y);
    const glm::vec3 z(row0.z, row1.z, row2.z);
    const glm::vec3 diagonal(glm::dot(x, x), glm::dot(y, y), glm::dot(z, z));
    if (!std::isfinite(diagonal.x) || !std::isfinite(diagonal.y) || !std::isfinite(diagonal.z))
        return std::numeric_limits<float>::infinity();
    const float xy = std::abs(glm::dot(x, y));
    const float xz = std::abs(glm::dot(x, z));
    const float yz = std::abs(glm::dot(y, z));
    // sigma_max(A)^2 = lambda_max(A^T A) <= ||A^T A||_infinity.
    // Both this and trace(A^T A) are bounds; choose the tighter one. Orthogonal
    // columns give max(scale), avoiding Frobenius' sqrt(3) inflation for a
    // uniform scale. Keep operation order/padding in sync with lod_scale.glsl.
    const float gram_bound = std::max({diagonal.x + xy + xz, diagonal.y + xy + yz,
                                       diagonal.z + xz + yz});
    const float frobenius_squared = diagonal.x + diagonal.y + diagonal.z;
    return std::sqrt(std::min(gram_bound, frobenius_squared)) * 1.000002F;
}

unsigned select_lod(std::span<const float> errors, float scale, float distance, float pixels,
                    unsigned previous, float budget) noexcept {
    if (distance <= 0.0F || errors.empty()) {
        return 0;
    }
    unsigned selected = 0;
    for (unsigned i = 1; i < errors.size(); ++i) {
        // Coarsening requires a margin; refinement immediately respects the
        // nominal budget. Error cannot grow past the advertised pixel limit.
        const float threshold = budget * (i > previous ? 0.8F : 1.0F);
        if (errors[i] * scale * pixels / distance <= threshold) {
            selected = i;
        }
    }
    return selected;
}
} // namespace nane
