#pragma once

#include <glm/vec4.hpp>
#include <cstdint>

namespace nane {

enum class DecalPattern : std::uint8_t { impact, footprint, dirt, puddle };
// Numeric values are shared with the particle vertex and fragment shaders.
enum class ParticleShape : std::uint8_t { soft, flame, cloud, ribbon, pollen, powder };

struct VfxSettings {
    int particles = 96;
    float lifetime = 2.0F;
    float speed = 1.2F;
    float radius = 0.08F;
    DecalPattern pattern = DecalPattern::impact;
    bool cpu_simulation = false;
    ParticleShape shape = ParticleShape::soft;
    bool additive = false;
    glm::vec4 end_tint{1.0F}; // Multiplier applied to the node color over its lifetime.
    float end_size = 1.4F;
    float spread = 0.65F;
    float turbulence = 0.0F;
    float source_radius = 0.0F;
    float brightness = 1.0F;
    float beam_length = 3.0F; // Local +Y, before the node and parent transforms.
    int branches = 0;
    int seed = 0;
    friend bool operator==(const VfxSettings&, const VfxSettings&) = default;
};

[[nodiscard]] inline bool valid_particle_emitter(const VfxSettings& v) noexcept {
    const auto within = [](float n, float lo, float hi) { return n >= lo && n <= hi; };
    for (int i = 0; i < 4; ++i)
        if (!within(v.end_tint[i], 0, 1)) return false;
    return v.shape <= ParticleShape::powder && !(v.cpu_simulation && v.shape==ParticleShape::powder) &&
        v.particles >= 1 && v.particles <= 4096 &&
        within(v.lifetime, 0.05F, 60) && within(v.speed, 0, 32) && within(v.radius, 0.005F, 5) &&
        within(v.end_size, 0, 16) && within(v.spread, 0, 8) && within(v.turbulence, 0, 8) &&
        within(v.source_radius, 0, 32) && within(v.brightness, 0, 16) &&
        within(v.beam_length, 0.01F, 1000) && v.branches >= 0 && v.branches <= 4 &&
        v.seed >= 0 && v.seed <= 65535 && !(v.shape == ParticleShape::ribbon && v.cpu_simulation);
}

enum class ParticlePreset : std::uint8_t { basic, fire, smoke, lightning };

struct ParticleLayer {
    VfxSettings settings{};
    glm::vec4 color{1.F, 0.55F, 0.15F, 0.8F};
};

[[nodiscard]] inline ParticleLayer particle_preset(ParticlePreset preset) noexcept {
    ParticleLayer layer;
    auto& s = layer.settings;
    switch (preset) {
    case ParticlePreset::basic: break;
    case ParticlePreset::fire:
        s.shape = ParticleShape::flame;
        s.additive = true;
        s.particles = 84;
        s.lifetime = 1.05F;
        s.speed = 1.7F;
        s.radius = 0.53F;
        s.source_radius = 0.35F;
        s.end_size = 0.12F;
        s.spread = 0.12F;
        s.turbulence = 0.19F;
        layer.color = {1.F, 0.47F, 0.09F, 0.85F};
        s.end_tint = {1.F, 0.08F, 0.01F, 0.3F};
        break;
    case ParticlePreset::smoke:
        s.shape = ParticleShape::cloud;
        s.particles = 54;
        s.lifetime = 3.3F;
        s.speed = 0.94F;
        s.radius = 0.33F;
        s.source_radius = 0.14F;
        s.end_size = 2.8F;
        s.spread = 0.30F;
        s.turbulence = 0.38F;
        layer.color = {0.36F, 0.36F, 0.38F, 0.57F};
        s.end_tint = {0.6F, 0.65F, 0.72F, 0.22F};
        break;
    case ParticlePreset::lightning:
        s.shape = ParticleShape::ribbon;
        s.additive = true;
        s.particles = 20;
        s.lifetime = 0.24F;
        s.radius = 0.085F;
        s.brightness = 3.5F;
        s.spread = 0.19F;
        s.beam_length = 3.8F;
        s.branches = 2;
        layer.color = {0.53F, 0.68F, 1.F, 1.F};
        s.end_tint = {0.36F, 0.53F, 1.F, 0.45F};
        break;
    }
    return layer;
}

} // namespace nane
