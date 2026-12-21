#pragma once
#include <chrono>

namespace nane {
// Civil time and geographic coordinates for one repeating calendar day.
struct SolarDay {
    double latitude{}, longitude{}, utc_offset_hours{};
    std::chrono::year_month_day date{};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return date.ok() && int(date.year()) >= 1800 && int(date.year()) <= 2200 &&
            latitude >= -90 && latitude <= 90 && longitude >= -180 && longitude <= 180 &&
            utc_offset_hours >= -12 && utc_offset_hours <= 14;
    }
    bool operator==(const SolarDay&) const = default;
};
} // namespace nane
