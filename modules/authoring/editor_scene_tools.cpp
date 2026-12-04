#include "editor_scene_tools.hpp"
#include "vegetation_layer.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <fstream>
#include <string>
#include <nlohmann/json.hpp>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

namespace nane {
namespace {

[[nodiscard]] bool finite_positive(const float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

[[nodiscard]] float next_unit_float(std::uint32_t& state) noexcept {
    // A fixed integer generator keeps authored placement identical across
    // standard-library implementations and future editor sessions.
    state = state * 1'664'525U + 1'013'904'223U;
    return static_cast<float>(state >> 8U) *
        (1.0F / 16'777'216.0F);
}

} // namespace

float model_tile_pitch(const std::filesystem::path& manifest) {
    std::error_code ec;
    if (std::filesystem::file_size(manifest, ec) > 4U * 1024U * 1024U || ec) return 1.0F;
    std::ifstream input(manifest, std::ios::binary);
    if (!input) return 1.0F;
    const auto json = nlohmann::json::parse(input, nullptr, false);
    const auto it = json.find("grass_tile_pitch");
    if (it == json.end() || !it->is_number()) return 1.0F;
    const float pitch = it->get<float>();
    return pitch >= 0.05F && pitch <= 100.F ? pitch : 1.0F;
}

SceneNodeId duplicate_scene_subtree(
    SceneDocument& scene,
    const SceneNodeId source,
    std::uint32_t& duplicated_nodes,
    std::string& error) {
    duplicated_nodes = 0U;
    error.clear();
    if (!scene.valid(source)) {
        error = "The source node handle is stale or invalid.";
        return {};
    }

    std::vector<SceneNodeRecord> records;
    std::vector<SceneHierarchyRow> rows;
    scene.build_node_records(records);
    scene.build_hierarchy_rows(rows, {}, SceneHierarchyScope::all);
    if (records.size() != rows.size()) {
        error = "Scene hierarchy records are inconsistent.";
        return {};
    }
    const auto source_iterator = std::find_if(
        rows.begin(), rows.end(),
        [source](const SceneHierarchyRow& row) {
            return row.id == source;
        });
    if (source_iterator == rows.end()) {
        error = "The source node is absent from the scene hierarchy.";
        return {};
    }
    const std::size_t begin = static_cast<std::size_t>(
        source_iterator - rows.begin());
    std::size_t end = begin + 1U;
    while (end < rows.size() && rows[end].depth > rows[begin].depth) {
        ++end;
    }
    const std::size_t subtree_size = end - begin;
    if (subtree_size > max_scene_nodes - scene.size()) {
        error = "The scene has no capacity for the duplicated subtree.";
        return {};
    }

    std::vector<SceneNodeId> copies(subtree_size);
    SceneNodeId duplicate_root{};
    for (std::size_t record_index = begin;
         record_index < end;
         ++record_index) {
        const SceneNodeRecord& record = records[record_index];
        SceneNodeId parent{};
        if (record_index == begin) {
            parent = scene.parent(source);
        } else {
            if (record.parent_record_index < begin ||
                record.parent_record_index >= record_index) {
                error = "The source subtree contains an invalid parent record.";
                static_cast<void>(scene.destroy_subtree(duplicate_root));
                return {};
            }
            parent = copies[record.parent_record_index - begin];
        }

        std::string name = record.value.name;
        if (record_index == begin &&
            name.size() <= max_scene_node_name_bytes - 5U) {
            name += " Copy";
        }
        const SceneNodeId copy = scene.create_node(
            name, record.value.kind, parent);
        if (!copy) {
            error = "Unable to allocate the complete duplicated subtree.";
            if (duplicate_root) {
                static_cast<void>(scene.destroy_subtree(duplicate_root));
            }
            return {};
        }
        if (!duplicate_root) {
            duplicate_root = copy;
        }
        copies[record_index - begin] = copy;
        const auto copy_node = scene.node(copy);
        if (!copy_node) {
            error = "A duplicated node became invalid.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        copy_node->get() = record.value;
        copy_node->get().name = std::move(name);
        if (record.collider &&
            !scene.set_collider(copy, *record.collider)) {
            error = "Unable to copy collider component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.rigid_body &&
            !scene.set_rigid_body(copy, *record.rigid_body)) {
            error = "Unable to copy rigid body component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.audio_source &&
            !scene.set_audio_source(copy, *record.audio_source)) {
            error = "Unable to copy audio source component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.audio_listener &&
            !scene.set_audio_listener(copy, *record.audio_listener)) {
            error = "Unable to copy audio listener component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.reverb_zone &&
            !scene.set_reverb_zone(copy, *record.reverb_zone)) {
            error = "Unable to copy reverb zone component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.animator &&
            !scene.set_animator(copy, *record.animator)) {
            error = "Unable to copy animator component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.gameplay &&
            !scene.set_gameplay(copy, *record.gameplay)) {
            error = "Unable to copy gameplay component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.ui_marker &&
            !scene.set_ui_marker(copy, *record.ui_marker)) {
            error = "Unable to copy ui_marker component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.spline &&
            !scene.set_spline(copy, *record.spline)) {
            error = "Unable to copy spline component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.nav_obstacle &&
            !scene.set_nav_obstacle(copy, *record.nav_obstacle)) {
            error = "Unable to copy nav_obstacle component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.off_mesh_link &&
            !scene.set_off_mesh_link(copy, *record.off_mesh_link)) {
            error = "Unable to copy off_mesh_link component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        if (record.npc_ai &&
            !scene.set_npc_ai(copy, *record.npc_ai)) {
            error = "Unable to copy npc_ai component to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
        const bool copy_prefab_link =
            record.prefab_instance.has_value() &&
            (record_index != begin ||
             record.prefab_instance->is_prefab_root ||
             (parent && scene.has_prefab_instance(parent)));
        if (copy_prefab_link &&
            !scene.set_prefab_instance(copy, *record.prefab_instance)) {
            error = "Unable to copy prefab instance metadata to duplicated node.";
            static_cast<void>(scene.destroy_subtree(duplicate_root));
            return {};
        }
    }
    // Remap intra-subtree UUID references across Gameplay, OffMeshLink, and NpcAi.
    const auto remap_uuid = [&](SceneUuid& target_uuid) noexcept {
        if (!target_uuid) {
            return;
        }
        for (std::size_t src_idx = begin; src_idx < end; ++src_idx) {
            if (records[src_idx].uuid == target_uuid) {
                if (const auto new_uuid =
                        scene.uuid(copies[src_idx - begin])) {
                    target_uuid = *new_uuid;
                }
                break;
            }
        }
    };
    for (std::size_t idx = 0U; idx < copies.size(); ++idx) {
        if (const auto gp_opt = scene.gameplay_mut(copies[idx])) {
            remap_uuid(gp_opt->get().target_node_uuid);
        }
        if (const auto oml_opt = scene.off_mesh_link_mut(copies[idx])) {
            remap_uuid(oml_opt->get().target_node_uuid);
        }
        if (const auto npc_opt = scene.npc_ai_mut(copies[idx])) {
            remap_uuid(npc_opt->get().target_node_uuid);
            remap_uuid(npc_opt->get().patrol_spline_uuid);
        }
    }
    duplicated_nodes = static_cast<std::uint32_t>(subtree_size);
    return duplicate_root;
}

SceneNodeId create_flat_ground(
    SceneDocument& scene,
    const FlatGroundOptions& options,
    std::string& error) {
    error.clear();
    if (options.name.empty() ||
        options.name.size() > max_scene_node_name_bytes ||
        options.name.find('\0') != std::string::npos) {
        error = "Flat terrain name must contain 1 through 255 UTF-8 bytes.";
        return {};
    }
    if ((options.parent && !scene.valid(options.parent)) ||
        !std::isfinite(options.center_x) ||
        !std::isfinite(options.height) ||
        !std::isfinite(options.center_z) ||
        !finite_positive(options.width) ||
        !finite_positive(options.depth)) {
        error = "Flat terrain parent and dimensions are invalid.";
        return {};
    }

    const SceneNodeId ground = scene.create_node(
        options.name, SceneNodeKind::ground, options.parent);
    if (!ground) {
        error = "Unable to create flat terrain; the scene capacity is exhausted.";
        return {};
    }
    const auto node = scene.node(ground);
    if (!node) {
        static_cast<void>(scene.destroy_subtree(ground));
        error = "The new flat terrain node became invalid.";
        return {};
    }
    node->get().transform.translation = glm::vec3(
        options.center_x, options.height, options.center_z);
    // The renderer's authored ground primitive spans [-1, 1] on X and Z.
    node->get().transform.scale = glm::vec3(
        options.width * 0.5F, 1.0F, options.depth * 0.5F);
    node->get().material = sanitize_pbr_material(options.material);
    scene.mark_content_changed();
    return ground;
}

SceneNodeId create_vegetation_layer(
    SceneDocument& scene, std::string name, std::string asset_path, SceneNodeId parent,
    glm::vec3 center, VegetationLayer layer, std::string& error) {
    error.clear();
    if (name.empty() || !valid_scene_asset_path(asset_path) || !valid_vegetation_layer(layer) ||
        !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z)) {
        error = "Check the layer name, model, placement settings and density mask.";
        return {};
    }
    auto settings = std::make_shared<const VegetationLayer>(std::move(layer));
    const auto id = scene.create_node(std::move(name), SceneNodeKind::vegetation_layer, parent);
    if (!id) {
        error = "Cannot create vegetation layer. Check the name, parent and scene capacity.";
        return {};
    }
    auto& node = scene.node(id)->get();
    node.asset_path = std::move(asset_path);
    node.transform.translation = center;
    node.vegetation = std::move(settings);
    return id;
}

bool scatter_model_instances(
    SceneDocument& scene,
    const ModelScatterOptions& options,
    std::vector<SceneNodeId>& created,
    std::string& error) {
    created.clear();
    error.clear();
    if (!valid_scene_asset_path(options.asset_path)) {
        error = "Scatter requires a relative .naneasset.json model path.";
        return false;
    }
    if (options.name_prefix.empty() ||
        options.name_prefix.size() > max_scene_node_name_bytes - 11U ||
        options.name_prefix.find('\0') != std::string::npos) {
        error = "Scatter name prefix is empty or too long.";
        return false;
    }
    if (options.count == 0U ||
        options.count > maximum_scatter_instances ||
        options.count > max_scene_nodes - scene.size()) {
        error = "Scatter count exceeds the operation or scene capacity.";
        return false;
    }
    if ((options.parent && !scene.valid(options.parent)) ||
        !std::isfinite(options.center_x) ||
        !std::isfinite(options.height) ||
        !std::isfinite(options.center_z) ||
        !finite_positive(options.width) ||
        !finite_positive(options.depth) ||
        !finite_positive(options.minimum_scale) ||
        !finite_positive(options.maximum_scale) ||
        options.minimum_scale > options.maximum_scale ||
        !finite_scene_transform(options.base_transform)) {
        error = "Scatter transform, parent, area, or scale range is invalid.";
        return false;
    }

    created.reserve(options.count);
    const auto rollback = [&]() noexcept {
        for (auto iterator = created.rbegin();
             iterator != created.rend(); ++iterator) {
            static_cast<void>(scene.destroy_subtree(*iterator));
        }
        created.clear();
    };
    std::uint32_t random_state = options.seed;
    for (std::uint32_t index = 0U; index < options.count; ++index) {
        const SceneNodeId id = scene.create_node(
            options.name_prefix + " " + std::to_string(index + 1U),
            SceneNodeKind::model,
            options.parent);
        if (!id) {
            rollback();
            error = "Unable to complete the scatter batch.";
            return false;
        }
        const auto node = scene.node(id);
        if (!node) {
            static_cast<void>(scene.destroy_subtree(id));
            rollback();
            error = "A scattered model node became invalid.";
            return false;
        }

        SceneNode& value = node->get();
        value.asset_path = options.asset_path;
        value.transform = options.base_transform;
        value.transform.translation += glm::vec3(
            options.center_x +
                (next_unit_float(random_state) - 0.5F) * options.width,
            options.height,
            options.center_z +
                (next_unit_float(random_state) - 0.5F) * options.depth);
        value.transform.rotation_degrees.y +=
            next_unit_float(random_state) * 360.0F;
        const float scale = options.minimum_scale +
            next_unit_float(random_state) *
                (options.maximum_scale - options.minimum_scale);
        value.transform.scale *= scale;
        if (!finite_scene_transform(value.transform)) {
            static_cast<void>(scene.destroy_subtree(id));
            rollback();
            error = "Scatter parameters overflow the authored transform range.";
            return false;
        }
        created.push_back(id);
    }
    scene.mark_content_changed();
    return true;
}

} // namespace nane
