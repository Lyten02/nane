#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {

enum class HairMode : std::uint8_t { mesh, motion, full };

[[nodiscard]] constexpr std::string_view to_token(HairMode mode) noexcept {
    switch (mode) {
    case HairMode::mesh: return "mesh";
    case HairMode::motion: return "motion";
    case HairMode::full: return "full";
    }
    return {};
}

[[nodiscard]] constexpr std::optional<HairMode> parse_hair_mode(std::string_view name) noexcept {
    if (name == "mesh") return HairMode::mesh;
    if (name == "motion") return HairMode::motion;
    if (name == "full") return HairMode::full;
    return std::nullopt;
}

// This view setting never changes authored strand counts or skeleton data.
struct HairRenderSettings {
    HairMode mode = HairMode::full;
    float fiber_fraction = 1.F;

    friend bool operator==(HairRenderSettings, HairRenderSettings) = default;
};

// CPU counts from the most recently recorded scene, before GPU visibility
// tests, transparency and occlusion. No query readback is required.
struct HairDrawStats {
    std::uint32_t simulated_nodes{};
    std::uint32_t guides{};
    std::uint64_t fibers{};
};

} // namespace nane
