#include "collision.hpp"
#include "collision_math.hpp"
#include "terrain_height.hpp"

#include <glm/geometric.hpp>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <limits>
#include <numeric>

namespace nane {
namespace {

constexpr float epsilon = 1.0e-6F;

constexpr std::array<glm::vec3, 21U> canonical_dop_axes{{
    {1.0F, 0.0F, 0.0F},
    {0.0F, 1.0F, 0.0F},
    {0.0F, 0.0F, 1.0F},
    {0.70710678F, 0.70710678F, 0.0F},
    {0.70710678F, -0.70710678F, 0.0F},
    {0.70710678F, 0.0F, 0.70710678F},
    {0.70710678F, 0.0F, -0.70710678F},
    {0.0F, 0.70710678F, 0.70710678F},
    {0.0F, 0.70710678F, -0.70710678F},
    {0.57735027F, 0.57735027F, 0.57735027F},
    {0.57735027F, 0.57735027F, -0.57735027F},
    {0.57735027F, -0.57735027F, 0.57735027F},
    {0.57735027F, -0.57735027F, -0.57735027F},
    {0.89442719F, 0.44721360F, 0.0F},
    {0.89442719F, -0.44721360F, 0.0F},
    {0.0F, 0.89442719F, 0.44721360F},
    {0.0F, 0.89442719F, -0.44721360F},
    {0.44721360F, 0.0F, 0.89442719F},
    {-0.44721360F, 0.0F, 0.89442719F},
    {0.81649658F, 0.40824829F, 0.40824829F},
    {0.40824829F, 0.81649658F, 0.40824829F},
}};

[[nodiscard]] Bounds transform_aabb_matrix(
    const Bounds& local,
    const glm::mat4& m) noexcept {
    const glm::vec3 world_center =
        glm::vec3(m * glm::vec4(local.center, 1.0F));
    glm::vec3 world_extent{0.0F};
    for (int row = 0; row < 3; ++row) {
        world_extent[row] =
            std::abs(m[0][row]) * local.extent.x +
            std::abs(m[1][row]) * local.extent.y +
            std::abs(m[2][row]) * local.extent.z;
    }
    return Bounds{.center = world_center, .extent = world_extent};
}

[[nodiscard]] bool segment_aabb_interval(
    const glm::vec3 p0,
    const glm::vec3 p1,
    const glm::vec3 half_extents,
    float& t_enter_out,
    float& t_exit_out) noexcept {
    const glm::vec3 d = p1 - p0;
    float t_enter = 0.0F;
    float t_exit = 1.0F;
    for (int axis = 0; axis < 3; ++axis) {
        if (std::abs(d[axis]) <= epsilon) {
            if (p0[axis] < -half_extents[axis] ||
                p0[axis] > half_extents[axis]) {
                return false;
            }
            continue;
        }
        const float inv = 1.0F / d[axis];
        float t1 = (-half_extents[axis] - p0[axis]) * inv;
        float t2 = (half_extents[axis] - p0[axis]) * inv;
        if (t1 > t2) {
            std::swap(t1, t2);
        }
        t_enter = std::max(t_enter, t1);
        t_exit = std::min(t_exit, t2);
        if (t_enter > t_exit) {
            return false;
        }
    }
    t_enter_out = t_enter;
    t_exit_out = t_exit;
    return true;
}

[[nodiscard]] float closest_segment_param_to_aabb(
    const glm::vec3 p0,
    const glm::vec3 p1,
    const glm::vec3 half_extents) noexcept {
    const glm::vec3 d = p1 - p0;
    std::array<float, 8> breaks{};
    std::size_t count = 0U;
    breaks[count++] = 0.0F;
    breaks[count++] = 1.0F;
    for (int axis = 0; axis < 3; ++axis) {
        if (std::abs(d[axis]) > epsilon) {
            const float inv = 1.0F / d[axis];
            const float t_neg = (-half_extents[axis] - p0[axis]) * inv;
            const float t_pos = (half_extents[axis] - p0[axis]) * inv;
            if (t_neg > 0.0F && t_neg < 1.0F) {
                breaks[count++] = t_neg;
            }
            if (t_pos > 0.0F && t_pos < 1.0F) {
                breaks[count++] = t_pos;
            }
        }
    }
    std::sort(
        breaks.begin(),
        breaks.begin() + static_cast<std::ptrdiff_t>(count));

    const auto dist_sq_at = [&](const float t) noexcept {
        const glm::vec3 p = p0 + d * t;
        const glm::vec3 clamped = glm::clamp(p, -half_extents, half_extents);
        const glm::vec3 diff = p - clamped;
        return glm::dot(diff, diff);
    };

    float best_t = 0.0F;
    float best_dist_sq = dist_sq_at(0.0F);
    if (const float d1 = dist_sq_at(1.0F); d1 < best_dist_sq) {
        best_dist_sq = d1;
        best_t = 1.0F;
    }

    for (std::size_t idx = 0U; idx + 1U < count; ++idx) {
        const float ta = breaks[idx];
        const float tb = breaks[idx + 1U];
        if (tb - ta <= 1.0e-7F) {
            continue;
        }
        const float t_mid = 0.5F * (ta + tb);
        const glm::vec3 p_mid = p0 + d * t_mid;
        float quad_a = 0.0F;
        float quad_b = 0.0F;
        for (int axis = 0; axis < 3; ++axis) {
            float bound = 0.0F;
            if (p_mid[axis] > half_extents[axis]) {
                bound = half_extents[axis];
            } else if (p_mid[axis] < -half_extents[axis]) {
                bound = -half_extents[axis];
            } else {
                continue;
            }
            quad_a += d[axis] * d[axis];
            quad_b += 2.0F * (p0[axis] - bound) * d[axis];
        }
        float candidate = ta;
        if (quad_a > epsilon) {
            candidate = std::clamp(-quad_b / (2.0F * quad_a), ta, tb);
        }
        const float candidate_dist_sq = dist_sq_at(candidate);
        if (candidate_dist_sq < best_dist_sq) {
            best_dist_sq = candidate_dist_sq;
            best_t = candidate;
        }
    }
    return best_t;
}

void closest_points_segments(
    const glm::vec3 p1,
    const glm::vec3 q1,
    const glm::vec3 p2,
    const glm::vec3 q2,
    glm::vec3& c1_out,
    glm::vec3& c2_out) noexcept {
    const glm::vec3 d1 = q1 - p1;
    const glm::vec3 d2 = q2 - p2;
    const glm::vec3 r = p1 - p2;
    const float a = glm::dot(d1, d1);
    const float e = glm::dot(d2, d2);
    const float f = glm::dot(d2, r);

    float s = 0.0F;
    float t = 0.0F;
    if (a <= epsilon && e <= epsilon) {
        c1_out = p1;
        c2_out = p2;
        return;
    }
    if (a <= epsilon) {
        t = std::clamp(f / e, 0.0F, 1.0F);
    } else {
        const float c = glm::dot(d1, r);
        if (e <= epsilon) {
            s = std::clamp(-c / a, 0.0F, 1.0F);
        } else {
            const float b = glm::dot(d1, d2);
            const float denom = a * e - b * b;
            if (denom != 0.0F) {
                s = std::clamp((b * f - c * e) / denom, 0.0F, 1.0F);
            }
            t = (b * s + f) / e;
            if (t < 0.0F) {
                t = 0.0F;
                s = std::clamp(-c / a, 0.0F, 1.0F);
            } else if (t > 1.0F) {
                t = 1.0F;
                s = std::clamp((b - c) / a, 0.0F, 1.0F);
            }
        }
    }
    c1_out = p1 + d1 * s;
    c2_out = p2 + d2 * t;
}

[[nodiscard]] bool segment_intersects_triangle(
    const glm::vec3 p0,
    const glm::vec3 p1,
    const glm::vec3 a,
    const glm::vec3 b,
    const glm::vec3 c,
    float& t_out) noexcept {
    const glm::vec3 dir = p1 - p0;
    const glm::vec3 e1 = b - a;
    const glm::vec3 e2 = c - a;
    const glm::vec3 h = glm::cross(dir, e2);
    const float det = glm::dot(e1, h);
    if (std::abs(det) <= 1.0e-8F) {
        return false;
    }
    const float inv_det = 1.0F / det;
    const glm::vec3 s = p0 - a;
    const float u = inv_det * glm::dot(s, h);
    if (u < 0.0F || u > 1.0F) {
        return false;
    }
    const glm::vec3 q = glm::cross(s, e1);
    const float v = inv_det * glm::dot(dir, q);
    if (v < 0.0F || u + v > 1.0F) {
        return false;
    }
    const float t = inv_det * glm::dot(e2, q);
    if (t < 0.0F || t > 1.0F) {
        return false;
    }
    t_out = t;
    return true;
}

struct Penetration {
    glm::vec3 normal{0.0F, 1.0F, 0.0F};
    glm::vec3 contact_point{0.0F};
    float depth = 0.0F;
};

[[nodiscard]] std::optional<Penetration> capsule_obb_penetration(
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float cap_radius,
    const glm::vec3 box_center,
    const glm::mat3& box_axes,
    const glm::vec3 box_half_extents) noexcept {
    const glm::mat3 inv_axes = glm::transpose(box_axes);
    const glm::vec3 p0 = inv_axes * (cap_a - box_center);
    const glm::vec3 p1 = inv_axes * (cap_b - box_center);

    const auto face_mtv = [&]() noexcept -> Penetration {
        float best_push = std::numeric_limits<float>::max();
        glm::vec3 best_local_normal{0.0F, 1.0F, 0.0F};
        for (int axis = 0; axis < 3; ++axis) {
            const float push_pos =
                (box_half_extents[axis] + cap_radius) -
                std::min(p0[axis], p1[axis]);
            if (push_pos < best_push) {
                best_push = push_pos;
                best_local_normal = glm::vec3{0.0F};
                best_local_normal[axis] = 1.0F;
            }
            const float push_neg =
                (box_half_extents[axis] + cap_radius) +
                std::max(p0[axis], p1[axis]);
            if (push_neg < best_push) {
                best_push = push_neg;
                best_local_normal = glm::vec3{0.0F};
                best_local_normal[axis] = -1.0F;
            }
        }
        const glm::vec3 wn = glm::normalize(box_axes * best_local_normal);
        const glm::vec3 mid = 0.5F * (cap_a + cap_b);
        return Penetration{
            .normal = wn,
            .contact_point = mid - wn * cap_radius,
            .depth = std::max(best_push, 0.0F),
        };
    };

    float t_enter = 0.0F;
    float t_exit = 0.0F;
    if (segment_aabb_interval(p0, p1, box_half_extents, t_enter, t_exit)) {
        return face_mtv();
    }

    const float best_t =
        closest_segment_param_to_aabb(p0, p1, box_half_extents);
    const glm::vec3 q_seg = p0 + (p1 - p0) * best_t;
    const glm::vec3 q_box =
        glm::clamp(q_seg, -box_half_extents, box_half_extents);
    const glm::vec3 diff = q_seg - q_box;
    const float dist_sq = glm::dot(diff, diff);
    if (dist_sq >= cap_radius * cap_radius) {
        return std::nullopt;
    }
    const float dist = std::sqrt(dist_sq);
    if (dist <= epsilon) {
        return face_mtv();
    }
    const glm::vec3 local_normal = diff / dist;
    return Penetration{
        .normal = glm::normalize(box_axes * local_normal),
        .contact_point = box_center + box_axes * q_box,
        .depth = cap_radius - dist,
    };
}

[[nodiscard]] std::optional<Penetration> capsule_sphere_penetration(
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float cap_radius,
    const glm::vec3 sphere_center,
    const float sphere_radius) noexcept {
    const glm::vec3 seg = cap_b - cap_a;
    const float seg_len_sq = glm::dot(seg, seg);
    float t = 0.0F;
    if (seg_len_sq > epsilon) {
        t = std::clamp(
            glm::dot(sphere_center - cap_a, seg) / seg_len_sq,
            0.0F,
            1.0F);
    }
    const glm::vec3 closest = cap_a + seg * t;
    const glm::vec3 diff = closest - sphere_center;
    const float combined = cap_radius + sphere_radius;
    const float dist_sq = glm::dot(diff, diff);
    if (dist_sq >= combined * combined) {
        return std::nullopt;
    }
    const float dist = std::sqrt(dist_sq);
    if (dist <= epsilon) {
        return Penetration{
            .normal = glm::vec3(0.0F, 1.0F, 0.0F),
            .contact_point = sphere_center + glm::vec3(0.0F, sphere_radius, 0.0F),
            .depth = combined,
        };
    }
    const glm::vec3 n = diff / dist;
    return Penetration{
        .normal = n,
        .contact_point = sphere_center + n * sphere_radius,
        .depth = combined - dist,
    };
}

[[nodiscard]] std::optional<Penetration> capsule_capsule_penetration(
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float cap_radius,
    const glm::vec3 other_a,
    const glm::vec3 other_b,
    const float other_radius) noexcept {
    glm::vec3 c1{0.0F};
    glm::vec3 c2{0.0F};
    closest_points_segments(cap_a, cap_b, other_a, other_b, c1, c2);
    const glm::vec3 diff = c1 - c2;
    const float combined = cap_radius + other_radius;
    const float dist_sq = glm::dot(diff, diff);
    if (dist_sq >= combined * combined) {
        return std::nullopt;
    }
    const float dist = std::sqrt(dist_sq);
    if (dist <= epsilon) {
        return Penetration{
            .normal = glm::vec3(0.0F, 1.0F, 0.0F),
            .contact_point = c2 + glm::vec3(0.0F, other_radius, 0.0F),
            .depth = combined,
        };
    }
    const glm::vec3 n = diff / dist;
    return Penetration{
        .normal = n,
        .contact_point = c2 + n * other_radius,
        .depth = combined - dist,
    };
}

[[nodiscard]] std::optional<Penetration> capsule_convex_hull_penetration(
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float cap_radius,
    const std::span<const glm::vec3> hull_vertices,
    const glm::vec3 hull_centroid,
    const glm::mat3& hull_axes) noexcept {
    if (hull_vertices.empty()) {
        return std::nullopt;
    }
    float best_depth = std::numeric_limits<float>::max();
    glm::vec3 best_normal{0.0F, 1.0F, 0.0F};

    const auto test_axis = [&](const glm::vec3 raw_axis) noexcept -> bool {
        const float len_sq = glm::dot(raw_axis, raw_axis);
        if (len_sq <= 1.0e-8F) {
            return true;
        }
        const glm::vec3 axis = raw_axis * (1.0F / std::sqrt(len_sq));
        float hull_min = std::numeric_limits<float>::max();
        float hull_max = -std::numeric_limits<float>::max();
        for (const glm::vec3 v : hull_vertices) {
            const float proj = glm::dot(axis, v);
            hull_min = std::min(hull_min, proj);
            hull_max = std::max(hull_max, proj);
        }
        const float pa = glm::dot(axis, cap_a);
        const float pb = glm::dot(axis, cap_b);
        const float cap_min = std::min(pa, pb) - cap_radius;
        const float cap_max = std::max(pa, pb) + cap_radius;
        if (cap_max <= hull_min || cap_min >= hull_max) {
            return false;
        }
        const float push_pos = hull_max - cap_min;
        const float push_neg = cap_max - hull_min;
        if (push_pos <= push_neg) {
            if (push_pos < best_depth) {
                best_depth = push_pos;
                best_normal = axis;
            }
        } else {
            if (push_neg < best_depth) {
                best_depth = push_neg;
                best_normal = -axis;
            }
        }
        return true;
    };

    const glm::vec3 seg_dir = cap_b - cap_a;
    for (const glm::vec3 local_dir : canonical_dop_axes) {
        const glm::vec3 world_axis = hull_axes * local_dir;
        if (!test_axis(world_axis)) {
            return std::nullopt;
        }
        if (glm::dot(seg_dir, seg_dir) > 1.0e-6F) {
            if (!test_axis(glm::cross(seg_dir, world_axis))) {
                return std::nullopt;
            }
        }
    }
    const glm::vec3 seg_mid = 0.5F * (cap_a + cap_b);
    if (!test_axis(seg_mid - hull_centroid)) {
        return std::nullopt;
    }

    // Closest vertex to capsule segment axis catches spherical cap bevels.
    const float seg_len_sq = glm::dot(seg_dir, seg_dir);
    glm::vec3 nearest_diff{0.0F};
    float nearest_dist_sq = std::numeric_limits<float>::max();
    for (const glm::vec3 v : hull_vertices) {
        float t = 0.0F;
        if (seg_len_sq > epsilon) {
            t = std::clamp(glm::dot(v - cap_a, seg_dir) / seg_len_sq, 0.0F, 1.0F);
        }
        const glm::vec3 diff = (cap_a + seg_dir * t) - v;
        const float d2 = glm::dot(diff, diff);
        if (d2 < nearest_dist_sq) {
            nearest_dist_sq = d2;
            nearest_diff = diff;
        }
    }
    if (!test_axis(nearest_diff)) {
        return std::nullopt;
    }

    if (best_depth <= 0.0F ||
        best_depth == std::numeric_limits<float>::max()) {
        return std::nullopt;
    }
    float max_sup = -std::numeric_limits<float>::max();
    glm::vec3 support_pt = hull_centroid;
    for (const glm::vec3 v : hull_vertices) {
        const float d = glm::dot(best_normal, v);
        if (d > max_sup) {
            max_sup = d;
            support_pt = v;
        }
    }
    return Penetration{
        .normal = best_normal,
        .contact_point = support_pt,
        .depth = best_depth,
    };
}

[[nodiscard]] std::optional<Penetration> capsule_triangle_penetration(
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float cap_radius,
    const glm::vec3 v0,
    const glm::vec3 v1,
    const glm::vec3 v2) noexcept {
    const glm::vec3 raw_n = glm::cross(v1 - v0, v2 - v0);
    const float raw_n_len = glm::length(raw_n);
    if (raw_n_len <= 1.0e-8F) {
        return std::nullopt;
    }
    const glm::vec3 tri_normal = raw_n / raw_n_len;

    float hit_t = 0.0F;
    if (segment_intersects_triangle(cap_a, cap_b, v0, v1, v2, hit_t)) {
        const glm::vec3 mid = 0.5F * (cap_a + cap_b);
        const float side = glm::dot(mid - v0, tri_normal);
        const glm::vec3 push_n = side >= 0.0F ? tri_normal : -tri_normal;
        const float d0 = glm::dot(cap_a - v0, push_n);
        const float d1 = glm::dot(cap_b - v0, push_n);
        const float depth = cap_radius - std::min(d0, d1);
        if (depth <= 0.0F) {
            return std::nullopt;
        }
        return Penetration{
            .normal = push_n,
            .contact_point = cap_a + (cap_b - cap_a) * hit_t,
            .depth = depth,
        };
    }

    float best_dist_sq = std::numeric_limits<float>::max();
    glm::vec3 best_seg_pt = cap_a;
    glm::vec3 best_tri_pt = v0;

    const auto consider = [&](const glm::vec3 sp, const glm::vec3 tp) noexcept {
        const glm::vec3 diff = sp - tp;
        const float d2 = glm::dot(diff, diff);
        if (d2 < best_dist_sq) {
            best_dist_sq = d2;
            best_seg_pt = sp;
            best_tri_pt = tp;
        }
    };

    consider(cap_a, closest_point_on_triangle(cap_a, v0, v1, v2));
    consider(cap_b, closest_point_on_triangle(cap_b, v0, v1, v2));

    glm::vec3 s_pt{0.0F};
    glm::vec3 e_pt{0.0F};
    closest_points_segments(cap_a, cap_b, v0, v1, s_pt, e_pt);
    consider(s_pt, e_pt);
    closest_points_segments(cap_a, cap_b, v1, v2, s_pt, e_pt);
    consider(s_pt, e_pt);
    closest_points_segments(cap_a, cap_b, v2, v0, s_pt, e_pt);
    consider(s_pt, e_pt);

    if (best_dist_sq >= cap_radius * cap_radius) {
        return std::nullopt;
    }
    const float dist = std::sqrt(best_dist_sq);
    glm::vec3 normal = tri_normal;
    if (dist > epsilon) {
        normal = (best_seg_pt - best_tri_pt) / dist;
    } else if (glm::dot(0.5F * (cap_a + cap_b) - v0, tri_normal) < 0.0F) {
        normal = -tri_normal;
    }
    return Penetration{
        .normal = normal,
        .contact_point = best_tri_pt,
        .depth = cap_radius - dist,
    };
}

[[nodiscard]] std::optional<RaycastHit> raycast_obb(
    const glm::vec3 origin,
    const glm::vec3 dir,
    const float max_dist,
    const glm::vec3 box_center,
    const glm::mat3& box_axes,
    const glm::vec3 half_extents) noexcept {
    const glm::mat3 inv_axes = glm::transpose(box_axes);
    const glm::vec3 local_o = inv_axes * (origin - box_center);
    const glm::vec3 local_d = inv_axes * dir;

    float t_min = -std::numeric_limits<float>::infinity();
    float t_max = max_dist;
    glm::vec3 enter_normal{0.0F};

    for (int axis = 0; axis < 3; ++axis) {
        if (std::abs(local_d[axis]) <= epsilon) {
            if (local_o[axis] < -half_extents[axis] ||
                local_o[axis] > half_extents[axis]) {
                return std::nullopt;
            }
            continue;
        }
        const float inv = 1.0F / local_d[axis];
        float t1 = (-half_extents[axis] - local_o[axis]) * inv;
        float t2 = (half_extents[axis] - local_o[axis]) * inv;
        float sign = -1.0F;
        if (t1 > t2) {
            std::swap(t1, t2);
            sign = 1.0F;
        }
        if (t1 > t_min) {
            t_min = t1;
            enter_normal = glm::vec3{0.0F};
            enter_normal[axis] = sign;
        }
        t_max = std::min(t_max, t2);
        if (t_min > t_max || t_max < 0.0F) {
            return std::nullopt;
        }
    }
    if (t_min > max_dist) {
        return std::nullopt;
    }
    const float hit_t = std::max(t_min, 0.0F);
    const glm::vec3 world_normal =
        t_min >= 0.0F
            ? glm::normalize(box_axes * enter_normal)
            : -dir;
    return RaycastHit{
        .point = origin + dir * hit_t,
        .normal = world_normal,
        .distance = hit_t,
    };
}

[[nodiscard]] std::optional<RaycastHit> raycast_sphere(
    const glm::vec3 origin,
    const glm::vec3 dir,
    const float max_dist,
    const glm::vec3 center,
    const float radius) noexcept {
    const glm::vec3 m = origin - center;
    const float c = glm::dot(m, m) - radius * radius;
    if (c <= 0.0F) {
        return RaycastHit{
            .point = origin,
            .normal = -dir,
            .distance = 0.0F,
        };
    }
    const float b = glm::dot(m, dir);
    if (b > 0.0F) {
        return std::nullopt;
    }
    const float disc = b * b - c;
    if (disc < 0.0F) {
        return std::nullopt;
    }
    const float t = -b - std::sqrt(disc);
    if (t < 0.0F || t > max_dist) {
        return std::nullopt;
    }
    const glm::vec3 point = origin + dir * t;
    return RaycastHit{
        .point = point,
        .normal = glm::normalize(point - center),
        .distance = t,
    };
}

[[nodiscard]] std::optional<RaycastHit> raycast_capsule(
    const glm::vec3 origin,
    const glm::vec3 dir,
    const float max_dist,
    const glm::vec3 point_a,
    const glm::vec3 point_b,
    const float radius) noexcept {
    std::optional<RaycastHit> best =
        raycast_sphere(origin, dir, max_dist, point_a, radius);
    if (const auto cap_b =
            raycast_sphere(origin, dir, max_dist, point_b, radius);
        cap_b && (!best || cap_b->distance < best->distance)) {
        best = cap_b;
    }

    const glm::vec3 axis = point_b - point_a;
    const float axis_len = glm::length(axis);
    if (axis_len <= epsilon) {
        return best;
    }
    const glm::vec3 u = axis / axis_len;
    const glm::vec3 ao = origin - point_a;
    const glm::vec3 ao_perp = ao - u * glm::dot(ao, u);
    const glm::vec3 d_perp = dir - u * glm::dot(dir, u);
    const float c = glm::dot(ao_perp, ao_perp) - radius * radius;
    const float a = glm::dot(d_perp, d_perp);
    if (c <= 0.0F) {
        const float proj = glm::dot(ao, u);
        if (proj >= 0.0F && proj <= axis_len) {
            return RaycastHit{
                .point = origin,
                .normal = -dir,
                .distance = 0.0F,
            };
        }
    }
    if (a > epsilon) {
        const float b = glm::dot(ao_perp, d_perp);
        const float disc = b * b - a * c;
        if (disc >= 0.0F) {
            const float t = (-b - std::sqrt(disc)) / a;
            if (t >= 0.0F && t <= max_dist &&
                (!best || t < best->distance)) {
                const glm::vec3 hit_pt = origin + dir * t;
                const float proj = glm::dot(hit_pt - point_a, u);
                if (proj >= 0.0F && proj <= axis_len) {
                    const glm::vec3 axis_pt = point_a + u * proj;
                    best = RaycastHit{
                        .point = hit_pt,
                        .normal = glm::normalize(hit_pt - axis_pt),
                        .distance = t,
                    };
                }
            }
        }
    }
    return best;
}

[[nodiscard]] std::optional<RaycastHit> raycast_convex_hull(
    const glm::vec3 origin,
    const glm::vec3 dir,
    const float max_dist,
    const std::span<const glm::vec3> hull_vertices,
    const glm::mat3& hull_axes) noexcept {
    if (hull_vertices.empty()) {
        return std::nullopt;
    }
    float t_enter = -std::numeric_limits<float>::infinity();
    float t_exit = max_dist;
    glm::vec3 enter_normal = -dir;

    for (const glm::vec3 local_axis : canonical_dop_axes) {
        const glm::vec3 n = glm::normalize(hull_axes * local_axis);
        float s_min = std::numeric_limits<float>::max();
        float s_max = -std::numeric_limits<float>::max();
        for (const glm::vec3 v : hull_vertices) {
            const float proj = glm::dot(n, v);
            s_min = std::min(s_min, proj);
            s_max = std::max(s_max, proj);
        }
        const float o_proj = glm::dot(n, origin);
        const float d_proj = glm::dot(n, dir);
        if (std::abs(d_proj) <= epsilon) {
            if (o_proj < s_min || o_proj > s_max) {
                return std::nullopt;
            }
            continue;
        }
        const float inv = 1.0F / d_proj;
        float t1 = (s_min - o_proj) * inv;
        float t2 = (s_max - o_proj) * inv;
        glm::vec3 n_in = -n;
        if (t1 > t2) {
            std::swap(t1, t2);
            n_in = n;
        }
        if (t1 > t_enter) {
            t_enter = t1;
            enter_normal = n_in;
        }
        t_exit = std::min(t_exit, t2);
        if (t_enter > t_exit || t_exit < 0.0F) {
            return std::nullopt;
        }
    }
    if (t_enter > max_dist) {
        return std::nullopt;
    }
    const float hit_t = std::max(t_enter, 0.0F);
    return RaycastHit{
        .point = origin + dir * hit_t,
        .normal = t_enter >= 0.0F ? enter_normal : -dir,
        .distance = hit_t,
    };
}

[[nodiscard]] bool raycast_triangle_double_sided(
    const glm::vec3 origin,
    const glm::vec3 dir,
    const float max_t,
    const glm::vec3 a,
    const glm::vec3 b,
    const glm::vec3 c,
    float& t_out,
    glm::vec3& normal_out) noexcept {
    const glm::vec3 e1 = b - a;
    const glm::vec3 e2 = c - a;
    const glm::vec3 h = glm::cross(dir, e2);
    const float det = glm::dot(e1, h);
    if (std::abs(det) <= 1.0e-8F) {
        return false;
    }
    const float inv_det = 1.0F / det;
    const glm::vec3 s = origin - a;
    const float u = inv_det * glm::dot(s, h);
    if (u < 0.0F || u > 1.0F) {
        return false;
    }
    const glm::vec3 q = glm::cross(s, e1);
    const float v = inv_det * glm::dot(dir, q);
    if (v < 0.0F || u + v > 1.0F) {
        return false;
    }
    const float t = inv_det * glm::dot(e2, q);
    if (t < 0.0F || t > max_t) {
        return false;
    }
    glm::vec3 n = glm::cross(e1, e2);
    const float n_len = glm::length(n);
    if (n_len <= 1.0e-8F) {
        return false;
    }
    n /= n_len;
    if (glm::dot(n, dir) > 0.0F) {
        n = -n;
    }
    t_out = t;
    normal_out = n;
    return true;
}

[[nodiscard]] std::optional<RaycastHit> raycast_procedural_terrain(
    const glm::vec3 origin,
    const glm::vec3 dir,
    const float max_dist) noexcept {
    constexpr float half_x = procedural_terrain_extent_x * 0.5F;
    constexpr float min_y = -6.0F;
    constexpr float max_y = 14.0F;
    const glm::vec3 box_min{-half_x, min_y, procedural_landscape_far_edge_z};
    const glm::vec3 box_max{half_x, max_y, procedural_landscape_near_edge_z};

    float t_enter = 0.0F;
    float t_exit = max_dist;
    for (int axis = 0; axis < 3; ++axis) {
        if (std::abs(dir[axis]) <= epsilon) {
            if (origin[axis] < box_min[axis] ||
                origin[axis] > box_max[axis]) {
                return std::nullopt;
            }
            continue;
        }
        const float inv = 1.0F / dir[axis];
        float t1 = (box_min[axis] - origin[axis]) * inv;
        float t2 = (box_max[axis] - origin[axis]) * inv;
        if (t1 > t2) {
            std::swap(t1, t2);
        }
        t_enter = std::max(t_enter, t1);
        t_exit = std::min(t_exit, t2);
        if (t_enter > t_exit) {
            return std::nullopt;
        }
    }

    const auto height_diff = [&](const float t) noexcept {
        const glm::vec3 p = origin + dir * t;
        return p.y - procedural_landscape_height(p.x, p.z);
    };

    float prev_t = t_enter;
    float prev_diff = height_diff(prev_t);
    if (prev_diff <= 0.0F) {
        const glm::vec3 hit_pt = origin + dir * prev_t;
        if (inside_procedural_terrain_xz(hit_pt.x, hit_pt.z)) {
            return RaycastHit{
                .point = hit_pt,
                .normal = procedural_landscape_normal(hit_pt.x, hit_pt.z),
                .distance = prev_t,
                .hit_terrain = true,
            };
        }
    }

    constexpr float march_step = 0.35F;
    bool done = false;
    for (float curr_t = t_enter + march_step; !done; curr_t += march_step) {
        if (curr_t >= t_exit) {
            curr_t = t_exit;
            done = true;
        }
        const glm::vec3 sample_p = origin + dir * curr_t;
        if (inside_procedural_terrain_xz(sample_p.x, sample_p.z)) {
            const float curr_diff =
                sample_p.y - procedural_landscape_height(sample_p.x, sample_p.z);
            if (prev_diff > 0.0F && curr_diff <= 0.0F) {
                float lo = prev_t;
                float hi = curr_t;
                for (int iter = 0; iter < 12; ++iter) {
                    const float mid = 0.5F * (lo + hi);
                    if (height_diff(mid) > 0.0F) {
                        lo = mid;
                    } else {
                        hi = mid;
                    }
                }
                const float hit_t = 0.5F * (lo + hi);
                const glm::vec3 hit_pt = origin + dir * hit_t;
                return RaycastHit{
                    .point = hit_pt,
                    .normal = procedural_landscape_normal(hit_pt.x, hit_pt.z),
                    .distance = hit_t,
                    .hit_terrain = true,
                };
            }
            prev_diff = curr_diff;
        }
        prev_t = curr_t;
    }
    return std::nullopt;
}

[[nodiscard]] Bounds union_bounds(
    const Bounds& a,
    const Bounds& b) noexcept {
    const glm::vec3 mn = glm::min(a.center - a.extent, b.center - b.extent);
    const glm::vec3 mx = glm::max(a.center + a.extent, b.center + b.extent);
    const glm::vec3 center = 0.5F * (mn + mx);
    const glm::vec3 half_span = 0.5F * (mx - mn);
    const glm::vec3 pad = glm::max(glm::abs(mn), glm::abs(mx)) * 1.0e-6F;
    const glm::vec3 extent =
        glm::max(half_span, glm::max(mx - center, center - mn)) + pad;
    return Bounds{.center = center, .extent = extent};
}

struct RayQuery {
    glm::vec3 origin{0.0F};
    glm::vec3 dir{0.0F, 0.0F, -1.0F};
    glm::vec3 inv_dir{0.0F};
    std::array<bool, 3> axis_parallel{false, false, false};
};

[[nodiscard]] RayQuery make_ray_query(
    const glm::vec3 origin,
    const glm::vec3 dir) noexcept {
    RayQuery q{};
    q.origin = origin;
    q.dir = dir;
    for (int axis = 0; axis < 3; ++axis) {
        if (std::abs(dir[axis]) <= collision_math_epsilon) {
            q.axis_parallel[static_cast<std::size_t>(axis)] = true;
            q.inv_dir[axis] = 0.0F;
        } else {
            q.axis_parallel[static_cast<std::size_t>(axis)] = false;
            q.inv_dir[axis] = 1.0F / dir[axis];
        }
    }
    return q;
}

[[nodiscard]] bool ray_aabb_t_enter(
    const RayQuery& ray,
    const float max_dist,
    const Bounds& aabb,
    float& t_enter_out) noexcept {
    const glm::vec3 bmin = aabb.center - aabb.extent;
    const glm::vec3 bmax = aabb.center + aabb.extent;
    float t_min = 0.0F;
    float t_max = max_dist;
    for (int axis = 0; axis < 3; ++axis) {
        if (ray.axis_parallel[static_cast<std::size_t>(axis)]) {
            if (ray.origin[axis] < bmin[axis] ||
                ray.origin[axis] > bmax[axis]) {
                return false;
            }
            continue;
        }
        const float inv = ray.inv_dir[axis];
        float t1 = (bmin[axis] - ray.origin[axis]) * inv;
        float t2 = (bmax[axis] - ray.origin[axis]) * inv;
        if (t1 > t2) {
            std::swap(t1, t2);
        }
        t_min = std::max(t_min, t1);
        t_max = std::min(t_max, t2);
        if (t_min > t_max) {
            return false;
        }
    }
    t_enter_out = t_min;
    return true;
}

template <typename MeshT, typename Fn>
void for_each_overlapping_chunk_triangle(
    const MeshT& shared,
    const glm::mat4& world_from_local,
    const Bounds& local_aabb,
    Fn&& on_triangle) noexcept(noexcept(
        on_triangle(glm::vec3{}, glm::vec3{}, glm::vec3{}))) {
    if (shared.chunk_bvh.empty() ||
        !aabb_overlaps(local_aabb, shared.local_aabb) ||
        !aabb_overlaps(local_aabb, shared.chunk_bvh[0].local_aabb)) {
        return;
    }
    std::array<std::uint32_t, 64> stack{};
    std::size_t sp = 0U;
    stack[sp++] = 0U;
    while (sp > 0U) {
        const auto& node = shared.chunk_bvh[stack[--sp]];
        if (node.is_leaf) {
            const auto& chunk = shared.chunks[node.left_or_chunk];
            const std::uint32_t end_tri =
                chunk.first_triangle + chunk.triangle_count;
            for (std::uint32_t t = chunk.first_triangle; t < end_tri; ++t) {
                const glm::vec3 v0 = glm::vec3(
                    world_from_local *
                    glm::vec4(
                        shared.positions[shared.indices[t * 3U + 0U]], 1.0F));
                const glm::vec3 v1 = glm::vec3(
                    world_from_local *
                    glm::vec4(
                        shared.positions[shared.indices[t * 3U + 1U]], 1.0F));
                const glm::vec3 v2 = glm::vec3(
                    world_from_local *
                    glm::vec4(
                        shared.positions[shared.indices[t * 3U + 2U]], 1.0F));
                if (!on_triangle(v0, v1, v2)) {
                    return;
                }
            }
            continue;
        }
        if (aabb_overlaps(
                local_aabb, shared.chunk_bvh[node.right].local_aabb)) {
            assert(sp < stack.size());
            if (sp < stack.size()) {
                stack[sp++] = node.right;
            }
        }
        if (aabb_overlaps(
                local_aabb,
                shared.chunk_bvh[node.left_or_chunk].local_aabb)) {
            assert(sp < stack.size());
            if (sp < stack.size()) {
                stack[sp++] = node.left_or_chunk;
            }
        }
    }
}

template <typename NodeT, typename Fn>
void traverse_bvh_aabb(
    const std::span<const NodeT> nodes,
    const Bounds& query_aabb,
    const std::uint32_t layer_mask,
    const std::uint8_t wanted_flags,
    const std::uint8_t leaf_flag,
    Fn&& on_leaf) noexcept(noexcept(
        on_leaf(NodeT{}.leaf_kind, std::uint32_t{0U}))) {
    if (nodes.empty()) {
        return;
    }
    const NodeT& root = nodes[0];
    if ((root.flags & wanted_flags) == 0U ||
        (root.layer_mask & layer_mask) == 0U ||
        !aabb_overlaps(query_aabb, root.world_aabb)) {
        return;
    }
    std::array<std::uint32_t, 128> stack{};
    std::size_t sp = 0U;
    stack[sp++] = 0U;
    while (sp > 0U) {
        const NodeT& node = nodes[stack[--sp]];
        if ((node.flags & leaf_flag) != 0U) {
            if (!on_leaf(node.leaf_kind, node.right_or_index)) {
                return;
            }
            continue;
        }
        const std::uint32_t right_idx = node.right_or_index;
        const NodeT& right = nodes[right_idx];
        if ((right.flags & wanted_flags) != 0U &&
            (right.layer_mask & layer_mask) != 0U &&
            aabb_overlaps(query_aabb, right.world_aabb)) {
            assert(sp < stack.size());
            if (sp < stack.size()) {
                stack[sp++] = right_idx;
            }
        }
        const std::uint32_t left_idx = node.left;
        const NodeT& left = nodes[left_idx];
        if ((left.flags & wanted_flags) != 0U &&
            (left.layer_mask & layer_mask) != 0U &&
            aabb_overlaps(query_aabb, left.world_aabb)) {
            assert(sp < stack.size());
            if (sp < stack.size()) {
                stack[sp++] = left_idx;
            }
        }
    }
}

} // namespace

CollisionWorld::CollisionWorld() {
    boxes_.reserve(256U);
    spheres_.reserve(64U);
    capsules_.reserve(64U);
    convex_hulls_.reserve(32U);
    shared_meshes_.reserve(16U);
    triangle_meshes_.reserve(32U);
    node_collider_lookup_.reserve(256U);
    bvh_nodes_.reserve(512U);
    bvh_parent_.reserve(512U);
    box_bvh_node_.reserve(256U);
    sphere_bvh_node_.reserve(64U);
    capsule_bvh_node_.reserve(64U);
    hull_bvh_node_.reserve(32U);
    tmesh_bvh_node_.reserve(32U);
    bvh_build_leaves_scratch_.reserve(512U);
    world_nodes_scratch_.reserve(256U);
    ancestor_scratch_.reserve(256U);
}

void CollisionWorld::clear() noexcept {
    boxes_.clear();
    spheres_.clear();
    capsules_.clear();
    convex_hulls_.clear();
    shared_meshes_.clear();
    uniform_shoe_sounds_.clear();
    triangle_meshes_.clear();
    std::fill(node_collider_lookup_.begin(), node_collider_lookup_.end(), NodeColliderRef{});
    bvh_nodes_.clear();
    bvh_parent_.clear();
    box_bvh_node_.clear();
    sphere_bvh_node_.clear();
    capsule_bvh_node_.clear();
    hull_bvh_node_.clear();
    tmesh_bvh_node_.clear();
    bvh_build_leaves_scratch_.clear();
    bvh_indexed_box_count_ = 0U;
    terrain_node_id_ = {};
    terrain_node_uuid_ = {};
    solid_count_ = 0U;
    trigger_count_ = 0U;
    terrain_enabled_ = false;
}

void CollisionWorld::register_node_collider(
    const SceneNodeId id,
    const ColliderStorageKind kind,
    const std::uint32_t first,
    const std::uint32_t count) {
    if (!id || id.index >= max_scene_nodes || count == 0U) {
        return;
    }
    if (id.index >= node_collider_lookup_.size()) {
        const std::size_t target = std::min(
            std::max(static_cast<std::size_t>(id.index) + 1U, node_collider_lookup_.size() * 2U),
            static_cast<std::size_t>(max_scene_nodes));
        node_collider_lookup_.resize(target, NodeColliderRef{});
    }
    node_collider_lookup_[id.index] = NodeColliderRef{
        .id = id,
        .kind = kind,
        .first = first,
        .count = count,
    };
}

const CollisionWorld::NodeColliderRef* CollisionWorld::find_node_collider(
    const SceneNodeId id) const noexcept {
    if (!id || id.index >= node_collider_lookup_.size()) {
        return nullptr;
    }
    const NodeColliderRef& ref = node_collider_lookup_[id.index];
    if (ref.id != id || ref.kind == ColliderStorageKind::none || ref.count == 0U) {
        return nullptr;
    }
    return &ref;
}

std::optional<std::uint32_t> CollisionWorld::intern_triangle_mesh(
    const std::string_view key,
    const CookedModelCollision& collision) {
    if (collision.triangle_positions.empty() ||
        collision.triangle_indices.size() < 3U) {
        return std::nullopt;
    }
    for (std::uint32_t idx = 0U; idx < shared_meshes_.size(); ++idx) {
        if (!key.empty() && shared_meshes_[idx].key == key) {
            return idx;
        }
    }

    SharedTriangleMesh mesh{};
    mesh.key = std::string(key);
    mesh.positions.reserve(collision.triangle_positions.size());
    glm::vec3 min_p(std::numeric_limits<float>::max());
    glm::vec3 max_p(std::numeric_limits<float>::lowest());
    for (const auto& p : collision.triangle_positions) {
        const glm::vec3 v{p[0], p[1], p[2]};
        if (!finite_vec3(v)) {
            return std::nullopt;
        }
        min_p = glm::min(min_p, v);
        max_p = glm::max(max_p, v);
        mesh.positions.push_back(v);
    }
    mesh.local_aabb = Bounds{
        .center = 0.5F * (min_p + max_p),
        .extent = glm::max(0.5F * (max_p - min_p), glm::vec3(0.001F)),
    };

    const std::size_t tri_count = collision.triangle_indices.size() / 3U;
    std::vector<glm::vec3> tri_centroids;
    tri_centroids.reserve(tri_count);
    for (std::size_t t = 0U; t < tri_count; ++t) {
        const std::uint32_t i0 = collision.triangle_indices[t * 3U + 0U];
        const std::uint32_t i1 = collision.triangle_indices[t * 3U + 1U];
        const std::uint32_t i2 = collision.triangle_indices[t * 3U + 2U];
        if (i0 >= mesh.positions.size() ||
            i1 >= mesh.positions.size() ||
            i2 >= mesh.positions.size()) {
            return std::nullopt;
        }
        tri_centroids.push_back(
            (mesh.positions[i0] + mesh.positions[i1] + mesh.positions[i2]) *
            (1.0F / 3.0F));
    }

    // Spatially partition triangles via longest-axis median split so chunk
    // AABBs stay tight instead of grouping arbitrary source index runs.
    const auto total_tris = static_cast<std::uint32_t>(tri_count);
    std::vector<std::uint32_t> tri_order(total_tris);
    std::iota(tri_order.begin(), tri_order.end(), 0U);

    constexpr std::uint32_t triangles_per_chunk = 32U;
    const std::size_t estimated_chunks =
        (tri_count + triangles_per_chunk - 1U) / triangles_per_chunk;
    mesh.indices.reserve(tri_count * 3U);
    const bool has_sounds = !collision.material_shoe_sounds.empty() && collision.triangle_materials.size() == tri_count;
    if (has_sounds) {
        mesh.shoe_sounds = collision.material_shoe_sounds;
        mesh.triangle_materials.reserve(tri_count);
    }
    mesh.chunks.reserve(estimated_chunks);
    mesh.chunk_bvh.reserve(std::max<std::size_t>(1U, estimated_chunks * 4U));

    const auto build_chunks = [&](auto& self,
                                  const std::uint32_t begin,
                                  const std::uint32_t end) -> std::uint32_t {
        const std::uint32_t count = end - begin;
        if (count == 0U) {
            return kInvalidBvhNode;
        }
        if (count <= triangles_per_chunk) {
            const auto first_out =
                static_cast<std::uint32_t>(mesh.indices.size() / 3U);
            glm::vec3 cmin(std::numeric_limits<float>::max());
            glm::vec3 cmax(std::numeric_limits<float>::lowest());
            for (std::uint32_t idx = begin; idx < end; ++idx) {
                const std::uint32_t src_t = tri_order[idx];
                if (has_sounds) mesh.triangle_materials.push_back(collision.triangle_materials[src_t]);
                for (std::uint32_t corner = 0U; corner < 3U; ++corner) {
                    const std::uint32_t vi =
                        collision.triangle_indices[src_t * 3U + corner];
                    mesh.indices.push_back(vi);
                    const glm::vec3& v = mesh.positions[vi];
                    cmin = glm::min(cmin, v);
                    cmax = glm::max(cmax, v);
                }
            }
            const Bounds chunk_bounds{
                .center = 0.5F * (cmin + cmax),
                .extent = glm::max(0.5F * (cmax - cmin), glm::vec3(0.001F)),
            };
            const auto chunk_idx = static_cast<std::uint32_t>(mesh.chunks.size());
            mesh.chunks.push_back(TriangleChunk{
                .local_aabb = chunk_bounds,
                .first_triangle = first_out,
                .triangle_count = count,
            });
            const auto node_idx =
                static_cast<std::uint32_t>(mesh.chunk_bvh.size());
            mesh.chunk_bvh.push_back(ChunkBvhNode{
                .local_aabb = chunk_bounds,
                .left_or_chunk = chunk_idx,
                .right = 0U,
                .is_leaf = true,
            });
            return node_idx;
        }

        glm::vec3 cent_min(std::numeric_limits<float>::max());
        glm::vec3 cent_max(std::numeric_limits<float>::lowest());
        for (std::uint32_t idx = begin; idx < end; ++idx) {
            const glm::vec3& c = tri_centroids[tri_order[idx]];
            cent_min = glm::min(cent_min, c);
            cent_max = glm::max(cent_max, c);
        }
        const glm::vec3 span = cent_max - cent_min;
        int axis = 0;
        if (span.y > span.x && span.y >= span.z) {
            axis = 1;
        } else if (span.z > span.x && span.z > span.y) {
            axis = 2;
        }
        const std::uint32_t mid = begin + count / 2U;
        std::nth_element(
            tri_order.begin() + static_cast<std::ptrdiff_t>(begin),
            tri_order.begin() + static_cast<std::ptrdiff_t>(mid),
            tri_order.begin() + static_cast<std::ptrdiff_t>(end),
            [&tri_centroids, axis](
                const std::uint32_t a, const std::uint32_t b) noexcept {
                return tri_centroids[a][axis] < tri_centroids[b][axis];
            });
        const auto node_idx =
            static_cast<std::uint32_t>(mesh.chunk_bvh.size());
        mesh.chunk_bvh.push_back(ChunkBvhNode{});
        const std::uint32_t left_idx = self(self, begin, mid);
        const std::uint32_t right_idx = self(self, mid, end);
        const Bounds combined = union_bounds(
            mesh.chunk_bvh[left_idx].local_aabb,
            mesh.chunk_bvh[right_idx].local_aabb);
        mesh.chunk_bvh[node_idx] = ChunkBvhNode{
            .local_aabb = combined,
            .left_or_chunk = left_idx,
            .right = right_idx,
            .is_leaf = false,
        };
        return node_idx;
    };
    static_cast<void>(build_chunks(build_chunks, 0U, total_tris));

    const auto out_idx = static_cast<std::uint32_t>(shared_meshes_.size());
    shared_meshes_.push_back(std::move(mesh));
    return out_idx;
}

void CollisionWorld::rebuild_from_scene(
    const SceneDocument& scene,
    const SceneNodeId excluded_node,
    const ModelBoundsProvider model_bounds,
    const ModelCollisionProvider model_collision,
    const bool skip_enabled_rigid_bodies) {
    clear();
    scene.build_world_nodes(world_nodes_scratch_, ancestor_scratch_);

    bool first_ground_seen = false;
    for (const SceneWorldNode& entry : world_nodes_scratch_) {
        if (!entry.world_visible || entry.id == excluded_node) {
            continue;
        }
        if (skip_enabled_rigid_bodies) {
            if (const auto rb = scene.rigid_body(entry.id);
                rb && rb->get().enabled) {
                continue;
            }
        }

        const auto explicit_collider = scene.collider(entry.id);
        if (entry.kind == SceneNodeKind::terrain) {
            if (!explicit_collider || explicit_collider->get().enabled) {
                if (!terrain_enabled_) {
                    terrain_enabled_ = true;
                    terrain_node_id_ = entry.id;
                    terrain_node_uuid_ = entry.uuid;
                }
            }
            if (!explicit_collider ||
                explicit_collider->get().shape == ColliderShape::auto_bounds) {
                continue;
            }
        }

        ColliderComponent resolved{};
        bool has_collision = false;
        if (explicit_collider) {
            resolved = sanitize_collider_component(explicit_collider->get());
            has_collision = resolved.enabled;
        } else if (entry.kind == SceneNodeKind::ground) {
            if (!first_ground_seen) {
                first_ground_seen = true;
                has_collision = true;
            }
        } else if (entry.kind == SceneNodeKind::cube ||
                   entry.kind == SceneNodeKind::model) {
            has_collision = true;
        }

        if (!has_collision) {
            continue;
        }

        const auto frame = decompose_affine_frame(entry.world_matrix, false);
        if (!frame) {
            continue;
        }
        const glm::vec3 world_offset =
            glm::vec3(entry.world_matrix[0]) * resolved.center_offset.x +
            glm::vec3(entry.world_matrix[1]) * resolved.center_offset.y +
            glm::vec3(entry.world_matrix[2]) * resolved.center_offset.z;
        const glm::vec3 base_center = frame->origin + world_offset;

        std::string_view asset_path{};
        if (entry.kind == SceneNodeKind::model) {
            if (const auto node_ref = scene.node(entry.id)) {
                asset_path = node_ref->get().asset_path;
            }
        }
        const CookedModelCollision* const cooked =
            entry.kind == SceneNodeKind::model
                ? model_collision(asset_path)
                : nullptr;
        const auto record_counts = [&](bool is_trigger) {
            if (is_trigger) ++trigger_count_; else ++solid_count_;
            if (!cooked || cooked->material_shoe_sounds.empty() || !find_node_collider(entry.id)) return;
            auto& ref = node_collider_lookup_[entry.id.index];
            if (ref.kind == ColliderStorageKind::triangle_mesh) return;
            const auto& sounds = cooked->material_shoe_sounds;
            const auto& sound = sounds.front();
            if (sound.empty() || !std::ranges::all_of(sounds, [&](const auto& s){ return s == sound; })) return;
            const auto it = std::ranges::find(uniform_shoe_sounds_, sound);
            ref.shoe_sound = static_cast<std::uint32_t>(it - uniform_shoe_sounds_.begin());
            if (it == uniform_shoe_sounds_.end()) uniform_shoe_sounds_.push_back(sound);
        };

        if (resolved.shape == ColliderShape::sphere) {
            const float max_scale = std::max(
                {frame->abs_scale.x, frame->abs_scale.y, frame->abs_scale.z});
            const float world_radius = std::max(
                resolved.radius * max_scale, minimum_collider_dimension);
            spheres_.push_back(SphereCollider{
                .center = base_center,
                .radius = world_radius,
                .local_center = resolved.center_offset,
                .local_radius = resolved.radius,
                .world_aabb = Bounds{
                    .center = base_center,
                    .extent = glm::vec3(world_radius),
                },
                .node_id = entry.id,
                .node_uuid = entry.uuid,
                .layer = resolved.collision_layer,
                .mask = resolved.collision_mask,
                .is_trigger = resolved.is_trigger,
            });
            register_node_collider(
                entry.id,
                ColliderStorageKind::sphere,
                static_cast<std::uint32_t>(spheres_.size() - 1U),
                1U);
            record_counts(resolved.is_trigger);
            continue;
        }

        if (resolved.shape == ColliderShape::capsule) {
            const float radial_scale =
                std::max(frame->abs_scale.x, frame->abs_scale.z);
            const float world_radius = std::max(
                resolved.radius * radial_scale, minimum_collider_dimension);
            const float half_segment =
                std::max(resolved.half_height * frame->abs_scale.y, 0.0F);
            const glm::vec3 up_vec = frame->axes[1] * half_segment;
            const glm::vec3 pa = base_center - up_vec;
            const glm::vec3 pb = base_center + up_vec;
            const glm::vec3 min_pt = glm::min(pa, pb) - glm::vec3(world_radius);
            const glm::vec3 max_pt = glm::max(pa, pb) + glm::vec3(world_radius);
            capsules_.push_back(CapsuleCollider{
                .point_a = pa,
                .point_b = pb,
                .radius = world_radius,
                .local_center = resolved.center_offset,
                .local_radius = resolved.radius,
                .local_half_height = resolved.half_height,
                .world_aabb = Bounds{
                    .center = 0.5F * (min_pt + max_pt),
                    .extent = 0.5F * (max_pt - min_pt),
                },
                .node_id = entry.id,
                .node_uuid = entry.uuid,
                .layer = resolved.collision_layer,
                .mask = resolved.collision_mask,
                .is_trigger = resolved.is_trigger,
            });
            register_node_collider(
                entry.id,
                ColliderStorageKind::capsule,
                static_cast<std::uint32_t>(capsules_.size() - 1U),
                1U);
            record_counts(resolved.is_trigger);
            continue;
        }

        if (resolved.shape == ColliderShape::box) {
            const glm::vec3 world_extents = glm::max(
                resolved.half_extents * frame->abs_scale,
                glm::vec3(minimum_collider_dimension));
            boxes_.push_back(OrientedBox{
                .center = base_center,
                .axes = frame->axes,
                .half_extents = world_extents,
                .local_center = resolved.center_offset,
                .local_half_extents = resolved.half_extents,
                .world_aabb = compute_obb_aabb(
                    base_center, frame->axes, world_extents),
                .node_id = entry.id,
                .node_uuid = entry.uuid,
                .layer = resolved.collision_layer,
                .mask = resolved.collision_mask,
                .is_trigger = resolved.is_trigger,
            });
            register_node_collider(
                entry.id,
                ColliderStorageKind::box,
                static_cast<std::uint32_t>(boxes_.size() - 1U),
                1U);
            record_counts(resolved.is_trigger);
            continue;
        }

        if (resolved.shape == ColliderShape::convex_hull) {
            if (cooked != nullptr && !cooked->convex_hull_vertices.empty()) {
                ConvexHullCollider hull{
                    .axes = frame->axes,
                    .node_id = entry.id,
                    .node_uuid = entry.uuid,
                    .layer = resolved.collision_layer,
                    .mask = resolved.collision_mask,
                    .is_trigger = resolved.is_trigger,
                };
                glm::vec3 hmin(std::numeric_limits<float>::max());
                glm::vec3 hmax(std::numeric_limits<float>::lowest());
                glm::vec3 sum{0.0F};
                const std::size_t limit = std::min(
                    cooked->convex_hull_vertices.size(),
                    maximum_cooked_convex_hull_vertices);
                for (std::size_t idx = 0U; idx < limit; ++idx) {
                    const auto& lv = cooked->convex_hull_vertices[idx];
                    const glm::vec3 local_pt =
                        glm::vec3(lv[0], lv[1], lv[2]) + resolved.center_offset;
                    const glm::vec3 wp =
                        glm::vec3(entry.world_matrix * glm::vec4(local_pt, 1.0F));
                    if (!finite_vec3(wp)) {
                        continue;
                    }
                    hull.local_vertices[hull.vertex_count] = local_pt;
                    hull.vertices[hull.vertex_count] = wp;
                    ++hull.vertex_count;
                    hmin = glm::min(hmin, wp);
                    hmax = glm::max(hmax, wp);
                    sum += wp;
                }
                if (hull.vertex_count >= 1U) {
                    hull.centroid = sum / static_cast<float>(hull.vertex_count);
                    hull.world_aabb = Bounds{
                        .center = 0.5F * (hmin + hmax),
                        .extent = glm::max(
                            0.5F * (hmax - hmin),
                            glm::vec3(minimum_collider_dimension)),
                    };
                    convex_hulls_.push_back(hull);
                    register_node_collider(
                        entry.id,
                        ColliderStorageKind::convex_hull,
                        static_cast<std::uint32_t>(convex_hulls_.size() - 1U),
                        1U);
                    record_counts(resolved.is_trigger);
                    continue;
                }
            }
            // Fallback to OBB when convex hull vertices are not yet resident.
            const glm::vec3 local_ext = entry.kind == SceneNodeKind::cube
                ? glm::vec3(1.0F)
                : resolved.half_extents;
            const glm::vec3 world_extents = glm::max(
                local_ext * frame->abs_scale, glm::vec3(minimum_collider_dimension));
            boxes_.push_back(OrientedBox{
                .center = base_center,
                .axes = frame->axes,
                .half_extents = world_extents,
                .local_center = resolved.center_offset,
                .local_half_extents = local_ext,
                .world_aabb = compute_obb_aabb(
                    base_center, frame->axes, world_extents),
                .node_id = entry.id,
                .node_uuid = entry.uuid,
                .layer = resolved.collision_layer,
                .mask = resolved.collision_mask,
                .is_trigger = resolved.is_trigger,
            });
            register_node_collider(
                entry.id,
                ColliderStorageKind::box,
                static_cast<std::uint32_t>(boxes_.size() - 1U),
                1U);
            record_counts(resolved.is_trigger);
            continue;
        }

        if (resolved.shape == ColliderShape::triangle_mesh) {
            if (cooked != nullptr) {
                const glm::mat4 world_from_local =
                    glm::translate(entry.world_matrix, resolved.center_offset);
                const float det = glm::determinant(world_from_local);
                if (std::isfinite(det) && std::abs(det) > 1.0e-8F) {
                    if (const auto mesh_idx =
                            intern_triangle_mesh(asset_path, *cooked)) {
                        const SharedTriangleMesh& shared =
                            shared_meshes_[*mesh_idx];
                        triangle_meshes_.push_back(TriangleMeshCollider{
                            .shared_mesh_index = *mesh_idx,
                            .local_center_offset = resolved.center_offset,
                            .world_from_local = world_from_local,
                            .local_from_world = glm::inverse(world_from_local),
                            .normal_matrix = glm::inverseTranspose(
                                glm::mat3(world_from_local)),
                            .world_aabb = transform_aabb_matrix(
                                shared.local_aabb, world_from_local),
                            .node_id = entry.id,
                            .node_uuid = entry.uuid,
                            .layer = resolved.collision_layer,
                            .mask = resolved.collision_mask,
                            .is_trigger = resolved.is_trigger,
                        });
                        register_node_collider(
                            entry.id,
                            ColliderStorageKind::triangle_mesh,
                            static_cast<std::uint32_t>(triangle_meshes_.size() - 1U),
                            1U);
                        record_counts(resolved.is_trigger);
                        continue;
                    }
                }
            }
        }

        // ColliderShape::auto_bounds (or fallback when cooked mesh isn't loaded)
        if (entry.kind == SceneNodeKind::ground) {
            constexpr float slab_half_thickness = 0.25F;
            const glm::vec3 world_extents{
                std::max(frame->abs_scale.x, minimum_collider_dimension),
                slab_half_thickness,
                std::max(frame->abs_scale.z, minimum_collider_dimension),
            };
            const glm::vec3 slab_center =
                base_center - frame->axes[1] * slab_half_thickness;
            boxes_.push_back(OrientedBox{
                .center = slab_center,
                .axes = frame->axes,
                .half_extents = world_extents,
                .local_center = resolved.center_offset,
                .local_half_extents = glm::vec3(1.0F, slab_half_thickness, 1.0F),
                .world_aabb = compute_obb_aabb(
                    slab_center, frame->axes, world_extents),
                .node_id = entry.id,
                .node_uuid = entry.uuid,
                .layer = resolved.collision_layer,
                .mask = resolved.collision_mask,
                .fixed_ground_slab = true,
                .is_trigger = resolved.is_trigger,
            });
            register_node_collider(
                entry.id,
                ColliderStorageKind::box,
                static_cast<std::uint32_t>(boxes_.size() - 1U),
                1U);
            record_counts(resolved.is_trigger);
        } else if (entry.kind == SceneNodeKind::model) {
            if (cooked != nullptr && !cooked->submesh_boxes.empty()) {
                const auto box_first = static_cast<std::uint32_t>(boxes_.size());
                for (const CookedCollisionBox& sbox : cooked->submesh_boxes) {
                    const glm::vec3 local_c =
                        glm::vec3(sbox.center[0], sbox.center[1], sbox.center[2]) +
                        resolved.center_offset;
                    const glm::vec3 world_c = glm::vec3(
                        entry.world_matrix * glm::vec4(local_c, 1.0F));
                    const glm::vec3 local_e{
                        sbox.half_extents[0],
                        sbox.half_extents[1],
                        sbox.half_extents[2],
                    };
                    const glm::vec3 world_e = glm::max(
                        local_e * frame->abs_scale,
                        glm::vec3(minimum_collider_dimension));
                    boxes_.push_back(OrientedBox{
                        .center = world_c,
                        .axes = frame->axes,
                        .half_extents = world_e,
                        .local_center = local_c,
                        .local_half_extents = local_e,
                        .world_aabb = compute_obb_aabb(
                            world_c, frame->axes, world_e),
                        .node_id = entry.id,
                        .node_uuid = entry.uuid,
                        .layer = resolved.collision_layer,
                        .mask = resolved.collision_mask,
                        .is_trigger = resolved.is_trigger,
                    });
                }
                register_node_collider(
                    entry.id,
                    ColliderStorageKind::box,
                    box_first,
                    static_cast<std::uint32_t>(boxes_.size()) - box_first);
                record_counts(resolved.is_trigger);
            } else if (const auto bounds = model_bounds(entry.id)) {
                const glm::vec3 world_extents = glm::max(
                    bounds->extent,
                    glm::vec3(minimum_collider_dimension));
                const glm::vec3 center = bounds->center + world_offset;
                glm::vec3 local_c = resolved.center_offset;
                const float det = glm::determinant(entry.world_matrix);
                if (std::isfinite(det) && std::abs(det) > 1.0e-8F) {
                    local_c = glm::vec3(
                        glm::inverse(entry.world_matrix) *
                        glm::vec4(center, 1.0F));
                }
                const glm::vec3 local_e =
                    world_extents / glm::max(frame->abs_scale, glm::vec3(1.0e-4F));
                boxes_.push_back(OrientedBox{
                    .center = center,
                    .axes = glm::mat3(1.0F),
                    .half_extents = world_extents,
                    .local_center = local_c,
                    .local_half_extents = local_e,
                    .world_aabb = Bounds{
                        .center = center,
                        .extent = world_extents,
                    },
                    .node_id = entry.id,
                    .node_uuid = entry.uuid,
                    .layer = resolved.collision_layer,
                    .mask = resolved.collision_mask,
                    .world_bounds_authored = true,
                    .is_trigger = resolved.is_trigger,
                });
                register_node_collider(
                    entry.id,
                    ColliderStorageKind::box,
                    static_cast<std::uint32_t>(boxes_.size() - 1U),
                    1U);
                record_counts(resolved.is_trigger);
            } else if (explicit_collider) {
                const glm::vec3 world_extents = glm::max(
                    resolved.half_extents * frame->abs_scale,
                    glm::vec3(minimum_collider_dimension));
                boxes_.push_back(OrientedBox{
                    .center = base_center,
                    .axes = frame->axes,
                    .half_extents = world_extents,
                    .local_center = resolved.center_offset,
                    .local_half_extents = resolved.half_extents,
                    .world_aabb = compute_obb_aabb(
                        base_center, frame->axes, world_extents),
                    .node_id = entry.id,
                    .node_uuid = entry.uuid,
                    .layer = resolved.collision_layer,
                    .mask = resolved.collision_mask,
                    .is_trigger = resolved.is_trigger,
                });
                register_node_collider(
                    entry.id,
                    ColliderStorageKind::box,
                    static_cast<std::uint32_t>(boxes_.size() - 1U),
                    1U);
                record_counts(resolved.is_trigger);
            }
        } else {
            const glm::vec3 local_extents =
                entry.kind == SceneNodeKind::cube
                    ? glm::vec3(1.0F)
                    : resolved.half_extents;
            const glm::vec3 world_extents = glm::max(
                local_extents * frame->abs_scale,
                glm::vec3(minimum_collider_dimension));
            boxes_.push_back(OrientedBox{
                .center = base_center,
                .axes = frame->axes,
                .half_extents = world_extents,
                .local_center = resolved.center_offset,
                .local_half_extents = local_extents,
                .world_aabb = compute_obb_aabb(
                    base_center, frame->axes, world_extents),
                .node_id = entry.id,
                .node_uuid = entry.uuid,
                .layer = resolved.collision_layer,
                .mask = resolved.collision_mask,
                .is_trigger = resolved.is_trigger,
            });
            register_node_collider(
                entry.id,
                ColliderStorageKind::box,
                static_cast<std::uint32_t>(boxes_.size() - 1U),
                1U);
            record_counts(resolved.is_trigger);
        }
    }

    build_top_level_bvh();
}

void CollisionWorld::build_top_level_bvh() {
    const std::size_t total_leaves =
        boxes_.size() +
        spheres_.size() +
        capsules_.size() +
        convex_hulls_.size() +
        triangle_meshes_.size();

    bvh_nodes_.clear();
    bvh_parent_.clear();
    box_bvh_node_.assign(boxes_.size(), kInvalidBvhNode);
    sphere_bvh_node_.assign(spheres_.size(), kInvalidBvhNode);
    capsule_bvh_node_.assign(capsules_.size(), kInvalidBvhNode);
    hull_bvh_node_.assign(convex_hulls_.size(), kInvalidBvhNode);
    tmesh_bvh_node_.assign(triangle_meshes_.size(), kInvalidBvhNode);
    bvh_indexed_box_count_ = boxes_.size();

    if (total_leaves == 0U ||
        total_leaves >
            (std::numeric_limits<std::uint32_t>::max() - 1U) / 2U) {
        return;
    }

    bvh_build_leaves_scratch_.clear();
    bvh_build_leaves_scratch_.reserve(total_leaves);

    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(boxes_.size()); ++i) {
        const OrientedBox& c = boxes_[i];
        bvh_build_leaves_scratch_.push_back(BvhBuildLeaf{
            .world_aabb = c.world_aabb,
            .index = i,
            .layer = c.layer,
            .kind = ColliderStorageKind::box,
            .is_trigger = c.is_trigger,
            .enabled = c.enabled,
        });
    }
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(spheres_.size()); ++i) {
        const SphereCollider& c = spheres_[i];
        bvh_build_leaves_scratch_.push_back(BvhBuildLeaf{
            .world_aabb = c.world_aabb,
            .index = i,
            .layer = c.layer,
            .kind = ColliderStorageKind::sphere,
            .is_trigger = c.is_trigger,
            .enabled = c.enabled,
        });
    }
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(capsules_.size()); ++i) {
        const CapsuleCollider& c = capsules_[i];
        bvh_build_leaves_scratch_.push_back(BvhBuildLeaf{
            .world_aabb = c.world_aabb,
            .index = i,
            .layer = c.layer,
            .kind = ColliderStorageKind::capsule,
            .is_trigger = c.is_trigger,
            .enabled = c.enabled,
        });
    }
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(convex_hulls_.size()); ++i) {
        const ConvexHullCollider& c = convex_hulls_[i];
        bvh_build_leaves_scratch_.push_back(BvhBuildLeaf{
            .world_aabb = c.world_aabb,
            .index = i,
            .layer = c.layer,
            .kind = ColliderStorageKind::convex_hull,
            .is_trigger = c.is_trigger,
            .enabled = c.enabled,
        });
    }
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(triangle_meshes_.size()); ++i) {
        const TriangleMeshCollider& c = triangle_meshes_[i];
        bvh_build_leaves_scratch_.push_back(BvhBuildLeaf{
            .world_aabb = c.world_aabb,
            .index = i,
            .layer = c.layer,
            .kind = ColliderStorageKind::triangle_mesh,
            .is_trigger = c.is_trigger,
            .enabled = c.enabled,
        });
    }

    const std::size_t total_nodes = 2U * total_leaves - 1U;
    bvh_nodes_.reserve(total_nodes);
    bvh_parent_.reserve(total_nodes);

    const auto set_leaf_node_index = [&](
        const ColliderStorageKind kind,
        const std::uint32_t elem_idx,
        const std::uint32_t node_idx) noexcept {
        switch (kind) {
        case ColliderStorageKind::box:
            box_bvh_node_[elem_idx] = node_idx;
            break;
        case ColliderStorageKind::sphere:
            sphere_bvh_node_[elem_idx] = node_idx;
            break;
        case ColliderStorageKind::capsule:
            capsule_bvh_node_[elem_idx] = node_idx;
            break;
        case ColliderStorageKind::convex_hull:
            hull_bvh_node_[elem_idx] = node_idx;
            break;
        case ColliderStorageKind::triangle_mesh:
            tmesh_bvh_node_[elem_idx] = node_idx;
            break;
        case ColliderStorageKind::none:
        default:
            break;
        }
    };

    const auto build_node = [&](auto& self,
                                const std::uint32_t begin,
                                const std::uint32_t end,
                                const std::uint32_t parent) -> std::uint32_t {
        const std::uint32_t count = end - begin;
        const auto node_idx = static_cast<std::uint32_t>(bvh_nodes_.size());
        if (count == 1U) {
            const BvhBuildLeaf& leaf = bvh_build_leaves_scratch_[begin];
            std::uint8_t flags = kBvhIsLeaf;
            if (leaf.enabled) {
                flags |= leaf.is_trigger
                    ? kBvhHasEnabledTrigger
                    : kBvhHasEnabledSolid;
            }
            bvh_nodes_.push_back(ColliderBvhNode{
                .world_aabb = leaf.world_aabb,
                .left = kInvalidBvhNode,
                .right_or_index = leaf.index,
                .layer_mask = leaf.enabled ? leaf.layer : 0U,
                .leaf_kind = leaf.kind,
                .flags = flags,
            });
            bvh_parent_.push_back(parent);
            set_leaf_node_index(leaf.kind, leaf.index, node_idx);
            return node_idx;
        }

        glm::vec3 cent_min(std::numeric_limits<float>::max());
        glm::vec3 cent_max(std::numeric_limits<float>::lowest());
        for (std::uint32_t i = begin; i < end; ++i) {
            const glm::vec3& c = bvh_build_leaves_scratch_[i].world_aabb.center;
            cent_min = glm::min(cent_min, c);
            cent_max = glm::max(cent_max, c);
        }
        const glm::vec3 span = cent_max - cent_min;
        int axis = 0;
        if (span.y > span.x && span.y >= span.z) {
            axis = 1;
        } else if (span.z > span.x && span.z > span.y) {
            axis = 2;
        }
        const std::uint32_t mid = begin + count / 2U;
        std::nth_element(
            bvh_build_leaves_scratch_.begin() +
                static_cast<std::ptrdiff_t>(begin),
            bvh_build_leaves_scratch_.begin() +
                static_cast<std::ptrdiff_t>(mid),
            bvh_build_leaves_scratch_.begin() +
                static_cast<std::ptrdiff_t>(end),
            [axis](const BvhBuildLeaf& a, const BvhBuildLeaf& b) noexcept {
                return a.world_aabb.center[axis] < b.world_aabb.center[axis];
            });

        bvh_nodes_.push_back(ColliderBvhNode{});
        bvh_parent_.push_back(parent);
        const std::uint32_t left_idx = self(self, begin, mid, node_idx);
        const std::uint32_t right_idx = self(self, mid, end, node_idx);
        const ColliderBvhNode& left_node = bvh_nodes_[left_idx];
        const ColliderBvhNode& right_node = bvh_nodes_[right_idx];
        const Bounds combined = union_bounds(
            left_node.world_aabb, right_node.world_aabb);
        const std::uint32_t combined_mask =
            left_node.layer_mask | right_node.layer_mask;
        const auto combined_flags = static_cast<std::uint8_t>(
            (left_node.flags | right_node.flags) &
            (kBvhHasEnabledSolid | kBvhHasEnabledTrigger));
        bvh_nodes_[node_idx] = ColliderBvhNode{
            .world_aabb = combined,
            .left = left_idx,
            .right_or_index = right_idx,
            .layer_mask = combined_mask,
            .leaf_kind = ColliderStorageKind::none,
            .flags = combined_flags,
        };
        return node_idx;
    };

    static_cast<void>(build_node(
        build_node,
        0U,
        static_cast<std::uint32_t>(total_leaves),
        kInvalidBvhNode));
}

