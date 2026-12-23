#include "fog.hpp"
#include "../plugins/render_vulkan/weather_presentation.hpp"
#include "../plugins/render_vulkan/weather_footprint.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>

namespace shader {
using std::exp;
using std::max;
using std::min;
using std::sqrt;
#include "../shaders/fog_density.glsl"
#include "../shaders/weather_visibility.glsl"
} // namespace shader

namespace {
int failures = 0;
void expect(const bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        ++failures;
    }
}

// Independent midpoint integration of local density along the ray.
double reference_mean(const double start, const double end,
                      const double base, const double falloff) {
    constexpr int steps = 16384;
    double sum = 0.0;
    for (int step = 0; step < steps; ++step) {
        const double t = (static_cast<double>(step) + 0.5) / steps;
        const double height = start + (end - start) * t;
        sum += std::exp(-std::max(height - base, 0.0) * falloff);
    }
    return sum / steps;
}
} // namespace

int main() {
    nane::WeatherPresentation display{};
    nane::FogSettings dense{};
    dense.enabled = true;
    dense.maximum_opacity = 1.F;
    display.advance(dense, 1.F, 1.F, 0.F);
    display.advance({}, 0.F, 0.F, 1.F);
    expect(display.fog.enabled && display.fog.maximum_opacity > .8F && display.snowfall > .8F,
           "an abrupt change after a stall cannot reveal the entire scene at once");
    const float opacity = display.fog.maximum_opacity;
    display.advance(dense, 1.F, 1.F, .016F);
    expect(display.fog.maximum_opacity > opacity && display.fog.maximum_opacity < 1.F,
           "reversing the weather continues from the displayed density");
    for (int i = 0; i < 24; ++i) display.advance({}, 0.F, 0.F, .016F);
    expect(!display.fog.enabled && display.snowfall == 0.F && display.blizzard == 0.F,
           "clear weather settles exactly and enables packet reuse");
    const float storm = shader::snowMinimumExtinction(1.F, 1.F);
    const auto road = [](float near_distance, float elevation, float snow, float shelter) {
        return shader::weatherLodScale(near_distance, elevation, near_distance * near_distance,
            1.77F, .00032F, 18.F, .00155F, 92.F, 4900.F, .072F, snow, shelter);
    };
    expect(road(70, 0, storm, 0) == 1.F, "keep detail in the foreground");
    expect(road(4500, 0, storm, 2) < 0.F, "fog and snow can hide the entire box behind a narrow pole");
    expect(road(4500, 0, 0.003F, 180) >= 1.F, "shelters reduce near haze under light snow");
    expect(road(4500, 0, storm, -1) >= 1.F, "preserve scene depth for light shafts");
    expect(road(4500, 4100, storm, 0) >= 1.F, "a peak may be visible over the fog");
    expect(road(4500, 0, 0, 0) >= 1.F, "honor fog range and opacity limits");
    expect(road(350, 0, storm, 0) > 1.F, "reduce detail before full rejection");
    const float depot = shader::snowMinimumExtinction(1.F, .34F);
    expect(road(1150.F, 65.F, depot, 180.F) < 0.F, "distant trees vanish even near urban shelters");
    expect(road(350.F, 0.F, depot, 0.F) >= 1.F, "preserve visible middle distance at the depot");
    expect(shader::distantSnowOpacity(180.F, 0.F, storm) == 0.F &&
           shader::distantSnowOpacity(4500.F, .85F, storm) == 0.F, "preserve nearby snow and overhead sky");
    expect(nane::weather_triangle_cells(0, 0, 8, 8) == ~std::uint64_t{} &&
           nane::weather_triangle_cells(7.1F, 7.1F, 8, 8) == (std::uint64_t{1} << 63) &&
           nane::weather_triangle_cells(1, 1, 1, 1) == 0x303U,
           "footprints cover triangle interiors, boundaries and the top bit");
    bool returned_opaque = false;
    float previous = 0.F;
    for (int i = 1000; i >= 0; --i) {
        const float snow = storm * (static_cast<float>(i) / 1000.F);
        const float transmission = std::exp(-.00032F * (4500.F - 92.F)) *
            shader::snowTransmissionBound(snow, 4500.F, 0.F, 2.F);
        const float weight = shader::weatherSurfaceWeight(4500.F, transmission) *
            (1.F - shader::distantSnowOpacity(4500.F, 0.F, snow));
        const bool culled = road(4500, 0, snow, 2) < 0.F;
        expect(!culled || weight == 0.F, "rejected surfaces have no remaining contrast");
        returned_opaque |= !culled && weight == 0.F;
        expect(weight >= previous && weight - previous < .02F, "continuous recovery as a blizzard subsides");
        previous = weight;
    }
    expect(returned_opaque && previous == 1.F, "restore the draw before exposing the surface");
    // The strength and range tests have independent safety margins. Check
    // both across the first distance where a box can be rejected.
    for (float k : {.00905F, .0091F, depot, storm}) {
        const float cutoff = 180.F + 6.F / k;
        for (float d : {cutoff - 1.F, cutoff + 1.F, cutoff + 1000.F}) {
            for (float slope : {0.F, .58F, .61F, .83F}) {
                const bool hidden = shader::distantSnowHidden(d, d * slope, d*d*(1.F - slope*slope), k);
                expect(!hidden || shader::distantSnowOpacity(d, slope, k) == 1.F,
                       "regional snow is fully opaque before geometry or clouds can be skipped");
                if (slope == 0.F)
                    expect(hidden == (k >= .0091F && d > cutoff), "keep the distance safety margin");
            }
        }
    }
    for (const float start : {-100.0F, -1.0F, 0.0F, 0.001F, 1.0F, 100.0F}) {
        for (const float end : {-100.0F, -1.0F, 0.0F, 0.001F, 1.0F, 100.0F}) {
            for (const float base : {-2.0F, 0.0F, 2.0F}) {
                for (const float falloff : {0.0F, 0.000001F, 0.001F, 0.05F, 10.0F}) {
                    const float actual = shader::fogMeanDensity(start, end, base, falloff);
                    const double expected = reference_mean(start, end, base, falloff);
                    expect(std::isfinite(actual) && actual >= 0.0F && actual <= 1.0F,
                           "horizontal, ascending and descending rays have bounded density");
                    expect(std::abs(actual - expected) < 0.00006,
                           "shader height integral agrees with numerical quadrature");
                }
            }
        }
    }
    expect(shader::fogMeanDensity(-100000.0F, -100000.0F, 0.0F, 10.0F) == 1.0F,
           "density below the base stays bounded without exponential overflow");
    expect(shader::fogMeanDensity(100000.0F, 100000.0F, 0.0F, 10.0F) == 0.0F,
           "very high altitude safely converges to clear air");
    expect(!nane::FogSettings{}.enabled && nane::valid_fog_settings({}),
           "fog defaults are valid and opt-in");
    constexpr std::array members{
        &nane::FogSettings::density, &nane::FogSettings::height_falloff,
        &nane::FogSettings::base_height, &nane::FogSettings::start_distance,
        &nane::FogSettings::maximum_distance, &nane::FogSettings::maximum_opacity,
    };
    for (const auto member : members) {
        for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::infinity(),
                                  -std::numeric_limits<float>::infinity()}) {
            nane::FogSettings settings;
            settings.*member = invalid;
            expect(!nane::valid_fog_settings(settings), "non-finite fog parameters are rejected");
        }
    }
    for (std::size_t channel = 0; channel < 3; ++channel) {
        for (const float invalid : {-0.1F, 16.1F, std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::infinity()}) {
            nane::FogSettings settings;
            settings.color[channel] = invalid;
            expect(!nane::valid_fog_settings(settings), "invalid HDR fog color is rejected");
        }
    }
    nane::FogSettings settings;
    expect(settings.sun_directionality == 62 && !settings.filter_light_shafts,
           "legacy scenes keep the previous scattering phase and reconstruction");
    settings.sun_directionality = 91;
    expect(!nane::valid_fog_settings(settings), "reject singular or excessively narrow phases");
    settings.sun_directionality = 90;
    settings.start_distance = settings.maximum_distance;
    expect(!nane::valid_fog_settings(settings), "empty fog interval is rejected");
    settings.start_distance = 0.0F;
    settings.base_height = -1000.0F;
    settings.density = 0.0F;
    settings.height_falloff = 0.0F;
    settings.maximum_opacity = 0.0F;
    expect(nane::valid_fog_settings(settings), "zero-density and negative-height settings are valid");
    if (failures == 0) std::cout << "Fog tests passed\n";
    return failures == 0 ? 0 : 1;
}
