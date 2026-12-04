#include "motion_matching.hpp"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace nane {
namespace {

constexpr float sample_rate = 30.0F;
constexpr std::array<float, 2> horizons{0.2F, 0.5F};
constexpr float search_interval = 0.15F;
constexpr float crossfade = 0.12F;

glm::vec2 rotate_xz(glm::vec2 v, float yaw) noexcept {
    const float s = std::sin(yaw), c = std::cos(yaw);
    return {c * v.x + s * v.y, c * v.y - s * v.x};
}

MotionTrajectoryPoint predict(const MotionIntent& intent, float t) noexcept {
    const float angle = intent.yaw_rate * t;
    // Midpoint heading times the chord length of a constant-curvature arc.
    const float half = angle * 0.5F;
    const float chord = std::abs(half) < 1.0e-4F ? 1.0F : std::sin(half) / half;
    return {rotate_xz(intent.local_velocity * (t * chord), half),
            rotate_xz({0.0F, 1.0F}, angle)};
}

struct RootSample {
    glm::vec2 position{};
    float yaw = 0.0F;
};

// Accumulate successive root deltas in the starting frame. At a loop seam
// use the authored end pose, then resume from the first delta in the new heading.
MotionTrajectoryPoint root_trajectory(std::size_t i, std::span<const RootSample> roots,
                                      float horizon, const AnimationClip& clip) noexcept {
    const float step = clip.duration_seconds / static_cast<float>(roots.size() - 1);
    const auto segments = static_cast<std::size_t>(std::ceil(horizon / step));
    glm::vec2 offset{0.0F};
    float heading = 0.0F;
    for (std::size_t segment = 0; segment < segments; ++segment) {
        if (i == roots.size() - 1) {
            if (!clip.looping) break;
            i = 0;
        }
        const RootSample& a = roots[i];
        const RootSample& b = roots[++i];
        const float remaining = horizon - static_cast<float>(segment) * step;
        const float fraction = std::clamp(remaining / step, 0.0F, 1.0F);
        offset += rotate_xz((b.position - a.position) * fraction, heading - a.yaw);
        heading += fraction * std::remainder(b.yaw - a.yaw, glm::two_pi<float>());
    }
    return {offset, rotate_xz({0.0F, 1.0F}, heading)};
}

int find_foot(const CookedSkeletonAsset& skeleton, bool left) noexcept {
    const auto tokens = left ? std::array{"foot_l", "leftfoot", "l_foot", "foot.l"}
                             : std::array{"foot_r", "rightfoot", "r_foot", "foot.r"};
    for (const char* token : tokens) {
        const int i = skeleton.find_bone_case_insensitive_contains(token);
        if (i >= 0) return i;
    }
    return -1;
}

const MotionMatchFrame& frame_at(const AnimationClip& clip, float t) noexcept {
    const auto n = clip.motion_frames.size();
    const float phase = std::clamp(t / clip.duration_seconds, 0.0F, 1.0F);
    return clip.motion_frames[std::min(n - 1, static_cast<std::size_t>(phase * static_cast<float>(n)))];
}

float frame_cost(const MotionMatchFrame& sample, const MotionMatchFrame* current,
                 const std::array<MotionTrajectoryPoint, 2>& desired) noexcept {
    float cost = 0.0F;
    for (std::size_t i = 0; i < desired.size(); ++i) {
        const glm::vec2 position = sample.trajectory.at(i).displacement - desired.at(i).displacement;
        const glm::vec2 facing = sample.trajectory.at(i).facing - desired.at(i).facing;
        cost += glm::dot(position, position) + 0.5F * glm::dot(facing, facing);
    }
    if (current) {
        for (std::size_t i = 0; i < sample.feet.size(); ++i) {
            const glm::vec3 position = sample.feet.at(i) - current->feet.at(i);
            const glm::vec3 velocity = sample.foot_velocities.at(i) - current->foot_velocities.at(i);
            cost += glm::dot(position, position) + 0.015F * glm::dot(velocity, velocity);
        }
    }
    return cost;
}

// Horizontal root travel belongs to the controller or root-motion sink. Keep
// vertical movement, pitch and roll in the skeleton across jumps in source time.
void sample_in_place(const CookedSkeletonAsset& skeleton, const AnimationClip& clip,
                     float time, bool looping, SkeletonPose& pose) noexcept {
    sample_animation_clip(skeleton, clip, time, looping && clip.looping, pose);
    const int root = skeleton.root_motion_bone_index;
    if (root < 0 || static_cast<std::uint32_t>(root) >= pose.bone_count) return;
    auto& local = pose.local.at(root);
    const auto& bind = skeleton.bones[root];
    local.translation.x = bind.local_bind_translation.x;
    local.translation.z = bind.local_bind_translation.z;
    const glm::vec3 forward = local.rotation * glm::vec3(0.0F, 0.0F, 1.0F);
    const glm::vec3 rest = bind.local_bind_rotation * glm::vec3(0.0F, 0.0F, 1.0F);
    const float undo_yaw = std::atan2(rest.x, rest.z) - std::atan2(forward.x, forward.z);
    local.rotation = glm::angleAxis(undo_yaw, glm::vec3(0.0F, 1.0F, 0.0F)) * local.rotation;
}

bool indexed(std::span<const AnimationClip> clips, std::size_t i) noexcept {
    return i < clips.size() && !clips[i].motion_frames.empty() &&
           std::isfinite(clips[i].duration_seconds) && clips[i].duration_seconds >= 1.0F / sample_rate;
}

} // namespace

