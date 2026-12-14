#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_vegetation.h"
#include <glm/glm.hpp>
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>

namespace {
[[nodiscard]] constexpr std::uint32_t gpu_grass_hash_u32(std::uint32_t value) noexcept {
    value ^= value >> 16U;
    value *= 0x7feb352dU;
    value ^= value >> 15U;
    value *= 0x846ca68bU;
    value ^= value >> 16U;
    return value;
}

[[nodiscard]] constexpr float gpu_grass_hash_unit(const std::uint32_t seed) noexcept {
    return static_cast<float>(gpu_grass_hash_u32(seed) & 0x00ffffffU) *
           (1.0F / 16777216.0F);
}

float terrain_height(const NaneTerrain& field, float u, float v, glm::vec2* gradient = nullptr) noexcept {
    const float px = u * static_cast<float>(field.width - 1);
    const float pz = v * static_cast<float>(field.height - 1);
    const auto x = std::min(static_cast<unsigned>(px), field.width - 2);
    const auto z = std::min(static_cast<unsigned>(pz), field.height - 2);
    const float dx = px - static_cast<float>(x), dz = pz - static_cast<float>(z);
    const auto i = std::size_t{z} * field.width + x;
    const float b = field.samples_cm[i + 1], c = field.samples_cm[i + field.width];
    // Match the two triangles of each cooked landscape quad, including its diagonal.
    const float a = field.samples_cm[i], d = field.samples_cm[i + field.width + 1];
    const bool first = dx + dz <= 1.F;
    if (gradient) {
        *gradient = glm::vec2{first ? b - a : d - c, first ? c - a : d - b} *
            glm::vec2{field.width - 1, field.height - 1} * 0.01F;
    }
    if (first) return (a * (1.F - dx - dz) + b * dx + c * dz) * 0.01F;
    return (d * (dx + dz - 1.F) +
            b * (1.F - dz) + c * (1.F - dx)) * 0.01F;
}

unsigned tile_axis_count(float length, float pitch) noexcept {
    return std::max(1U, static_cast<unsigned>(std::round(length / pitch)));
}
std::optional<glm::mat4> vegetation_placement(const NaneLayer& layer, unsigned candidate,
                                              unsigned seed_offset, glm::vec2 scatter_offset) noexcept {
    const unsigned key = gpu_grass_hash_u32(layer.seed ^ seed_offset) + candidate * 5U;
    const bool tiled = layer.tile_pitch > 0.0F;
    const unsigned columns = tiled ? tile_axis_count(layer.width, layer.tile_pitch) : 1U;
    const unsigned rows = tiled ? tile_axis_count(layer.depth, layer.tile_pitch) : 1U;
    if (tiled && candidate / columns >= rows) return std::nullopt;
    float u = tiled ? (static_cast<float>(candidate % columns) + 0.5F) / static_cast<float>(columns) : gpu_grass_hash_unit(key);
    float v = tiled ? (static_cast<float>(candidate / columns) + 0.5F) / static_cast<float>(rows) : gpu_grass_hash_unit(key + 1U);
    if (!tiled && scatter_offset != glm::vec2{}) {
        u = glm::fract(u + scatter_offset.x / layer.width);
        v = glm::fract(v + scatter_offset.y / layer.depth);
    }
    const auto x = std::min(static_cast<unsigned>(u * static_cast<float>(layer.mask.width)), layer.mask.width - 1);
    const auto z = std::min(static_cast<unsigned>(v * static_cast<float>(layer.mask.height)), layer.mask.height - 1);
    const auto density = layer.mask.pixels[std::size_t{z} * layer.mask.width + x];
    if (gpu_grass_hash_unit(key + 2U) >= static_cast<float>(density) / 255.F)
        return std::nullopt;
    // Keep the original five random lanes stable when artists change the shape settings.
    const float height = layer.height_variation == 0.F ? 1.F :
        1.F + layer.height_variation * (2.F * gpu_grass_hash_unit(key ^ 0x9324ae6bU) - 1.F);
    if (tiled) {
        // Fit the outer cells to the rectangle. Quarter turns keep every shared edge aligned.
        const float sx = layer.width / (static_cast<float>(columns) * layer.tile_pitch);
        const float sz = layer.depth / (static_cast<float>(rows) * layer.tile_pitch);
        constexpr std::array<float, 4> cosine{1, 0, -1, 0}, sine{0, 1, 0, -1};
        const auto turn = gpu_grass_hash_u32(key + 3U) & 3U;
        const glm::vec2 axis_x{sx * cosine[turn], -sz * sine[turn]};
        const glm::vec2 axis_z{sx * sine[turn], sz * cosine[turn]};
        glm::vec2 slope{0.0F};
        const float y = layer.heightfield ? terrain_height(*layer.heightfield, u, v, &slope) : 0.F;
        slope /= glm::vec2{layer.width, layer.depth};
        return glm::mat4{{axis_x.x, glm::dot(slope, axis_x), axis_x.y, 0}, {0, height, 0, 0},
                         {axis_z.x, glm::dot(slope, axis_z), axis_z.y, 0},
                         {(u - 0.5F) * layer.width, y, (v - 0.5F) * layer.depth, 1}};
    }
    const float yaw = gpu_grass_hash_unit(key + 3U) * (2.F * std::numbers::pi_v<float>) * (layer.yaw_range_degrees / 360.F);
    const float scale = std::lerp(layer.minimum_scale, layer.maximum_scale, gpu_grass_hash_unit(key + 4U));
    const float c = std::cos(yaw) * scale, s = std::sin(yaw) * scale;
    const float y = layer.heightfield ? terrain_height(*layer.heightfield, u, v) : 0.F;
    if (layer.maximum_lean_degrees > 0.F) {
        const float lean = glm::radians(layer.maximum_lean_degrees) * gpu_grass_hash_unit(key ^ 0x81f40cb9U);
        const float direction = 2.F * std::numbers::pi_v<float> * gpu_grass_hash_unit(key ^ 0x4fca169dU);
        const glm::vec3 up{std::sin(lean) * std::cos(direction), std::cos(lean), std::sin(lean) * std::sin(direction)};
        const glm::vec3 right{c, 0, -s};
        const auto x_axis = glm::normalize(right - glm::dot(right, up) * up);
        return glm::mat4{glm::vec4{x_axis * scale, 0}, glm::vec4{up * (height * scale), 0},
                         glm::vec4{glm::cross(x_axis, up) * scale, 0},
                         {(u - .5F) * layer.width, y, (v - .5F) * layer.depth, 1}};
    }
    return glm::mat4{{c, 0, -s, 0}, {0, scale * height, 0, 0}, {s, 0, c, 0},
                     {(u - 0.5F) * layer.width, y, (v - 0.5F) * layer.depth, 1}};
}

int place(const NaneLayer* layer, uint32_t candidate, uint32_t seed, float x, float z, float* out) noexcept {
    if (!layer || !out) return 0;
    const auto matrix = vegetation_placement(*layer, candidate, seed, {x,z});
    if (!matrix) return 0;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i) out[j*4+i] = (*matrix)[j][i];
    return 1;
}

int start(const NanePluginHostV2* host) noexcept {
    return nane_service<NaneVegetationV1>(host->services, "nane.vegetation") != nullptr;
}

const NaneScatterV1 implementation{place};
} // namespace

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const NaneService service{"nane.vegetation.scatter", 1, sizeof(implementation), &implementation};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "scatter", PLUGIN_VERSION, 1, &service, start};
    return &plugin;
}
