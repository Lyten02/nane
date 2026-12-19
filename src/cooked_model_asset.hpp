#pragma once
#include "model_lod_limits.hpp"
#include "grass_wind.hpp"

#include "pbr_material.hpp"
#include "skeletal_animation.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace nane {

inline constexpr std::uint32_t cooked_model_schema_version = 1U;
inline constexpr std::uint32_t cooked_mesh_binary_version = 1U;
inline constexpr std::uint32_t cooked_mesh_prebaked_binary_version = 2U;
inline constexpr std::uint32_t cooked_mesh_vertex_stride = 48U;
inline constexpr std::uint32_t cooked_mesh_extended_lod_version = 3U;

inline constexpr std::uint32_t material_coverage_alpha_mask_bit = 1U;
inline constexpr std::uint32_t material_coverage_two_sided_bit = 2U;
inline constexpr std::uint32_t material_coverage_packed_ao_bit = 4U;
inline constexpr std::uint32_t material_coverage_alpha_blend_bit = 8U;
inline constexpr std::uint32_t material_coverage_glass_bit = 16U;
inline constexpr std::uint32_t material_coverage_detail_aa_bit = 32U;
inline constexpr std::uint32_t material_coverage_local_resolve_bit = 64U;
inline constexpr std::uint32_t material_landscape_detail_bit = 128U;
inline constexpr std::uint32_t material_tidal_sand_bit = 256U;
inline constexpr std::uint32_t material_tidal_swash_bit = 512U;
inline constexpr std::uint32_t material_stream_water_bit = 1024U;
inline constexpr std::uint32_t material_stream_bank_probes_bit = 2048U;
inline constexpr std::uint32_t material_grass_wind_bit = 4096U;
inline constexpr std::uint32_t material_skin_specular_bit = 8192U;
inline constexpr std::uint32_t material_impostor_lighting_bit = 16384U;
inline constexpr std::uint32_t material_coverage_transparent_mask =
    material_coverage_alpha_blend_bit | material_coverage_glass_bit;

struct CookedModelVertex {
    std::array<float, 3U> position{};
    std::array<float, 3U> normal{};
    std::array<float, 2U> texcoord{};
    std::array<float, 4U> tangent{};
};

static_assert(sizeof(CookedModelVertex) == cooked_mesh_vertex_stride);

struct CookedModelSubmesh {
    std::uint64_t first_index = 0U;
    std::uint64_t index_count = 0U;
    std::uint32_t material_index = 0U;
    std::string name{};
    std::optional<float> authored_geometric_error{};
    std::optional<float> lod_cull_error{}; // Model-space error when this detail is omitted.
    // Runtime-prepared or prebaked (v2/v3) index ranges.
    std::array<std::uint32_t, model_lod_count> lod_first{};
    std::array<std::uint32_t, model_lod_count> lod_count{};
    std::array<float, model_lod_count> lod_error{};
};

struct MaterialTessellation {
    // Model-local displacement = scale * (height - center).
    float displacement_scale = 0.05F;
    float displacement_center = 0.5F;
    // Compatibility fields for materials and editor clients authored with hardware tessellation.
    float target_edge_pixels = 24.0F;
    float maximum_factor = 8.0F;
    // World-space Y threshold used to keep displacement off vertical faces.
    float normal_threshold = 0.55F;
    // Normalized UV distance over which displacement fades to zero at a mesh edge.
    float uv_edge_fade = 0.0F;
    std::uint32_t enabled_flag = 0U;
    std::uint32_t up_facing_only = 0U;
    std::uint32_t max_steps = 32U;

    [[nodiscard]] bool enabled() const noexcept {
        return enabled_flag != 0U &&
            displacement_scale > 0.0F && maximum_factor > 1.0F;
    }
};

static_assert(sizeof(MaterialTessellation) == 36U);

