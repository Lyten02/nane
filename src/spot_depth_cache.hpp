#pragma once
#include "scene_visibility.hpp"
#include "spot_shadow_selection.hpp"
#include <cstdint>
#include <utility>

namespace nane {

// Pixel bounds are half open. One enclosing rectangle per layer keeps the number
// of render passes / dispatches bounded even with thousands of moving parts.
struct SpotRegion {
    unsigned left{}, top{}, right{}, bottom{};
    bool empty() const noexcept { return left >= right || top >= bottom; }
    bool intersects(SpotRegion b) const noexcept {
        return !b.empty() && left < b.right && b.left < right && top < b.bottom && b.top < bottom;
    }
    void include(SpotRegion b) noexcept {
        if (b.empty()) return;
        if (empty()) { *this = b; return; }
        left = std::min(left,b.left); top = std::min(top,b.top);
        right = std::max(right,b.right); bottom = std::max(bottom,b.bottom);
    }
};

// Conservative projection of a world AABB. Match the positive viewport and
// reverse-Z near plane in spot_shadow.vert. Include a pixel for edge rounding.
inline SpotRegion spot_region(const SpotShadowSet::Light& light, const Bounds& bounds, unsigned edge) noexcept {
    const auto d = bounds.center - glm::vec3(light.position_range);
    const auto e = bounds.extent;
    const float far_z = -d.y + e.y;
    if (far_z < .04F) return {};
    const float near_z = std::max(.04F, -d.y - e.y);
    const float near_scale = 1.F/(near_z * light.slope), far_scale = 1.F/(far_z * light.slope);
    const auto pixel = [edge](float t) {
        return (std::clamp(t, -1.F, 1.F) + 1.F) * (.5F * float(edge));
    };
    const auto lo = [&](float x) {
        return static_cast<unsigned>(std::max(0.F, pixel(x * (x < 0 ? near_scale : far_scale)) - 1.F));
    };
    const auto hi = [&](float x) {
        return static_cast<unsigned>(std::min(float(edge), pixel(x * (x > 0 ? near_scale : far_scale)) + 2.F));
    };
    if (std::abs(d.x)-e.x > far_z*light.slope || std::abs(d.z)-e.z > far_z*light.slope) return {};
    return {lo(d.x-e.x),lo(d.z-e.z),hi(d.x+e.x),hi(d.z+e.z)};
}

// All history belongs to a single fenced image. Compare actual draw records,
// including old footprints of removed parts. No per-light scene copies or hashes.
struct SpotDepthCache {
    struct Caster {
        std::uint32_t order, source, draw, first, count;
        std::int32_t offset;
        std::uint64_t pose;
        Bounds bounds;
        std::array<glm::vec4,3> rows;
        auto key() const noexcept { return std::pair{order,source}; }
        bool same(const Caster& other) const noexcept {
            return draw == other.draw && first == other.first && count == other.count && offset == other.offset &&
                   pose == other.pose && rows == other.rows && bounds.center == other.bounds.center &&
                   bounds.extent == other.bounds.extent;
        }
    };
    SpotShadowSet previous{};
    std::array<Caster,SpotShadowSet::max_parts> casters{};
    unsigned count{};
    std::uint64_t revision{};
    bool initialized{};

    void update(const SpotShadowSet& spots, unsigned edge, std::uint64_t scene_revision,
                std::span<const Caster> current, std::span<SpotRegion> regions) noexcept {
        const bool reset = !initialized || revision != scene_revision;
        for (unsigned i=0; i<spots.count; ++i) {
            const auto& a = spots.lights[i];
            const auto& b = previous.lights[i];
            regions[i] = reset || i >= previous.count || a.index != b.index ||
                a.position_range != b.position_range || a.slope != b.slope
                ? SpotRegion{0,0,edge,edge} : SpotRegion{};
        }
        const auto dirty = [&](const Bounds& bounds) {
            for (unsigned i=0; i<spots.count; ++i)
                regions[i].include(spot_region(spots.lights[i],bounds,edge));
        };
        if (!reset) {
            // The draw loop visits (order,source) in ascending order. A single
            // insertion or removal must not invalidate all subsequent entries.
            unsigned old = 0;
            for (const auto& next : current) {
                while (old < count && casters[old].key() < next.key()) dirty(casters[old++].bounds);
                if (old < count && casters[old].key() == next.key()) {
                    const auto& prior = casters[old++];
                    if (prior.same(next)) continue;
                    dirty(prior.bounds);
                }
                dirty(next.bounds);
            }
            while (old < count) dirty(casters[old++].bounds);
        }
        std::copy(current.begin(),current.end(),casters.begin());
        count = static_cast<unsigned>(current.size());
        previous.assign(spots);
        revision = scene_revision;
        initialized = true;
    }
};

} // namespace nane
