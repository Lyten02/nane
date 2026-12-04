#pragma once

#include "skeletal_animation.hpp"

#include <optional>

namespace nane {

struct MotionIntent {
    glm::vec2 local_velocity{0.0F}; // X right, Z forward, metres per second.
    float yaw_rate = 0.0F;          // Radians per second about +Y.
};

inline constexpr std::size_t max_motion_frames_per_clip = 8192;
inline constexpr std::size_t max_motion_frames_per_model = 65536;

// Run after binding tracks to the skeleton. An in-place clip can supply its
// authored travel speed and turn rate. Otherwise the animated root supplies them.
[[nodiscard]] bool index_motion_clip(
    const CookedSkeletonAsset& skeleton, AnimationClip& clip,
    std::optional<MotionIntent> in_place = std::nullopt,
    std::size_t frame_budget = max_motion_frames_per_clip);

struct MotionMatchingPlayer {
    std::size_t clip_index = SIZE_MAX;
    std::size_t outgoing_clip = SIZE_MAX;
    float time = 0.0F;
    float step_start_time = 0.0F; // Event/root-motion interval starts after a seek.
    float outgoing_time = 0.0F;
    float fade_elapsed = 0.0F;
    float until_search = 0.0F;
};

// Reset the player when replacing its clip set. Returns false for an empty index.
// Writes local transforms, ready for the normal pose layers, IK and skinning.
[[nodiscard]] bool evaluate_motion_matching(
    const CookedSkeletonAsset& skeleton, std::span<const AnimationClip> clips,
    const MotionIntent& desired, float delta_seconds, bool looping,
    MotionMatchingPlayer& player, SkeletonPose& scratch, SkeletonPose& out_pose) noexcept;

} // namespace nane