struct CookedModelMaterial {
    std::filesystem::path relative_path{};
    std::string name{};
    PbrMaterial factors{};
    std::string shoe_contact_sound{}; // Audio path relative to the project asset root.
    std::optional<std::filesystem::path> base_color_texture{};
    std::optional<std::filesystem::path> normal_texture{};
    // Linear glTF packing: G roughness, B metallic; optional R occlusion.
    std::optional<std::filesystem::path> metallic_roughness_texture{};
    std::optional<std::filesystem::path> displacement_texture{};
    // Linear emitted radiance, independent of the surface's reflected color.
    // RGB is linear radiance. A negative W opts into runtime emission control.
    glm::vec4 emissive_factor{0.0F};
    std::optional<std::filesystem::path> emissive_texture{};
    // Opaque landscapes reuse the emission descriptor for a tiled sRGB detail map.
    std::optional<std::filesystem::path> landscape_detail_texture{};
    glm::vec4 landscape_parameters{}; // U repeats, fade start/end in metres, V repeats
    GrassWindSettings grass_wind{};
    MaterialTessellation tessellation{};
    // Bits 0/1 select alpha masking/two-sided shading, bit 2 packed occlusion;
    // high 16 bits hold cutoff.
    // Matches the per-draw fragment push constant without changing instance ABI.
    std::uint32_t coverage = 0U;
    std::uint8_t surface_layer{}; // Opaque project material tag. Zero bypasses the extension.
};

struct CookedModelLodReference {
    // Relative to asset_root, unlike mesh/material references within a model.
    std::filesystem::path model{};
    // Conservative deviation from LOD0 in model-local units, including removals.
    float geometric_error = 0;
};

inline constexpr std::size_t maximum_cooked_collision_boxes = 64U;
inline constexpr std::size_t maximum_cooked_convex_hull_vertices = 64U;
inline constexpr std::size_t maximum_cooked_collision_triangles = 16'384U;

struct CookedCollisionBox {
    std::array<float, 3U> center{};
    std::array<float, 3U> half_extents{0.5F, 0.5F, 0.5F};
};

struct CookedModelCollision {
    CookedCollisionBox local_bounds{};
    std::vector<CookedCollisionBox> submesh_boxes{};
    std::vector<std::array<float, 3U>> convex_hull_vertices{};
    std::vector<std::array<float, 3U>> triangle_positions{};
    std::vector<std::uint32_t> triangle_indices{};
    bool authored_in_metadata = false;
    std::vector<std::string> material_shoe_sounds{};
    std::vector<std::uint32_t> triangle_materials{};
};

struct CookedAnimationReference {
    std::string name{};
    std::filesystem::path relative_path{};
    float duration_seconds = 0.0F;
};

// A 32-view albedo/coverage atlas baked from this model in normalized local space.
inline constexpr unsigned spherical_impostor_vertex_count = 12;
struct SphericalImpostor {
    std::filesystem::path atlas;
    glm::vec3 center{}, radii{};
    std::optional<std::filesystem::path> normal_depth, surface;
};

struct ImpostorCard {
    ImpostorType type = ImpostorType::hemi_octahedral;
    ImpostorGeometry geometry = ImpostorGeometry::horizontal_strips;
    unsigned grid = 8;
    float diameter_scale = 1.F;
    std::filesystem::path atlas, normal_depth, surface;
    glm::vec3 center{}, radii{};
    // UV coordinates from the upper left, clockwise in image space.
    std::vector<glm::vec2> points;
};

struct CookedModelAsset {
    std::optional<SphericalImpostor> spherical_impostor{};
    std::vector<ImpostorCard> impostors{};
    std::optional<ImpostorType> preferred_impostor{};
    std::filesystem::path metadata_relative_path{};
    std::filesystem::path mesh_relative_path{};
    std::filesystem::path skeleton_relative_path{};
    std::vector<CookedModelVertex> vertices{};
    std::vector<std::uint32_t> indices{};
    std::vector<CookedModelSubmesh> submeshes{};
    std::vector<CookedModelMaterial> materials{};
    std::vector<CookedModelLodReference> lods{};
    CookedModelCollision collision{};
    // Imported source-quality assets may opt out of runtime simplification.
    CookedSkeletonAsset skeleton{};
    std::vector<CookedSkinVertex> skin_vertices{};
    std::vector<CookedAnimationReference> animation_refs{};
    std::vector<AnimationClip> animations{};
    bool vegetation = false;
    bool detail_aa = false;
    bool skinned_lods = false;
    bool generate_lods = true;
    bool prebaked_lods = false;
    // Authored volumes enclosed by opaque render geometry at every LOD.
    std::vector<CookedCollisionBox> occlusion_boxes{};

