#pragma once

#include "cooked_model_asset.hpp"

namespace nane {
struct ImpostorBakeOptions {
    ImpostorType type = ImpostorType::hemi_octahedral;
    ImpostorGeometry geometry = ImpostorGeometry::horizontal_strips;
    unsigned grid = 8, strips = 6;
    bool bc7 = true;
};
struct BakedCard {
    static constexpr int tile = impostor_tile, light_tile = tile;
    int columns{}, rows{}, width{}, height{}, light_width{}, light_height{};
    glm::vec3 center{}, radii{};
    std::vector<std::uint8_t> rgba, normal_depth, surface;
    std::vector<glm::vec2> points;
};
[[nodiscard]] BakedCard bake_impostor_card(const CookedModelAsset& model,
    const std::filesystem::path& root, const ImpostorBakeOptions& options);
} // namespace nane