void CollisionWorld::refit_bvh_leaf(const std::uint32_t leaf_node_idx) noexcept {
    if (leaf_node_idx >= bvh_nodes_.size()) {
        return;
    }
    ColliderBvhNode& leaf = bvh_nodes_[leaf_node_idx];
    if ((leaf.flags & kBvhIsLeaf) == 0U) {
        return;
    }

    Bounds new_aabb{};
    std::uint32_t layer = 0U;
    bool is_trigger = false;
    bool enabled = false;
    switch (leaf.leaf_kind) {
    case ColliderStorageKind::box: {
        if (leaf.right_or_index >= boxes_.size()) {
            return;
        }
        const OrientedBox& c = boxes_[leaf.right_or_index];
        new_aabb = c.world_aabb;
        layer = c.layer;
        is_trigger = c.is_trigger;
        enabled = c.enabled;
        break;
    }
    case ColliderStorageKind::sphere: {
        if (leaf.right_or_index >= spheres_.size()) {
            return;
        }
        const SphereCollider& c = spheres_[leaf.right_or_index];
        new_aabb = c.world_aabb;
        layer = c.layer;
        is_trigger = c.is_trigger;
        enabled = c.enabled;
        break;
    }
    case ColliderStorageKind::capsule: {
        if (leaf.right_or_index >= capsules_.size()) {
            return;
        }
        const CapsuleCollider& c = capsules_[leaf.right_or_index];
        new_aabb = c.world_aabb;
        layer = c.layer;
        is_trigger = c.is_trigger;
        enabled = c.enabled;
        break;
    }
    case ColliderStorageKind::convex_hull: {
        if (leaf.right_or_index >= convex_hulls_.size()) {
            return;
        }
        const ConvexHullCollider& c = convex_hulls_[leaf.right_or_index];
        new_aabb = c.world_aabb;
        layer = c.layer;
        is_trigger = c.is_trigger;
        enabled = c.enabled;
        break;
    }
    case ColliderStorageKind::triangle_mesh: {
        if (leaf.right_or_index >= triangle_meshes_.size()) {
            return;
        }
        const TriangleMeshCollider& c = triangle_meshes_[leaf.right_or_index];
        new_aabb = c.world_aabb;
        layer = c.layer;
        is_trigger = c.is_trigger;
        enabled = c.enabled;
        break;
    }
    case ColliderStorageKind::none:
    default:
        return;
    }

    leaf.world_aabb = new_aabb;
    leaf.layer_mask = enabled ? layer : 0U;
    leaf.flags = kBvhIsLeaf;
    if (enabled) {
        leaf.flags |= is_trigger ? kBvhHasEnabledTrigger : kBvhHasEnabledSolid;
    }

    std::uint32_t curr = bvh_parent_[leaf_node_idx];
    while (curr < bvh_nodes_.size()) {
        ColliderBvhNode& node = bvh_nodes_[curr];
        const ColliderBvhNode& left = bvh_nodes_[node.left];
        const ColliderBvhNode& right = bvh_nodes_[node.right_or_index];
        node.world_aabb = union_bounds(left.world_aabb, right.world_aabb);
        node.layer_mask = left.layer_mask | right.layer_mask;
        node.flags = static_cast<std::uint8_t>(
            (left.flags | right.flags) &
            (kBvhHasEnabledSolid | kBvhHasEnabledTrigger));
        curr = bvh_parent_[curr];
    }
}

