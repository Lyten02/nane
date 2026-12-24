#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {
enum class ShadowDepthFormat : std::uint8_t { automatic, d32, d16 };

[[nodiscard]] constexpr std::string_view to_token(ShadowDepthFormat format) noexcept {
    switch (format) {
    case ShadowDepthFormat::automatic: return "auto";
    case ShadowDepthFormat::d32: return "d32";
    case ShadowDepthFormat::d16: return "d16";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<ShadowDepthFormat> parse_shadow_depth_format(
    std::string_view value) noexcept {
    if (value == "auto") return ShadowDepthFormat::automatic;
    if (value == "d32") return ShadowDepthFormat::d32;
    if (value == "d16") return ShadowDepthFormat::d16;
    return std::nullopt;
}

inline constexpr std::array<std::uint32_t, 4> shadow_resolutions{1024, 2048, 4096, 8192};
[[nodiscard]] constexpr bool valid_shadow_resolution(std::uint32_t resolution) noexcept {
    for (const auto preset : shadow_resolutions)
        if (resolution == preset)
            return true;
    return false;
}
inline constexpr unsigned gi_cascade_count = 5;
inline constexpr float gi_max_distance = 1536.0F;
struct LightingSettings {
    bool dynamic = true;
    bool voxel_gi = true;
    // Prefer a dedicated low-priority compute queue for Voxel GI when available;
    // GPUs without one (or started with NANE_BG_GI=0) fall back to the graphics queue.
    bool background_gi = true;
    // Prefer the dedicated compute queue for cloud density/shadow caches and snow mesh updates.
    bool background_clouds = true;
    bool background_snow = true;
    bool cycle = true;
    // Optional independent cascade refresh; full-atlas baseline remains available.
    bool cascade_cache = false;
    double hour = 14.0;
    double day_seconds = 600.0;
    float gi_extent = 64.0F;
    float gi_strength = 1.0F;
    std::uint32_t triangle_budget = 65536;
    float gi_update_hz = 30.0F;
    // Full atlas edge; dynamic lighting uses four tiles of half this size.
    std::uint32_t shadow_resolution = 2048;
    // Startup profile; device format/filter capabilities decide availability.
    ShadowDepthFormat shadow_depth = ShadowDepthFormat::automatic;
    // Multiplier for sky illumination; the visible sky remains unchanged.
    float sky_intensity = 1.0F;
    std::array<float, 3> sun_tint{1.0F, 1.0F, 1.0F};
    std::array<float, 3> sky_tint{1.0F, 1.0F, 1.0F};
    float gi_distance = 0.0F; // Camera cutoff in metres. Zero uses the full cascade range.
};
[[nodiscard]] constexpr float gi_coverage(float extent) noexcept {
    // The outer 8 cells on each face are reserved for snapping and filtering.
    return extent * (24.0F / 64.0F) * (1U << (gi_cascade_count - 1));
}
[[nodiscard]] constexpr float gi_effective_distance(const LightingSettings &settings) noexcept {
    const float limit = gi_coverage(settings.gi_extent);
    return settings.gi_distance > 0 && settings.gi_distance < limit ? settings.gi_distance : limit;
}
[[nodiscard]] constexpr unsigned gi_cascades_for_distance(float extent, float distance) noexcept {
    unsigned levels = 1;
    // A coarser level contributes as soon as the finer one's transition begins.
    while (levels < gi_cascade_count && distance > extent * 0.25F * (1U << (levels - 1))) ++levels;
    return levels;
}
[[nodiscard]] inline bool valid_lighting_settings(const LightingSettings &s) noexcept {
    for (std::size_t i = 0; i < s.sun_tint.size(); ++i) {
        const auto valid = [](float v) { return std::isfinite(v) && v >= 0 && v <= 4; };
        if (!valid(s.sun_tint[i]) || !valid(s.sky_tint[i])) return false;
    }
    return (!s.voxel_gi || s.dynamic) &&
           std::isfinite(s.sky_intensity) && s.sky_intensity >= 0 && s.sky_intensity <= 64 &&
           std::isfinite(s.hour) && std::isfinite(s.day_seconds) &&
           s.day_seconds >= 1 && s.day_seconds <= 864000 && std::isfinite(s.gi_extent) &&
           s.gi_extent >= 16 && s.gi_extent <= 256 && std::isfinite(s.gi_strength) &&
           std::isfinite(s.gi_distance) && s.gi_distance >= 0 && s.gi_distance <= gi_max_distance &&
           s.gi_strength >= 0 && s.gi_strength <= 4 && s.triangle_budget >= 1024 &&
           s.triangle_budget <= 262144 && std::isfinite(s.gi_update_hz) && s.gi_update_hz >= 1 &&
           s.gi_update_hz <= 120 && valid_shadow_resolution(s.shadow_resolution) &&
           (s.shadow_depth == ShadowDepthFormat::automatic || s.shadow_depth == ShadowDepthFormat::d32 ||
            s.shadow_depth == ShadowDepthFormat::d16);
}
} // namespace nane
