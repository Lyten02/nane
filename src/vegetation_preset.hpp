#pragma once

#include "scene_document.hpp"
#include "vegetation_layer.hpp"

#include <array>

namespace nane {

struct PlantingClearing {
    std::string name{"Clearing"};
    glm::vec2 center{};
    glm::vec2 radii{30.F, 20.F};
    float angle_degrees{};
    std::string flowers;
};

enum class PlantingCover { forest, understory, sward, flowers };

// A stand uses the same roots at all densities. At a clearing boundary the
// individual roots let the editor cut a curved edge through the instanced tile.
struct PlantingTree {
    std::string asset;
    glm::mat4 transform{1.F};
};
struct PlantingStand {
    std::array<std::string, 2> density_models; // Quarter and half density.
    std::vector<PlantingTree> trees;
    float root_radius{};
};
struct PlantingPatch {
    std::string asset;
    glm::vec3 origin{};
    PlantingCover cover{};
    ObjectAntiAliasing detail_aa{};
    std::shared_ptr<const VegetationLayer> layer;
    int stand = -1;
};
struct PlantingSources {
    std::vector<PlantingPatch> patches;
    std::vector<PlantingStand> stands;
};
inline constexpr unsigned max_planting_clearings = 32;
struct VegetationPreset {
    float density = 1.F;
    unsigned seed{};
    glm::vec2 center{}, extent{8192.F}, mask_offset{};
    std::vector<PlantingClearing> clearings;
    // Editing controls and undo snapshots share the immutable terrain and species data.
    std::shared_ptr<const PlantingSources> sources;
};

[[nodiscard]] bool valid_planting_controls(const VegetationPreset&) noexcept;
[[nodiscard]] nlohmann::json encode_vegetation_preset(const VegetationPreset&);
[[nodiscard]] std::shared_ptr<const VegetationPreset> decode_vegetation_preset(const nlohmann::json&);
[[nodiscard]] bool append_vegetation_preset(const NaneScatterV1& scatter, const VegetationPreset&, const glm::mat4& world, SceneNodeId owner,
                                            unsigned& remaining_candidates, std::vector<SceneModelInstance>& output);

} // namespace nane
