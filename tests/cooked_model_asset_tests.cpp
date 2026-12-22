#include "cooked_model_asset.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using Json = nlohmann::json;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        std::error_code error;
        const std::filesystem::path base =
            std::filesystem::temp_directory_path(error);
        if (error) {
            return;
        }
        const auto token =
            std::chrono::steady_clock::now()
                .time_since_epoch()
                .count();
        for (std::size_t attempt = 0U; attempt < 128U; ++attempt) {
            const std::filesystem::path candidate =
                base /
                ("nane_cooked_model_tests_" +
                 std::to_string(token) + "_" +
                 std::to_string(attempt));
            if (std::filesystem::create_directory(candidate, error)) {
                path_ = candidate;
                return;
            }
            if (error) {
                return;
            }
        }
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    ~TemporaryDirectory() noexcept {
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_{};
};

int failures = 0;

void expect(const bool condition, const std::string_view message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        ++failures;
    }
}

void append_u32(
    std::vector<std::byte>& output,
    const std::uint32_t value) {
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        output.push_back(static_cast<std::byte>(
            (value >> shift) & 0xFFU));
    }
}

void append_u64(
    std::vector<std::byte>& output,
    const std::uint64_t value) {
    append_u32(output, static_cast<std::uint32_t>(value));
    append_u32(
        output, static_cast<std::uint32_t>(value >> 32U));
}

void append_f32(std::vector<std::byte>& output, const float value) {
    append_u32(output, std::bit_cast<std::uint32_t>(value));
}

