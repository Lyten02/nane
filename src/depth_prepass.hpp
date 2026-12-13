#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {

// Partial covers terrain and primitive scene/cube batches, excluding imported
// model batches. Full covers every opaque batch.
enum class DepthPrepass : std::uint8_t { off, partial, full, automatic };

// Count authored foliage draws once per scene revision. Changing the depth
// strategy with the visible count would thrash pipelines when turning around.
[[nodiscard]] constexpr bool dense_foliage_prepass(std::uint32_t cards, bool msaa) noexcept {
    // MSAA cutouts write sample coverage in the color pass and skip prepass.
    return !msaa && cards >= 1024U;
}

[[nodiscard]] constexpr std::string_view to_token(DepthPrepass mode) noexcept {
    switch (mode) {
    case DepthPrepass::off: return "off";
    case DepthPrepass::partial: return "partial";
    case DepthPrepass::full: return "full";
    case DepthPrepass::automatic: return "auto";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<DepthPrepass> parse_depth_prepass(
    std::string_view value) noexcept {
    if (value == "off") return DepthPrepass::off;
    if (value == "partial") return DepthPrepass::partial;
    if (value == "full") return DepthPrepass::full;
    if (value == "auto") return DepthPrepass::automatic;
    return std::nullopt;
}

} // namespace nane
