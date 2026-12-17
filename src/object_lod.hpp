#pragma once

#include "model_lod_limits.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>

namespace nane {

// Relative to renderer quality. The impostor threshold also includes the asset's
// diameter scale. Zero keeps the mesh chain active at every distance.
struct ObjectLod {
    float detail_scale = 1.F;
    float impostor_scale = 1.F;
    unsigned max_level = model_lod_count - 1U;
    friend bool operator==(const ObjectLod&, const ObjectLod&) = default;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return detail_scale >= .125F && detail_scale <= 4.F &&
               impostor_scale >= 0.F && impostor_scale <= 4.F && max_level < model_lod_count;
    }
    [[nodiscard]] constexpr unsigned detail_units() const noexcept {
        return static_cast<unsigned>(detail_scale * 128.F + .5F);
    }
    [[nodiscard]] constexpr float effective_detail() const noexcept {
        return float(detail_units()) / 128.F;
    }
};

// Never key an edit by the compacted draw index. Density and mask edits can
// remove earlier candidates without changing the identity of the rest.
using PlacementId = std::uint64_t;
[[nodiscard]] constexpr PlacementId placement_id(unsigned patch, unsigned candidate, unsigned part = 0) noexcept {
    return (PlacementId{patch} << 32U) | (PlacementId{candidate + 1U} << 10U) | part;
}
struct PlacementLod {
    PlacementId id{};
    ObjectLod lod{};
    friend bool operator==(const PlacementLod&, const PlacementLod&) = default;
};

[[nodiscard]] inline std::optional<ObjectLod> placement_lod(
    std::span<const PlacementLod> overrides, PlacementId id) noexcept {
    const auto found = std::ranges::lower_bound(overrides, id, {}, &PlacementLod::id);
    if (found != overrides.end() && found->id == id) return found->lod;
    return std::nullopt;
}

} // namespace nane
