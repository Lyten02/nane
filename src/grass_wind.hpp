#pragma once

#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <numbers>

namespace nane {

struct GrassWindSettings {
    bool enabled = false;
    float direction_degrees = 32.F;
    float wavelength = 4.F;
    float speed = 1.4F;
    float bend = 0.20F;
    float sheen = 0.65F;
    [[nodiscard]] bool deforms_geometry() const noexcept { return enabled && bend > 0.F; }
    friend bool operator==(const GrassWindSettings&, const GrassWindSettings&) = default;
};

// Two std140 lanes shared by color, temporal, depth and shadow vertex shaders.
struct GrassWindUniform {
    glm::vec4 wave{};      // world wave vector, angular frequency, active
    glm::vec4 response{};  // maximum displacement, sheen, world direction X/Z
};
static_assert(sizeof(GrassWindUniform) == 32);

inline constexpr float grass_wind_period = 256.F;

[[nodiscard]] inline GrassWindUniform grass_wind_uniform(const GrassWindSettings& wind) noexcept {
    if (!wind.enabled) return {};
    constexpr float tau = 2.F * std::numbers::pi_v<float>;
    const float angle = wind.direction_degrees * (tau / 360.F);
    const glm::vec2 direction{std::cos(angle), std::sin(angle)};
    // Match the renderer's wrapping clock without a phase jump after long sessions.
    const float cycles = std::round(wind.speed * grass_wind_period / wind.wavelength);
    return {{direction * (tau / wind.wavelength), cycles * (tau / grass_wind_period), 1.F},
            {wind.bend, wind.sheen, direction}};
}

// The Hero brush uses model space = world space. Mirrors grassWave in grass_vertex.glsl.
[[nodiscard]] inline glm::vec3 grass_wave_offset(const GrassWindUniform& wind, glm::vec3 rest, float time) noexcept {
    if (wind.wave.w == 0.F || time <= 0.F) return {};
    const glm::vec2 xz{rest.x, rest.z};
    const float phase = glm::dot(xz, glm::vec2(wind.wave)) - time * wind.wave.z;
    const float crest = 0.5F + 0.5F * std::sin(phase);
    const float h = std::clamp(rest.y, 0.F, 1.F);
    const float ramp = glm::smoothstep(0.F, 0.5F, time);
    const float offset = wind.response.x * h * h * crest * crest * ramp;
    return {wind.response.z * offset, 0.F, wind.response.w * offset};
}
} // namespace nane
