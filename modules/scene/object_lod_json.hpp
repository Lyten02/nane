#pragma once

#include "scene_document.hpp"
#include "vegetation_layer.hpp"
#include <nlohmann/json.hpp>

namespace nane {

inline bool valid_placement_key(PlacementId id) noexcept {
    const auto candidate = static_cast<std::uint32_t>(id) >> 10U;
    return (id >> 32U) < max_scene_nodes && candidate > 0 && candidate <= max_vegetation_candidates &&
           (id & 1023U) <= 512U;
}

inline bool write_object_lods(nlohmann::json& encoded, const SceneNode& node) {
    const auto encode = [](ObjectLod lod) {
        return nlohmann::json{{"detail_scale", lod.detail_scale}, {"max_level", lod.max_level},
                              {"impostor_scale", lod.impostor_scale}};
    };
    if (node.lod) {
        if (!node.lod->valid()) return false;
        encoded["lod"] = encode(*node.lod);
    }
    if (!node.placement_lods) return true;
    if (node.placement_lods->size() > max_scene_nodes ||
        (node.kind != SceneNodeKind::vegetation_layer && node.kind != SceneNodeKind::vegetation_preset)) return false;
    PlacementId previous = 0;
    for (const auto& [id, lod] : *node.placement_lods) {
        if (!valid_placement_key(id) || id <= previous || !lod.valid()) return false;
        encoded["placement_lods"].push_back({{"id", id}, {"lod", encode(lod)}});
        previous = id;
    }
    return true;
}

inline bool read_object_lods(const nlohmann::json& encoded, SceneNode& node) {
    const auto decode = [](const nlohmann::json& j, ObjectLod& lod) {
        if (!j.is_object()) return false;
        if (const auto it = j.find("max_level"); it != j.end()) {
            if (!it->is_number_unsigned() || it->get<std::uint64_t>() >= model_lod_count) return false;
            lod.max_level = it->get<unsigned>();
        }
        for (auto [name, dst] : {std::pair{"detail_scale", &lod.detail_scale}, {"impostor_scale", &lod.impostor_scale}}) {
            if (const auto it = j.find(name); it != j.end()) {
                if (!it->is_number()) return false;
                *dst = it->get<float>();
            }
        }
        return lod.valid();
    };
    if (const auto it = encoded.find("lod"); it != encoded.end() && !decode(*it, node.lod.emplace())) return false;
    const auto entries = encoded.find("placement_lods");
    if (entries == encoded.end()) return true;
    if (!entries->is_array() || entries->size() > max_scene_nodes ||
        (node.kind != SceneNodeKind::vegetation_layer && node.kind != SceneNodeKind::vegetation_preset)) return false;
    std::vector<PlacementLod> overrides;
    overrides.reserve(entries->size());
    for (const auto& item : *entries) {
        if (!item.contains("id") || !item["id"].is_number_unsigned() || !item.contains("lod")) return false;
        PlacementLod entry{item["id"].get<PlacementId>()};
        if (!valid_placement_key(entry.id) || !decode(item["lod"], entry.lod)) return false;
        overrides.push_back(entry);
    }
    std::ranges::sort(overrides, {}, &PlacementLod::id);
    if (std::ranges::adjacent_find(overrides, {}, &PlacementLod::id) != overrides.end()) return false;
    if (!overrides.empty()) node.placement_lods = std::make_shared<const std::vector<PlacementLod>>(std::move(overrides));
    return true;
}

} // namespace nane
