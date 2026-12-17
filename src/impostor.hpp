#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {
enum class ImpostorType : std::uint8_t {
    off, spherical, octahedral, hemi_octahedral, per_model,
    legacy_sphere = spherical
};
enum class ImpostorGeometry : std::uint8_t { quad, horizontal_strips, convex_hull };
enum class ImpostorDebug : std::uint8_t { off, wireframe, weights, depth, normals, quality };
// Values 0..3 are passed directly to the card fragment shader.
enum class ImpostorQuality : std::uint8_t { automatic, performance, balanced, quality };
inline constexpr std::array<std::string_view, 4> impostor_quality_names{
    "auto", "performance", "balanced", "quality"};
inline constexpr std::array<std::string_view, 5> impostor_names{
    "off", "spherical", "octahedral", "hemi_octahedral", "per_model"};
inline constexpr std::array<const char*, 5> impostor_labels{
    "Off", "Spherical", "Octahedral", "Hemi-Octahedral", "Per model"};
inline constexpr std::array<std::string_view, 6> impostor_debug_names{
    "off", "wireframe", "weights", "depth", "normals", "quality"};
inline constexpr std::array<std::string_view, 3> impostor_geometry_names{
    "quad", "horizontal_strips", "convex_hull"};

template<class T, std::size_t N>
[[nodiscard]] constexpr std::optional<T> parse_impostor_option(
    std::string_view name, const std::array<std::string_view, N>& names) noexcept {
    for (std::size_t i = 0; i < N; ++i)
        if (name == names[i]) return static_cast<T>(i);
    return std::nullopt;
}

[[nodiscard]] constexpr bool is_card(ImpostorType type) noexcept {
    return type == ImpostorType::octahedral || type == ImpostorType::hemi_octahedral;
}
[[nodiscard]] constexpr ImpostorType effective_impostor_type(ImpostorType type, bool legacy) noexcept {
    return legacy && type == ImpostorType::off ? ImpostorType::spherical : type;
}
inline constexpr unsigned impostor_tile = 64;
inline constexpr unsigned max_impostor_strips = 16;
inline constexpr unsigned max_card_points = 256;
} // namespace nane