void CollisionWorld::refit_bvh_storage_element(
    const ColliderStorageKind kind,
    const std::uint32_t index) noexcept {
    switch (kind) {
    case ColliderStorageKind::box:
        if (index < bvh_indexed_box_count_ && index < box_bvh_node_.size()) {
            refit_bvh_leaf(box_bvh_node_[index]);
        }
        break;
    case ColliderStorageKind::sphere:
        if (index < sphere_bvh_node_.size()) {
            refit_bvh_leaf(sphere_bvh_node_[index]);
        }
        break;
    case ColliderStorageKind::capsule:
        if (index < capsule_bvh_node_.size()) {
            refit_bvh_leaf(capsule_bvh_node_[index]);
        }
        break;
    case ColliderStorageKind::convex_hull:
        if (index < hull_bvh_node_.size()) {
            refit_bvh_leaf(hull_bvh_node_[index]);
        }
        break;
    case ColliderStorageKind::triangle_mesh:
        if (index < tmesh_bvh_node_.size()) {
            refit_bvh_leaf(tmesh_bvh_node_[index]);
        }
        break;
    case ColliderStorageKind::none:
    default:
        break;
    }
}

std::string_view CollisionWorld::shoe_contact_sound(const RaycastHit& hit) const noexcept {
    const auto* ref = find_node_collider(hit.node_id);
    if (!ref) return {};
    if (ref->kind != ColliderStorageKind::triangle_mesh) {
        if (ref->shoe_sound < uniform_shoe_sounds_.size()) return uniform_shoe_sounds_[ref->shoe_sound];
        return {};
    }
    const auto& mesh = shared_meshes_[triangle_meshes_[ref->first].shared_mesh_index];
    if (hit.mesh_triangle >= mesh.triangle_materials.size()) return {};
    const auto material = mesh.triangle_materials[hit.mesh_triangle];
    if (material >= mesh.shoe_sounds.size()) return {};
    return mesh.shoe_sounds[material];
}