[[nodiscard]] bool write_bytes(
    const std::filesystem::path& path,
    const std::span<const std::byte> bytes) {
    std::ofstream output(
        path, std::ios::binary | std::ios::trunc);
    output.write(
        reinterpret_cast<const char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

[[nodiscard]] bool write_json(
    const std::filesystem::path& path,
    const Json& json) {
    const std::string text = json.dump(2);
    std::ofstream output(
        path, std::ios::binary | std::ios::trunc);
    output.write(
        text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(output);
}

struct TestVertex {
    std::array<float, 3U> position{};
    std::array<float, 3U> normal{};
    std::array<float, 2U> texcoord{};
    std::array<float, 4U> tangent{};
};

struct TestSubmesh {
    std::uint64_t first_index = 0U;
    std::uint64_t index_count = 0U;
    std::uint32_t material_index = 0U;
};

[[nodiscard]] std::vector<std::byte> make_mesh(
    const std::span<const TestVertex> vertices,
    const std::span<const std::uint32_t> indices,
    const std::span<const TestSubmesh> submeshes) {
    std::vector<std::byte> output;
    constexpr std::array<char, 8U> magic{
        'V', 'C', 'R', 'M', 'E', 'S', 'H', '\0'};
    for (const char value : magic) {
        output.push_back(static_cast<std::byte>(value));
    }
    append_u32(output, nane::cooked_mesh_binary_version);
    append_u32(output, nane::cooked_mesh_vertex_stride);
    append_u64(output, vertices.size());
    append_u64(output, indices.size());
    append_u32(
        output, static_cast<std::uint32_t>(submeshes.size()));
    append_u32(output, 0U);
    for (const TestSubmesh& submesh : submeshes) {
        append_u64(output, submesh.first_index);
        append_u64(output, submesh.index_count);
        append_u32(output, submesh.material_index);
        append_u32(output, 0U);
    }
    for (const TestVertex& vertex : vertices) {
        for (const float value : vertex.position) {
            append_f32(output, value);
        }
        for (const float value : vertex.normal) {
            append_f32(output, value);
        }
        for (const float value : vertex.texcoord) {
            append_f32(output, value);
        }
        for (const float value : vertex.tangent) {
            append_f32(output, value);
        }
    }
    for (const std::uint32_t index : indices) {
        append_u32(output, index);
    }
    return output;
}

struct Fixture {
    std::filesystem::path metadata_relative{};
    std::filesystem::path metadata_absolute{};
    std::filesystem::path mesh_absolute{};
    std::filesystem::path material_absolute{};
    Json metadata{};
    Json material{};
};

[[nodiscard]] Fixture create_fixture(
    const std::filesystem::path& asset_root,
    const std::string_view name) {
    const std::filesystem::path directory =
        asset_root / std::string(name);
    std::error_code error;
    std::filesystem::create_directories(
        directory / "mesh", error);
    std::filesystem::create_directories(
        directory / "materials", error);

    constexpr std::array<TestVertex, 3U> vertices{{
        TestVertex{
            .position = {0.0F, 0.0F, 0.0F},
            .normal = {0.0F, 0.0F, 1.0F},
            .texcoord = {0.0F, 0.0F},
            .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
        },
        TestVertex{
            .position = {1.0F, 0.0F, 0.0F},
            .normal = {0.0F, 0.0F, 1.0F},
            .texcoord = {1.0F, 0.0F},
            .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
        },
        TestVertex{
            .position = {0.0F, 1.0F, 0.0F},
            .normal = {0.0F, 0.0F, 1.0F},
            .texcoord = {0.0F, 1.0F},
            .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
        },
    }};
    constexpr std::array<std::uint32_t, 3U> indices{
        0U, 1U, 2U};
    constexpr std::array<TestSubmesh, 1U> submeshes{{
        TestSubmesh{
            .first_index = 0U,
            .index_count = 3U,
            .material_index = 0U,
        },
    }};

    Fixture fixture{
        .metadata_relative =
            std::filesystem::path(name) / "triangle.naneasset.json",
        .metadata_absolute = directory / "triangle.naneasset.json",
        .mesh_absolute = directory / "mesh" / "triangle.nanemesh",
        .material_absolute =
            directory / "materials" / "0_painted.nanematerial.json",
        .metadata =
            Json{
                {"schema", "nane.asset"},
                {"version", 1U},
                {"kind", "model"},
                {"name", "triangle"},
                {"mesh", "mesh/triangle.nanemesh"},
                {"geometry",
                 {
                     {"vertex_count", 3U},
                     {"index_count", 3U},
                     {"index_type", "uint32"},
                     {"primitive", "triangles"},
                     {"vertex_stride", 48U},
                 }},
                {"materials",
                 {"materials/0_painted.nanematerial.json"}},
                {"submeshes",
                 {
                     {
                         {"name", "triangle_mesh"},
                         {"first_index", 0U},
                         {"index_count", 3U},
                         {"material_index", 0U},
                         {"material",
                          "materials/0_painted.nanematerial.json"},
                     },
                 }},
            },
        .material =
            Json{
                {"schema", "nane.asset"},
                {"version", 1U},
                {"kind", "material"},
                {"name", "Painted"},
                {"shoe_contact_sound", "audio/wood.wav"},
                {"pbr",
                 {
                     {"base_color", {0.2F, 0.4F, 0.8F, 0.75F}},
                     {"metallic", 0.6F},
                     {"roughness", 0.25F},
                     {"ambient_occlusion", 0.9F},
                 }},
                {"textures", Json::object()},
            },
    };
    expect(
        !error &&
            write_bytes(
                fixture.mesh_absolute,
                make_mesh(vertices, indices, submeshes)) &&
            write_json(
                fixture.material_absolute, fixture.material) &&
            write_json(
                fixture.metadata_absolute, fixture.metadata),
        "fixture is written");
    return fixture;
}

[[nodiscard]] bool has_error(
    const nane::CookedModelLoadResult& result,
    const nane::CookedModelLoadErrorCode code) {
    return !result && result.error().code == code;
}

} // namespace

int main() {
    using nane::CookedModelLoadErrorCode;

    TemporaryDirectory temporary;
    expect(
        !temporary.path().empty(),
        "temporary test directory is created");
    if (temporary.path().empty()) {
        return 1;
    }
    const std::filesystem::path asset_root =
        temporary.path() / "assets";
    std::error_code error;
    std::filesystem::create_directory(asset_root, error);
    expect(!error, "asset root is created");

    const Fixture valid = create_fixture(asset_root, "valid");
    const nane::CookedModelLoadResult loaded =
        nane::load_cooked_model_asset(
            asset_root, valid.metadata_relative);
    expect(static_cast<bool>(loaded), "valid cooked model loads");
    expect(loaded && !loaded->materials[0].metallic_roughness_texture,
           "legacy material without packed texture preserves scalar factors");
    expect(loaded && loaded->materials[0].factors.ior == 1.5F &&
               loaded->materials[0].factors.model == nane::MaterialModel::standard &&
               loaded->materials[0].factors.subsurface_profile ==
                   nane::SubsurfaceProfile::none &&
               loaded->materials[0].factors.subsurface_strength == 0.0F,
           "legacy cooked materials preserve default optical and subsurface values");
    Fixture impostor = create_fixture(asset_root, "impostor");
    auto& proxy = impostor.metadata["spherical_impostor"];
    proxy = {{"atlas","textures/color.json"},{"center",{0,1,0}},{"half_extents",{1,1,1}}};
    const auto load_proxy = [&] {
        expect(write_json(impostor.metadata_absolute, impostor.metadata), "impostor metadata written");
        return nane::load_cooked_model_asset(asset_root, impostor.metadata_relative);
    };
    const auto legacy_proxy = load_proxy();
    expect(legacy_proxy && legacy_proxy->spherical_impostor && !legacy_proxy->spherical_impostor->normal_depth,
           "color-only impostor remains valid");
    proxy["normal_depth"] = "textures/normal_depth.json";
    expect(has_error(load_proxy(), CookedModelLoadErrorCode::invalid_json), "lighting maps must be paired");
    proxy["surface"] = "../escape.json";
    expect(has_error(load_proxy(), CookedModelLoadErrorCode::invalid_json), "impostor surface stays in the package");
    proxy["surface"] = "textures/surface.json";
    const auto lit_proxy = load_proxy();
    const auto package = impostor.metadata_relative.parent_path();
    expect(lit_proxy && lit_proxy->spherical_impostor &&
           lit_proxy->spherical_impostor->normal_depth == package / "textures/normal_depth.json" &&
           lit_proxy->spherical_impostor->surface == package / "textures/surface.json",
           "relightable impostor resolves both linear maps in the model package");

    auto& variants = impostor.metadata["impostors"];
    variants["version"] = 1;
    auto& card = variants["hemi_octahedral"];
    card = proxy;
    card["grid"] = 12;
    card["tile_size"] = 64;
    card["geometry"] = {{"type","horizontal_strips"},{"strip_count",2},
        {"points", {{0,0},{1,0},{1,.5},{0,.5},{.25,.5},{.75,.5},{.75,1},{.25,1}}}};
    variants["octahedral"] = card;
    impostor.metadata["impostor_type"] = "per_model";
    expect(has_error(load_proxy(),CookedModelLoadErrorCode::invalid_json), "model cannot select per_model");
    impostor.metadata["impostor_type"] = "spherical";
    const auto all = load_proxy();
    expect(all && all->preferred_impostor==nane::ImpostorType::spherical && all->spherical_impostor && all->impostors.size()==2 &&
        all->impostors[1].grid==12 && all->impostors[1].points.size()==8 &&
        all->impostors[0].surface==package/"textures/surface.json","all baked variants coexist");
    card["grid"] = 1;
    expect(has_error(load_proxy(),CookedModelLoadErrorCode::invalid_json),"degenerate grid rejected");
    card["grid"] = 8;
    card["surface"] = "../escape.json";
    expect(has_error(load_proxy(),CookedModelLoadErrorCode::invalid_json),"invalid card texture rejected");
    card["surface"] = "textures/surface.json";
    card["geometry"]["points"][4][1] = .25;
    expect(has_error(load_proxy(),CookedModelLoadErrorCode::invalid_json),"overlapping strips rejected");

    Fixture optical = create_fixture(asset_root, "optical");
    for (const float ior : {1.0F, 1.0001234F, 2.417123F, std::numeric_limits<float>::max()}) {
        for (const char* model : {"standard", "unlit"}) {
            optical.material["pbr"]["ior"] = ior;
            optical.material["pbr"]["model"] = model;
            expect(write_json(optical.material_absolute, optical.material),
                   "full-precision optical material fixture written");
            const auto first = nane::load_cooked_model_asset(asset_root, optical.metadata_relative);
            expect(first && first->materials[0].factors.ior == ior &&
                       nane::to_token(first->materials[0].factors.model) == model,
                   "cooked material preserves full float IOR and exact model identity");
            if (first) {
                optical.material["pbr"]["ior"] = first->materials[0].factors.ior;
                optical.material["pbr"]["model"] = nane::to_token(first->materials[0].factors.model);
                expect(write_json(optical.material_absolute, optical.material), "optical factors reserialized");
                const auto second = nane::load_cooked_model_asset(asset_root, optical.metadata_relative);
                expect(second && second->materials[0].factors.ior == ior &&
                           second->materials[0].factors.model == first->materials[0].factors.model,
                       "cooked optical factors round-trip without quantization");
            }
        }
    }
    optical.material["pbr"].erase("ior");
    expect(write_json(optical.material_absolute, optical.material), "model-only optical fixture written");
    const auto model_only = nane::load_cooked_model_asset(asset_root, optical.metadata_relative);
    expect(model_only && model_only->materials[0].factors.ior == 1.5F &&
               model_only->materials[0].factors.model == nane::MaterialModel::unlit,
           "optional IOR defaults independently of an explicit model");
    optical.material["pbr"].erase("model");
    optical.material["pbr"]["ior"] = 1.7F;
    expect(write_json(optical.material_absolute, optical.material), "IOR-only optical fixture written");
    const auto ior_only = nane::load_cooked_model_asset(asset_root, optical.metadata_relative);
    expect(ior_only && ior_only->materials[0].factors.ior == 1.7F &&
               ior_only->materials[0].factors.model == nane::MaterialModel::standard,
           "optional model defaults independently of explicit IOR");

    Fixture subsurface = create_fixture(asset_root, "subsurface");
    subsurface.material["surface_layer"] = 12;
    subsurface.material["pbr"]["model"] = "subsurface";
    subsurface.material["pbr"]["subsurface_profile"] = "medium";
    subsurface.material["pbr"]["subsurface_strength"] = 0.37123457F;
    expect(write_json(subsurface.material_absolute, subsurface.material),
           "subsurface material fixture written");
    const auto first_subsurface = nane::load_cooked_model_asset(
        asset_root, subsurface.metadata_relative);
    expect(first_subsurface && first_subsurface->materials[0].surface_layer == 12 &&
               first_subsurface->materials[0].factors.model ==
                   nane::MaterialModel::subsurface &&
               first_subsurface->materials[0].factors.subsurface_profile ==
                   nane::SubsurfaceProfile::medium &&
               first_subsurface->materials[0].factors.subsurface_strength ==
                   0.37123457F,
           "cooked material preserves exact subsurface schema values");
    if (first_subsurface) {
        const auto& factors = first_subsurface->materials[0].factors;
        subsurface.material["pbr"]["model"] = nane::to_token(factors.model);
        subsurface.material["pbr"]["subsurface_profile"] =
            nane::to_token(factors.subsurface_profile);
        subsurface.material["pbr"]["subsurface_strength"] =
            factors.subsurface_strength;
        expect(write_json(subsurface.material_absolute, subsurface.material),
               "subsurface factors reserialized");
        const auto second_subsurface = nane::load_cooked_model_asset(
            asset_root, subsurface.metadata_relative);
        expect(second_subsurface &&
                   second_subsurface->materials[0].factors.model == factors.model &&
                   second_subsurface->materials[0].factors.subsurface_profile ==
                       factors.subsurface_profile &&
                   second_subsurface->materials[0].factors.subsurface_strength ==
                       factors.subsurface_strength,
               "cooked subsurface factors round-trip without quantization");
        subsurface.material["pbr"]["subsurface_profile"] = "foliage";
        subsurface.material["pbr"]["subsurface_strength"] = 0.78F;
        expect(write_json(subsurface.material_absolute, subsurface.material),
               "foliage subsurface material written");
        const auto foliage_subsurface = nane::load_cooked_model_asset(
            asset_root, subsurface.metadata_relative);
        expect(foliage_subsurface &&
                   foliage_subsurface->materials[0].factors.subsurface_profile ==
                       nane::SubsurfaceProfile::foliage &&
                   foliage_subsurface->materials[0].factors.subsurface_strength == 0.78F,
               "cooked foliage subsurface profile loads cleanly");

        subsurface.material["pbr"]["subsurface_profile"] = "skin";
        subsurface.material["pbr"]["subsurface_strength"] = 0.62F;
        expect(write_json(subsurface.material_absolute, subsurface.material),
               "skin subsurface material written");
        const auto skin_subsurface = nane::load_cooked_model_asset(
            asset_root, subsurface.metadata_relative);
        expect(skin_subsurface &&
                   skin_subsurface->materials[0].factors.subsurface_profile ==
                       nane::SubsurfaceProfile::skin &&
                   skin_subsurface->materials[0].factors.subsurface_strength == 0.62F &&
                   (skin_subsurface->materials[0].coverage & nane::material_skin_specular_bit) == 0U,
               "cooked skin subsurface profile loads cleanly");
        subsurface.material["skin_specular_in_metallic_roughness"] = true;
        expect(write_json(subsurface.material_absolute, subsurface.material) &&
            has_error(nane::load_cooked_model_asset(asset_root, subsurface.metadata_relative),
                      CookedModelLoadErrorCode::invalid_material), "Skin specular requires its packed map");
        subsurface.material["textures"]["metallic_roughness"] = "skin.nanetexture.json";
        expect(write_json(subsurface.metadata_absolute.parent_path() / "skin.nanetexture.json", Json::object()) &&
               write_json(subsurface.material_absolute, subsurface.material), "Packed skin fixture written");
        const auto mapped = nane::load_cooked_model_asset(asset_root, subsurface.metadata_relative);
        expect(mapped && (mapped->materials[0].coverage & nane::material_skin_specular_bit) != 0U,
               "Skin explicitly opts into the packed specular channel");
        subsurface.material["pbr"]["subsurface_profile"] = "medium";
        expect(write_json(subsurface.material_absolute, subsurface.material) &&
            has_error(nane::load_cooked_model_asset(asset_root, subsurface.metadata_relative),
                      CookedModelLoadErrorCode::invalid_material), "Other profiles reject the skin specular flag");
        subsurface.material.erase("skin_specular_in_metallic_roughness");
        subsurface.material["textures"].erase("metallic_roughness");
    }
    const std::array invalid_profiles{
        Json(""), Json("Medium"), Json("medium "), Json("wax"),
        Json(nullptr), Json(true), Json(1), Json::array({"medium"}),
        Json::object()};
    for (const auto& profile : invalid_profiles) {
        subsurface.material["pbr"]["subsurface_profile"] = profile;
        expect(write_json(subsurface.material_absolute, subsurface.material),
               "invalid subsurface profile fixture written");
        expect(has_error(
                   nane::load_cooked_model_asset(
                       asset_root, subsurface.metadata_relative),
                   CookedModelLoadErrorCode::invalid_material),
               "cooked subsurface profile accepts only exact string tokens");
    }
    subsurface.material["pbr"]["subsurface_profile"] = "medium";
    const std::array invalid_strengths{
        Json(-0.0001), Json(1.0001), Json(1.0e39), Json(nullptr), Json(true),
        Json("0.5"), Json::array({0.5}), Json::object()};
    for (const auto& strength : invalid_strengths) {
        subsurface.material["pbr"]["subsurface_strength"] = strength;
        expect(write_json(subsurface.material_absolute, subsurface.material),
               "invalid subsurface strength fixture written");
        expect(has_error(
                   nane::load_cooked_model_asset(
                       asset_root, subsurface.metadata_relative),
                   CookedModelLoadErrorCode::invalid_material),
               "cooked subsurface strength rejects values outside [0, 1] and invalid types");
    }

    const std::array invalid_iors{Json(0), Json(-1), Json(.999999999), Json(1.0e39),
        Json(nullptr), Json(true), Json("1.5"), Json::array({1.5}), Json::object()};
    for (const auto& ior : invalid_iors) {
        optical.material["pbr"]["ior"] = ior;
        expect(write_json(optical.material_absolute, optical.material), "invalid optical IOR fixture written");
        expect(has_error(nane::load_cooked_model_asset(asset_root, optical.metadata_relative),
                         CookedModelLoadErrorCode::invalid_material),
               "cooked IOR rejects unsupported values, types and float overflow");
    }
    optical.material["pbr"]["ior"] = 1.5F;
    const std::array invalid_models{Json(""), Json("Standard"), Json("unlit "), Json("sss"),
        Json("Subsurface"), Json("eyes"),
        Json(nullptr), Json(true), Json(1), Json::array({"unlit"}), Json::object()};
    for (const auto& model : invalid_models) {
        optical.material["pbr"]["model"] = model;
        expect(write_json(optical.material_absolute, optical.material), "invalid shading model fixture written");
        expect(has_error(nane::load_cooked_model_asset(asset_root, optical.metadata_relative),
                         CookedModelLoadErrorCode::invalid_material),
               "cooked shading model accepts only exact standard/unlit/subsurface string tokens");
    }
    Fixture packed = create_fixture(asset_root, "packed");
    auto grass = create_fixture(asset_root, "invalid_grass_geometry");
    grass.material["pbr"]["model"] = "gpu_grass";
    expect(write_json(grass.material_absolute, grass.material) &&
        has_error(nane::load_cooked_model_asset(asset_root, grass.metadata_relative),
                  CookedModelLoadErrorCode::invalid_mesh),
        "ordinary geometry cannot be reclassified as procedural GPU grass");
    grass.material["alpha_mode"] = "mask";
    expect(write_json(grass.material_absolute, grass.material) &&
        has_error(nane::load_cooked_model_asset(asset_root, grass.metadata_relative),
                  CookedModelLoadErrorCode::invalid_material),
        "GPU grass rejects unsupported alpha-masked geometry");
    grass.material["alpha_mode"] = "opaque";
    grass.material["tessellation"] = Json::object();
    expect(write_json(grass.material_absolute, grass.material) &&
        has_error(nane::load_cooked_model_asset(asset_root, grass.metadata_relative),
                  CookedModelLoadErrorCode::invalid_material),
        "GPU grass rejects tessellation settings");
    packed.material["textures"]["metallic_roughness"] = "packed.nanetexture.json";
    expect(write_json(asset_root / "packed/packed.nanetexture.json", Json::object()) &&
               write_json(packed.material_absolute, packed.material),
           "packed material reference fixture is written");
    const auto packed_loaded = nane::load_cooked_model_asset(asset_root, packed.metadata_relative);
    expect(packed_loaded && packed_loaded->materials[0].metallic_roughness_texture ==
               std::filesystem::path("packed/packed.nanetexture.json") &&
               packed_loaded->materials[0].factors.metallic == 0.6F &&
               packed_loaded->materials[0].factors.roughness == 0.25F,
           "packed reference resolves relative to asset and retains factors");
    packed.material["textures"]["metallic_roughness"] = "../outside.nanetexture.json";
    expect(write_json(packed.material_absolute, packed.material), "escaping packed fixture written");
    expect(has_error(nane::load_cooked_model_asset(asset_root, packed.metadata_relative),
                     CookedModelLoadErrorCode::invalid_path),
           "packed texture cannot escape asset sandbox");
    packed.material["textures"]["metallic_roughness"] = 7;
    expect(write_json(packed.material_absolute, packed.material), "invalid packed fixture written");
    expect(has_error(nane::load_cooked_model_asset(asset_root, packed.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material),
           "packed texture rejects non-string reference");
    Fixture emitting = create_fixture(asset_root, "emitting");
    emitting.material["pbr"]["emissive"] = {24.0, 8.0, 0.5};
    emitting.material["textures"]["emissive"] = "light.nanetexture.json";
    expect(write_json(asset_root / "emitting/light.nanetexture.json", Json::object()) &&
               write_json(emitting.material_absolute, emitting.material),
           "HDR emissive fixture is written");
    const auto emitting_loaded = nane::load_cooked_model_asset(asset_root, emitting.metadata_relative);
    expect(emitting_loaded && emitting_loaded->materials[0].emissive_factor.x == 24.0F &&
               emitting_loaded->materials[0].emissive_factor.y == 8.0F &&
               emitting_loaded->materials[0].emissive_texture ==
                   std::filesystem::path("emitting/light.nanetexture.json"),
           "emission remains HDR and resolves independently of albedo");
    emitting.material["pbr"]["runtime_emission"] = true;
    expect(write_json(emitting.material_absolute, emitting.material), "runtime emission fixture written");
    const auto controlled = nane::load_cooked_model_asset(asset_root, emitting.metadata_relative);
    expect(controlled && controlled->materials[0].emissive_factor == glm::vec4(24.F, 8.F, .5F, -1.F) &&
               emitting_loaded && emitting_loaded->materials[0].emissive_factor.w == 0.F,
           "game modulation is opt-in and preserves HDR factors");
    emitting.material["pbr"]["runtime_emission"] = "true";
    expect(write_json(emitting.material_absolute, emitting.material) &&
           has_error(nane::load_cooked_model_asset(asset_root, emitting.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material), "non-boolean emission control rejected");
    emitting.material["pbr"].erase("runtime_emission");
    emitting.material["pbr"]["emissive"] = {-1.0, 0.0, 0.0};
    expect(write_json(emitting.material_absolute, emitting.material), "invalid emission fixture written");
    expect(has_error(nane::load_cooked_model_asset(asset_root, emitting.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material),
           "negative emitted radiance is rejected");
    emitting.material["pbr"]["emissive"] = {65505.0, 0.0, 0.0};
    expect(write_json(emitting.material_absolute, emitting.material), "overflowing emission fixture written");
    expect(has_error(nane::load_cooked_model_asset(asset_root, emitting.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material),
           "emission above the HDR attachment range is rejected");
    Fixture displaced = create_fixture(asset_root, "displaced");
    displaced.material["textures"]["displacement"] =
        "displacement.nanetexture.json";
    displaced.material["tessellation"] = {
        {"enabled", true},
        {"displacement_scale", 0.08F},
        {"displacement_center", 0.5F},
        {"target_edge_pixels", 18.0F},
        {"maximum_factor", 16.0F},
        {"up_facing_only", true},
        {"normal_threshold", 0.55F},
        {"uv_edge_fade", 0.04F},
    };
    expect(
        write_json(
            asset_root / "displaced/displacement.nanetexture.json",
            Json::object()) &&
            write_json(displaced.material_absolute, displaced.material),
        "displaced material fixture is written");
    const auto displaced_loaded = nane::load_cooked_model_asset(
        asset_root, displaced.metadata_relative);
    expect(
        displaced_loaded &&
            displaced_loaded->materials[0].displacement_texture ==
                std::filesystem::path(
                    "displaced/displacement.nanetexture.json") &&
            displaced_loaded->materials[0].tessellation.displacement_scale ==
                0.08F &&
            displaced_loaded->materials[0].tessellation.displacement_center ==
                0.5F &&
            displaced_loaded->materials[0].tessellation.target_edge_pixels ==
                18.0F &&
            displaced_loaded->materials[0].tessellation.maximum_factor ==
                16.0F &&
            displaced_loaded->materials[0].tessellation.enabled() &&
            displaced_loaded->materials[0].tessellation.up_facing_only == 1U &&
            displaced_loaded->materials[0].tessellation.normal_threshold ==
                0.55F &&
            displaced_loaded->materials[0].tessellation.uv_edge_fade ==
                0.04F,
        "material preserves validated tessellation and displacement settings");
    displaced.material["spom"] = {{"max_steps", 24}, {"displacement_scale", 0.12F}};
    expect(write_json(displaced.material_absolute, displaced.material) &&
           !nane::load_cooked_model_asset(asset_root, displaced.metadata_relative),
           "conflicting SPOM and legacy material blocks are rejected");
    displaced.material.erase("tessellation");
    expect(write_json(displaced.material_absolute, displaced.material), "SPOM material is written");
    const auto spom = nane::load_cooked_model_asset(asset_root, displaced.metadata_relative);
    expect(spom && spom->materials[0].tessellation.enabled() &&
           spom->materials[0].tessellation.max_steps == 24U &&
           spom->materials[0].tessellation.displacement_scale == 0.12F,
           "SPOM preserves ray budget and thickness without legacy tessellation fields");
    displaced.material["alpha_mode"] = "mask";
    displaced.material["alpha_cutoff"] = 0.375F;
    displaced.material["double_sided"] = true;
    expect(write_json(displaced.material_absolute, displaced.material), "Cutout SPOM material is written");
    const auto cutout = nane::load_cooked_model_asset(asset_root, displaced.metadata_relative);
    expect(cutout && cutout->materials[0].tessellation.enabled() &&
           (cutout->materials[0].coverage & nane::material_coverage_alpha_mask_bit) != 0U &&
           (cutout->materials[0].coverage & nane::material_coverage_two_sided_bit) != 0U &&
           (cutout->materials[0].coverage >> 16U) == 24576U,
           "SPOM preserves two-sided cutout coverage and quantized cutoff");
    displaced.material["alpha_cutoff"] = 1.1F;
    expect(write_json(displaced.material_absolute, displaced.material) &&
           !nane::load_cooked_model_asset(asset_root, displaced.metadata_relative),
           "cutout SPOM still validates the opacity threshold");
    displaced.material.erase("alpha_mode");
    displaced.material.erase("alpha_cutoff");
    displaced.material.erase("double_sided");
    for (const auto& invalid_steps : {Json(3), Json(65), Json(12.5)}) {
        displaced.material["spom"]["max_steps"] = invalid_steps;
        expect(write_json(displaced.material_absolute, displaced.material) &&
               !nane::load_cooked_model_asset(asset_root, displaced.metadata_relative),
               "SPOM rejects invalid ray budgets");
    }
    displaced.material.erase("spom");
    expect(write_json(displaced.material_absolute, displaced.material),
           "unpaired displacement fixture is written");
    expect(
        static_cast<bool>(nane::load_cooked_model_asset(
            asset_root, displaced.metadata_relative)),
        "displacement texture can be authored before tessellation is enabled");
    displaced.material["tessellation"] = {
        {"enabled", true},
        {"displacement_scale", 0.08F},
        {"displacement_center", 1.5F},
        {"target_edge_pixels", 18.0F},
        {"maximum_factor", 16.0F},
        {"up_facing_only", true},
        {"normal_threshold", 0.55F},
        {"uv_edge_fade", 0.04F},
    };
    expect(write_json(displaced.material_absolute, displaced.material),
           "invalid tessellation fixture is written");
    expect(
        has_error(
            nane::load_cooked_model_asset(
                asset_root, displaced.metadata_relative),
            CookedModelLoadErrorCode::invalid_material),
        "out-of-range tessellation settings are rejected");
    displaced.material["tessellation"] = {
        {"enabled", true},
        {"displacement_scale", 0.12F},
        {"displacement_center", 0.5F},
        {"target_edge_pixels", 10.0F},
        {"maximum_factor", 16.0F},
        {"up_facing_only", true},
        {"normal_threshold", 0.55F},
        {"uv_edge_fade", 0.04F},
    };
    displaced.material["textures"].erase("displacement");
    expect(write_json(displaced.material_absolute, displaced.material),
           "tessellation-without-height fixture is written");
    expect(
        has_error(
            nane::load_cooked_model_asset(
                asset_root, displaced.metadata_relative),
            CookedModelLoadErrorCode::invalid_material),
        "tessellation without a displacement texture is rejected");
    displaced.material["textures"]["displacement"] =
        "displacement.nanetexture.json";
    displaced.material["tessellation"]["up_facing_only"] = "yes";
    expect(write_json(displaced.material_absolute, displaced.material),
           "invalid tessellation filter fixture is written");
    expect(
        has_error(
            nane::load_cooked_model_asset(
                asset_root, displaced.metadata_relative),
            CookedModelLoadErrorCode::invalid_material),
        "tessellation boolean filters reject non-boolean values");
    if (loaded) {
        expect(
            loaded->metadata_relative_path ==
                valid.metadata_relative,
            "model metadata path remains root-relative");
        expect(
            loaded->mesh_relative_path ==
                "valid/mesh/triangle.nanemesh",
            "mesh path remains root-relative");
        expect(
            loaded->vertices.size() == 3U &&
                loaded->indices ==
                    std::vector<std::uint32_t>{0U, 1U, 2U},
            "contiguous geometry is decoded");
        expect(
            loaded->vertices[1U].position[0U] == 1.0F &&
                loaded->vertices[2U].texcoord[1U] == 1.0F,
            "vertex attributes preserve binary values");
        expect(
            loaded->submeshes.size() == 1U &&
                loaded->submeshes[0U].name == "triangle_mesh" &&
                loaded->submeshes[0U].index_count == 3U,
            "submesh range and name are decoded");
        expect(
            loaded->materials.size() == 1U &&
                loaded->materials[0U].name == "Painted" &&
                loaded->collision.material_shoe_sounds == std::vector<std::string>{"audio/wood.wav"} &&
                loaded->collision.triangle_materials == std::vector<std::uint32_t>{0U} &&
                std::abs(
                    loaded->materials[0U].factors.metallic -
                    0.6F) < 0.0001F &&
                std::abs(
                    loaded->materials[0U].factors.roughness -
                    0.25F) < 0.0001F,
            "material metadata and PBR factors are decoded");
    }

    const auto caller_traversal =
        nane::load_cooked_model_asset(
            asset_root, "../outside.naneasset.json");
    expect(
        has_error(
            caller_traversal,
            CookedModelLoadErrorCode::invalid_path),
        "caller path traversal is rejected");

    Fixture mesh_traversal =
        create_fixture(asset_root, "mesh_traversal");
    mesh_traversal.metadata["mesh"] =
        "../../outside.nanemesh";
    expect(
        write_json(
            mesh_traversal.metadata_absolute,
            mesh_traversal.metadata),
        "mesh traversal metadata is written");
    const auto escaped_mesh = nane::load_cooked_model_asset(
        asset_root, mesh_traversal.metadata_relative);
    expect(
        has_error(
            escaped_mesh, CookedModelLoadErrorCode::invalid_path),
        "mesh reference traversal is rejected");

    Fixture normalized_traversal =
        create_fixture(asset_root, "normalized_traversal");
    normalized_traversal.metadata["mesh"] =
        "mesh/../mesh/triangle.nanemesh";
    expect(
        write_json(
            normalized_traversal.metadata_absolute,
            normalized_traversal.metadata),
        "normalized traversal metadata is written");
    const auto normalized_traversal_result =
        nane::load_cooked_model_asset(
            asset_root, normalized_traversal.metadata_relative);
    expect(
        has_error(
            normalized_traversal_result,
            CookedModelLoadErrorCode::invalid_path),
        "in-root parent traversal is rejected instead of normalized away");

    Fixture material_traversal =
        create_fixture(asset_root, "material_traversal");
    material_traversal.metadata["materials"][0U] =
        "../../outside.nanematerial.json";
    material_traversal.metadata["submeshes"][0U]["material"] =
        "../../outside.nanematerial.json";
    expect(
        write_json(
            material_traversal.metadata_absolute,
            material_traversal.metadata),
        "material traversal metadata is written");
    const auto escaped_material =
        nane::load_cooked_model_asset(
            asset_root, material_traversal.metadata_relative);
    expect(
        has_error(
            escaped_material,
            CookedModelLoadErrorCode::invalid_path),
        "material reference traversal is rejected");

    std::filesystem::create_directory_symlink(
        asset_root / "valid",
        asset_root / "linked",
        error);
    if (!error) {
        const auto symlinked = nane::load_cooked_model_asset(
            asset_root, "linked/triangle.naneasset.json");
        expect(
            has_error(
                symlinked,
                CookedModelLoadErrorCode::symbolic_link),
            "symbolic-link path component is rejected");
    }
    error.clear();

    Fixture truncated = create_fixture(asset_root, "truncated");
    constexpr std::array<std::byte, 12U> incomplete{
        static_cast<std::byte>('V'),
        static_cast<std::byte>('C'),
        static_cast<std::byte>('R'),
        static_cast<std::byte>('M'),
        static_cast<std::byte>('E'),
        static_cast<std::byte>('S'),
        static_cast<std::byte>('H'),
        std::byte{0U},
    };
    expect(
        write_bytes(truncated.mesh_absolute, incomplete),
        "truncated mesh is written");
    const auto truncated_result =
        nane::load_cooked_model_asset(
            asset_root, truncated.metadata_relative);
    expect(
        has_error(
            truncated_result,
            CookedModelLoadErrorCode::invalid_mesh),
        "truncated binary is rejected");

    Fixture bad_index = create_fixture(asset_root, "bad_index");
    constexpr std::array<TestVertex, 3U> minimal_vertices{{
        TestVertex{}, TestVertex{}, TestVertex{},
    }};
    constexpr std::array<std::uint32_t, 3U> invalid_indices{
        0U, 1U, 3U};
    constexpr std::array<TestSubmesh, 1U> one_submesh{{
        TestSubmesh{
            .first_index = 0U,
            .index_count = 3U,
            .material_index = 0U,
        },
    }};
    expect(
        write_bytes(
            bad_index.mesh_absolute,
            make_mesh(
                minimal_vertices,
                invalid_indices,
                one_submesh)),
        "out-of-range index mesh is written");
    const auto bad_index_result =
        nane::load_cooked_model_asset(
            asset_root, bad_index.metadata_relative);
    expect(
        has_error(
            bad_index_result,
            CookedModelLoadErrorCode::invalid_mesh),
        "out-of-range vertex index is rejected");

    Fixture count_limit = create_fixture(asset_root, "count_limit");
    count_limit.metadata["geometry"]["vertex_count"] =
        std::numeric_limits<std::uint64_t>::max();
    expect(
        write_json(
            count_limit.metadata_absolute,
            count_limit.metadata),
        "overflowing count metadata is written");
    const auto count_limit_result =
        nane::load_cooked_model_asset(
            asset_root, count_limit.metadata_relative);
    expect(
        has_error(
            count_limit_result,
            CookedModelLoadErrorCode::limit_exceeded),
        "overflow-sized declared geometry is rejected before allocation");

    Fixture trailing = create_fixture(asset_root, "trailing");
    constexpr std::array<TestVertex, 3U> trailing_vertices{{
        TestVertex{}, TestVertex{}, TestVertex{},
    }};
    constexpr std::array<std::uint32_t, 3U> valid_indices{
        0U, 1U, 2U};
    std::vector<std::byte> trailing_mesh =
        make_mesh(trailing_vertices, valid_indices, one_submesh);
    trailing_mesh.push_back(std::byte{0x7FU});
    expect(
        write_bytes(trailing.mesh_absolute, trailing_mesh),
        "mesh with trailing byte is written");
    const auto trailing_result =
        nane::load_cooked_model_asset(
            asset_root, trailing.metadata_relative);
    expect(
        has_error(
            trailing_result,
            CookedModelLoadErrorCode::invalid_mesh),
        "binary size mismatch is rejected");

    Fixture bad_material =
        create_fixture(asset_root, "bad_material");
    bad_material.material["pbr"]["roughness"] = 0.0F;
    expect(
        write_json(
            bad_material.material_absolute,
            bad_material.material),
        "invalid material is written");
    const auto bad_material_result =
        nane::load_cooked_model_asset(
            asset_root, bad_material.metadata_relative);
    expect(
        has_error(
            bad_material_result,
            CookedModelLoadErrorCode::invalid_material),
        "out-of-range PBR factor is rejected");

    nane::CookedModelLoadOptions small_metadata_limit;
    small_metadata_limit.maximum_model_metadata_bytes = 16U;
    const auto oversized_metadata =
        nane::load_cooked_model_asset(
            asset_root,
            valid.metadata_relative,
            small_metadata_limit);
    expect(
        has_error(
            oversized_metadata,
            CookedModelLoadErrorCode::file_too_large),
        "model metadata byte limit is enforced");

    auto authored = create_fixture(asset_root, "authored");
    const auto lod1 = create_fixture(asset_root, "authored_lod1");
    const auto lod2 = create_fixture(asset_root, "authored_lod2");
    const Json valid_lods = Json::array({
        {{"model", lod1.metadata_relative.generic_string()}, {"geometric_error", .05}},
        {{"model", lod2.metadata_relative.generic_string()}, {"geometric_error", .2}},
    });
    authored.metadata["lods"] = valid_lods;
    expect(write_json(authored.metadata_absolute, authored.metadata), "authored LOD metadata written");
    const auto authored_result = nane::load_cooked_model_asset(asset_root, authored.metadata_relative);
    expect(static_cast<bool>(authored_result), "root-relative sibling authored LOD references load");
    if (authored_result) {
        expect(authored_result->lods.size() == 2 &&
                   authored_result->lods[0].model == lod1.metadata_relative &&
                   authored_result->lods[1].geometric_error == .2F &&
                   authored_result->indices.size() == 3,
               "loader preserves authored references and leaves geometry at LOD0 until preparation");
    }
    const auto check_lods = [&](const Json &lods, CookedModelLoadErrorCode code,
                                std::string_view message) {
        authored.metadata["lods"] = lods;
        expect(write_json(authored.metadata_absolute, authored.metadata), "LOD test metadata written");
        expect(has_error(nane::load_cooked_model_asset(asset_root, authored.metadata_relative), code),
               message);
    };
    auto invalid_lods = valid_lods;
    {
        auto four = valid_lods;
        four.push_back({{"model",lod2.metadata_relative.generic_string()},{"geometric_error",.4}});
        authored.metadata["lods"] = four;
        expect(write_json(authored.metadata_absolute, authored.metadata), "four-level chain written");
        const auto loaded_four = nane::load_cooked_model_asset(asset_root, authored.metadata_relative);
        expect(loaded_four && loaded_four->lods.size() == 3 && loaded_four->lods[2].geometric_error == .4F,
               "cooked metadata accepts all three references for four LOD levels");
        four.push_back(four.back());
        check_lods(four, CookedModelLoadErrorCode::invalid_json, "five LOD levels are rejected");
    }
    invalid_lods[0]["model"] = "../outside.naneasset.json";
    check_lods(invalid_lods, CookedModelLoadErrorCode::invalid_path, "LOD traversal rejected");
    invalid_lods = valid_lods;
    invalid_lods[0]["model"] = lod1.metadata_absolute.string();
    check_lods(invalid_lods, CookedModelLoadErrorCode::invalid_path, "absolute LOD path rejected");
    invalid_lods = valid_lods;
    invalid_lods[0]["model"] = "missing/unknown.naneasset.json";
    check_lods(invalid_lods, CookedModelLoadErrorCode::file_not_found, "missing authored LOD rejected");
    invalid_lods = valid_lods;
    invalid_lods[0]["geometric_error"] = 0;
    check_lods(invalid_lods, CookedModelLoadErrorCode::invalid_json, "zero authored error rejected");
    invalid_lods = valid_lods;
    invalid_lods[1]["geometric_error"] = .01;
    check_lods(invalid_lods, CookedModelLoadErrorCode::invalid_json, "decreasing authored error rejected");
    invalid_lods = valid_lods;
    invalid_lods[1]["geometric_error"] = 1e100;
    check_lods(invalid_lods, CookedModelLoadErrorCode::invalid_json, "overflowing authored error rejected");
    check_lods(Json::array({valid_lods[0]}), CookedModelLoadErrorCode::invalid_json,
               "partial authored chain rejected");
    check_lods(Json::object(), CookedModelLoadErrorCode::invalid_json, "non-array LOD rejected");
    authored.metadata["lods"] = Json::array();
    expect(write_json(authored.metadata_absolute, authored.metadata), "empty LOD metadata written");
    const auto empty_lods = nane::load_cooked_model_asset(asset_root, authored.metadata_relative);
    expect(empty_lods && empty_lods->lods.empty(), "empty authored list preserves automatic LOD fallback");

    // Verify legacy synthesized collision + authored collision metadata:
    expect(
        loaded &&
            !loaded->collision.authored_in_metadata &&
            !loaded->collision.submesh_boxes.empty() &&
            !loaded->collision.convex_hull_vertices.empty() &&
            loaded->collision.triangle_positions.size() == 3U &&
            loaded->collision.triangle_indices.size() == 3U,
        "legacy cooked models synthesize local_bounds, submesh boxes, convex hull, and triangle proxy");

    auto coll_fixture = create_fixture(asset_root, "authored_collision");
    coll_fixture.metadata["collision"] = Json{
        {"local_bounds", Json{{"center", {0.25F, 0.5F, -0.25F}}, {"half_extents", {1.5F, 2.0F, 1.0F}}}},
        {"boxes", Json::array({
            Json{{"center", {0.0F, 0.5F, 0.0F}}, {"half_extents", {0.75F, 1.0F, 0.5F}}},
        })},
        {"convex_hull_vertices", Json::array({
            {-1.0F, 0.0F, -1.0F},
            {1.0F, 0.0F, -1.0F},
            {0.0F, 2.0F, 0.0F},
            {0.0F, 0.0F, 1.0F},
        })},
    };
    expect(
        write_json(coll_fixture.metadata_absolute, coll_fixture.metadata),
        "authored collision metadata written");
    const auto coll_loaded = nane::load_cooked_model_asset(
        asset_root, coll_fixture.metadata_relative);
    expect(
        coll_loaded &&
            coll_loaded->collision.authored_in_metadata &&
            coll_loaded->collision.local_bounds.half_extents[1] == 2.0F &&
            coll_loaded->collision.submesh_boxes.size() == 1U &&
            coll_loaded->collision.convex_hull_vertices.size() == 4U,
        "authored collision metadata loads exact bounds, boxes, and convex hull");

    coll_fixture.metadata["collision"]["convex_hull_vertices"] = Json::array();
    expect(
        write_json(coll_fixture.metadata_absolute, coll_fixture.metadata) &&
            has_error(
                nane::load_cooked_model_asset(asset_root, coll_fixture.metadata_relative),
                CookedModelLoadErrorCode::limit_exceeded),
        "empty authored convex_hull_vertices array is rejected");

    auto foliage = create_fixture(asset_root, "foliage_coverage");
    foliage.material["alpha_mode"] = "mask";
    foliage.material["alpha_cutoff"] = 0.25F;
    foliage.material["double_sided"] = true;
    expect(write_json(foliage.material_absolute, foliage.material), "foliage material written");
    const auto masked = nane::load_cooked_model_asset(asset_root, foliage.metadata_relative);
    expect(masked && masked->materials[0].coverage == ((16384U << 16U) | 3U),
           "masked two-sided coverage survives cooked load");
    foliage.material["name"] = "MI_Clasters_Grass 123";
    expect(write_json(foliage.material_absolute, foliage.material), "legacy masked grass material written");
    const auto legacy_grass = nane::load_cooked_model_asset(asset_root, foliage.metadata_relative);
    expect(legacy_grass && legacy_grass->vegetation, "legacy masked grass opts into vegetation defaults");
    foliage.material["occlusion_in_metallic_roughness"] = true;
    expect(write_json(foliage.material_absolute, foliage.material), "packed occlusion material written");
    const auto with_ao = nane::load_cooked_model_asset(asset_root, foliage.metadata_relative);
    expect(with_ao && with_ao->materials[0].coverage == ((16384U << 16U) | 7U),
           "packed occlusion preserves alpha masking, cutoff and two-sided flags");
    foliage.material["occlusion_in_metallic_roughness"] = "true";
    expect(write_json(foliage.material_absolute, foliage.material) &&
        has_error(nane::load_cooked_model_asset(asset_root, foliage.metadata_relative),
                  CookedModelLoadErrorCode::invalid_material), "nonboolean packed occlusion is rejected");
    foliage.material.erase("occlusion_in_metallic_roughness");
    for (const auto& invalid : {Json(-0.01), Json(1.01), Json("0.5")}) {
        foliage.material["alpha_cutoff"] = invalid;
        expect(write_json(foliage.material_absolute, foliage.material) &&
            has_error(nane::load_cooked_model_asset(asset_root, foliage.metadata_relative),
                      CookedModelLoadErrorCode::invalid_material), "invalid alpha cutoff is rejected");
    }
    foliage.material["alpha_cutoff"] = 0.5F;
    foliage.material["double_sided"] = "true";
    expect(write_json(foliage.material_absolute, foliage.material) &&
        has_error(nane::load_cooked_model_asset(asset_root, foliage.metadata_relative),
                  CookedModelLoadErrorCode::invalid_material), "nonboolean double_sided is rejected");

    auto source_quality = create_fixture(asset_root, "source_quality");
    source_quality.metadata["generate_lods"] = false;
    expect(write_json(source_quality.metadata_absolute, source_quality.metadata), "source-quality flag written");
    const auto source_loaded = nane::load_cooked_model_asset(asset_root, source_quality.metadata_relative);
    expect(source_loaded && !source_loaded->generate_lods, "source-quality flag survives cooked loading");
    source_quality.metadata["generate_lods"] = "false";
    expect(write_json(source_quality.metadata_absolute, source_quality.metadata) &&
        has_error(nane::load_cooked_model_asset(asset_root, source_quality.metadata_relative),
                  CookedModelLoadErrorCode::invalid_json), "nonboolean source-quality flag is rejected");

    expect(nane::material_coverage_alpha_mask_bit == 1U &&
               nane::material_coverage_two_sided_bit == 2U &&
               nane::material_coverage_packed_ao_bit == 4U &&
               nane::material_coverage_alpha_blend_bit == 8U &&
               nane::material_coverage_glass_bit == 16U &&
               nane::material_coverage_transparent_mask == 24U,
           "material coverage bit constants match shader contract");

    auto blend_fixture = create_fixture(asset_root, "alpha_blend_default");
    blend_fixture.material["alpha_mode"] = "blend";
    expect(write_json(blend_fixture.material_absolute, blend_fixture.material),
           "alpha_blend material written");
    const auto blend_loaded =
        nane::load_cooked_model_asset(asset_root, blend_fixture.metadata_relative);
    expect(blend_loaded && blend_loaded->materials.size() == 1U &&
               blend_loaded->materials[0].coverage ==
                   (nane::material_coverage_alpha_blend_bit |
                    nane::material_coverage_two_sided_bit),
           "alpha_mode blend defaults to two-sided alpha blend coverage (10)");

    auto glass_fixture = create_fixture(asset_root, "glass_material");
    glass_fixture.material["glass"] = true;
    expect(write_json(glass_fixture.material_absolute, glass_fixture.material),
           "glass material written");
    const auto glass_loaded =
        nane::load_cooked_model_asset(asset_root, glass_fixture.metadata_relative);
    expect(glass_loaded && glass_loaded->materials.size() == 1U &&
               glass_loaded->materials[0].coverage ==
                   (nane::material_coverage_alpha_blend_bit |
                    nane::material_coverage_glass_bit |
                    nane::material_coverage_two_sided_bit),
           "glass flag implies alpha_blend | glass | two_sided coverage (26)");

    auto one_sided_blend = create_fixture(asset_root, "alpha_blend_single_sided");
    one_sided_blend.material["alpha_mode"] = "blend";
    one_sided_blend.material["double_sided"] = false;
    expect(write_json(one_sided_blend.material_absolute, one_sided_blend.material),
           "single-sided blend material written");
    const auto one_sided_loaded =
        nane::load_cooked_model_asset(asset_root, one_sided_blend.metadata_relative);
    expect(one_sided_loaded && one_sided_loaded->materials.size() == 1U &&
               one_sided_loaded->materials[0].coverage ==
                   nane::material_coverage_alpha_blend_bit,
           "explicit double_sided false clears two-sided bit on alpha_mode blend (8)");

    auto shore = create_fixture(asset_root, "tidal_shore");
    for (const auto* response : {"sand", "swash"}) {
        const bool sand = std::string_view(response) == "sand";
        shore.material["tidal_surface"] = response;
        shore.material["alpha_mode"] = sand ? "opaque" : "blend";
        expect(write_json(shore.material_absolute, shore.material), "write tidal response");
        const auto loaded = nane::load_cooked_model_asset(asset_root, shore.metadata_relative);
        expect(loaded && (loaded->materials[0].coverage &
            (sand ? nane::material_tidal_sand_bit : nane::material_tidal_swash_bit)), "retain tidal response");
        shore.material["alpha_mode"] = sand ? "blend" : "mask";
        expect(write_json(shore.material_absolute, shore.material), "write mismatched tidal mode");
        expect(has_error(nane::load_cooked_model_asset(asset_root, shore.metadata_relative),
                         nane::CookedModelLoadErrorCode::invalid_material), "reject mismatched tidal mode");
    }

    auto stream_fixture = create_fixture(asset_root, "stream_water");
    stream_fixture.material["stream_water"] = true;
    stream_fixture.material["alpha_mode"] = "blend";
    expect(write_json(stream_fixture.material_absolute, stream_fixture.material), "write unmapped stream");
    expect(has_error(nane::load_cooked_model_asset(asset_root, stream_fixture.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material), "stream water requires authored flow data");

    stream_fixture.material["stream_bank_probes"] = true;
    expect(write_json(asset_root / "stream_water/channel.nanetexture.json", Json::object()) &&
           write_json(asset_root / "stream_water/banks.nanetexture.json", Json::object()), "write stream textures");
    stream_fixture.material["textures"]["metallic_roughness"] = "channel.nanetexture.json";
    expect(write_json(stream_fixture.material_absolute, stream_fixture.material), "write unmapped bank probes");
    expect(has_error(nane::load_cooked_model_asset(asset_root, stream_fixture.metadata_relative),
                     nane::CookedModelLoadErrorCode::invalid_material), "bank probes require an atlas");
    stream_fixture.material["textures"]["base_color"] = "banks.nanetexture.json";
    expect(write_json(stream_fixture.material_absolute, stream_fixture.material), "write stream bank probes");
    const auto bank_stream = nane::load_cooked_model_asset(asset_root, stream_fixture.metadata_relative);
    expect(bank_stream && (bank_stream->materials[0].coverage & nane::material_stream_bank_probes_bit),
           "retain bank reflection atlas on stream");
    stream_fixture.material["stream_water"] = false;
    expect(write_json(stream_fixture.material_absolute, stream_fixture.material), "write probes on a non-stream");
    expect(has_error(nane::load_cooked_model_asset(asset_root, stream_fixture.metadata_relative),
                     nane::CookedModelLoadErrorCode::invalid_material), "bank probes require stream water");

    auto bad_alpha_mode = create_fixture(asset_root, "bad_alpha_mode");
    bad_alpha_mode.material["alpha_mode"] = "dither";
    expect(write_json(bad_alpha_mode.material_absolute, bad_alpha_mode.material),
           "invalid alpha_mode material written");
    expect(has_error(nane::load_cooked_model_asset(asset_root, bad_alpha_mode.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material),
           "unsupported alpha_mode is rejected");

    auto grass_blend = create_fixture(asset_root, "gpu_grass_blend");
    grass_blend.material["pbr"]["model"] = "gpu_grass";
    grass_blend.material["alpha_mode"] = "blend";
    expect(write_json(grass_blend.material_absolute, grass_blend.material),
           "gpu_grass blend material written");
    expect(has_error(nane::load_cooked_model_asset(asset_root, grass_blend.metadata_relative),
                     CookedModelLoadErrorCode::invalid_material),
           "gpu_grass rejects transparent blend coverage");

    // Prebaked v2 .nanemesh round-trip, validation, and LOD0-only collision proxy:
    {
        Fixture prebaked_fx = create_fixture(asset_root, "prebaked_v2");
        const float pos_inf = std::numeric_limits<float>::infinity();
        const float neg_inf = -std::numeric_limits<float>::infinity();
        const float qnan = std::numeric_limits<float>::quiet_NaN();

        nane::CookedModelAsset prebaked;
        prebaked.vertices = {
            // Submesh 0 LOD0 quad (0..3)
            nane::CookedModelVertex{{0.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{1.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{1.0F, 1.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{0.0F, 1.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            // Submesh 1 LOD0 quad (4..7)
            nane::CookedModelVertex{{2.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{3.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{3.0F, 1.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{2.0F, 1.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            // Vertices used exclusively by appended LOD1..3 triangles (8..10)
            nane::CookedModelVertex{{500.0F, 500.0F, 500.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{501.0F, 500.0F, 500.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            nane::CookedModelVertex{{500.0F, 501.0F, 500.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
        };
        prebaked.indices = {
            // Submesh 0 LOD0 [0, 6)
            0U, 1U, 2U, 0U, 2U, 3U,
            // Submesh 1 LOD0 [6, 12)
            4U, 5U, 6U, 4U, 6U, 7U,
            // Submesh 0 LOD1 [12, 15), LOD2 [15, 18), LOD3 [18, 21)
            8U, 9U, 10U,
            8U, 9U, 10U,
            8U, 9U, 10U,
            // Submesh 1 LOD1 [21, 24), LOD2 [24, 27), LOD3 empty at 27
            8U, 9U, 10U,
            4U, 5U, 6U,
        };
        prebaked.submeshes = {
            nane::CookedModelSubmesh{
                .first_index = 0U,
                .index_count = 6U,
                .material_index = 0U,
                .name = "sub0",
                .lod_first = {0U, 12U, 15U, 18U},
                .lod_count = {6U, 3U, 3U, 3U},
                .lod_error = {0.0F, 0.015F, 0.045F, 0.12F},
            },
            nane::CookedModelSubmesh{
                .first_index = 6U,
                .index_count = 6U,
                .material_index = 0U,
                .name = "sub1",
                .lod_first = {6U, 21U, 24U, 27U},
                .lod_count = {6U, 3U, 3U, 0U},
                .lod_error = {0.0F, 0.02F, 0.06F, pos_inf},
            },
        };

        std::vector<std::uint8_t> v2_bytes;
        std::string serialize_error;
        const bool serialized = nane::serialize_prebaked_nanemesh(
            prebaked, v2_bytes, serialize_error);
        expect(serialized && serialize_error.empty() &&
                   v2_bytes.size() == (40U + 2U * 72U + 11U * 48U + 27U * 4U),
               "serialize_prebaked_nanemesh emits exact v2 header, 72B submeshes, vertices, and indices");

        prebaked_fx.metadata["prebaked_lods"] = true;
        prebaked_fx.metadata["generate_lods"] = false;
        prebaked_fx.metadata["lods"] = Json::array();
        prebaked_fx.metadata["geometry"]["vertex_count"] = prebaked.vertices.size();
        prebaked_fx.metadata["geometry"]["index_count"] = prebaked.indices.size();
        prebaked_fx.metadata["submeshes"] = Json::array({
            Json{
                {"name", "sub0"},
                {"first_index", 0U},
                {"index_count", 6U},
                {"material_index", 0U},
                {"material", "materials/0_painted.nanematerial.json"},
            },
            Json{
                {"name", "sub1"},
                {"first_index", 6U},
                {"index_count", 6U},
                {"material_index", 0U},
                {"material", "materials/0_painted.nanematerial.json"},
            },
        });
        expect(write_bytes(prebaked_fx.mesh_absolute, std::as_bytes(std::span{v2_bytes})) &&
                   write_json(prebaked_fx.metadata_absolute, prebaked_fx.metadata),
               "prebaked v2 model fixture written");

        const auto prebaked_loaded = nane::load_cooked_model_asset(
            asset_root, prebaked_fx.metadata_relative);
        expect(static_cast<bool>(prebaked_loaded),
               "valid prebaked v2 model loads");
        if (prebaked_loaded) {
            expect(prebaked_loaded->prebaked_lods && !prebaked_loaded->generate_lods,
                   "prebaked_lods and generate_lods flags round-trip");
            expect(prebaked_loaded->vertices.size() == 11U &&
                       prebaked_loaded->indices == prebaked.indices,
                   "v2 bulk-copied vertices and indices match input");
            expect(prebaked_loaded->submeshes.size() == 2U &&
                       prebaked_loaded->submeshes[0U].lod_first ==
                           std::array<std::uint32_t, nane::model_lod_count>{0U, 12U, 15U, 18U} &&
                       prebaked_loaded->submeshes[0U].lod_count ==
                           std::array<std::uint32_t, nane::model_lod_count>{6U, 3U, 3U, 3U} &&
                       prebaked_loaded->submeshes[0U].lod_error ==
                           std::array<float, nane::model_lod_count>{0.0F, 0.015F, 0.045F, 0.12F, pos_inf, pos_inf},
                   "submesh 0 prebaked LOD0..3 ranges and errors are preserved");
            expect(prebaked_loaded->submeshes[1U].lod_first ==
                           std::array<std::uint32_t, nane::model_lod_count>{6U, 21U, 24U, 27U} &&
                       prebaked_loaded->submeshes[1U].lod_count ==
                           std::array<std::uint32_t, nane::model_lod_count>{6U, 3U, 3U, 0U} &&
                       prebaked_loaded->submeshes[1U].lod_error[0U] == 0.0F &&
                       prebaked_loaded->submeshes[1U].lod_error[1U] == 0.02F &&
                       prebaked_loaded->submeshes[1U].lod_error[2U] == 0.06F &&
                       std::isinf(prebaked_loaded->submeshes[1U].lod_error[3U]) &&
                       prebaked_loaded->submeshes[1U].lod_error[3U] > 0.0F,
                   "submesh 1 preserves LOD0..3 ranges and +inf error for empty LOD3");
            expect(prebaked_loaded->collision.submesh_boxes.size() == 2U,
                   "prebaked model synthesizes LOD0 submesh collision boxes");
            expect(prebaked_loaded->collision.triangle_indices ==
                       std::vector<std::uint32_t>(
                           prebaked.indices.begin(), prebaked.indices.begin() + 12),
                   "collision proxy samples LOD0 triangles only and excludes LOD1..3");
            bool all_proxy_tris_lod0 = true;
            for (const std::uint32_t tri_idx : prebaked_loaded->collision.triangle_indices) {
                if (tri_idx >= prebaked_loaded->collision.triangle_positions.size() ||
                    prebaked_loaded->collision.triangle_positions[tri_idx][0U] >= 10.0F) {
                    all_proxy_tris_lod0 = false;
                }
            }
            expect(all_proxy_tris_lod0,
                   "collision proxy never references LOD1..3-only vertices");
        }

        // A v3 record carries both extra levels, including intentional removal.
        auto extended = prebaked;
        auto& extended_mesh = extended.submeshes[0];
        extended_mesh.lod_first[4] = 18U;
        extended_mesh.lod_count[4] = 3U;
        extended_mesh.lod_error[4] = 0.25F;
        extended_mesh.lod_error[5] = 0.5F;
        std::vector<std::uint8_t> v3_bytes;
        expect(nane::serialize_prebaked_nanemesh(extended, v3_bytes, serialize_error) &&
                   v3_bytes.size() == v2_bytes.size() + 48U &&
                   write_bytes(prebaked_fx.mesh_absolute, std::as_bytes(std::span{v3_bytes})),
               "six-level prebaked mesh stores two extra ranges per section");
        const auto v3_loaded = nane::load_cooked_model_asset(asset_root, prebaked_fx.metadata_relative);
        expect(v3_loaded && v3_loaded->submeshes[0].lod_first == extended_mesh.lod_first &&
                   v3_loaded->submeshes[0].lod_count == extended_mesh.lod_count &&
                   v3_loaded->submeshes[0].lod_error == extended_mesh.lod_error,
               "v3 round-trips the added geometry and intentional removal");
        expect(write_bytes(prebaked_fx.mesh_absolute, std::as_bytes(std::span{v2_bytes})),
               "restore the legacy binary for corruption tests");

        // Verify downsampled (>16384 tris) collision proxy path also excludes LOD1..3:
        {
            Fixture dense_fx = create_fixture(asset_root, "prebaked_dense_proxy");
            nane::CookedModelAsset dense;
            dense.vertices = {
                nane::CookedModelVertex{{0.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
                nane::CookedModelVertex{{1.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
                nane::CookedModelVertex{{0.0F, 1.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
                nane::CookedModelVertex{{500.0F, 500.0F, 500.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
                nane::CookedModelVertex{{501.0F, 500.0F, 500.0F}, {0.0F, 0.0F, 1.0F}, {1.0F, 0.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
                nane::CookedModelVertex{{500.0F, 501.0F, 500.0F}, {0.0F, 0.0F, 1.0F}, {0.0F, 1.0F}, {1.0F, 0.0F, 0.0F, 1.0F}},
            };
            constexpr std::size_t lod0_tris = nane::maximum_cooked_collision_triangles + 1U;
            constexpr std::uint32_t lod0_idx_count =
                static_cast<std::uint32_t>(lod0_tris * 3U);
            dense.indices.reserve(lod0_idx_count + 3U);
            for (std::size_t t = 0U; t < lod0_tris; ++t) {
                dense.indices.push_back(0U);
                dense.indices.push_back(1U);
                dense.indices.push_back(2U);
            }
            dense.indices.push_back(3U);
            dense.indices.push_back(4U);
            dense.indices.push_back(5U);
            dense.submeshes = {
                nane::CookedModelSubmesh{
                    .first_index = 0U,
                    .index_count = lod0_idx_count,
                    .material_index = 0U,
                    .name = "dense_sub",
                    .lod_first = {0U, lod0_idx_count, lod0_idx_count, lod0_idx_count},
                    .lod_count = {lod0_idx_count, 3U, 0U, 0U},
                    .lod_error = {0.0F, 0.05F, pos_inf, pos_inf},
                },
            };
            std::vector<std::uint8_t> dense_bytes;
            std::string dense_err;
            expect(nane::serialize_prebaked_nanemesh(dense, dense_bytes, dense_err),
                   "dense prebaked v2 mesh serialized");
            dense_fx.metadata["prebaked_lods"] = true;
            dense_fx.metadata["generate_lods"] = false;
            dense_fx.metadata["geometry"]["vertex_count"] = dense.vertices.size();
            dense_fx.metadata["geometry"]["index_count"] = dense.indices.size();
            dense_fx.metadata["submeshes"][0U]["name"] = "dense_sub";
            dense_fx.metadata["submeshes"][0U]["index_count"] = lod0_idx_count;
            expect(write_bytes(dense_fx.mesh_absolute, std::as_bytes(std::span{dense_bytes})) &&
                       write_json(dense_fx.metadata_absolute, dense_fx.metadata),
                   "dense prebaked v2 fixture written");
            const auto dense_loaded = nane::load_cooked_model_asset(
                asset_root, dense_fx.metadata_relative);
            bool dense_lod0_only = static_cast<bool>(dense_loaded) &&
                dense_loaded->collision.triangle_indices.size() ==
                    nane::maximum_cooked_collision_triangles * 3U;
            if (dense_lod0_only) {
                for (const std::uint32_t idx : dense_loaded->collision.triangle_indices) {
                    if (idx >= dense_loaded->collision.triangle_positions.size() ||
                        dense_loaded->collision.triangle_positions[idx][0U] >= 10.0F) {
                        dense_lod0_only = false;
                        break;
                    }
                }
            }
            expect(dense_lod0_only,
                   "downsampled collision proxy samples LOD0 only and excludes appended LOD1");
        }

        // Mismatched prebaked_lods vs v1/v2 binary and invalid metadata flags:
        {
            Json mismatch_json = prebaked_fx.metadata;
            mismatch_json["prebaked_lods"] = false;
            expect(write_json(prebaked_fx.metadata_absolute, mismatch_json) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, prebaked_fx.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_mesh),
                   "v2 mesh with prebaked_lods == false is rejected with invalid_mesh");

            mismatch_json.erase("prebaked_lods");
            expect(write_json(prebaked_fx.metadata_absolute, mismatch_json) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, prebaked_fx.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_mesh),
                   "v2 mesh with omitted prebaked_lods is rejected with invalid_mesh");

            mismatch_json = prebaked_fx.metadata;
            mismatch_json["generate_lods"] = true;
            expect(write_json(prebaked_fx.metadata_absolute, mismatch_json) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, prebaked_fx.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_json),
                   "prebaked_lods == true with generate_lods == true is rejected");

            mismatch_json.erase("generate_lods");
            expect(write_json(prebaked_fx.metadata_absolute, mismatch_json) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, prebaked_fx.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_json),
                   "prebaked_lods == true with defaulted generate_lods == true is rejected");

            mismatch_json = prebaked_fx.metadata;
            mismatch_json["lods"] = Json::array({
                {{"model", valid.metadata_relative.generic_string()}, {"geometric_error", 0.05}},
                {{"model", valid.metadata_relative.generic_string()}, {"geometric_error", 0.2}},
            });
            expect(write_json(prebaked_fx.metadata_absolute, mismatch_json) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, prebaked_fx.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_json),
                   "prebaked_lods == true with non-empty lods array is rejected");

            mismatch_json = prebaked_fx.metadata;
            mismatch_json["prebaked_lods"] = "true";
            expect(write_json(prebaked_fx.metadata_absolute, mismatch_json) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, prebaked_fx.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_json),
                   "non-boolean prebaked_lods is rejected");

            // v1 binary with prebaked_lods == true must fail with invalid_mesh:
            Fixture v1_with_prebaked = create_fixture(asset_root, "v1_with_prebaked_flag");
            v1_with_prebaked.metadata["prebaked_lods"] = true;
            v1_with_prebaked.metadata["generate_lods"] = false;
            expect(write_json(v1_with_prebaked.metadata_absolute, v1_with_prebaked.metadata) &&
                       has_error(nane::load_cooked_model_asset(
                                     asset_root, v1_with_prebaked.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_mesh),
                   "v1 mesh with prebaked_lods == true is rejected with invalid_mesh");
        }

        // Corrupt v2 LOD record checks & bulk-copy finite vertex check:
        {
            // Restore valid metadata for prebaked_fx
            expect(write_json(prebaked_fx.metadata_absolute, prebaked_fx.metadata),
                   "prebaked metadata restored");
            // Submesh 0 record begins at byte 40:
            // lod_first[4] at 40 + 24 = 64, lod_count[4] at 40 + 40 = 80, lod_error[4] at 40 + 56 = 96.
            const auto write_u32_at = [](std::vector<std::uint8_t>& buf, const std::size_t off, const std::uint32_t v) {
                buf[off + 0U] = static_cast<std::uint8_t>(v & 0xFFU);
                buf[off + 1U] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
                buf[off + 2U] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
                buf[off + 3U] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
            };
            const auto check_corrupt_v2 = [&](const std::size_t offset, const std::uint32_t value, const std::string_view msg) {
                std::vector<std::uint8_t> bad = v2_bytes;
                write_u32_at(bad, offset, value);
                expect(write_bytes(prebaked_fx.mesh_absolute, std::as_bytes(std::span{bad})) &&
                           has_error(nane::load_cooked_model_asset(
                                         asset_root, prebaked_fx.metadata_relative),
                                     CookedModelLoadErrorCode::invalid_mesh),
                       msg);
            };
            check_corrupt_v2(80U + 4U, 4U, "v2 rejects lod_count not divisible by 3");
            check_corrupt_v2(64U + 4U, 25U, "v2 rejects lod_first + lod_count past index buffer");
            check_corrupt_v2(96U + 0U, std::bit_cast<std::uint32_t>(0.1F), "v2 rejects non-zero lod_error[0]");
            check_corrupt_v2(96U + 4U, std::bit_cast<std::uint32_t>(pos_inf), "v2 rejects +inf lod_error when lod_count > 0");
            // Submesh 1 is at 40 + 72 = 112; lod_error[3] is at 112 + 56 + 12 = 180 (lod_count[3] == 0):
            check_corrupt_v2(180U, std::bit_cast<std::uint32_t>(-0.5F), "v2 rejects negative lod_error when lod_count == 0");
            check_corrupt_v2(180U, std::bit_cast<std::uint32_t>(neg_inf), "v2 rejects -inf lod_error when lod_count == 0");
            check_corrupt_v2(180U, std::bit_cast<std::uint32_t>(qnan), "v2 rejects NaN lod_error when lod_count == 0");

            // Bulk-copy vertex finite check in v1:
            Fixture nan_v1 = create_fixture(asset_root, "nan_v1_vertex");
            const std::array<TestVertex, 3U> nan_verts{{
                TestVertex{.position = {0.0F, qnan, 0.0F}},
                TestVertex{},
                TestVertex{},
            }};
            const std::array<std::uint32_t, 3U> nan_idx{0U, 1U, 2U};
            expect(write_bytes(nan_v1.mesh_absolute, make_mesh(nan_verts, nan_idx, one_submesh)) &&
                       has_error(nane::load_cooked_model_asset(asset_root, nan_v1.metadata_relative),
                                 CookedModelLoadErrorCode::invalid_mesh),
                   "bulk-copy v1 parse_mesh rejects non-finite vertex attributes");
        }

        // serialize_prebaked_nanemesh validation failures:
        {
            std::vector<std::uint8_t> tmp_bytes{1U, 2U, 3U};
            std::string tmp_err;

            auto bad_vert = prebaked;
            bad_vert.vertices[0U].normal[1U] = qnan;
            expect(!nane::serialize_prebaked_nanemesh(bad_vert, tmp_bytes, tmp_err) &&
                       tmp_bytes.empty() && !tmp_err.empty(),
                   "serialize_prebaked_nanemesh rejects non-finite vertex");

            auto bad_idx = prebaked;
            bad_idx.indices.back() = 99U;
            expect(!nane::serialize_prebaked_nanemesh(bad_idx, tmp_bytes, tmp_err) &&
                       tmp_bytes.empty() && !tmp_err.empty(),
                   "serialize_prebaked_nanemesh rejects out-of-range index");

            auto bad_lod_mod = prebaked;
            bad_lod_mod.submeshes[0U].lod_count[1U] = 2U;
            expect(!nane::serialize_prebaked_nanemesh(bad_lod_mod, tmp_bytes, tmp_err) &&
                       tmp_bytes.empty() && !tmp_err.empty(),
                   "serialize_prebaked_nanemesh rejects lod_count not divisible by 3");

            auto bad_lod_inf = prebaked;
            bad_lod_inf.submeshes[0U].lod_error[1U] = pos_inf;
            expect(!nane::serialize_prebaked_nanemesh(bad_lod_inf, tmp_bytes, tmp_err) &&
                       tmp_bytes.empty() && !tmp_err.empty(),
                   "serialize_prebaked_nanemesh rejects +inf error on non-empty LOD");

            auto bad_lod0_err = prebaked;
            bad_lod0_err.submeshes[0U].lod_error[0U] = 0.01F;
            expect(!nane::serialize_prebaked_nanemesh(bad_lod0_err, tmp_bytes, tmp_err) &&
                       tmp_bytes.empty() && !tmp_err.empty(),
                   "serialize_prebaked_nanemesh rejects non-zero lod_error[0]");
        }
    }

    if (failures != 0) {
        std::cerr << failures << " cooked model test(s) failed\n";
        return 1;
    }
    std::cout << "All cooked model asset tests passed\n";
    return 0;
}
