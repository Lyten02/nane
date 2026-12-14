#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"

namespace {
using namespace nane;
double advance(StormPulse& v, double dt, const StormSettings& s, std::array<float,3> camera,
               std::array<float,3> forward, float base, float thickness) noexcept {
    double delay = -1;
    auto uniform = [&] {
        v.random ^= v.random << 13;
        v.random ^= v.random >> 17;
        v.random ^= v.random << 5;
        return static_cast<float>(v.random >> 8) / 16777216.0F;
    };
    // Phase is normalized to the configured interval so changing frequency
    // midway through a long interval takes effect immediately.
    if (!v.running) {
        v.running = true;
        v.phase = 1.0;
        v.interval_scale = 1.0;
    }
    v.clock += dt;
    v.phase += dt / (static_cast<double>(s.interval_seconds) * v.interval_scale);
    if (v.phase >= 1.0) {
        const bool first = v.sequence == 0 || v.clock == dt;
        ++v.sequence;
        v.phase = 0;
        v.interval_scale = 0.80F + 0.40F * uniform();
        const float azimuth = std::atan2(forward[2], forward[0]) +
            (uniform() - 0.5F) * (first ? 0.25F : 3.5F);
        const float height = base + thickness * (0.43F + 0.27F * uniform());
        const float range = std::clamp(std::abs(height - camera[1]) * (1.35F + uniform()), 400.0F, 10000.0F);
        v.center = {camera[0] + range * std::cos(azimuth), height, camera[2] + range * std::sin(azimuth)};
        v.flash_start = v.clock;
        v.second_pulse = 0.14F + 0.13F * uniform();
        const float distance = std::hypot(v.center[0]-camera[0], v.center[1]-camera[1], v.center[2]-camera[2]);
        if (distance < 12000.0F && s.thunder_volume > 0) delay = distance / 343.0;
    }
    const float age = static_cast<float>(v.clock - v.flash_start);
    v.light = 0;
    if (age < 0.85F) {
        const float primary = std::exp(-8.0F * age);
        const float echo = std::max(0.0F, 1.0F - std::abs(age - v.second_pulse) / 0.09F);
        v.light = s.flash_strength * (primary + 0.76F * echo * echo);
    }
    return delay;
}

int start(const NanePluginHostV2* host) noexcept {
    return nane_service<WeatherChannelV1>(host->services, "nane.weather.clouds") != nullptr;
}

const StormV1 implementation{advance};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.weather.storm", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "storm", PLUGIN_VERSION, 1, &service, start};
    return &plugin;
}