std::optional<RaycastHit> CollisionWorld::raycast(
    const glm::vec3 origin,
    const glm::vec3 direction,
    const float max_distance,
    const std::uint32_t layer_mask,
    const bool include_triggers,
    const SceneNodeId ignored_node) const noexcept {
    if (!finite_vec3(origin) ||
        !finite_vec3(direction) ||
        !std::isfinite(max_distance) ||
        max_distance < 0.0F) {
        return std::nullopt;
    }
    const float dir_len = glm::length(direction);
    if (!std::isfinite(dir_len) || dir_len <= epsilon) {
        return std::nullopt;
    }
    const glm::vec3 unit_dir = direction / dir_len;
    const RayQuery world_ray = make_ray_query(origin, unit_dir);
    const std::uint8_t wanted_flags = include_triggers
        ? static_cast<std::uint8_t>(kBvhHasEnabledSolid | kBvhHasEnabledTrigger)
        : kBvhHasEnabledSolid;

    std::optional<RaycastHit> closest{};
    float best_dist = max_distance;

    const auto test_box = [&](const OrientedBox& box,
                              const bool check_aabb) noexcept {
        if (!box.enabled ||
            (ignored_node && box.node_id == ignored_node) ||
            (box.layer & layer_mask) == 0U ||
            (box.is_trigger && !include_triggers)) {
            return;
        }
        float t_box = 0.0F;
        if (check_aabb &&
            !ray_aabb_t_enter(world_ray, best_dist, box.world_aabb, t_box)) {
            return;
        }
        static_cast<void>(t_box);
        if (auto hit = raycast_obb(
                origin,
                unit_dir,
                best_dist,
                box.center,
                box.axes,
                box.half_extents)) {
            hit->node_id = box.node_id;
            hit->node_uuid = box.node_uuid;
            hit->collision_layer = box.layer;
            hit->is_trigger = box.is_trigger;
            best_dist = hit->distance;
            closest = hit;
        }
    };

    const auto test_leaf = [&](const ColliderStorageKind kind,
                               const std::uint32_t index) noexcept {
        switch (kind) {
        case ColliderStorageKind::box:
            test_box(boxes_[index], false);
            break;
        case ColliderStorageKind::sphere: {
            const SphereCollider& sphere = spheres_[index];
            if (!sphere.enabled ||
                (ignored_node && sphere.node_id == ignored_node) ||
                (sphere.layer & layer_mask) == 0U ||
                (sphere.is_trigger && !include_triggers)) {
                return;
            }
            if (auto hit = raycast_sphere(
                    origin,
                    unit_dir,
                    best_dist,
                    sphere.center,
                    sphere.radius)) {
                hit->node_id = sphere.node_id;
                hit->node_uuid = sphere.node_uuid;
                hit->collision_layer = sphere.layer;
                hit->is_trigger = sphere.is_trigger;
                best_dist = hit->distance;
                closest = hit;
            }
            break;
        }
        case ColliderStorageKind::capsule: {
            const CapsuleCollider& cap = capsules_[index];
            if (!cap.enabled ||
                (ignored_node && cap.node_id == ignored_node) ||
                (cap.layer & layer_mask) == 0U ||
                (cap.is_trigger && !include_triggers)) {
                return;
            }
            if (auto hit = raycast_capsule(
                    origin,
                    unit_dir,
                    best_dist,
                    cap.point_a,
                    cap.point_b,
                    cap.radius)) {
                hit->node_id = cap.node_id;
                hit->node_uuid = cap.node_uuid;
                hit->collision_layer = cap.layer;
                hit->is_trigger = cap.is_trigger;
                best_dist = hit->distance;
                closest = hit;
            }
            break;
        }
        case ColliderStorageKind::convex_hull: {
            const ConvexHullCollider& hull = convex_hulls_[index];
            if (!hull.enabled ||
                (ignored_node && hull.node_id == ignored_node) ||
                (hull.layer & layer_mask) == 0U ||
                (hull.is_trigger && !include_triggers)) {
                return;
            }
            if (auto hit = raycast_convex_hull(
                    origin,
                    unit_dir,
                    best_dist,
                    std::span<const glm::vec3>(
                        hull.vertices.data(), hull.vertex_count),
                    hull.axes)) {
                hit->node_id = hull.node_id;
                hit->node_uuid = hull.node_uuid;
                hit->collision_layer = hull.layer;
                hit->is_trigger = hull.is_trigger;
                best_dist = hit->distance;
                closest = hit;
            }
            break;
        }
        case ColliderStorageKind::triangle_mesh: {
            const TriangleMeshCollider& tmesh = triangle_meshes_[index];
            if (!tmesh.enabled ||
                (ignored_node && tmesh.node_id == ignored_node) ||
                (tmesh.layer & layer_mask) == 0U ||
                (tmesh.is_trigger && !include_triggers)) {
                return;
            }
            const SharedTriangleMesh& shared =
                shared_meshes_[tmesh.shared_mesh_index];
            const glm::vec3 local_o =
                glm::vec3(tmesh.local_from_world * glm::vec4(origin, 1.0F));
            const glm::vec3 end_world = origin + unit_dir * best_dist;
            const glm::vec3 local_end =
                glm::vec3(tmesh.local_from_world * glm::vec4(end_world, 1.0F));
            const glm::vec3 local_seg = local_end - local_o;
            const float local_max_t = glm::length(local_seg);
            if (!std::isfinite(local_max_t) || local_max_t <= epsilon) {
                return;
            }
            const glm::vec3 local_d = local_seg / local_max_t;
            const RayQuery local_ray = make_ray_query(local_o, local_d);
            float shared_t = 0.0F;
            if (shared.chunk_bvh.empty() ||
                !ray_aabb_t_enter(
                    local_ray, local_max_t, shared.local_aabb, shared_t)) {
                return;
            }
            static_cast<void>(shared_t);

            float best_local_t = local_max_t;
            glm::vec3 best_local_n{0.0F, 1.0F, 0.0F};
            std::uint32_t best_triangle = UINT32_MAX;
            float chunk_root_t = 0.0F;
            if (ray_aabb_t_enter(
                    local_ray,
                    best_local_t,
                    shared.chunk_bvh[0].local_aabb,
                    chunk_root_t)) {
                std::array<std::uint32_t, 64> chunk_stack{};
                std::array<float, 64> chunk_t_stack{};
                std::size_t chunk_sp = 0U;
                chunk_stack[chunk_sp] = 0U;
                chunk_t_stack[chunk_sp] = chunk_root_t;
                ++chunk_sp;
                while (chunk_sp > 0U) {
                    --chunk_sp;
                    const std::uint32_t cnode_idx = chunk_stack[chunk_sp];
                    const float cnode_t = chunk_t_stack[chunk_sp];
                    if (cnode_t > best_local_t) {
                        continue;
                    }
                    const ChunkBvhNode& cnode = shared.chunk_bvh[cnode_idx];
                    if (cnode.is_leaf) {
                        const TriangleChunk& chunk =
                            shared.chunks[cnode.left_or_chunk];
                        const std::uint32_t end_tri =
                            chunk.first_triangle + chunk.triangle_count;
                        for (std::uint32_t t = chunk.first_triangle;
                             t < end_tri;
                             ++t) {
                            const glm::vec3 a =
                                shared.positions[shared.indices[t * 3U + 0U]];
                            const glm::vec3 b =
                                shared.positions[shared.indices[t * 3U + 1U]];
                            const glm::vec3 c =
                                shared.positions[shared.indices[t * 3U + 2U]];
                            float tri_t = 0.0F;
                            glm::vec3 tri_n{0.0F};
                            if (raycast_triangle_double_sided(
                                    local_o,
                                    local_d,
                                    best_local_t,
                                    a,
                                    b,
                                    c,
                                    tri_t,
                                    tri_n)) {
                                best_local_t = tri_t;
                                best_local_n = tri_n;
                                best_triangle = t;
                            }
                        }
                        continue;
                    }
                    float t_left = 0.0F;
                    float t_right = 0.0F;
                    const bool hit_left = ray_aabb_t_enter(
                        local_ray,
                        best_local_t,
                        shared.chunk_bvh[cnode.left_or_chunk].local_aabb,
                        t_left);
                    const bool hit_right = ray_aabb_t_enter(
                        local_ray,
                        best_local_t,
                        shared.chunk_bvh[cnode.right].local_aabb,
                        t_right);
                    if (hit_left && hit_right) {
                        const bool left_first = t_left <= t_right;
                        const std::uint32_t first_idx =
                            left_first ? cnode.left_or_chunk : cnode.right;
                        const float first_t = left_first ? t_left : t_right;
                        const std::uint32_t second_idx =
                            left_first ? cnode.right : cnode.left_or_chunk;
                        const float second_t = left_first ? t_right : t_left;
                        assert(chunk_sp + 2U <= chunk_stack.size());
                        if (chunk_sp + 2U <= chunk_stack.size()) {
                            chunk_stack[chunk_sp] = second_idx;
                            chunk_t_stack[chunk_sp] = second_t;
                            ++chunk_sp;
                            chunk_stack[chunk_sp] = first_idx;
                            chunk_t_stack[chunk_sp] = first_t;
                            ++chunk_sp;
                        }
                    } else if (hit_left) {
                        assert(chunk_sp < chunk_stack.size());
                        if (chunk_sp < chunk_stack.size()) {
                            chunk_stack[chunk_sp] = cnode.left_or_chunk;
                            chunk_t_stack[chunk_sp] = t_left;
                            ++chunk_sp;
                        }
                    } else if (hit_right) {
                        assert(chunk_sp < chunk_stack.size());
                        if (chunk_sp < chunk_stack.size()) {
                            chunk_stack[chunk_sp] = cnode.right;
                            chunk_t_stack[chunk_sp] = t_right;
                            ++chunk_sp;
                        }
                    }
                }
            }
            if (best_triangle != UINT32_MAX) {
                const glm::vec3 local_hit = local_o + local_d * best_local_t;
                const glm::vec3 world_hit = glm::vec3(
                    tmesh.world_from_local * glm::vec4(local_hit, 1.0F));
                const float world_dist = glm::length(world_hit - origin);
                if (world_dist <= best_dist) {
                    glm::vec3 wn = tmesh.normal_matrix * best_local_n;
                    const float wn_len = glm::length(wn);
                    wn = wn_len > epsilon ? (wn / wn_len) : -unit_dir;
                    if (glm::dot(wn, unit_dir) > 0.0F) {
                        wn = -wn;
                    }
                    best_dist = world_dist;
                    closest = RaycastHit{
                        .point = world_hit,
                        .normal = wn,
                        .distance = world_dist,
                        .node_id = tmesh.node_id,
                        .node_uuid = tmesh.node_uuid,
                        .collision_layer = tmesh.layer,
                        .is_trigger = tmesh.is_trigger,
                        .mesh_triangle = best_triangle,
                    };
                }
            }
            break;
        }
        case ColliderStorageKind::none:
        default:
            break;
        }
    };

    if (!bvh_nodes_.empty()) {
        const ColliderBvhNode& root = bvh_nodes_[0];
        float root_t = 0.0F;
        if ((root.flags & wanted_flags) != 0U &&
            (root.layer_mask & layer_mask) != 0U &&
            ray_aabb_t_enter(world_ray, best_dist, root.world_aabb, root_t)) {
            std::array<std::uint32_t, 128> node_stack{};
            std::array<float, 128> node_t_stack{};
            std::size_t sp = 0U;
            node_stack[sp] = 0U;
            node_t_stack[sp] = root_t;
            ++sp;
            while (sp > 0U) {
                --sp;
                const std::uint32_t node_idx = node_stack[sp];
                const float node_t = node_t_stack[sp];
                if (node_t > best_dist) {
                    continue;
                }
                const ColliderBvhNode& node = bvh_nodes_[node_idx];
                if ((node.flags & kBvhIsLeaf) != 0U) {
                    test_leaf(node.leaf_kind, node.right_or_index);
                    continue;
                }
                const std::uint32_t left_idx = node.left;
                const ColliderBvhNode& left = bvh_nodes_[left_idx];
                float t_left = 0.0F;
                const bool hit_left =
                    (left.flags & wanted_flags) != 0U &&
                    (left.layer_mask & layer_mask) != 0U &&
                    ray_aabb_t_enter(
                        world_ray, best_dist, left.world_aabb, t_left);

                const std::uint32_t right_idx = node.right_or_index;
                const ColliderBvhNode& right = bvh_nodes_[right_idx];
                float t_right = 0.0F;
                const bool hit_right =
                    (right.flags & wanted_flags) != 0U &&
                    (right.layer_mask & layer_mask) != 0U &&
                    ray_aabb_t_enter(
                        world_ray, best_dist, right.world_aabb, t_right);

                if (hit_left && hit_right) {
                    const bool left_first = t_left <= t_right;
                    const std::uint32_t first_idx =
                        left_first ? left_idx : right_idx;
                    const float first_t = left_first ? t_left : t_right;
                    const std::uint32_t second_idx =
                        left_first ? right_idx : left_idx;
                    const float second_t = left_first ? t_right : t_left;
                    assert(sp + 2U <= node_stack.size());
                    if (sp + 2U <= node_stack.size()) {
                        node_stack[sp] = second_idx;
                        node_t_stack[sp] = second_t;
                        ++sp;
                        node_stack[sp] = first_idx;
                        node_t_stack[sp] = first_t;
                        ++sp;
                    }
                } else if (hit_left) {
                    assert(sp < node_stack.size());
                    if (sp < node_stack.size()) {
                        node_stack[sp] = left_idx;
                        node_t_stack[sp] = t_left;
                        ++sp;
                    }
                } else if (hit_right) {
                    assert(sp < node_stack.size());
                    if (sp < node_stack.size()) {
                        node_stack[sp] = right_idx;
                        node_t_stack[sp] = t_right;
                        ++sp;
                    }
                }
            }
        }
    }

    for (std::size_t i = bvh_indexed_box_count_; i < boxes_.size(); ++i) {
        test_box(boxes_[i], true);
    }

    if (terrain_enabled_ && (layer_mask & 1U) != 0U) {
        if (auto hit = raycast_procedural_terrain(
                origin, unit_dir, best_dist)) {
            hit->node_id = terrain_node_id_;
            hit->node_uuid = terrain_node_uuid_;
            hit->collision_layer = 1U;
            closest = hit;
        }
    }

    return closest;
}