bool index_motion_clip(const CookedSkeletonAsset& skeleton, AnimationClip& clip,
                       std::optional<MotionIntent> in_place, std::size_t frame_budget) {
    clip.motion_frames.clear();
    const float duration = clip.duration_seconds;
    const int root = skeleton.root_motion_bone_index == -1 && in_place
        ? 0 : skeleton.root_motion_bone_index;
    if (root < 0 || static_cast<std::size_t>(root) >= skeleton.bones.size() ||
        skeleton.bones.size() > max_skeleton_bones || !std::isfinite(duration) ||
        duration < 1.0F / sample_rate ||
        std::ceil(duration * sample_rate) > static_cast<float>(
            std::min(frame_budget, max_motion_frames_per_clip))) return false;
    if (in_place && (!std::isfinite(in_place->local_velocity.x) ||
        !std::isfinite(in_place->local_velocity.y) || !std::isfinite(in_place->yaw_rate))) return false;

    const auto count = static_cast<std::size_t>(std::ceil(duration * sample_rate));
    const float step = duration / static_cast<float>(count);
    const std::array feet{find_foot(skeleton, true), find_foot(skeleton, false)};
    std::vector<RootSample> roots(count + 1);
    std::vector<MotionMatchFrame> frames(count + 1);
    const auto pose = std::make_unique<SkeletonPose>();
    for (std::size_t i = 0; i <= count; ++i) {
        sample_animation_clip(skeleton, clip, i == count ? duration : static_cast<float>(i) * step,
                              false, *pose);
        compute_model_space_pose(skeleton, *pose);
        const glm::mat4& m = pose->model_space.at(root);
        const float yaw = std::atan2(m[2].x, m[2].z);
        roots[i] = {{m[3].x, m[3].z}, yaw};
        for (std::size_t f = 0; f < feet.size(); ++f) {
            if (feet.at(f) < 0) {
                frames[i].feet.at(f) = glm::vec3(0.0F);
                continue;
            }
            const glm::vec3 delta = glm::vec3(pose->model_space.at(feet.at(f))[3] - m[3]);
            const glm::vec2 xz = rotate_xz({delta.x, delta.z}, -yaw);
            frames[i].feet.at(f) = {xz.x, delta.y, xz.y};
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        for (std::size_t f = 0; f < feet.size(); ++f) {
            frames[i].foot_velocities.at(f) = (frames[i + 1].feet.at(f) - frames[i].feet.at(f)) / step;
        }
        for (std::size_t h = 0; h < horizons.size(); ++h) {
            frames[i].trajectory.at(h) = in_place ? predict(*in_place, horizons.at(h))
                : root_trajectory(i, roots, horizons.at(h), clip);
        }
    }
    frames.pop_back(); // The endpoint is for derivatives, not another loop candidate.
    clip.motion_frames = std::move(frames);
    return true;
}

bool evaluate_motion_matching(const CookedSkeletonAsset& skeleton, std::span<const AnimationClip> clips,
                              const MotionIntent& desired, float delta_seconds, bool looping,
                              MotionMatchingPlayer& player, SkeletonPose& scratch,
                              SkeletonPose& out_pose) noexcept {
    const float dt = std::isfinite(delta_seconds) ? delta_seconds : 0.0F;
    const bool active = indexed(clips, player.clip_index);
    if (active) {
        const auto& clip = clips[player.clip_index];
        player.time = wrap_clip_time(player.time, clip.duration_seconds, looping && clip.looping);
    } else {
        player = {};
    }
    player.until_search -= std::abs(dt);
    if (!active || (dt != 0.0F && player.until_search <= 0.0F)) {
        const std::array target{predict(desired, horizons[0]), predict(desired, horizons[1])};
        const MotionMatchFrame* current = active ? &frame_at(clips[player.clip_index], player.time) : nullptr;
        // Keep advancing the current clip unless a new frame improves the cost.
        float best = current ? frame_cost(*current, current, target) - 0.025F
                             : std::numeric_limits<float>::infinity();
        std::size_t winner = SIZE_MAX;
        float entry_time = 0.0F;
        for (std::size_t c = 0; c < clips.size(); ++c) {
            if (!indexed(clips, c)) continue;
            const auto& frames = clips[c].motion_frames;
            for (std::size_t f = 0; f < frames.size(); ++f) {
                const float cost = frame_cost(frames[f], current, target);
                if (cost < best) {
                    best = cost;
                    winner = c;
                    entry_time = static_cast<float>(f) * clips[c].duration_seconds /
                                 static_cast<float>(frames.size());
                }
            }
        }
        if (winner != SIZE_MAX) {
            player.outgoing_clip = player.clip_index;
            player.outgoing_time = player.time;
            player.fade_elapsed = 0.0F;
            player.clip_index = winner;
            player.time = entry_time;
        }
        player.until_search = search_interval;
    }
    if (!indexed(clips, player.clip_index)) return false;
    const auto& clip = clips[player.clip_index];
    player.step_start_time = player.time;
    player.time = wrap_clip_time(player.time + dt, clip.duration_seconds, looping && clip.looping);
    sample_in_place(skeleton, clip, player.time, looping, out_pose);
    player.fade_elapsed += std::abs(dt);
    if (player.fade_elapsed < crossfade && indexed(clips, player.outgoing_clip)) {
        const auto& old = clips[player.outgoing_clip];
        player.outgoing_time = wrap_clip_time(player.outgoing_time + dt, old.duration_seconds,
                                             looping && old.looping);
        sample_in_place(skeleton, old, player.outgoing_time, looping, scratch);
        blend_poses(scratch, out_pose, player.fade_elapsed / crossfade, out_pose);
    } else {
        player.outgoing_clip = SIZE_MAX;
    }
    return true;
}

} // namespace nane
