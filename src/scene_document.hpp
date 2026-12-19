#pragma once

#include "fog.hpp"
#include "weather.hpp"
#include "nane_vegetation.h"
#include "snow_settings.hpp"
#include "nane_snow_cover.hpp"
#include "exposure.hpp"
#include "lighting_settings.hpp"
#include "lod_transition.hpp"
#include "foliage_alpha.hpp"
#include "model_lod_limits.hpp"
#include "object_lod.hpp"
#include "ocean_settings.hpp"
#include "particle_effect.hpp"
#include "pbr_material.hpp"
#include "punctual_light.hpp"
#include "scene_components.hpp"
#include "scene_uuid.hpp"
#include "tone_mapping.hpp"

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace nane {

inline constexpr std::uint32_t max_scene_nodes = 100'000U;
inline constexpr std::size_t max_scene_node_name_bytes = 255U;
inline constexpr std::size_t max_scene_asset_path_bytes = 4'096U;
inline constexpr std::uint32_t invalid_scene_node_index =
    UINT32_MAX;

// First-order diffuse irradiance: one (constant, x, y, z) vector per RGB channel.
struct BakedProbeVolume {
    static constexpr unsigned capacity = 256;
    SceneUuid anchor{};
    bool enabled = true;
    std::array<float, 3> minimum{}, maximum{};
    std::array<unsigned, 3> dimensions{};
    using Sample = std::array<float, 12>;
    std::vector<Sample> samples{};

    [[nodiscard]] bool valid() const noexcept {
        unsigned count = 1;
        for (unsigned i = 0; i < 3; ++i) {
            const float extent = maximum[i] - minimum[i];
            if (!std::isfinite(extent) || extent < 0.001F || dimensions[i] < 2 ||
                dimensions[i] > capacity / count) return false;
            count *= dimensions[i];
        }
        if (samples.size() != count) return false;
        for (const auto& probe : samples)
            for (float coefficient : probe)
                if (!std::isfinite(coefficient) || std::abs(coefficient) > 65504.F) return false;
        return true;
    }
};

struct SceneNodeId {
    std::uint32_t index = invalid_scene_node_index;
    std::uint32_t generation = 0U;

    [[nodiscard]] explicit operator bool() const noexcept {
        return index != invalid_scene_node_index && generation != 0U;
    }

    friend bool operator==(
        const SceneNodeId&,
        const SceneNodeId&) = default;
};

enum class SceneNodeKind : std::uint8_t {
    folder,
    cube,
    ground,
    terrain,
    camera,
    directional_light,
    point_light,
    spot_light,
    environment,
    model,
    ocean,
    particle_emitter,
    projected_decal,
    vegetation_layer,
    lake,
    river,
    stream,
    vegetation_preset,
};

[[nodiscard]] constexpr std::optional<WaterKind> water_kind(SceneNodeKind kind) noexcept {
    switch (kind) {
    case SceneNodeKind::ocean: return WaterKind::ocean;
    case SceneNodeKind::lake: return WaterKind::lake;
    case SceneNodeKind::river: return WaterKind::river;
    case SceneNodeKind::stream: return WaterKind::stream;
    default: return std::nullopt;
    }
}

// std140 instance data read by both local-water stages. The footprint spans
// origin +/- across and along; channels may descend along the latter axis.
inline constexpr std::size_t max_inland_waters = 64;
struct alignas(16) SceneWaterBody {
    glm::vec4 origin_flow{};
    glm::vec4 across_kind{};
    glm::vec4 along_bend{};
    glm::vec4 color_depth{};
    glm::vec4 waves{};  // crest-to-trough height, wavelength, speed, foam
    glm::vec4 optics{}; // transparency, volume, cos/sin ripple heading
};
static_assert(sizeof(SceneWaterBody) == 96);


[[nodiscard]] constexpr bool uses_model_asset(SceneNodeKind kind) noexcept {
    return kind == SceneNodeKind::model || kind == SceneNodeKind::vegetation_layer;
}

struct VegetationLayer;
struct VegetationPreset;

struct SceneTransform {
    glm::vec3 translation{0.0F};
    glm::vec3 rotation_degrees{0.0F};
    glm::vec3 scale{1.0F};
    friend bool operator==(const SceneTransform&, const SceneTransform&) = default;
};

enum class ObjectAntiAliasing : std::uint8_t { asset, off, coverage };

inline constexpr std::size_t max_scene_effects = 256;
struct SceneEffect {
    glm::mat4 transform{1.0F};
    glm::vec4 color{1.0F};
    VfxSettings settings{};
    SceneNodeKind kind{};
};

struct SceneNode {
    std::string name;
    // UTF-8 generic path to a .naneasset.json file, relative to the
    // editor's assets root. Also supplies the species for a vegetation layer.
    std::string asset_path;
    // Scene snapshots and duplicate layers share immutable mask data until edited.
    std::shared_ptr<const VegetationLayer> vegetation{};
    std::shared_ptr<const VegetationPreset> planting{};
    ObjectAntiAliasing detail_aa = ObjectAntiAliasing::asset;
    SceneTransform transform{};
    PbrMaterial material{};
    PunctualLight light{};
    OceanSettings ocean{};
    VfxSettings vfx{};
    SceneNodeKind kind = SceneNodeKind::folder;
    bool visible = true;
    bool expanded = true;
    std::optional<ObjectLod> lod{};
    // Immutable snapshots keep inspector undo and duplication cheap.
    std::shared_ptr<const std::vector<PlacementLod>> placement_lods{};
    [[nodiscard]] ObjectLod resolve_placement(PlacementId id, ObjectLod inherited) const noexcept {
        return placement_lods ? placement_lod(*placement_lods, id).value_or(inherited) : inherited;
    }
    friend bool operator==(const SceneNode&, const SceneNode&) = default;
};

enum class SceneHierarchyScope : std::uint8_t {
    expanded,
    all,
};

struct SceneHierarchyRow {
    SceneNodeId id{};
    std::uint32_t depth = 0U;
    bool has_children = false;
};

struct SceneNodeRecord {
    friend bool operator==(const SceneNodeRecord&, const SceneNodeRecord&) = default;
    SceneNodeId id{};
    SceneUuid uuid{};
    SceneNode value{};
    std::optional<ColliderComponent> collider{};
    std::optional<RigidBodyComponent> rigid_body{};
    std::optional<PrefabInstanceComponent> prefab_instance{};
    std::optional<AudioSourceComponent> audio_source{};
    std::optional<AudioListenerComponent> audio_listener{};
    std::optional<AudioReverbZoneComponent> reverb_zone{};
    std::optional<AnimatorComponent> animator{};
    std::optional<GameplayComponent> gameplay{};
    std::optional<UiMarkerComponent> ui_marker{};
    std::optional<SplineComponent> spline{};
    std::optional<NavObstacleComponent> nav_obstacle{};
    std::optional<OffMeshLinkComponent> off_mesh_link{};
    std::optional<NpcAiComponent> npc_ai{};
    std::uint32_t parent_record_index =
        invalid_scene_node_index;
};

struct SceneWorldNode {
    SceneNodeId id{};
    SceneUuid uuid{};
    glm::mat4 world_matrix{1.0F};
    SceneNodeKind kind = SceneNodeKind::folder;
    bool world_visible = false;
};

struct alignas(16) SceneGpuInstance {
    glm::vec4 model_row_0{1.0F, 0.0F, 0.0F, 0.0F};
    glm::vec4 model_row_1{0.0F, 1.0F, 0.0F, 0.0F};
    glm::vec4 model_row_2{0.0F, 0.0F, 1.0F, 0.0F};
    PbrMaterial material{};
};

static_assert(sizeof(SceneGpuInstance) == 96U);
static_assert(offsetof(SceneGpuInstance, material) == 48U);

struct SceneModelInstance {
    glm::vec4 model_row_0{1.0F, 0.0F, 0.0F, 0.0F};
    glm::vec4 model_row_1{0.0F, 1.0F, 0.0F, 0.0F};
    glm::vec4 model_row_2{0.0F, 0.0F, 1.0F, 0.0F};
    // Refers to SceneNode::asset_path. Consume the render view before
    // mutating the document.
    std::string_view asset_path{};
    SceneNodeId id{};
    ObjectAntiAliasing detail_aa = ObjectAntiAliasing::asset;
    // Static scatter instances can be picked as a layer without sharing a runtime transform.
    SceneNodeId layer_id{};
    PlacementId placement{};
    ObjectLod lod{};
};

struct ScenePick {
    SceneNodeId node{};
    PlacementId placement{};
};

struct ScenePunctualLight {
    GpuPunctualLight gpu{};
    SceneNodeId id{};
};

struct OceanBathymetry;

// One choice per asset, including all of its individual and scattered instances.
struct ModelImpostor {
    std::string path;
    ImpostorType type;
    bool operator==(const ModelImpostor&) const = default;
};

[[nodiscard]] inline std::optional<ImpostorType> model_impostor(
    std::span<const ModelImpostor> choices, std::string_view path) noexcept {
    const auto it = std::ranges::lower_bound(choices, path, {}, &ModelImpostor::path);
    if (it == choices.end() || it->path != path) return std::nullopt;
    return it->type;
}

// Consume the borrowed instance spans before mutating the document or output vectors.
struct SceneRenderView {
    SceneGpuInstance ground{};
    std::span<const SceneGpuInstance> cubes{};
    std::span<const SceneModelInstance> models{};
    std::span<const ModelImpostor> model_impostors{};
    std::span<const ScenePunctualLight> local_lights{};
    std::uint64_t revision = 0U;
    bool has_ground = false;
    bool terrain_visible = false;
    SnowSurfaceSettings snow_surface{};
    bool sky_visible = false;
    bool sun_visible = false;
    bool diagnostic_hud = true;
    bool ocean_visible = false;
    float ocean_height = 0.0F;
    OceanSettings ocean{};
    std::span<const SceneWaterBody> inland_waters{};
    std::span<const SceneEffect> effects{};
    bool local_lights_overflow = false;
    bool vegetation_overflow = false;
    SceneNodeId ground_id{};
    SceneNodeId terrain_id{};
    std::span<const SceneNodeId> cube_ids{};
    std::shared_ptr<const OceanBathymetry> ocean_bathymetry{};
};

struct SceneCameraPose {
    glm::vec3 position{};
    float yaw_radians = 0;
    float pitch_radians = 0;
};

struct SublevelReference {
    std::string scene_path;
    glm::vec3 center{};
    float radius = 64.F;
    friend bool operator==(const SublevelReference&, const SublevelReference&) = default;
};
inline constexpr std::size_t max_sublevels = 64;
class SceneDocument final {
public:
    SceneDocument();

    // Explicit opt-in preserves legacy documents containing placeholder camera nodes.
    std::vector<SublevelReference> sublevels{};
    SceneNodeId startup_camera{};
    bool diagnostic_hud = true;
    std::optional<LightingSettings> lighting{};
    std::optional<BakedProbeVolume> baked_probe_volume{};
    std::optional<ToneMapper> tone_mapper{};
    std::optional<LodFadePattern> lod_fade{};
    std::optional<float> lod_error_pixels{}; // Serialized as cluster_error_pixels; applies only to CLOD.
    bool spherical_impostors = false;
    ImpostorType impostor_type = ImpostorType::off;
    ImpostorQuality impostor_quality = ImpostorQuality::automatic;
    std::vector<ModelImpostor> model_impostors{}; // Sorted by asset path for lookup during batching.
    void set_model_impostor(std::string_view path, std::optional<ImpostorType> choice);
    float impostor_diameter_pixels = default_impostor_diameter_pixels;
    FoliageAlphaSettings foliage_alpha{};
    bool vegetation_aa = false;
    std::optional<ExposureSettings> exposure{};
    std::optional<SubsurfaceMode> subsurface{};
    std::optional<FogSettings> fog{};
    WeatherSettings weather{};
    SnowCoverSettings snow_cover{};
    SnowSurfaceSettings snow_surface{};
    std::shared_ptr<const OceanBathymetry> ocean_bathymetry{};
    [[nodiscard]] std::optional<SceneCameraPose> startup_camera_pose() const noexcept;

    [[nodiscard]] SceneNodeId visible_ocean() const noexcept { return render_ocean_id_; }
    [[nodiscard]] SceneNodeId weather_ocean() const noexcept {
        return render_ocean_id_ ? render_ocean_id_ : first_ocean_id_;
    }

    [[nodiscard]] SceneNodeId create_node(
        std::string name,
        SceneNodeKind kind,
        SceneNodeId parent = {});
    [[nodiscard]] SceneNodeId create_node_with_uuid(
        std::string name,
        SceneNodeKind kind,
        SceneUuid uuid,
        SceneNodeId parent = {});
    [[nodiscard]] bool destroy_subtree(SceneNodeId id);
    [[nodiscard]] bool reparent(
        SceneNodeId id,
        SceneNodeId new_parent);
    [[nodiscard]] bool rename_node(
        SceneNodeId id,
        std::string name);

    [[nodiscard]] bool valid(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<SceneUuid> uuid(
        SceneNodeId id) const noexcept;
    [[nodiscard]] SceneNodeId find_by_uuid(
        SceneUuid uuid) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<SceneNode>>
        node(SceneNodeId id) noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const SceneNode>>
        node(SceneNodeId id) const noexcept;
    [[nodiscard]] SceneNodeId parent(SceneNodeId id) const noexcept;

    [[nodiscard]] bool set_collider(
        SceneNodeId id,
        const ColliderComponent& collider);
    [[nodiscard]] bool remove_collider(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_collider(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const ColliderComponent>>
        collider(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<ColliderComponent>>
        collider_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        ColliderComponent,
        max_scene_nodes>& colliders() const noexcept {
        return colliders_;
    }

    [[nodiscard]] bool set_rigid_body(
        SceneNodeId id,
        const RigidBodyComponent& rigid_body);
    [[nodiscard]] bool remove_rigid_body(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_rigid_body(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const RigidBodyComponent>>
        rigid_body(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<RigidBodyComponent>>
        rigid_body_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        RigidBodyComponent,
        max_scene_nodes>& rigid_bodies() const noexcept {
        return rigid_bodies_;
    }

    [[nodiscard]] bool set_prefab_instance(
        SceneNodeId id,
        const PrefabInstanceComponent& prefab_instance);
    [[nodiscard]] bool remove_prefab_instance(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_prefab_instance(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const PrefabInstanceComponent>>
        prefab_instance(SceneNodeId id) const noexcept;
    [[nodiscard]] SceneNodeId enclosing_prefab_root(
        SceneNodeId id) const noexcept;
    [[nodiscard]] std::uint32_t unpack_prefab_instance(SceneNodeId id);
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        PrefabInstanceComponent,
        max_scene_nodes>& prefab_instances() const noexcept {
        return prefab_instances_;
    }

    [[nodiscard]] bool set_audio_source(
        SceneNodeId id,
        const AudioSourceComponent& audio_source);
    [[nodiscard]] bool remove_audio_source(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_audio_source(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const AudioSourceComponent>>
        audio_source(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<AudioSourceComponent>>
        audio_source_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        AudioSourceComponent,
        max_scene_nodes>& audio_sources() const noexcept {
        return audio_sources_;
    }

    [[nodiscard]] bool set_audio_listener(
        SceneNodeId id,
        const AudioListenerComponent& audio_listener);
    [[nodiscard]] bool remove_audio_listener(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_audio_listener(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const AudioListenerComponent>>
        audio_listener(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<AudioListenerComponent>>
        audio_listener_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        AudioListenerComponent,
        max_scene_nodes>& audio_listeners() const noexcept {
        return audio_listeners_;
    }

    [[nodiscard]] bool set_reverb_zone(
        SceneNodeId id,
        const AudioReverbZoneComponent& reverb_zone);
    [[nodiscard]] bool remove_reverb_zone(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_reverb_zone(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const AudioReverbZoneComponent>>
        reverb_zone(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<AudioReverbZoneComponent>>
        reverb_zone_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        AudioReverbZoneComponent,
        max_scene_nodes>& reverb_zones() const noexcept {
        return reverb_zones_;
    }

    [[nodiscard]] bool set_animator(
        SceneNodeId id,
        const AnimatorComponent& animator);
    [[nodiscard]] bool remove_animator(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_animator(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const AnimatorComponent>>
        animator(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<AnimatorComponent>>
        animator_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        AnimatorComponent,
        max_scene_nodes>& animators() const noexcept {
        return animators_;
    }

    [[nodiscard]] bool set_gameplay(
        SceneNodeId id,
        const GameplayComponent& gameplay);
    [[nodiscard]] bool remove_gameplay(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_gameplay(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const GameplayComponent>>
        gameplay(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<GameplayComponent>>
        gameplay_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        GameplayComponent,
        max_scene_nodes>& gameplays() const noexcept {
        return gameplays_;
    }

    [[nodiscard]] bool set_ui_marker(
        SceneNodeId id,
        const UiMarkerComponent& ui_marker);
    [[nodiscard]] bool remove_ui_marker(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_ui_marker(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<const UiMarkerComponent>>
        ui_marker(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<
        std::reference_wrapper<UiMarkerComponent>>
        ui_marker_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        UiMarkerComponent,
        max_scene_nodes>& ui_markers() const noexcept {
        return ui_markers_;
    }

    bool set_spline(SceneNodeId id, const SplineComponent& spline_value);
    bool remove_spline(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_spline(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<const SplineComponent>>
    spline(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<SplineComponent>>
    spline_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        SplineComponent,
        max_scene_nodes>& splines() const noexcept {
        return splines_;
    }

    bool set_nav_obstacle(SceneNodeId id, const NavObstacleComponent& obstacle);
    bool remove_nav_obstacle(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_nav_obstacle(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<const NavObstacleComponent>>
    nav_obstacle(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<NavObstacleComponent>>
    nav_obstacle_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        NavObstacleComponent,
        max_scene_nodes>& nav_obstacles() const noexcept {
        return nav_obstacles_;
    }

    bool set_off_mesh_link(SceneNodeId id, const OffMeshLinkComponent& link);
    bool remove_off_mesh_link(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_off_mesh_link(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<const OffMeshLinkComponent>>
    off_mesh_link(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<OffMeshLinkComponent>>
    off_mesh_link_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        OffMeshLinkComponent,
        max_scene_nodes>& off_mesh_links() const noexcept {
        return off_mesh_links_;
    }

    bool set_npc_ai(SceneNodeId id, const NpcAiComponent& npc_ai);
    bool remove_npc_ai(SceneNodeId id) noexcept;
    [[nodiscard]] bool has_npc_ai(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<const NpcAiComponent>>
    npc_ai(SceneNodeId id) const noexcept;
    [[nodiscard]] std::optional<std::reference_wrapper<NpcAiComponent>>
    npc_ai_mut(SceneNodeId id) noexcept;
    [[nodiscard]] const SparseComponentPool<
        SceneNodeId,
        NpcAiComponent,
        max_scene_nodes>& npc_ais() const noexcept {
        return npc_ais_;
    }

    void mark_content_changed() noexcept;
    [[nodiscard]] std::uint32_t last_transform_updates() const noexcept {
        return last_transform_updates_;
    }
    void set_expanded(SceneNodeId id, bool expanded) noexcept;

    void build_hierarchy_rows(
        std::vector<SceneHierarchyRow>& output,
        std::string_view filter = {},
        SceneHierarchyScope scope = SceneHierarchyScope::expanded) const;
    void build_node_records(
        std::vector<SceneNodeRecord>& output) const;
    // Returns false when the claim is larger than the caller's bounded working set.
    [[nodiscard]] bool build_node_records(std::vector<SceneNodeRecord>& output,
        SceneNodeId root, bool descendants, std::size_t limit) const;
    void build_world_nodes(
        std::vector<SceneWorldNode>& output,
        std::vector<std::uint32_t>& ancestor_scratch) const;
    [[nodiscard]] SceneRenderView build_render_view(
        std::vector<SceneGpuInstance>& cube_output,
        std::vector<SceneModelInstance>& model_output,
        std::vector<ScenePunctualLight>& light_output, NaneServices services = {});

    [[nodiscard]] std::uint32_t size() const noexcept {
        return live_count_;
    }
    [[nodiscard]] std::uint32_t local_light_count() const noexcept;
    [[nodiscard]] std::uint64_t structure_revision() const noexcept {
        return structure_revision_;
    }
    [[nodiscard]] std::uint64_t content_revision() const noexcept {
        return content_revision_;
    }
    [[nodiscard]] std::uint64_t instance_id() const noexcept {
        return instance_stamp_.value();
    }

    [[nodiscard]] static SceneDocument make_default();

private:
    friend class SceneHistoryDelta;
    class DocumentStamp final {
    public:
        DocumentStamp() noexcept;
        DocumentStamp(const DocumentStamp&) noexcept;
        DocumentStamp(DocumentStamp&&) noexcept;
        DocumentStamp& operator=(const DocumentStamp&) noexcept;
        DocumentStamp& operator=(DocumentStamp&&) noexcept;
        ~DocumentStamp() = default;

        [[nodiscard]] std::uint64_t value() const noexcept {
            return value_;
        }

    private:
        std::uint64_t value_ = 0U;
    };

    struct Slot {
        SceneUuid uuid{};
        SceneNode value{};
        glm::mat4 world_matrix{1.0F};
        SceneTransform cached_transform{};
        ObjectLod resolved_lod{};
        SceneNodeId cached_parent{};
        std::uint64_t world_revision = 0, cached_parent_revision = 0;
        bool cached_visible = false;
        std::uint32_t generation = 1U;
        std::uint32_t parent = invalid_scene_node_index;
        std::uint32_t first_child = invalid_scene_node_index;
        std::uint32_t last_child = invalid_scene_node_index;
        std::uint32_t previous_sibling = invalid_scene_node_index;
        std::uint32_t next_sibling = invalid_scene_node_index;
        bool alive = false;
        bool world_visible = true;
    };

    static constexpr std::uint32_t uuid_bucket_empty =
        invalid_scene_node_index;
    static constexpr std::uint32_t uuid_bucket_tombstone =
        invalid_scene_node_index - 1U;

    void ensure_uuid_table_capacity();
    void rehash_uuid_table(std::size_t new_capacity);
    void insert_uuid_bucket(SceneUuid uuid, std::uint32_t index) noexcept;
    void erase_uuid_bucket(SceneUuid uuid, std::uint32_t index) noexcept;

    [[nodiscard]] SceneNodeId id_for_index(
        std::uint32_t index) const noexcept;
    [[nodiscard]] bool would_create_cycle(
        std::uint32_t child,
        std::uint32_t new_parent) const noexcept;
    void unlink(std::uint32_t index) noexcept;
    void link_last(
        std::uint32_t index,
        std::uint32_t parent) noexcept;
    [[nodiscard]] std::uint32_t traversal_next(
        std::uint32_t index,
        std::uint32_t& depth,
        bool descend) const noexcept;
    [[nodiscard]] bool name_matches(
        std::string_view name,
        std::string_view filter) const noexcept;

    std::vector<Slot> slots_{};
    std::vector<std::uint32_t> free_indices_{};
    std::vector<std::uint32_t> traversal_scratch_{};
    std::vector<SceneEffect> render_effects_{};
    std::vector<SceneWaterBody> render_water_{};
    SceneNodeId render_ocean_id_{}, first_ocean_id_{};
    std::vector<SceneNodeId> render_cube_ids_{};
    std::vector<std::uint32_t> uuid_buckets_{};
    std::size_t uuid_tombstones_ = 0U;
    SparseComponentPool<
        SceneNodeId,
        ColliderComponent,
        max_scene_nodes> colliders_{};
    SparseComponentPool<
        SceneNodeId,
        RigidBodyComponent,
        max_scene_nodes> rigid_bodies_{};
    SparseComponentPool<
        SceneNodeId,
        PrefabInstanceComponent,
        max_scene_nodes> prefab_instances_{};
    SparseComponentPool<
        SceneNodeId,
        AudioSourceComponent,
        max_scene_nodes> audio_sources_{};
    SparseComponentPool<
        SceneNodeId,
        AudioListenerComponent,
        max_scene_nodes> audio_listeners_{};
    SparseComponentPool<
        SceneNodeId,
        AudioReverbZoneComponent,
        max_scene_nodes> reverb_zones_{};
    SparseComponentPool<
        SceneNodeId,
        AnimatorComponent,
        max_scene_nodes> animators_{};
    SparseComponentPool<
        SceneNodeId,
        GameplayComponent,
        max_scene_nodes> gameplays_{};
    SparseComponentPool<
        SceneNodeId,
        UiMarkerComponent,
        max_scene_nodes> ui_markers_{};
    SparseComponentPool<
        SceneNodeId,
        SplineComponent,
        max_scene_nodes> splines_{};
    SparseComponentPool<
        SceneNodeId,
        NavObstacleComponent,
        max_scene_nodes> nav_obstacles_{};
    SparseComponentPool<
        SceneNodeId,
        OffMeshLinkComponent,
        max_scene_nodes> off_mesh_links_{};
    SparseComponentPool<
        SceneNodeId,
        NpcAiComponent,
        max_scene_nodes> npc_ais_{};
    std::uint32_t first_root_ = invalid_scene_node_index;
    std::uint32_t last_root_ = invalid_scene_node_index;
    std::uint32_t live_count_ = 0U;
    std::uint32_t last_transform_updates_ = 0;
    std::uint64_t structure_revision_ = 1U;
    std::uint64_t content_revision_ = 1U;
    DocumentStamp instance_stamp_{};
};

static_assert(
    std::is_nothrow_move_constructible_v<SceneDocument> &&
    std::is_nothrow_move_assignable_v<SceneDocument>);

[[nodiscard]] std::string_view to_string(
    SceneNodeKind kind) noexcept;

[[nodiscard]] bool valid_scene_asset_path(
    std::string_view path) noexcept;

} // namespace nane
