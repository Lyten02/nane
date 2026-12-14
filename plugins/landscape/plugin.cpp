#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_landscape.h"
#include <glm/glm.hpp>
#include <cmath>
#include <algorithm>
#include <cstdint>

namespace {
constexpr std::uint32_t hash(unsigned x, unsigned z, unsigned seed) noexcept {
    auto h = x * 0x85ebca6bU + z * 0xc2b2ae35U + seed;
    h ^= h >> 16U;
    h *= 0x7feb352dU;
    h ^= h >> 15U;
    return h;
}

float noise(float x, float z, unsigned seed) {
    const int ix = static_cast<int>(x), iz = static_cast<int>(z);
    auto fade = [](float f) { return f * f * (3.F - 2.F * f); };
    const float u = fade(x - ix), v = fade(z - iz);
    auto at = [&](unsigned dx, unsigned dz) { return (hash(ix + dx, iz + dz, seed) >> 8U) / 16777215.F; };
    return std::lerp(std::lerp(at(0, 0), at(1, 0), u), std::lerp(at(0, 1), at(1, 1), u), v);
}

float mountain_height(float u, float v, unsigned seed) {
    const float ridge_z = 0.30F + 0.17F * (noise(u * 6.F, 0.5F, seed) - 0.5F);
    const float ridge_distance = (v - ridge_z) * 5.2F;
    const float envelope = std::exp(-ridge_distance * ridge_distance);
    float ridge = 0.F, amplitude = 0.52F;
    for (int octave = 0; octave < 5; ++octave) {
        ridge += amplitude * (1.F - std::abs(2.F * noise(u * 5.F, v * 5.F, seed + octave) - 1.F));
        u *= 2.F;
        v *= 2.F;
        amplitude *= 0.5F;
    }
    return std::clamp(0.025F + 0.95F * envelope * ridge + 0.024F * ridge, 0.F, 1.F);
}

void overview(float h, float ny, float mx, float mz, float relief, float* rgb) noexcept {
    const float cover =
        noise(mx / 85.F, mz / 85.F, 72) + 0.35F * noise(mx / 18.F, mz / 18.F, 41);
    const float rock = std::max(glm::smoothstep(0.24F, 0.56F, h + 0.1F * cover),
                                1.F - glm::smoothstep(0.64F, 0.94F, ny));
    const auto grass =
        glm::mix(glm::vec3(72, 91, 54), glm::vec3(139, 145, 91), cover * 0.75F);
    const float strata = std::sin(h * relief * 0.12F + mx * 0.012F + 3.F * cover);
    const auto stone = glm::vec3(143, 134, 123) * (0.90F + 0.13F * cover + 0.07F * strata);
    auto color = glm::mix(grass, stone, rock);
    const float snow = glm::smoothstep(0.53F, 0.68F, h + 0.09F * (cover - 0.65F)) *
                       glm::smoothstep(0.46F, 0.88F, ny);
    color = glm::mix(color, glm::vec3(225, 232, 233), snow);
    for (int c = 0; c < 3; ++c) rgb[c] = color[c];
}

float grain(uint32_t x, uint32_t z) noexcept {
    return 155.F + 60.F * (static_cast<float>(hash(x, z, 19U) >> 24U) / 255.F);
}

const NaneLandscapeV1 implementation{mountain_height, overview, grain};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.landscape", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "landscape", PLUGIN_VERSION, 1, &service};
    return &plugin;
}
