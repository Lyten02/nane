#pragma once
#include <string_view>
#include <cmath>
#include <span>
#include <array>
#include <algorithm>
#include <cstdint>

namespace nane {
// Independent of precipitation: a clear sky can coexist with settled snow.
// Keep the WeatherV1 frame layout intact for existing weather providers.
struct SnowControl {
    char key[40], label[64];
    float initial, minimum, maximum;
};
struct SnowParameter {
    std::array<char, 40> key{};
    float value{};
    friend bool operator==(const SnowParameter&, const SnowParameter&) = default;
};
struct SnowCoverSettings {
    bool enabled = false;
    bool automatic = true;
    float depth = .135F, amount = 1.F, limit = 1.F, accumulation = 1.F, thaw = 1.F;
    float blizzard = 1.85F, rain = 1.15F, drainage = .26F;
    float pressure = 1.F, refill = 1.F;

    // Named project overrides survive editing a scene without its module.
    // Store sorted keys so scene comparisons do not depend on edit order.
    static constexpr std::size_t max_parameters = 16;
    std::array<SnowParameter, max_parameters> parameters{};
    float value(const SnowControl& control) const noexcept {
        for (const auto& p : parameters) {
            if (!p.key[0]) break;
            if (std::string_view(p.key.data()) == control.key)
                return std::clamp(p.value, control.minimum, control.maximum);
        }
        return control.initial;
    }
    bool set(std::string_view key, float x) noexcept;
    friend bool operator==(const SnowCoverSettings&, const SnowCoverSettings&) = default;
};
struct SnowCoverField {
    const char* key;
    const char* label;
    float SnowCoverSettings::*member;
    float minimum, maximum;
};
inline constexpr std::array snow_cover_fields{
    SnowCoverField{"depth_m", "Base depth (m)", &SnowCoverSettings::depth, .01F, .5F},
    SnowCoverField{"max_cover", "Maximum cover", &SnowCoverSettings::limit, 0, 1},
    SnowCoverField{"amount", "Initial cover", &SnowCoverSettings::amount, 0, 1},
    SnowCoverField{"accumulation", "Accumulation / hour", &SnowCoverSettings::accumulation, 0, 5},
    SnowCoverField{"thaw", "Natural melt", &SnowCoverSettings::thaw, 0, 5},
    SnowCoverField{"blizzard_gain", "Blizzard gain", &SnowCoverSettings::blizzard, 0, 5},
    SnowCoverField{"rain_melt", "Rain melt", &SnowCoverSettings::rain, 0, 5},
    SnowCoverField{"drainage", "Drainage", &SnowCoverSettings::drainage, 0, 5},
    SnowCoverField{"print_pressure", "Print depth", &SnowCoverSettings::pressure, 0, 2},
    SnowCoverField{"print_refill", "Print refill rate", &SnowCoverSettings::refill, 0, 5}
};
inline bool SnowCoverSettings::set(std::string_view key, float x) noexcept {
    if (key.empty() || key.size() >= parameters.front().key.size() || !std::isfinite(x) ||
        key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string_view::npos ||
        key == "enabled" || key == "automatic") return false;
    for (const auto& f : snow_cover_fields) if (key == f.key) return false;
    for (auto i = parameters.begin(); i != parameters.end(); ++i) {
        if (key == i->key.data()) { i->value = x; return true; }
        if (!i->key[0] || key < i->key.data()) {
            if (parameters.back().key[0]) return false;
            std::move_backward(i, parameters.end()-1, parameters.end());
            *i = {};
            std::copy(key.begin(), key.end(), i->key.begin());
            i->value = x;
            return true;
        }
    }
    return false;
}
inline bool valid_snow_controls(std::span<const SnowControl> fields) noexcept {
    if (fields.size() > SnowCoverSettings::max_parameters) return false;
    SnowCoverSettings test{};
    for (const auto& f : fields) {
        if (f.key[39] || f.label[63] || !f.label[0] ||
            !std::isfinite(f.minimum) || !std::isfinite(f.maximum) ||
            !(f.minimum <= f.initial && f.initial <= f.maximum) || !test.set(f.key, f.initial)) return false;
    }
    return fields.empty() || test.parameters[fields.size()-1].key[0];
}
inline bool valid_snow_cover(const SnowCoverSettings& s) noexcept {
    for (const auto& f : snow_cover_fields)
        if (!(s.*f.member >= f.minimum && s.*f.member <= f.maximum)) return false;
    return true;
}
struct SnowPrint {
    float height{};
    std::uint8_t compaction{}, soil{};
    // Only interpreted by SnowTile::compute_update. Reuse the two padding
    // bytes so existing CPU tiles retain their size and offsets.
    std::uint8_t detail{}, reserved{};
};
static_assert(sizeof(SnowPrint)==8);
} // namespace nane