std::optional<float> CollisionWorld::sample_supporting_height(
    const float x,
    const float z,
    const float reference_y,
    const float max_drop,
    const std::uint32_t layer_mask) const noexcept {
    if (!std::isfinite(x) ||
        !std::isfinite(z) ||
        !std::isfinite(reference_y) ||
        !std::isfinite(max_drop) ||
        max_drop <= 0.0F) {
        return std::nullopt;
    }
    constexpr float probe_lift = 0.02F;
    const glm::vec3 origin{x, reference_y + probe_lift, z};
    const auto hit = raycast(
        origin,
        glm::vec3(0.0F, -1.0F, 0.0F),
        probe_lift + max_drop,
        layer_mask,
        false);
    if (!hit || hit->distance <= 1.0e-4F) {
        return std::nullopt;
    }
    return hit->point.y;
}

bool CollisionWorld::is_solid_leaf_candidate(
    const ColliderLeaf leaf,
    const std::uint32_t layer_mask,
    const SceneNodeId ignored_node) const noexcept {
    switch (leaf.kind) {
    case ColliderStorageKind::box: {
        const OrientedBox& c = boxes_[leaf.index];
        return c.enabled && !c.is_trigger && (c.layer & layer_mask) != 0U &&
               !(ignored_node && c.node_id == ignored_node);
    }
    case ColliderStorageKind::sphere: {
        const SphereCollider& c = spheres_[leaf.index];
        return c.enabled && !c.is_trigger && (c.layer & layer_mask) != 0U &&
               !(ignored_node && c.node_id == ignored_node);
    }
    case ColliderStorageKind::capsule: {
        const CapsuleCollider& c = capsules_[leaf.index];
        return c.enabled && !c.is_trigger && (c.layer & layer_mask) != 0U &&
               !(ignored_node && c.node_id == ignored_node);
    }
    case ColliderStorageKind::convex_hull: {
        const ConvexHullCollider& c = convex_hulls_[leaf.index];
        return c.enabled && !c.is_trigger && (c.layer & layer_mask) != 0U &&
               !(ignored_node && c.node_id == ignored_node);
    }
    case ColliderStorageKind::triangle_mesh: {
        const TriangleMeshCollider& c = triangle_meshes_[leaf.index];
        return c.enabled && !c.is_trigger && (c.layer & layer_mask) != 0U &&
               !(ignored_node && c.node_id == ignored_node);
    }
    case ColliderStorageKind::none:
    default:
        return false;
    }
}

