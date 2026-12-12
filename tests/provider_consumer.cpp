#define NANE_PLUGIN_IMPLEMENTATION
#include "physics_simulation.hpp"
#include "nane_weather.hpp"

namespace {
int start(const NanePluginHostV2* host) noexcept {
    nane::PhysicsSimulation simulation(host->services);
    return simulation && simulation.advance(0);
}
}
extern "C" const NanePluginV2* nane_plugin_v2() {
    static const nane::WeatherModifierV1 modifier{
        [](nane::WeatherSettings& s) noexcept { s.sea_state = .875F; }
    };
    static const NaneService table{"nane.weather.modifier.test", 1, sizeof(modifier), &modifier};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "consumer", "1.0.0", 1, &table, start};
    return &plugin;
}
