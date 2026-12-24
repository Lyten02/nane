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
    bool near_or_overlaps(SpotRegion b, unsigned pad) const noexcept {
        if (empty() || b.empty()) return false;
        const unsigned r_pad = right + pad;
        const unsigned b_pad = bottom + pad;
        const unsigned br_pad = b.right + pad;
        const unsigned bb_pad = b.bottom + pad;
        return left <= br_pad && b.left <= r_pad && top <= bb_pad && b.top <= b_pad;
    }
    std::uint64_t area() const noexcept {
        return empty() ? 0ULL : std::uint64_t(right - left) * std::uint64_t(bottom - top);
    }
};

// Bounded list of disjoint dirty pixel rectangles per spot shadow layer so two
// distant moving casters do not coalesce into a full-map refresh.
struct SpotDirtyRects {
    static constexpr unsigned max_rects = 16;
    static constexpr unsigned coalesce_pad = 16;
    std::array<SpotRegion, max_rects> rects{};
    unsigned count = 0;

    void clear() noexcept { count = 0; }
    bool empty() const noexcept { return count == 0; }
    void set_full(unsigned edge) noexcept {
        if (edge == 0) { count = 0; return; }
        rects[0] = {0, 0, edge, edge};
        count = 1;
    }
    bool is_full(unsigned edge) const noexcept {
        return count == 1 && rects[0].left == 0 && rects[0].top == 0 &&
               rects[0].right == edge && rects[0].bottom == edge;
    }
    SpotRegion bounds() const noexcept {
        SpotRegion out{};
        for (unsigned i = 0; i < count; ++i) out.include(rects[i]);
        return out;
    }
    bool intersects(SpotRegion b) const noexcept {
        if (b.empty()) return false;
        for (unsigned i = 0; i < count; ++i)
            if (rects[i].intersects(b)) return true;
        return false;
    }
    void include(SpotRegion r) noexcept {
        if (r.empty()) return;
        for (unsigned i = 0; i < count; ++i) {
            if (rects[i].left <= r.left && rects[i].top <= r.top &&
                rects[i].right >= r.right && rects[i].bottom >= r.bottom) {
                return;
            }
        }
        if (count < max_rects) {
            rects[count++] = r;
        } else {
            // Merge into the existing rectangle with minimal area growth.
            unsigned best_idx = 0;
            std::uint64_t best_cost = ~std::uint64_t{0};
            for (unsigned i = 0; i < count; ++i) {
                SpotRegion merged = rects[i];
                merged.include(r);
                const std::uint64_t cost = merged.area() - rects[i].area();
                if (cost < best_cost) {
                    best_cost = cost;
                    best_idx = i;
                }
            }
            rects[best_idx].include(r);
        }
        // Iteratively coalesce overlapping or adjacent rectangles (no recursion).
        bool merged_any = true;
        while (merged_any) {
            merged_any = false;
            for (unsigned i = 0; i < count && !merged_any; ++i) {
                for (unsigned j = i + 1; j < count; ++j) {
                    if (rects[i].near_or_overlaps(rects[j], coalesce_pad)) {
                        rects[i].include(rects[j]);
                        rects[j] = rects[--count];
                        merged_any = true;
                        break;
                    }
                }
            }
        }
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

    void update(const SpotShadowSet& spots, unsigned edge, std::uint64_t scene_revision,
                std::span<const Caster> current, std::span<SpotDirtyRects> dirty_rects,
                bool force_full_reset = false) noexcept {
        const bool reset = !initialized || force_full_reset || revision != scene_revision;
        for (unsigned i = 0; i < spots.count; ++i) {
            const auto& a = spots.lights[i];
            const auto& b = previous.lights[i];
            if (reset || i >= previous.count || a.index != b.index ||
                a.position_range != b.position_range || a.slope != b.slope) {
                dirty_rects[i].set_full(edge);
            } else {
                dirty_rects[i].clear();
            }
        }
        const auto dirty = [&](const Bounds& bounds) {
            for (unsigned i = 0; i < spots.count; ++i) {
                if (!dirty_rects[i].is_full(edge)) {
                    dirty_rects[i].include(spot_region(spots.lights[i], bounds, edge));
                }
            }
        };
        if (!reset) {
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
        std::copy(current.begin(), current.end(), casters.begin());
        count = static_cast<unsigned>(current.size());
        previous.assign(spots);
        revision = scene_revision;
        initialized = true;
    }
};

} // namespace nane