void CollisionWorld::resolve_capsule_leaf(
    const ColliderLeaf leaf,
    glm::vec3& feet,
    const float radius,
    const float safe_height,
    const float walk_cos,
    CapsuleContactResult& result,
    bool& any_penetration) const noexcept {
    const auto apply_contact = [&](const Penetration& pen,
                                   const SceneNodeId id) noexcept {
        if (pen.depth <= 0.0F) {
            return;
        }
        feet += pen.normal * pen.depth;
        any_penetration = true;
        if (pen.normal.y >= walk_cos) {
            if (!result.grounded ||
                pen.normal.y > result.ground_normal.y) {
                result.grounded = true;
                result.ground_normal = pen.normal;
                result.ground_node = id;
            }
        } else if (pen.normal.y < -0.5F) {
            result.hit_ceiling = true;
        } else {
            result.hit_wall = true;
        }
    };

    const Bounds cap_aabb{
        .center = glm::vec3(feet.x, feet.y + 0.5F * safe_height, feet.z),
        .extent = glm::vec3(radius, 0.5F * safe_height, radius),
    };

    switch (leaf.kind) {
    case ColliderStorageKind::box: {
        const OrientedBox& box = boxes_[leaf.index];
        if (!aabb_overlaps(cap_aabb, box.world_aabb)) {
            return;
        }
        const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
        const glm::vec3 cap_b =
            feet + glm::vec3(0.0F, safe_height - radius, 0.0F);
        if (const auto pen = capsule_obb_penetration(
                cap_a,
                cap_b,
                radius,
                box.center,
                box.axes,
                box.half_extents)) {
            apply_contact(*pen, box.node_id);
        }
        break;
    }
    case ColliderStorageKind::sphere: {
        const SphereCollider& sphere = spheres_[leaf.index];
        if (!aabb_overlaps(cap_aabb, sphere.world_aabb)) {
            return;
        }
        const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
        const glm::vec3 cap_b =
            feet + glm::vec3(0.0F, safe_height - radius, 0.0F);
        if (const auto pen = capsule_sphere_penetration(
                cap_a,
                cap_b,
                radius,
                sphere.center,
                sphere.radius)) {
            apply_contact(*pen, sphere.node_id);
        }
        break;
    }
    case ColliderStorageKind::capsule: {
        const CapsuleCollider& cap = capsules_[leaf.index];
        if (!aabb_overlaps(cap_aabb, cap.world_aabb)) {
            return;
        }
        const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
        const glm::vec3 cap_b =
            feet + glm::vec3(0.0F, safe_height - radius, 0.0F);
        if (const auto pen = capsule_capsule_penetration(
                cap_a,
                cap_b,
                radius,
                cap.point_a,
                cap.point_b,
                cap.radius)) {
            apply_contact(*pen, cap.node_id);
        }
        break;
    }
    case ColliderStorageKind::convex_hull: {
        const ConvexHullCollider& hull = convex_hulls_[leaf.index];
        if (!aabb_overlaps(cap_aabb, hull.world_aabb)) {
            return;
        }
        const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
        const glm::vec3 cap_b =
            feet + glm::vec3(0.0F, safe_height - radius, 0.0F);
        if (const auto pen = capsule_convex_hull_penetration(
                cap_a,
                cap_b,
                radius,
                std::span<const glm::vec3>(
                    hull.vertices.data(), hull.vertex_count),
                hull.centroid,
                hull.axes)) {
            apply_contact(*pen, hull.node_id);
        }
        break;
    }
    case ColliderStorageKind::triangle_mesh: {
        const TriangleMeshCollider& tmesh = triangle_meshes_[leaf.index];
        if (!aabb_overlaps(cap_aabb, tmesh.world_aabb)) {
            return;
        }
        const SharedTriangleMesh& shared =
            shared_meshes_[tmesh.shared_mesh_index];
        const Bounds local_cap_aabb =
            transform_aabb_matrix(cap_aabb, tmesh.local_from_world);
        for_each_overlapping_chunk_triangle(
            shared,
            tmesh.world_from_local,
            local_cap_aabb,
            [&](const glm::vec3 v0,
                const glm::vec3 v1,
                const glm::vec3 v2) noexcept {
                const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
                const glm::vec3 cap_b =
                    feet + glm::vec3(0.0F, safe_height - radius, 0.0F);
                if (const auto pen = capsule_triangle_penetration(
                        cap_a, cap_b, radius, v0, v1, v2)) {
                    apply_contact(*pen, tmesh.node_id);
                }
                return true;
            });
        break;
    }
    case ColliderStorageKind::none:
    default:
        break;
    }
}

CapsuleContactResult CollisionWorld::resolve_capsule(
    glm::vec3 feet,
    const float radius,
    const float height,
    const float walkable_normal_y,
    const std::uint32_t layer_mask,
    const SceneNodeId ignored_node) const noexcept {
    CapsuleContactResult result{.resolved_feet = feet};
    if (!finite_vec3(feet) ||
        !std::isfinite(radius) ||
        radius < minimum_collider_dimension ||
        !std::isfinite(height)) {
        return result;
    }
    const float safe_height = std::max(height, radius * 2.0F);
    const float walk_cos = std::clamp(walkable_normal_y, 0.05F, 0.999F);

    constexpr int max_iterations = 4;
    for (int iter = 0; iter < max_iterations; ++iter) {
        bool any_penetration = false;

        if (terrain_enabled_ &&
            (layer_mask & 1U) != 0U &&
            inside_procedural_terrain_xz(feet.x, feet.z)) {
            const float terrain_y =
                procedural_landscape_height(feet.x, feet.z);
            if (feet.y < terrain_y) {
                const glm::vec3 terrain_n =
                    procedural_landscape_normal(feet.x, feet.z);
                feet.y = terrain_y;
                any_penetration = true;
                if (terrain_n.y >= walk_cos) {
                    result.grounded = true;
                    result.ground_normal = terrain_n;
                    result.ground_node = terrain_node_id_;
                } else {
                    result.hit_wall = true;
                }
            }
        }

        const Bounds query_cap_aabb{
            .center = glm::vec3(feet.x, feet.y + 0.5F * safe_height, feet.z),
            .extent = glm::vec3(radius, 0.5F * safe_height, radius),
        };
        std::array<ColliderLeaf, 128> leaves{};
        std::size_t leaf_count = 0U;
        bool overflowed = false;

        traverse_bvh_aabb(
            std::span<const ColliderBvhNode>(bvh_nodes_),
            query_cap_aabb,
            layer_mask,
            kBvhHasEnabledSolid,
            kBvhIsLeaf,
            [&](const ColliderStorageKind kind,
                const std::uint32_t index) noexcept {
                const ColliderLeaf leaf{.kind = kind, .index = index};
                if (!is_solid_leaf_candidate(leaf, layer_mask, ignored_node)) {
                    return true;
                }
                if (leaf_count >= leaves.size()) {
                    overflowed = true;
                    return false;
                }
                leaves[leaf_count++] = leaf;
                return true;
            });

        if (!overflowed) {
            for (std::size_t i = bvh_indexed_box_count_; i < boxes_.size(); ++i) {
                const ColliderLeaf leaf{
                    .kind = ColliderStorageKind::box,
                    .index = static_cast<std::uint32_t>(i),
                };
                if (!is_solid_leaf_candidate(leaf, layer_mask, ignored_node) ||
                    !aabb_overlaps(query_cap_aabb, boxes_[i].world_aabb)) {
                    continue;
                }
                if (leaf_count >= leaves.size()) {
                    overflowed = true;
                    break;
                }
                leaves[leaf_count++] = leaf;
            }
        }

        if (!overflowed) {
            std::sort(
                leaves.begin(),
                leaves.begin() + static_cast<std::ptrdiff_t>(leaf_count),
                [](const ColliderLeaf a, const ColliderLeaf b) noexcept {
                    const auto ka = static_cast<std::uint8_t>(a.kind);
                    const auto kb = static_cast<std::uint8_t>(b.kind);
                    if (ka != kb) {
                        return ka < kb;
                    }
                    return a.index < b.index;
                });
            for (std::size_t k = 0U; k < leaf_count; ++k) {
                resolve_capsule_leaf(
                    leaves[k],
                    feet,
                    radius,
                    safe_height,
                    walk_cos,
                    result,
                    any_penetration);
            }
        } else {
            const auto visit_storage = [&](const ColliderStorageKind kind,
                                           const std::size_t count) noexcept {
                for (std::size_t i = 0U; i < count; ++i) {
                    const ColliderLeaf leaf{
                        .kind = kind,
                        .index = static_cast<std::uint32_t>(i),
                    };
                    if (is_solid_leaf_candidate(
                            leaf, layer_mask, ignored_node)) {
                        resolve_capsule_leaf(
                            leaf,
                            feet,
                            radius,
                            safe_height,
                            walk_cos,
                            result,
                            any_penetration);
                    }
                }
            };
            visit_storage(ColliderStorageKind::box, boxes_.size());
            visit_storage(ColliderStorageKind::sphere, spheres_.size());
            visit_storage(ColliderStorageKind::capsule, capsules_.size());
            visit_storage(ColliderStorageKind::convex_hull, convex_hulls_.size());
            visit_storage(
                ColliderStorageKind::triangle_mesh, triangle_meshes_.size());
        }

        if (!any_penetration) {
            break;
        }
    }

    result.resolved_feet = feet;
    return result;
}

