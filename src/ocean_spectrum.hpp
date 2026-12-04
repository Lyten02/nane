#pragma once

#include "ocean_settings.hpp"
#include <glm/geometric.hpp>
#include <glm/vec2.hpp>
#include <glm/vec4.hpp>
#include <numbers>

namespace nane {
// std140 layout shared by the ocean, its shoreline reflections and the listener.
struct alignas(16) OceanSpectrum {
    glm::vec4 bend{};  // spatial frequency XY, phase, active band count
    glm::vec4 warp{};  // horizontal displacement XY, wind direction ZW
    glm::vec4 shape{}; // vertical scale, crest sharpening, variance, spread
    glm::vec4 groups{}; // first wind wave, first capillary band, reference wavelength
    std::array<glm::vec4, 10> bands{}; // wave vector XY, amplitude fraction, phase
};
static_assert(sizeof(OceanSpectrum) == 14 * 16);

[[nodiscard]] inline OceanSpectrum make_ocean_spectrum(const OceanSettings& sea, double time, double dispersion_clock) noexcept {
    struct Band {
        float wavelength;
        glm::vec2 heading;
        float regular, crossed, phase;
    };
    // Longest first for footprint filtering. Nearby wavelengths with different
    // headings form moving groups at the difference of their angular frequencies.
    static constexpr std::array<Band, 10> bands{{
        {23.67F, {0.881F,-0.473F}, 0,      0.195F,  2.37F},
        {18.00F, {1, 0},           0.620F, 0.242F,  0.0F},
        {13.39F, {0.778F, 0.628F}, 0,      0.169F, -1.87F},
        {10.37F, {0.972F, 0.235F}, 0,      0.100F,  0.83F},
        { 9.00F, {-0.116F,0.993F}, 0.237F, 0.103F,  1.73F},
        { 6.31F, {0.647F,-0.763F}, 0,      0.075F, -2.68F},
        { 4.20F, {0.425F,-0.905F}, 0.094F, 0.069F,  3.46F},
        { 1.90F, {0.560F, 0.828F}, 0.035F, 0.032F,  5.19F},
        { 0.80F, {-0.969F,-0.247F},0.011F, 0.011F,  6.92F},
        { 0.34F, {0.855F,-0.519F}, 0.003F, 0.004F,  8.65F},
    }};
    constexpr double tau = 2 * std::numbers::pi;
    const float angle = sea.wave_direction_degrees * (std::numbers::pi_v<float> / 180.0F);
    const glm::vec2 wind{std::cos(angle), std::sin(angle)}, side{-wind.y, wind.x};
    const float k = static_cast<float>(tau) / sea.wave_length;
    OceanSpectrum spectrum{};
    spectrum.bend = {k * (0.09F * wind + 0.47F * side), static_cast<float>(std::remainder(time * 0.19, tau)), 0};
    spectrum.warp = {wind * (sea.wave_length * std::lerp(0.12F, 0.055F, sea.wave_variation)), wind};
    float variance = 0;
    std::size_t active = 0;
    for (const Band& band : bands) {
        const float weight = std::lerp(band.regular, band.crossed, sea.wave_variation);
        if (weight == 0) continue;
        if (band.wavelength >= 9.0F) ++spectrum.groups.x;
        if (band.wavelength >= 1.9F) ++spectrum.groups.y;
        const float frequency = static_cast<float>(tau) / band.wavelength;
        const glm::vec2 direction = wind * band.heading.x + side * band.heading.y;
        const double phase = band.phase - std::sqrt(9.81 * frequency) * dispersion_clock;
        spectrum.bands[active++] = {direction * (k * 18.0F / band.wavelength), weight,
                                    static_cast<float>(std::remainder(phase, tau))};
        variance += 0.5F * weight * weight;
    }
    const float steepness = std::clamp((sea.wave_height / sea.wave_length - 0.045F) / 0.095F, 0.0F, 1.0F);
    const float sharpen = 0.43F * steepness * steepness * (3.0F - 2.0F * steepness);
    spectrum.bend.w = static_cast<float>(active);
    spectrum.groups.z = sea.wave_length;
    spectrum.shape = {0.5F * sea.wave_height / (1.0F + sharpen * (1.0F - variance)), sharpen, variance, sea.wave_variation};
    return spectrum;
}

[[nodiscard]] inline float ocean_listener_crest(const OceanSpectrum& spectrum, glm::vec2 position) noexcept {
    const float bend = glm::dot(glm::vec2{spectrum.bend}, position) + spectrum.bend.z;
    position += glm::vec2{spectrum.warp} * std::sin(bend);
    // The longer swells carry the wash and breakers. Capillary ripples make
    // highlights on the water but do not trigger an audible breaker.
    float swell = 0, variance = 0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(spectrum.groups.x); ++i) {
        const auto& wave = spectrum.bands[i];
        swell += wave.z * std::sin(glm::dot(glm::vec2{wave}, position) + wave.w);
        variance += wave.z * wave.z;
    }
    // Normalize by the spectrum's energy so an isolated breaking group is audible.
    return std::clamp(0.5F + 0.5F * swell / std::sqrt(std::max(variance, 0.001F)), 0.0F, 1.0F);
}
} // namespace nane