    [[nodiscard]] bool is_skinned() const noexcept {
        return !skeleton.empty() &&
               !skin_vertices.empty() &&
               skin_vertices.size() == vertices.size();
    }
};

enum class CookedModelLoadErrorCode : std::uint8_t {
    invalid_asset_root,
    invalid_path,
    symbolic_link,
    file_not_found,
    file_too_large,
    io_error,
    invalid_json,
    unsupported_schema,
    limit_exceeded,
    invalid_mesh,
    invalid_material,
};

struct CookedModelLoadError {
    CookedModelLoadErrorCode code =
        CookedModelLoadErrorCode::io_error;
    std::string message{};
    std::filesystem::path path{};
};

class CookedModelLoadResult final {
public:
    explicit CookedModelLoadResult(CookedModelAsset asset)
        : asset_(std::move(asset)) {}
    explicit CookedModelLoadResult(CookedModelLoadError error)
        : error_(std::move(error)) {}

    [[nodiscard]] explicit operator bool() const noexcept {
        return asset_.has_value();
    }
    [[nodiscard]] CookedModelAsset& value() & {
        return *asset_;
    }
    [[nodiscard]] const CookedModelAsset& value() const& {
        return *asset_;
    }
    [[nodiscard]] CookedModelAsset&& value() && {
        return std::move(*asset_);
    }
    [[nodiscard]] CookedModelAsset* operator->() noexcept {
        return &value();
    }
    [[nodiscard]] const CookedModelAsset* operator->() const noexcept {
        return &value();
    }
    [[nodiscard]] CookedModelAsset& operator*() & {
        return value();
    }
    [[nodiscard]] const CookedModelAsset& operator*() const& {
        return value();
    }
    [[nodiscard]] const CookedModelLoadError& error() const& {
        return error_;
    }

private:
    std::optional<CookedModelAsset> asset_{};
    CookedModelLoadError error_{};
};

struct CookedModelLoadOptions {
    std::uintmax_t maximum_model_metadata_bytes =
        8ULL * 1024ULL * 1024ULL;
    std::uintmax_t maximum_material_metadata_bytes =
        1ULL * 1024ULL * 1024ULL;
    std::uintmax_t maximum_total_material_metadata_bytes =
        64ULL * 1024ULL * 1024ULL;
    std::uintmax_t maximum_mesh_file_bytes =
        2ULL * 1024ULL * 1024ULL * 1024ULL;
    std::uint64_t maximum_vertices = 10'000'000ULL;
    std::uint64_t maximum_indices = 30'000'000ULL;
    std::uint32_t maximum_submeshes = 100'000U;
    std::uint32_t maximum_materials = 100'000U;
    std::size_t maximum_name_bytes = 255U;
    std::size_t maximum_reference_bytes = 4096U;
};

// Loads editor-cooked data into owned, contiguous CPU arrays. Every path in
// the model and material metadata is resolved beneath asset_root without
// following symbolic links.
[[nodiscard]] CookedModelLoadResult load_cooked_model_asset(
    const std::filesystem::path& asset_root,
    const std::filesystem::path& model_metadata_relative_path,
    const CookedModelLoadOptions& options = {});

[[nodiscard]] CookedModelLoadResult load_model_with_morphs(
    const std::filesystem::path& asset_root,
    const std::filesystem::path& model_metadata_relative_path,
    const CookedModelLoadOptions& options,
    std::vector<std::uint8_t>& morphs);

// Emit the compact v2 record for up to four levels, or v3 for an extended chain.
[[nodiscard]] bool serialize_prebaked_nanemesh(
    const CookedModelAsset& model,
    std::vector<std::uint8_t>& out_bytes,
    std::string& out_error);

} // namespace nane