bool CollisionWorld::check_capsule_free_leaf(
    const ColliderLeaf leaf,
    const Bounds& cap_aabb,
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float radius,
    const std::uint32_t layer_mask,
    const SceneNodeId ignored_node) const noexcept {
    if (!is_solid_leaf_candidate(leaf, layer_mask, ignored_node)) {
        return true;
    }
    constexpr float pen_tolerance = 1.0e-3F;
    switch (leaf.kind) {
    case ColliderStorageKind::box: {
        const OrientedBox& box = boxes_[leaf.index];
        if (!aabb_overlaps(cap_aabb, box.world_aabb)) {
            return true;
        }
        const auto pen = capsule_obb_penetration(
            cap_a, cap_b, radius, box.center, box.axes, box.half_extents);
        return !(pen && pen->depth > pen_tolerance);
    }
    case ColliderStorageKind::sphere: {
        const SphereCollider& sphere = spheres_[leaf.index];
        if (!aabb_overlaps(cap_aabb, sphere.world_aabb)) {
            return true;
        }
        const auto pen = capsule_sphere_penetration(
            cap_a, cap_b, radius, sphere.center, sphere.radius);
        return !(pen && pen->depth > pen_tolerance);
    }
    case ColliderStorageKind::capsule: {
        const CapsuleCollider& cap = capsules_[leaf.index];
        if (!aabb_overlaps(cap_aabb, cap.world_aabb)) {
            return true;
        }
        const auto pen = capsule_capsule_penetration(
            cap_a, cap_b, radius, cap.point_a, cap.point_b, cap.radius);
        return !(pen && pen->depth > pen_tolerance);
    }
    case ColliderStorageKind::convex_hull: {
        const ConvexHullCollider& hull = convex_hulls_[leaf.index];
        if (!aabb_overlaps(cap_aabb, hull.world_aabb)) {
            return true;
        }
        const auto pen = capsule_convex_hull_penetration(
            cap_a,
            cap_b,
            radius,
            std::span<const glm::vec3>(
                hull.vertices.data(), hull.vertex_count),
            hull.centroid,
            hull.axes);
        return !(pen && pen->depth > pen_tolerance);
    }
    case ColliderStorageKind::triangle_mesh: {
        const TriangleMeshCollider& tmesh = triangle_meshes_[leaf.index];
        if (!aabb_overlaps(cap_aabb, tmesh.world_aabb)) {
            return true;
        }
        const SharedTriangleMesh& shared =
            shared_meshes_[tmesh.shared_mesh_index];
        const Bounds local_cap_aabb =
            transform_aabb_matrix(cap_aabb, tmesh.local_from_world);
        bool is_free = true;
        for_each_overlapping_chunk_triangle(
            shared,
            tmesh.world_from_local,
            local_cap_aabb,
            [&](const glm::vec3 v0,
                const glm::vec3 v1,
                const glm::vec3 v2) noexcept {
                if (const auto pen = capsule_triangle_penetration(
                        cap_a, cap_b, radius, v0, v1, v2);
                    pen && pen->depth > pen_tolerance) {
                    is_free = false;
                    return false;
                }
                return true;
            });
        return is_free;
    }
    case ColliderStorageKind::none:
    default:
        return true;
    }
}

bool CollisionWorld::check_capsule_free(
    const glm::vec3 feet,
    const float radius,
    const float height,
    const std::uint32_t layer_mask,
    const SceneNodeId ignored_node) const noexcept {
    if (!finite_vec3(feet) ||
        !std::isfinite(radius) ||
        radius < minimum_collider_dimension ||
        !std::isfinite(height)) {
        return false;
    }
    const float safe_height = std::max(height, radius * 2.0F);
    constexpr float pen_tolerance = 1.0e-3F;

    if (terrain_enabled_ &&
        (layer_mask & 1U) != 0U &&
        inside_procedural_terrain_xz(feet.x, feet.z)) {
        const float terrain_y = procedural_landscape_height(feet.x, feet.z);
        if (terrain_y - feet.y > pen_tolerance) {
            return false;
        }
    }

    const Bounds cap_aabb{
        .center = glm::vec3(feet.x, feet.y + 0.5F * safe_height, feet.z),
        .extent = glm::vec3(radius, 0.5F * safe_height, radius),
    };
    const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
    const glm::vec3 cap_b =
        feet + glm::vec3(0.0F, safe_height - radius, 0.0F);

    bool is_free = true;
    traverse_bvh_aabb(
        std::span<const ColliderBvhNode>(bvh_nodes_),
        cap_aabb,
        layer_mask,
        kBvhHasEnabledSolid,
        kBvhIsLeaf,
        [&](const ColliderStorageKind kind,
            const std::uint32_t index) noexcept {
            if (!check_capsule_free_leaf(
                    ColliderLeaf{.kind = kind, .index = index},
                    cap_aabb,
                    cap_a,
                    cap_b,
                    radius,
                    layer_mask,
                    ignored_node)) {
                is_free = false;
                return false;
            }
            return true;
        });
    if (!is_free) {
        return false;
    }

    for (std::size_t i = bvh_indexed_box_count_; i < boxes_.size(); ++i) {
        if (!check_capsule_free_leaf(
                ColliderLeaf{
                    .kind = ColliderStorageKind::box,
                    .index = static_cast<std::uint32_t>(i),
                },
                cap_aabb,
                cap_a,
                cap_b,
                radius,
                layer_mask,
                ignored_node)) {
            return false;
        }
    }

    return true;
}

void CollisionWorld::reserve_dynamic_boxes(const std::size_t count) {
    boxes_.reserve(boxes_.size() + count);
}

bool CollisionWorld::upsert_box_collider(
    const SceneNodeId id,
    const glm::vec3 center,
    const glm::mat3 axes,
    const glm::vec3 half_extents,
    const std::uint32_t layer,
    const std::uint32_t mask,
    const bool is_trigger) {
    if (!id || !finite_vec3(center) || !finite_vec3(half_extents)) {
        return false;
    }
    const glm::vec3 safe_extents =
        glm::max(half_extents, glm::vec3(minimum_collider_dimension));
    const glm::mat3 clean_axes = orthonormalize_axes(axes, true);
    const Bounds world_aabb = compute_obb_aabb(center, clean_axes, safe_extents);

    const auto apply_box = [&](OrientedBox& box) noexcept {
        box.center = center;
        box.axes = clean_axes;
        box.half_extents = safe_extents;
        box.local_center = glm::vec3(0.0F);
        box.local_half_extents = safe_extents;
        box.world_aabb = world_aabb;
        box.layer = layer;
        box.mask = mask;
        box.fixed_ground_slab = false;
        box.world_bounds_authored = false;
        box.is_trigger = is_trigger;
        box.enabled = true;
    };

    if (const NodeColliderRef* const ref = find_node_collider(id);
        ref != nullptr && ref->kind == ColliderStorageKind::box) {
        const std::uint32_t end = std::min<std::uint32_t>(
            ref->first + ref->count, static_cast<std::uint32_t>(boxes_.size()));
        for (std::uint32_t i = ref->first; i < end; ++i) {
            if (boxes_[i].node_id == id) {
                apply_box(boxes_[i]);
                refit_bvh_storage_element(ColliderStorageKind::box, i);
                return true;
            }
        }
    }

    for (std::size_t i = 0U; i < boxes_.size(); ++i) {
        if (boxes_[i].node_id == id) {
            apply_box(boxes_[i]);
            refit_bvh_storage_element(
                ColliderStorageKind::box, static_cast<std::uint32_t>(i));
            return true;
        }
    }

    const auto new_idx = static_cast<std::uint32_t>(boxes_.size());
    boxes_.push_back(OrientedBox{
        .center = center,
        .axes = clean_axes,
        .half_extents = safe_extents,
        .local_center = glm::vec3(0.0F),
        .local_half_extents = safe_extents,
        .world_aabb = world_aabb,
        .node_id = id,
        .node_uuid = {},
        .layer = layer,
        .mask = mask,
        .fixed_ground_slab = false,
        .world_bounds_authored = false,
        .is_trigger = is_trigger,
        .enabled = true,
    });
    register_node_collider(id, ColliderStorageKind::box, new_idx, 1U);
    if (is_trigger) {
        ++trigger_count_;
    } else {
        ++solid_count_;
    }
    return true;
}

bool CollisionWorld::update_collider_transform(
    const SceneNodeId id,
    const glm::mat4& world_matrix) noexcept {
    if (!id) {
        return false;
    }
    const auto frame = decompose_affine_frame(world_matrix, false);
    if (!frame) {
        return false;
    }

    const auto update_box = [&](OrientedBox& box) noexcept {
        const glm::vec3 base_center =
            glm::vec3(world_matrix * glm::vec4(box.local_center, 1.0F));
        if (box.world_bounds_authored) {
            box.center = base_center;
            box.axes = glm::mat3(1.0F);
            box.half_extents = glm::max(
                box.local_half_extents * frame->abs_scale,
                glm::vec3(minimum_collider_dimension));
            box.world_aabb = Bounds{
                .center = box.center,
                .extent = box.half_extents,
            };
        } else if (box.fixed_ground_slab) {
            box.half_extents = glm::vec3(
                std::max(frame->abs_scale.x, minimum_collider_dimension),
                box.local_half_extents.y,
                std::max(frame->abs_scale.z, minimum_collider_dimension));
            box.center =
                base_center - frame->axes[1] * box.local_half_extents.y;
            box.axes = frame->axes;
            box.world_aabb =
                compute_obb_aabb(box.center, box.axes, box.half_extents);
        } else {
            box.center = base_center;
            box.axes = frame->axes;
            box.half_extents = glm::max(
                box.local_half_extents * frame->abs_scale,
                glm::vec3(minimum_collider_dimension));
            box.world_aabb =
                compute_obb_aabb(box.center, box.axes, box.half_extents);
        }
    };
    const auto update_sphere = [&](SphereCollider& sphere) noexcept {
        const float max_scale = std::max(
            {frame->abs_scale.x, frame->abs_scale.y, frame->abs_scale.z});
        sphere.center =
            glm::vec3(world_matrix * glm::vec4(sphere.local_center, 1.0F));
        sphere.radius = std::max(
            sphere.local_radius * max_scale, minimum_collider_dimension);
        sphere.world_aabb = Bounds{
            .center = sphere.center,
            .extent = glm::vec3(sphere.radius),
        };
    };
    const auto update_capsule = [&](CapsuleCollider& cap) noexcept {
        const glm::vec3 base_center =
            glm::vec3(world_matrix * glm::vec4(cap.local_center, 1.0F));
        const float radial_scale = std::max(frame->abs_scale.x, frame->abs_scale.z);
        cap.radius = std::max(
            cap.local_radius * radial_scale, minimum_collider_dimension);
        const float half_seg =
            std::max(cap.local_half_height * frame->abs_scale.y, 0.0F);
        const glm::vec3 up = frame->axes[1] * half_seg;
        cap.point_a = base_center - up;
        cap.point_b = base_center + up;
        const glm::vec3 min_pt =
            glm::min(cap.point_a, cap.point_b) - glm::vec3(cap.radius);
        const glm::vec3 max_pt =
            glm::max(cap.point_a, cap.point_b) + glm::vec3(cap.radius);
        cap.world_aabb = Bounds{
            .center = 0.5F * (min_pt + max_pt),
            .extent = 0.5F * (max_pt - min_pt),
        };
    };
    const auto update_hull = [&](ConvexHullCollider& hull) noexcept {
        if (hull.vertex_count == 0U) {
            return false;
        }
        glm::vec3 hmin(std::numeric_limits<float>::max());
        glm::vec3 hmax(std::numeric_limits<float>::lowest());
        glm::vec3 sum{0.0F};
        std::uint32_t valid_count = 0U;
        for (std::uint32_t idx = 0U; idx < hull.vertex_count; ++idx) {
            const glm::vec3 wp =
                glm::vec3(world_matrix * glm::vec4(hull.local_vertices[idx], 1.0F));
            hull.vertices[idx] = wp;
            if (!finite_vec3(wp)) {
                continue;
            }
            hmin = glm::min(hmin, wp);
            hmax = glm::max(hmax, wp);
            sum += wp;
            ++valid_count;
        }
        if (valid_count == 0U) {
            return false;
        }
        hull.centroid = sum / static_cast<float>(valid_count);
        hull.axes = frame->axes;
        hull.world_aabb = Bounds{
            .center = 0.5F * (hmin + hmax),
            .extent = glm::max(
                0.5F * (hmax - hmin),
                glm::vec3(minimum_collider_dimension)),
        };
        return true;
    };
    const auto update_tmesh = [&](TriangleMeshCollider& tmesh) noexcept {
        const glm::mat4 world_from_local =
            glm::translate(world_matrix, tmesh.local_center_offset);
        const float det = glm::determinant(world_from_local);
        if (!std::isfinite(det) || std::abs(det) <= 1.0e-8F) {
            return false;
        }
        tmesh.world_from_local = world_from_local;
        tmesh.local_from_world = glm::inverse(world_from_local);
        tmesh.normal_matrix =
            glm::transpose(glm::inverse(glm::mat3(world_from_local)));
        const SharedTriangleMesh& shared =
            shared_meshes_[tmesh.shared_mesh_index];
        tmesh.world_aabb =
            transform_aabb_matrix(shared.local_aabb, world_from_local);
        return true;
    };

    if (const NodeColliderRef* const ref = find_node_collider(id)) {
        bool updated = false;
        const std::uint32_t first = ref->first;
        const std::uint32_t count = ref->count;
        switch (ref->kind) {
        case ColliderStorageKind::box: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(boxes_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (boxes_[i].node_id == id) {
                    update_box(boxes_[i]);
                    refit_bvh_storage_element(ColliderStorageKind::box, i);
                    updated = true;
                }
            }
            break;
        }
        case ColliderStorageKind::sphere: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(spheres_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (spheres_[i].node_id == id) {
                    update_sphere(spheres_[i]);
                    refit_bvh_storage_element(ColliderStorageKind::sphere, i);
                    updated = true;
                }
            }
            break;
        }
        case ColliderStorageKind::capsule: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(capsules_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (capsules_[i].node_id == id) {
                    update_capsule(capsules_[i]);
                    refit_bvh_storage_element(ColliderStorageKind::capsule, i);
                    updated = true;
                }
            }
            break;
        }
        case ColliderStorageKind::convex_hull: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(convex_hulls_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (convex_hulls_[i].node_id == id &&
                    update_hull(convex_hulls_[i])) {
                    refit_bvh_storage_element(
                        ColliderStorageKind::convex_hull, i);
                    updated = true;
                }
            }
            break;
        }
        case ColliderStorageKind::triangle_mesh: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(triangle_meshes_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (triangle_meshes_[i].node_id == id &&
                    update_tmesh(triangle_meshes_[i])) {
                    refit_bvh_storage_element(
                        ColliderStorageKind::triangle_mesh, i);
                    updated = true;
                }
            }
            break;
        }
        case ColliderStorageKind::none:
        default:
            break;
        }
        return updated;
    }

    if (id.index < max_scene_nodes) {
        return false;
    }

    bool updated = false;
    for (std::size_t i = 0U; i < boxes_.size(); ++i) {
        if (boxes_[i].node_id == id) {
            update_box(boxes_[i]);
            refit_bvh_storage_element(
                ColliderStorageKind::box, static_cast<std::uint32_t>(i));
            updated = true;
        }
    }
    for (std::size_t i = 0U; i < spheres_.size(); ++i) {
        if (spheres_[i].node_id == id) {
            update_sphere(spheres_[i]);
            refit_bvh_storage_element(
                ColliderStorageKind::sphere, static_cast<std::uint32_t>(i));
            updated = true;
        }
    }
    for (std::size_t i = 0U; i < capsules_.size(); ++i) {
        if (capsules_[i].node_id == id) {
            update_capsule(capsules_[i]);
            refit_bvh_storage_element(
                ColliderStorageKind::capsule, static_cast<std::uint32_t>(i));
            updated = true;
        }
    }
    for (std::size_t i = 0U; i < convex_hulls_.size(); ++i) {
        if (convex_hulls_[i].node_id == id && update_hull(convex_hulls_[i])) {
            refit_bvh_storage_element(
                ColliderStorageKind::convex_hull,
                static_cast<std::uint32_t>(i));
            updated = true;
        }
    }
    for (std::size_t i = 0U; i < triangle_meshes_.size(); ++i) {
        if (triangle_meshes_[i].node_id == id &&
            update_tmesh(triangle_meshes_[i])) {
            refit_bvh_storage_element(
                ColliderStorageKind::triangle_mesh,
                static_cast<std::uint32_t>(i));
            updated = true;
        }
    }
    return updated;
}

