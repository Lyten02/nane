#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_vegetation.h"
#include <cmath>
#include <numbers>

namespace {
constexpr float period = 256.F; // shared with the GPU animation clock
float phase(double elapsed, int frozen) noexcept {
    if (frozen || !std::isfinite(elapsed) || elapsed <= 0) return 0;
    return static_cast<float>(elapsed < period ? elapsed : period + std::fmod(elapsed - period, period));
}

NaneWind wind(float heading, float wavelength, float speed, float bend, float sheen) noexcept {
    constexpr float tau = 2.F * std::numbers::pi_v<float>;
    const float angle = heading * (tau / 360.F);
    const float x = std::cos(angle), z = std::sin(angle);
    const float cycles = std::round(speed * period / wavelength);
    return {{x * (tau / wavelength), z * (tau / wavelength), cycles * (tau / period), 1.F},
            {bend, sheen, x, z}};
}

const NaneVegetationV1 implementation{phase, wind};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.vegetation", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "vegetation", PLUGIN_VERSION, 1, &service};
    return &plugin;
}