void CollisionWorld::set_collider_enabled(
    const SceneNodeId id,
    const bool enabled) noexcept {
    if (!id) {
        return;
    }
    if (const NodeColliderRef* const ref = find_node_collider(id)) {
        const std::uint32_t first = ref->first;
        const std::uint32_t count = ref->count;
        switch (ref->kind) {
        case ColliderStorageKind::box: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(boxes_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (boxes_[i].node_id == id && boxes_[i].enabled != enabled) {
                    boxes_[i].enabled = enabled;
                    refit_bvh_storage_element(ColliderStorageKind::box, i);
                }
            }
            return;
        }
        case ColliderStorageKind::sphere: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(spheres_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (spheres_[i].node_id == id && spheres_[i].enabled != enabled) {
                    spheres_[i].enabled = enabled;
                    refit_bvh_storage_element(ColliderStorageKind::sphere, i);
                }
            }
            return;
        }
        case ColliderStorageKind::capsule: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(capsules_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (capsules_[i].node_id == id && capsules_[i].enabled != enabled) {
                    capsules_[i].enabled = enabled;
                    refit_bvh_storage_element(ColliderStorageKind::capsule, i);
                }
            }
            return;
        }
        case ColliderStorageKind::convex_hull: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(convex_hulls_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (convex_hulls_[i].node_id == id &&
                    convex_hulls_[i].enabled != enabled) {
                    convex_hulls_[i].enabled = enabled;
                    refit_bvh_storage_element(
                        ColliderStorageKind::convex_hull, i);
                }
            }
            return;
        }
        case ColliderStorageKind::triangle_mesh: {
            const std::uint32_t end = std::min<std::uint32_t>(
                first + count, static_cast<std::uint32_t>(triangle_meshes_.size()));
            for (std::uint32_t i = first; i < end; ++i) {
                if (triangle_meshes_[i].node_id == id &&
                    triangle_meshes_[i].enabled != enabled) {
                    triangle_meshes_[i].enabled = enabled;
                    refit_bvh_storage_element(
                        ColliderStorageKind::triangle_mesh, i);
                }
            }
            return;
        }
        case ColliderStorageKind::none:
        default:
            return;
        }
    }

    if (id.index < max_scene_nodes) {
        return;
    }
    for (std::size_t i = 0U; i < boxes_.size(); ++i) {
        if (boxes_[i].node_id == id && boxes_[i].enabled != enabled) {
            boxes_[i].enabled = enabled;
            refit_bvh_storage_element(
                ColliderStorageKind::box, static_cast<std::uint32_t>(i));
        }
    }
    for (std::size_t i = 0U; i < spheres_.size(); ++i) {
        if (spheres_[i].node_id == id && spheres_[i].enabled != enabled) {
            spheres_[i].enabled = enabled;
            refit_bvh_storage_element(
                ColliderStorageKind::sphere, static_cast<std::uint32_t>(i));
        }
    }
    for (std::size_t i = 0U; i < capsules_.size(); ++i) {
        if (capsules_[i].node_id == id && capsules_[i].enabled != enabled) {
            capsules_[i].enabled = enabled;
            refit_bvh_storage_element(
                ColliderStorageKind::capsule, static_cast<std::uint32_t>(i));
        }
    }
    for (std::size_t i = 0U; i < convex_hulls_.size(); ++i) {
        if (convex_hulls_[i].node_id == id &&
            convex_hulls_[i].enabled != enabled) {
            convex_hulls_[i].enabled = enabled;
            refit_bvh_storage_element(
                ColliderStorageKind::convex_hull,
                static_cast<std::uint32_t>(i));
        }
    }
    for (std::size_t i = 0U; i < triangle_meshes_.size(); ++i) {
        if (triangle_meshes_[i].node_id == id &&
            triangle_meshes_[i].enabled != enabled) {
            triangle_meshes_[i].enabled = enabled;
            refit_bvh_storage_element(
                ColliderStorageKind::triangle_mesh,
                static_cast<std::uint32_t>(i));
        }
    }
}

void CollisionWorld::gather_sphere_leaf(
    const ColliderLeaf leaf,
    const glm::vec3 center,
    const float radius,
    const Bounds& sphere_aabb,
    const std::uint32_t layer_mask,
    std::vector<SphereContact>& output) const {
    switch (leaf.kind) {
    case ColliderStorageKind::box: {
        const OrientedBox& box = boxes_[leaf.index];
        if (!box.enabled ||
            box.is_trigger ||
            (box.layer & layer_mask) == 0U ||
            !aabb_overlaps(sphere_aabb, box.world_aabb)) {
            return;
        }
        if (const auto pen = capsule_obb_penetration(
                center,
                center,
                radius,
                box.center,
                box.axes,
                box.half_extents)) {
            output.push_back(SphereContact{
                .point = pen->contact_point,
                .normal = pen->normal,
                .penetration = pen->depth,
                .node_id = box.node_id,
            });
        }
        break;
    }
    case ColliderStorageKind::sphere: {
        const SphereCollider& sphere = spheres_[leaf.index];
        if (!sphere.enabled ||
            sphere.is_trigger ||
            (sphere.layer & layer_mask) == 0U ||
            !aabb_overlaps(sphere_aabb, sphere.world_aabb)) {
            return;
        }
        if (const auto pen = capsule_sphere_penetration(
                center, center, radius, sphere.center, sphere.radius)) {
            output.push_back(SphereContact{
                .point = pen->contact_point,
                .normal = pen->normal,
                .penetration = pen->depth,
                .node_id = sphere.node_id,
            });
        }
        break;
    }
    case ColliderStorageKind::capsule: {
        const CapsuleCollider& cap = capsules_[leaf.index];
        if (!cap.enabled ||
            cap.is_trigger ||
            (cap.layer & layer_mask) == 0U ||
            !aabb_overlaps(sphere_aabb, cap.world_aabb)) {
            return;
        }
        if (const auto pen = capsule_capsule_penetration(
                center,
                center,
                radius,
                cap.point_a,
                cap.point_b,
                cap.radius)) {
            output.push_back(SphereContact{
                .point = pen->contact_point,
                .normal = pen->normal,
                .penetration = pen->depth,
                .node_id = cap.node_id,
            });
        }
        break;
    }
    case ColliderStorageKind::convex_hull: {
        const ConvexHullCollider& hull = convex_hulls_[leaf.index];
        if (!hull.enabled ||
            hull.is_trigger ||
            (hull.layer & layer_mask) == 0U ||
            !aabb_overlaps(sphere_aabb, hull.world_aabb)) {
            return;
        }
        if (const auto pen = capsule_convex_hull_penetration(
                center,
                center,
                radius,
                std::span<const glm::vec3>(
                    hull.vertices.data(), hull.vertex_count),
                hull.centroid,
                hull.axes)) {
            output.push_back(SphereContact{
                .point = pen->contact_point,
                .normal = pen->normal,
                .penetration = pen->depth,
                .node_id = hull.node_id,
            });
        }
        break;
    }
    case ColliderStorageKind::triangle_mesh: {
        const TriangleMeshCollider& tmesh = triangle_meshes_[leaf.index];
        if (!tmesh.enabled ||
            tmesh.is_trigger ||
            (tmesh.layer & layer_mask) == 0U ||
            !aabb_overlaps(sphere_aabb, tmesh.world_aabb)) {
            return;
        }
        const SharedTriangleMesh& shared =
            shared_meshes_[tmesh.shared_mesh_index];
        const Bounds local_aabb =
            transform_aabb_matrix(sphere_aabb, tmesh.local_from_world);
        for_each_overlapping_chunk_triangle(
            shared,
            tmesh.world_from_local,
            local_aabb,
            [&](const glm::vec3 v0,
                const glm::vec3 v1,
                const glm::vec3 v2) {
                if (const auto pen = capsule_triangle_penetration(
                        center, center, radius, v0, v1, v2)) {
                    output.push_back(SphereContact{
                        .point = pen->contact_point,
                        .normal = pen->normal,
                        .penetration = pen->depth,
                        .node_id = tmesh.node_id,
                    });
                }
                return true;
            });
        break;
    }
    case ColliderStorageKind::none:
    default:
        break;
    }
}

void CollisionWorld::gather_sphere_contacts(
    const glm::vec3 center,
    const float radius,
    const std::uint32_t layer_mask,
    std::vector<SphereContact>& output) const {
    output.clear();
    if (!finite_vec3(center) ||
        !std::isfinite(radius) ||
        radius < minimum_collider_dimension) {
        return;
    }

    if (terrain_enabled_ &&
        (layer_mask & 1U) != 0U &&
        inside_procedural_terrain_xz(center.x, center.z)) {
        const float terrain_y = procedural_landscape_height(center.x, center.z);
        const glm::vec3 terrain_n =
            procedural_landscape_normal(center.x, center.z);
        const glm::vec3 surf_pt{center.x, terrain_y, center.z};
        const float signed_dist = glm::dot(center - surf_pt, terrain_n);
        if (signed_dist < radius) {
            output.push_back(SphereContact{
                .point = center - terrain_n * signed_dist,
                .normal = terrain_n,
                .penetration = radius - signed_dist,
                .node_id = terrain_node_id_,
            });
        }
    }

    const Bounds sphere_aabb{.center = center, .extent = glm::vec3(radius)};
    traverse_bvh_aabb(
        std::span<const ColliderBvhNode>(bvh_nodes_),
        sphere_aabb,
        layer_mask,
        kBvhHasEnabledSolid,
        kBvhIsLeaf,
        [&](const ColliderStorageKind kind, const std::uint32_t index) {
            gather_sphere_leaf(
                ColliderLeaf{.kind = kind, .index = index},
                center,
                radius,
                sphere_aabb,
                layer_mask,
                output);
            return true;
        });

    for (std::size_t i = bvh_indexed_box_count_; i < boxes_.size(); ++i) {
        gather_sphere_leaf(
            ColliderLeaf{
                .kind = ColliderStorageKind::box,
                .index = static_cast<std::uint32_t>(i),
            },
            center,
            radius,
            sphere_aabb,
            layer_mask,
            output);
    }
}

void CollisionWorld::query_trigger_leaf(
    const ColliderLeaf leaf,
    const Bounds& cap_aabb,
    const glm::vec3 cap_a,
    const glm::vec3 cap_b,
    const float radius,
    const std::uint32_t layer_mask,
    std::vector<TriggerOverlap>& output) const {
    const auto push_unique = [&](const SceneNodeId id, const SceneUuid uuid) {
        for (const TriggerOverlap& existing : output) {
            if (existing.node_id == id) {
                return;
            }
        }
        output.push_back(TriggerOverlap{.node_id = id, .node_uuid = uuid});
    };

    switch (leaf.kind) {
    case ColliderStorageKind::box: {
        const OrientedBox& box = boxes_[leaf.index];
        if (!box.enabled ||
            !box.is_trigger ||
            (box.layer & layer_mask) == 0U ||
            !aabb_overlaps(cap_aabb, box.world_aabb)) {
            return;
        }
        if (capsule_obb_penetration(
                cap_a,
                cap_b,
                radius,
                box.center,
                box.axes,
                box.half_extents)) {
            push_unique(box.node_id, box.node_uuid);
        }
        break;
    }
    case ColliderStorageKind::sphere: {
        const SphereCollider& sphere = spheres_[leaf.index];
        if (!sphere.enabled ||
            !sphere.is_trigger ||
            (sphere.layer & layer_mask) == 0U ||
            !aabb_overlaps(cap_aabb, sphere.world_aabb)) {
            return;
        }
        if (capsule_sphere_penetration(
                cap_a, cap_b, radius, sphere.center, sphere.radius)) {
            push_unique(sphere.node_id, sphere.node_uuid);
        }
        break;
    }
    case ColliderStorageKind::capsule: {
        const CapsuleCollider& cap = capsules_[leaf.index];
        if (!cap.enabled ||
            !cap.is_trigger ||
            (cap.layer & layer_mask) == 0U ||
            !aabb_overlaps(cap_aabb, cap.world_aabb)) {
            return;
        }
        if (capsule_capsule_penetration(
                cap_a,
                cap_b,
                radius,
                cap.point_a,
                cap.point_b,
                cap.radius)) {
            push_unique(cap.node_id, cap.node_uuid);
        }
        break;
    }
    case ColliderStorageKind::convex_hull: {
        const ConvexHullCollider& hull = convex_hulls_[leaf.index];
        if (!hull.enabled ||
            !hull.is_trigger ||
            (hull.layer & layer_mask) == 0U ||
            !aabb_overlaps(cap_aabb, hull.world_aabb)) {
            return;
        }
        if (capsule_convex_hull_penetration(
                cap_a,
                cap_b,
                radius,
                std::span<const glm::vec3>(
                    hull.vertices.data(), hull.vertex_count),
                hull.centroid,
                hull.axes)) {
            push_unique(hull.node_id, hull.node_uuid);
        }
        break;
    }
    case ColliderStorageKind::triangle_mesh: {
        const TriangleMeshCollider& tmesh = triangle_meshes_[leaf.index];
        if (!tmesh.enabled ||
            !tmesh.is_trigger ||
            (tmesh.layer & layer_mask) == 0U ||
            !aabb_overlaps(cap_aabb, tmesh.world_aabb)) {
            return;
        }
        const SharedTriangleMesh& shared =
            shared_meshes_[tmesh.shared_mesh_index];
        const Bounds local_cap_aabb =
            transform_aabb_matrix(cap_aabb, tmesh.local_from_world);
        for_each_overlapping_chunk_triangle(
            shared,
            tmesh.world_from_local,
            local_cap_aabb,
            [&](const glm::vec3 v0,
                const glm::vec3 v1,
                const glm::vec3 v2) {
                if (capsule_triangle_penetration(
                        cap_a, cap_b, radius, v0, v1, v2)) {
                    push_unique(tmesh.node_id, tmesh.node_uuid);
                    return false;
                }
                return true;
            });
        break;
    }
    case ColliderStorageKind::none:
    default:
        break;
    }
}

void CollisionWorld::query_capsule_triggers(
    const glm::vec3 feet,
    const float radius,
    const float height,
    const std::uint32_t layer_mask,
    std::vector<TriggerOverlap>& output) const {
    output.clear();
    if (!finite_vec3(feet) ||
        !std::isfinite(radius) ||
        radius < minimum_collider_dimension ||
        !std::isfinite(height)) {
        return;
    }
    if (bvh_indexed_box_count_ == boxes_.size() &&
        (bvh_nodes_.empty() ||
         (bvh_nodes_[0].flags & kBvhHasEnabledTrigger) == 0U)) {
        return;
    }

    const float safe_height = std::max(height, radius * 2.0F);
    const glm::vec3 cap_a = feet + glm::vec3(0.0F, radius, 0.0F);
    const glm::vec3 cap_b =
        feet + glm::vec3(0.0F, safe_height - radius, 0.0F);
    const Bounds cap_aabb{
        .center = glm::vec3(feet.x, feet.y + 0.5F * safe_height, feet.z),
        .extent = glm::vec3(radius, 0.5F * safe_height, radius),
    };

    traverse_bvh_aabb(
        std::span<const ColliderBvhNode>(bvh_nodes_),
        cap_aabb,
        layer_mask,
        kBvhHasEnabledTrigger,
        kBvhIsLeaf,
        [&](const ColliderStorageKind kind, const std::uint32_t index) {
            query_trigger_leaf(
                ColliderLeaf{.kind = kind, .index = index},
                cap_aabb,
                cap_a,
                cap_b,
                radius,
                layer_mask,
                output);
            return true;
        });

    for (std::size_t i = bvh_indexed_box_count_; i < boxes_.size(); ++i) {
        query_trigger_leaf(
            ColliderLeaf{
                .kind = ColliderStorageKind::box,
                .index = static_cast<std::uint32_t>(i),
            },
            cap_aabb,
            cap_a,
            cap_b,
            radius,
            layer_mask,
            output);
    }

    std::sort(
        output.begin(),
        output.end(),
        [](const TriggerOverlap& lhs, const TriggerOverlap& rhs) noexcept {
            if (lhs.node_id.index != rhs.node_id.index) {
                return lhs.node_id.index < rhs.node_id.index;
            }
            return lhs.node_id.generation < rhs.node_id.generation;
        });
}

TriggerOverlapTracker::TriggerOverlapTracker() {
    active_.reserve(32U);
    scratch_.reserve(32U);
    events_.reserve(32U);
}

void TriggerOverlapTracker::reset() noexcept {
    active_.clear();
    scratch_.clear();
    events_.clear();
}

void TriggerOverlapTracker::update(
    const CollisionWorld& world,
    const glm::vec3 feet,
    const float radius,
    const float height,
    const std::uint32_t layer_mask) {
    events_.clear();
    world.query_capsule_triggers(feet, radius, height, layer_mask, scratch_);

    const auto less_id = [](const TriggerOverlap& a,
                            const TriggerOverlap& b) noexcept {
        if (a.node_id.index != b.node_id.index) {
            return a.node_id.index < b.node_id.index;
        }
        return a.node_id.generation < b.node_id.generation;
    };

    std::size_t old_idx = 0U;
    std::size_t new_idx = 0U;
    while (old_idx < active_.size() && new_idx < scratch_.size()) {
        if (active_[old_idx] == scratch_[new_idx]) {
            ++old_idx;
            ++new_idx;
        } else if (less_id(active_[old_idx], scratch_[new_idx])) {
            events_.push_back(TriggerEvent{
                .node_id = active_[old_idx].node_id,
                .node_uuid = active_[old_idx].node_uuid,
                .kind = TriggerEventKind::exited,
            });
            ++old_idx;
        } else {
            events_.push_back(TriggerEvent{
                .node_id = scratch_[new_idx].node_id,
                .node_uuid = scratch_[new_idx].node_uuid,
                .kind = TriggerEventKind::entered,
            });
            ++new_idx;
        }
    }
    while (old_idx < active_.size()) {
        events_.push_back(TriggerEvent{
            .node_id = active_[old_idx].node_id,
            .node_uuid = active_[old_idx].node_uuid,
            .kind = TriggerEventKind::exited,
        });
        ++old_idx;
    }
    while (new_idx < scratch_.size()) {
        events_.push_back(TriggerEvent{
            .node_id = scratch_[new_idx].node_id,
            .node_uuid = scratch_[new_idx].node_uuid,
            .kind = TriggerEventKind::entered,
        });
        ++new_idx;
    }

    active_.swap(scratch_);
}

} // namespace nane
