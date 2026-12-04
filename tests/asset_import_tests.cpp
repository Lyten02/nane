#include "world_surface.hpp"
#include "open_level.hpp"
#include "png_encoder.hpp"
#include "scene_io.hpp"
#include "cooked_model_asset.hpp"
#include "asset_importer.hpp"
#include "cooked_texture_asset.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
                ("nane_asset_import_tests_" +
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

[[nodiscard]] bool write_text(
    const std::filesystem::path& path,
    const std::string_view text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(
        text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(output);
}

[[nodiscard]] bool write_binary(
    const std::filesystem::path& path,
    const std::span<const std::byte> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(
        reinterpret_cast<const char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

[[nodiscard]] std::vector<std::byte> read_bytes(
    const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        return {};
    }
    const std::streamoff end = input.tellg();
    if (end < 0) {
        return {};
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(end));
    input.seekg(0, std::ios::beg);
    input.read(
        reinterpret_cast<char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    if (!input) {
        return {};
    }
    return bytes;
}

[[nodiscard]] nlohmann::json read_json(
    const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return {};
    }
    try {
        return nlohmann::json::parse(input);
    } catch (const nlohmann::json::exception&) {
        return {};
    }
}

[[nodiscard]] bool has_staging_directory(
    const std::filesystem::path& destination) {
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(
             destination,
             std::filesystem::directory_options::skip_permission_denied,
             error),
         end;
         !error && iterator != end;
         iterator.increment(error)) {
        const std::string name =
            iterator->path().filename().string();
        if (name.starts_with(".nane-import-")) {
            return true;
        }
    }
    return error || false;
}

[[nodiscard]] bool result_has_kind(
    const nane::AssetImportResult& result,
    const nane::ImportedAssetKind kind) {
    return std::any_of(
        result.files.begin(),
        result.files.end(),
        [kind](const nane::ImportedAssetFile& file) {
            return file.kind == kind;
        });
}

[[nodiscard]] std::filesystem::path first_file_of_kind(
    const nane::AssetImportResult& result,
    const nane::ImportedAssetKind kind) {
    const auto found = std::find_if(
        result.files.begin(),
        result.files.end(),
        [kind](const nane::ImportedAssetFile& file) {
            return file.kind == kind;
        });
    return found == result.files.end()
        ? std::filesystem::path{}
        : found->relative_path;
}

[[nodiscard]] bool has_explicit_disabled_subsurface(
    const nlohmann::json& material) {
    const auto pbr = material.find("pbr");
    return pbr != material.end() && pbr->is_object() &&
        pbr->contains("subsurface_profile") &&
        pbr->at("subsurface_profile").is_string() &&
        pbr->at("subsurface_profile").get_ref<const std::string&>() == "none" &&
        pbr->contains("subsurface_strength") &&
        pbr->at("subsurface_strength").is_number() &&
        pbr->at("subsurface_strength").get<float>() == 0.0F;
}

} // namespace

int main() {
    using nane::AssetImportErrorCode;
    using nane::AssetSourceKind;
    using nane::ImportedAssetKind;

    TemporaryDirectory temporary;
    expect(
        !temporary.path().empty(),
        "temporary test directory is created");
    if (temporary.path().empty()) {
        return 1;
    }

    const std::filesystem::path source_root =
        temporary.path() / "source";
    const std::filesystem::path asset_root =
        temporary.path() / "assets";
    const std::filesystem::path import_root =
        asset_root / "imported";
    std::error_code filesystem_error;
    std::filesystem::create_directories(
        source_root, filesystem_error);
    std::filesystem::create_directories(
        import_root, filesystem_error);
    {
        // A partial tile across the 64-cell boundary and two heights one R16 unit apart.
        constexpr unsigned width = 67, height = 3;
        std::vector<std::uint8_t> gray(width * height * 2);
        for (unsigned i = 0; i < width * height; ++i) {
            gray[i * 2] = 128;
            gray[i * 2 + 1] = static_cast<std::uint8_t>(i % width);
        }
        const auto png = nane::encode_png_gray16(gray, width, height);
        nane::OpenLevelSettings settings{.name = "precision",
                                        .heightmap = source_root / "heights.png",
                                        .width_m = 660.F,
                                        .relief_m = 1000.F};
        expect(png && write_binary(settings.heightmap, std::as_bytes(std::span(png.bytes))),
               "write grayscale PNG");
        std::filesystem::path scene_path;
        std::string error;
        const bool generated = nane::generate_open_level(asset_root, settings, scene_path, error);
        expect(generated, "generate level from 16-bit heightmap: " + error);
        if (generated) {
            const std::filesystem::path package = "landscapes/level_precision";
            nane::SceneDocument scene;
            expect(nane::load_scene_file(asset_root / scene_path, scene, error) &&
                       scene.startup_camera_pose() && scene.colliders().size() == 2,
                   "reopen generated scene and per-tile colliders");
            expect(read_bytes(asset_root / package / "heightmap.png") == read_bytes(settings.heightmap),
                   "heightmap round trip preserves all 16 bits");
            const auto a = nane::load_cooked_model_asset(asset_root, package / "tile_0_0.naneasset.json");
            const auto b = nane::load_cooked_model_asset(asset_root, package / "tile_1_0.naneasset.json");
            expect(a && b, "both tiles load through runtime asset path");
            if (a && b) {
                expect(a->prebaked_lods && a->collision.triangle_indices.size() == 64 * 2 * 6 &&
                           b->collision.triangle_indices.size() == 2 * 2 * 6,
                       "full collision coverage on partial tiles");
                const auto& material = a->materials.at(0);
                expect(material.landscape_detail_texture && material.base_color_texture &&
                           (material.coverage & nane::material_landscape_detail_bit), "landscape material loads");
                if (material.landscape_detail_texture && material.base_color_texture) {
                    const auto detail = nane::load_cooked_texture_asset(asset_root, *material.landscape_detail_texture);
                    const auto overview = nane::load_cooked_texture_asset(asset_root, *material.base_color_texture);
                    expect(detail && overview && !detail->clamp_to_edge && overview->clamp_to_edge &&
                           overview->pixel_format == nane::CookedTexturePixelFormat::bc7_unorm &&
                           overview->mip_levels > 1, "tiled detail and non-repeating BC7 overview with mips");
                }
                unsigned seam_vertices = 0;
                for (const auto& vertex : b->vertices) {
                    if (vertex.position[0] != 310.F)
                        continue;
                    ++seam_vertices;
                    expect(std::ranges::any_of(a->vertices,
                                               [&](const auto& other) {
                                                   return other.position == vertex.position &&
                                                          other.normal == vertex.normal &&
                                                          other.texcoord == vertex.texcoord;
                                               }),
                           "shared tile position, normal and atlas UV");
                }
                expect(seam_vertices == 3, "three shared edge samples");
            }
            expect(!nane::generate_open_level(asset_root, settings, scene_path, error),
                   "existing level is preserved");
        }
        settings.name = "bad_fade";
        settings.fade_end_m = settings.fade_start_m;
        expect(!nane::generate_open_level(asset_root, settings, scene_path, error) &&
                   !std::filesystem::exists(asset_root / "scenes/level_bad_fade.scene.json"),
               "reject empty fade interval");
        settings.name = "bad_texture";
        settings.fade_end_m += 100;
        settings.overview = source_root / "missing.png";
        expect(!nane::generate_open_level(asset_root, settings, scene_path, error) &&
                   !std::filesystem::exists(asset_root / "landscapes/level_bad_texture"),
               "failed bake rolls back assets");
    }
    {
        const std::array<std::uint8_t,12> magic{0xab,'K','T','X',' ','2','0',0xbb,13,10,26,10};
        std::array<std::uint8_t,160> bytes{};
        std::copy(magic.begin(),magic.end(),bytes.begin());
        auto field = [&](std::size_t offset, std::uint32_t value) {
            std::memcpy(bytes.data()+offset,&value,sizeof(value));
        };
        field(12,132); field(16,1); field(20,4); field(24,4); field(36,1); field(40,1);
        field(48,104); field(52,44); field(80,152); field(88,8); field(96,8);
        field(104,44); field(112,(40U<<16)|2U); field(116,128U|(1U<<8)|(2U<<16));
        field(120,0x0303); field(124,8); field(132,63U<<16); field(144,0xffffffffU);
        const auto source = source_root / "native.ktx2";
        expect(write_binary(source,std::as_bytes(std::span(bytes))), "write BC1 sRGB import fixture");
        const auto imported = nane::import_asset(source,{.asset_root = asset_root});
        expect(static_cast<bool>(imported), "import KTX2 from the native asset importer");
        if (imported) {
            const auto texture = nane::load_cooked_texture_asset(asset_root,imported->primary_asset);
            expect(texture && texture->color_space == nane::CookedTextureColorSpace::srgb &&
                texture->pixel_format == nane::CookedTexturePixelFormat::bc1_rgb, "standalone KTX2 inherits native sRGB format");
        }
    }
    {
        nane::TerrainCanvas patch;
        patch.brush(16, 16, 5, 3, -1);
        patch.brush(16, 16, 5, 0, 2);
        std::string model, error;
        expect(nane::bake_world_surface(asset_root, patch, nullptr, 1, false, model, error), "bake terrain: " + error);
        nane::TerrainCanvas reopened;
        expect(nane::load_terrain_canvas(asset_root, model, reopened, error) &&
            reopened.heights == patch.heights && reopened.layers == patch.layers, "reopen painted and sculpted terrain: " + error);
        const nane::SplineComponent spline{};
        expect(nane::bake_world_surface(asset_root, patch, &spline, 4, true, model, error), "bake river spline: " + error);
    }
    expect(
        !filesystem_error,
        "source and destination directories are created");

    expect(
        nane::asset_source_is_supported("Packed.KTX2") &&
            nane::classify_asset_source("MODEL.FBX") ==
                AssetSourceKind::model_fbx &&
            nane::classify_asset_source("mesh.obj") ==
                AssetSourceKind::model_obj &&
            nane::classify_asset_source("scene.gltf") ==
                AssetSourceKind::model_gltf &&
            nane::classify_asset_source("scene.GLB") ==
                AssetSourceKind::model_glb &&
            nane::classify_asset_source("mesh.dae") ==
                AssetSourceKind::model_collada &&
            nane::classify_asset_source("scan.ply") ==
                AssetSourceKind::model_ply &&
            nane::classify_asset_source("solid.stl") ==
                AssetSourceKind::model_stl &&
            nane::classify_asset_source("legacy.3DS") ==
                AssetSourceKind::model_3ds &&
            nane::classify_asset_source("albedo.JpEg") ==
                AssetSourceKind::image &&
            nane::classify_asset_source("readme.txt") ==
                AssetSourceKind::unsupported,
        "asset source classification is case-insensitive and bounded");
    expect(
        nane::asset_source_is_supported("normal.dds") &&
            nane::asset_source_is_supported("environment.EXR") &&
            !nane::asset_source_is_supported("archive.zip"),
        "supported extensions match the import API");

    nane::ImportAssetOptions options{
        .asset_root = asset_root,
        .destination_directory = "imported",
    };

    const std::filesystem::path image_source =
        source_root / "Painted Texture.PNG";
    constexpr std::string_view image_payload =
        "copy-only image payload";
    expect(
        write_text(image_source, image_payload),
        "image source is authored");
    const auto image_import =
        nane::import_asset(image_source, options);
    if (!image_import) {
        std::cerr
            << "image import error: "
            << image_import.error().message << " ["
            << image_import.error().path.string() << "]\n";
    }
    expect(
        static_cast<bool>(image_import),
        "image import succeeds without a decoder");
    if (image_import) {
        expect(
            image_import->source_kind == AssetSourceKind::image &&
                image_import->primary_asset ==
                    std::filesystem::path(
                        "imported/Painted_Texture/"
                        "Painted_Texture.nanetexture.json") &&
                result_has_kind(
                    *image_import, ImportedAssetKind::source) &&
                result_has_kind(
                    *image_import, ImportedAssetKind::texture),
            "image import returns stable relative asset paths");
        const std::filesystem::path copied_relative =
            first_file_of_kind(
                *image_import, ImportedAssetKind::source);
        expect(
            read_bytes(asset_root / copied_relative) ==
                read_bytes(image_source),
            "image import preserves exact source bytes");
        const nlohmann::json metadata =
            read_json(asset_root / image_import->primary_asset);
        expect(
            metadata.value("kind", std::string{}) == "texture" &&
                metadata.value(
                    "source_format", std::string{}) == "png" &&
                metadata.value(
                    "decode", std::string{}) == "deferred",
            "image metadata records deferred decode");
    }

    const auto duplicate_image =
        nane::import_asset(image_source, options);
    expect(
        !duplicate_image &&
            duplicate_image.error().code ==
                AssetImportErrorCode::destination_exists &&
            !has_staging_directory(import_root),
        "duplicate import is rejected without staging residue");

    const std::filesystem::path escaping_source =
        source_root / "escape.png";
    expect(
        write_text(escaping_source, "escape"),
        "path-escape source is authored");
    nane::ImportAssetOptions escaping_options = options;
    escaping_options.destination_directory = "../outside";
    const auto escaping_import =
        nane::import_asset(escaping_source, escaping_options);
    expect(
        !escaping_import &&
            escaping_import.error().code ==
                AssetImportErrorCode::invalid_destination &&
            !std::filesystem::exists(
                temporary.path() / "outside" / "escape"),
        "destination traversal is rejected");

    const std::filesystem::path limited_source =
        source_root / "limited.png";
    expect(
        write_text(limited_source, "payload exceeds four bytes"),
        "limited source is authored");
    nane::ImportAssetOptions limited_options = options;
    limited_options.maximum_source_file_bytes = 4U;
    const auto limited_import =
        nane::import_asset(limited_source, limited_options);
    expect(
        !limited_import &&
            limited_import.error().code ==
                AssetImportErrorCode::source_too_large &&
            !std::filesystem::exists(import_root / "limited") &&
            !has_staging_directory(import_root),
        "source size limit fails transactionally");

    const std::filesystem::path unsupported_source =
        source_root / "unsupported.txt";
    expect(
        write_text(unsupported_source, "unsupported"),
        "unsupported source is authored");
    const auto unsupported_import =
        nane::import_asset(unsupported_source, options);
    expect(
        !unsupported_import &&
            unsupported_import.error().code ==
                AssetImportErrorCode::unsupported_format,
        "unsupported source fails before staging");

    const std::filesystem::path invalid_model =
        source_root / "broken.obj";
    expect(
        write_text(invalid_model, "this is not an OBJ mesh\n"),
        "invalid model source is authored");
    const auto invalid_model_import =
        nane::import_asset(invalid_model, options);
    expect(
        !invalid_model_import &&
            !std::filesystem::exists(import_root / "broken") &&
            !has_staging_directory(import_root),
        "decoder failure removes all staged model files");

    const std::filesystem::path material_source =
        source_root / "triangle.mtl";
    constexpr std::string_view material_text =
        "newmtl Painted\n"
        "Kd 0.25 0.50 0.75\n"
        "d 0.80\n"
        "Ns 64.0\n";
    const std::filesystem::path model_source =
        source_root / "triangle.obj";
    constexpr std::string_view model_text =
        "mtllib triangle.mtl\n"
        "o AuthoredTriangle\n"
        "v 0.0 0.0 0.0\n"
        "v 1.0 0.0 0.0\n"
        "v 0.0 1.0 0.0\n"
        "vt 0.0 0.0\n"
        "vt 1.0 0.0\n"
        "vt 0.0 1.0\n"
        "vn 0.0 0.0 1.0\n"
        "usemtl Painted\n"
        "f 1/1/1 2/2/1 3/3/1\n";
    expect(
        write_text(material_source, material_text) &&
            write_text(model_source, model_text),
        "authored OBJ and MTL fixtures are written");

    const auto model_import =
        nane::import_asset(model_source, options);
    if (!model_import) {
        std::cerr
            << "OBJ import error: "
            << model_import.error().message << " ["
            << model_import.error().path.string() << "]\n";
    }
    expect(
        static_cast<bool>(model_import),
        "authored OBJ and MTL import succeeds");
    if (model_import) {
        expect(
            model_import->source_kind ==
                    AssetSourceKind::model_obj &&
                result_has_kind(
                    *model_import, ImportedAssetKind::model) &&
                result_has_kind(
                    *model_import, ImportedAssetKind::mesh_binary) &&
                result_has_kind(
                    *model_import, ImportedAssetKind::material) &&
                result_has_kind(
                    *model_import, ImportedAssetKind::source),
            "OBJ produces model, mesh, material, and source assets");
        const nlohmann::json model_metadata =
            read_json(asset_root / model_import->primary_asset);
        expect(
            model_metadata.value(
                "kind", std::string{}) == "model" &&
                model_metadata["geometry"].value(
                    "vertex_count", 0U) == 3U &&
                model_metadata["geometry"].value(
                    "index_count", 0U) == 3U &&
                !model_metadata["materials"].empty() &&
                !model_metadata["submeshes"].empty() &&
                model_metadata.contains("collision") &&
                model_metadata["collision"].contains("local_bounds") &&
                model_metadata["collision"].contains("boxes") &&
                model_metadata["collision"].contains("convex_hull_vertices") &&
                !model_metadata["collision"]["convex_hull_vertices"].empty(),
            "normalized OBJ metadata preserves geometry, material slots, and cooked collision proxies");

        bool painted_material_found = false;
        for (const nane::ImportedAssetFile& file :
             model_import->files) {
            if (file.kind != ImportedAssetKind::material) {
                continue;
            }
            const nlohmann::json material =
                read_json(asset_root / file.relative_path);
            if (material.value(
                    "name", std::string{}) != "Painted") {
                continue;
            }
            const auto& base_color =
                material["pbr"]["base_color"];
            const float roughness =
                material["pbr"].value("roughness", 1.0F);
            painted_material_found =
                base_color.is_array() &&
                base_color.size() == 4U &&
                base_color.at(0U).get<float>() == 0.25F &&
                base_color.at(1U).get<float>() == 0.50F &&
                base_color.at(2U).get<float>() == 0.75F &&
                base_color.at(3U).get<float>() == 0.80F &&
                std::abs(
                    roughness -
                    std::sqrt(2.0F / 66.0F)) < 0.0001F;
            expect(material["pbr"].value("ior", 0.0F) == 1.5F &&
                       material["pbr"].value("model", std::string{}) == "standard" &&
                       has_explicit_disabled_subsurface(material),
                   "legacy OBJ retains explicit standard and disabled-subsurface defaults");
        }
        expect(
            painted_material_found,
            "OBJ MTL is emitted as a separate authored material asset");
    }

    // Preserve the legacy contract even when OBJ Ni is authored: Assimp's
    // default and an authored Ni=1.0 cannot be distinguished in its material API.
    const auto legacy_ior_source = source_root / "legacy_ior.obj";
    expect(write_text(material_source, std::string(material_text) + "Ni 2.4\n") &&
               write_text(legacy_ior_source, model_text),
           "legacy OBJ authored IOR fixture written");
    const auto legacy_ior_import = nane::import_asset(legacy_ior_source, options);
    expect(static_cast<bool>(legacy_ior_import), "legacy OBJ with authored Ni still imports");
    if (legacy_ior_import) {
        bool found = false;
        for (const auto& file : legacy_ior_import->files) {
            if (file.kind != ImportedAssetKind::material) continue;
            const auto material = read_json(asset_root / file.relative_path);
            if (material.value("name", std::string{}) != "Painted") continue;
            found = true;
            expect(material["pbr"].value("ior", 0.0F) == 1.5F,
                   "legacy formats retain IOR 1.5 until explicit provenance support exists");
        }
        expect(found, "legacy authored Ni fixture has its expected material");
    }

    const std::filesystem::path gltf_buffer_source =
        source_root / "portable_triangle.bin";
    std::array<std::byte, 42U> gltf_buffer{};
    constexpr std::array<float, 9U> gltf_positions{
        0.0F, 0.0F, 0.0F,
        1.0F, 0.0F, 0.0F,
        0.0F, 1.0F, 0.0F,
    };
    constexpr std::array<std::uint16_t, 3U> gltf_indices{0U, 1U, 2U};
    std::memcpy(
        gltf_buffer.data(),
        gltf_positions.data(),
        sizeof(gltf_positions));
    std::memcpy(
        gltf_buffer.data() + sizeof(gltf_positions),
        gltf_indices.data(),
        sizeof(gltf_indices));
    const std::filesystem::path gltf_source =
        source_root / "portable_triangle.gltf";
    constexpr std::string_view gltf_text = R"json({
  "asset": {"version": "2.0"},
  "buffers": [{"uri": "portable_triangle.bin", "byteLength": 42}],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962},
    {"buffer": 0, "byteOffset": 36, "byteLength": 6, "target": 34963}
  ],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
  "nodes": [{"mesh": 0}],
  "scenes": [{"nodes": [0]}],
  "scene": 0
})json";
    expect(
        write_binary(gltf_buffer_source, gltf_buffer) &&
            write_text(gltf_source, gltf_text),
        "authored glTF and external buffer fixtures are written");
    const auto gltf_import = nane::import_asset(gltf_source, options);
    if (!gltf_import) {
        std::cerr
            << "glTF import error: "
            << gltf_import.error().message << " ["
            << gltf_import.error().path.string() << "]\n";
    }
    expect(
        gltf_import &&
            gltf_import->source_kind == AssetSourceKind::model_gltf &&
            result_has_kind(*gltf_import, ImportedAssetKind::model) &&
            std::count_if(
                gltf_import->files.begin(),
                gltf_import->files.end(),
                [](const nane::ImportedAssetFile& file) {
                    return file.kind == ImportedAssetKind::source;
                }) == 2,
        "glTF with a sandboxed external buffer imports transactionally");

    {
        using Json = nlohmann::json;
        auto optical = Json::parse(gltf_text);
        optical["extensionsUsed"] = {"KHR_materials_ior"};
        optical["materials"] = {{{"name", "Optical"}, {"extensions", {
            {"KHR_materials_ior", {{"ior", 1.7654321F}}}}}}};
        optical["meshes"][0]["primitives"][0]["material"] = 0;
        const auto write_optical_source = [&](const std::filesystem::path& source, Json document) {
            if (source.extension() == ".gltf") return write_text(source, document.dump());
            document["buffers"][0].erase("uri");
            auto json_text = document.dump();
            while (json_text.size() % 4 != 0) json_text.push_back(' ');
            std::vector<std::byte> binary(gltf_buffer.begin(), gltf_buffer.end());
            while (binary.size() % 4 != 0) binary.push_back(std::byte{});
            std::vector<std::byte> container;
            const auto append_u32 = [&](std::uint32_t value) {
                for (unsigned shift = 0; shift < 32; shift += 8) {
                    container.push_back(static_cast<std::byte>((value >> shift) & 255U));
                }
            };
            append_u32(0x46546C67U);
            append_u32(2);
            append_u32(static_cast<std::uint32_t>(28 + json_text.size() + binary.size()));
            append_u32(static_cast<std::uint32_t>(json_text.size()));
            append_u32(0x4E4F534AU);
            for (const char value : json_text) container.push_back(static_cast<std::byte>(value));
            append_u32(static_cast<std::uint32_t>(binary.size()));
            append_u32(0x004E4942U);
            container.insert(container.end(), binary.begin(), binary.end());
            return write_binary(source, container);
        };
        const auto check_optical_import = [&](const auto& result, float expected_ior,
                                               std::string_view expected_model) {
            expect(static_cast<bool>(result), "authored glTF optical material imports");
            if (!result) {
                std::cerr << result.error().message << '\n';
                return;
            }
            bool found = false;
            for (const auto& file : result->files) {
                if (file.kind != ImportedAssetKind::material) continue;
                const auto material = read_json(asset_root / file.relative_path);
                if (material.value("name", std::string{}) != "Optical") continue;
                found = true;
                expect(material["pbr"].value("ior", 0.0F) == expected_ior &&
                           material["pbr"].value("model", std::string{}) == expected_model &&
                           has_explicit_disabled_subsurface(material),
                       "glTF/GLB optical fields survive cooking without inferred subsurface data");
            }
            expect(found, "authored optical material is present in cooked output");
        };
        std::size_t fixture_index = 0;
        for (const char* extension : {".gltf", ".glb"}) {
            const auto next_source = [&] {
                return source_root / ("optical_" + std::to_string(fixture_index++) + extension);
            };
            for (const float ior : {1.0F, 1.7654321F, std::numeric_limits<float>::max()}) {
                optical["materials"][0]["extensions"]["KHR_materials_ior"]["ior"] = ior;
                const auto source = next_source();
                expect(write_optical_source(source, optical), "optical import fixture written");
                check_optical_import(nane::import_asset(source, options), ior, "standard");
            }
            auto default_ior = optical;
            default_ior["materials"][0]["extensions"]["KHR_materials_ior"].erase("ior");
            const auto default_source = next_source();
            expect(write_optical_source(default_source, default_ior), "default IOR extension fixture written");
            check_optical_import(nane::import_asset(default_source, options), 1.5F, "standard");
            auto unlit_only = optical;
            unlit_only["materials"][0]["extensions"].erase("KHR_materials_ior");
            unlit_only["materials"][0]["extensions"]["KHR_materials_unlit"] = Json::object();
            unlit_only["extensionsUsed"] = {"KHR_materials_unlit"};
            const auto unlit_source = next_source();
            expect(write_optical_source(unlit_source, unlit_only), "independent unlit extension fixture written");
            check_optical_import(nane::import_asset(unlit_source, options), 1.5F, "unlit");

            auto standard = optical;
            standard["materials"][0]["extensions"]["KHR_materials_ior"]["ior"] = 2.417123F;
            standard["extensionsUsed"] = {"KHR_materials_ior"};
            const auto standard_source = next_source();
            expect(write_optical_source(standard_source, standard), "standard IOR fixture written");
            check_optical_import(nane::import_asset(standard_source, options), 2.417123F, "standard");

            auto legacy = optical;
            legacy["materials"][0].erase("extensions");
            legacy.erase("extensionsUsed");
            const auto legacy_source = next_source();
            expect(write_optical_source(legacy_source, legacy), "legacy glTF material fixture written");
            check_optical_import(nane::import_asset(legacy_source, options), 1.5F, "standard");

            auto separate_materials = standard;
            separate_materials["extensionsUsed"].push_back("KHR_materials_unlit");
            auto second_material = unlit_only["materials"][0];
            second_material["name"] = "Unlit";
            separate_materials["materials"].push_back(std::move(second_material));
            auto second_primitive = separate_materials["meshes"][0]["primitives"][0];
            second_primitive["material"] = 1;
            separate_materials["meshes"][0]["primitives"].push_back(std::move(second_primitive));
            const auto separate_source = next_source();
            expect(write_optical_source(separate_source, separate_materials),
                   "separate IOR and unlit materials fixture written");
            check_optical_import(nane::import_asset(separate_source, options), 2.417123F, "standard");

            for (const char* excluded : {"KHR_materials_unlit", "KHR_materials_pbrSpecularGlossiness"}) {
                auto incompatible = standard;
                incompatible["extensionsUsed"].push_back(excluded);
                incompatible["materials"][0]["extensions"][excluded] = Json::object();
                const auto source = next_source();
                expect(write_optical_source(source, incompatible), "incompatible glTF extensions fixture written");
                const auto result = nane::import_asset(source, options);
                expect(!result && result.error().code == nane::AssetImportErrorCode::invalid_asset_data &&
                           result.error().message.find("KHR_materials_ior") != std::string::npos &&
                           result.error().message.find(excluded) != std::string::npos &&
                           !std::filesystem::exists(import_root / source.stem()) &&
                           !has_staging_directory(import_root),
                       "glTF/GLB rejects IOR exclusions transactionally with both extension names");
            }

            const std::array invalid_iors{Json(0), Json(-1), Json(.999999999), Json(1.0e39),
                Json(nullptr), Json(true), Json("1.5"), Json::array({1.5}), Json::object()};
            for (const auto& ior : invalid_iors) {
                auto invalid = optical;
                invalid["materials"][0]["extensions"]["KHR_materials_ior"]["ior"] = ior;
                const auto source = next_source();
                expect(write_optical_source(source, invalid), "invalid glTF IOR fixture written");
                const auto result = nane::import_asset(source, options);
                expect(!result && result.error().code == nane::AssetImportErrorCode::invalid_asset_data &&
                           !std::filesystem::exists(import_root / source.stem()) &&
                           !has_staging_directory(import_root),
                       "glTF/GLB rejects invalid IOR before Assimp can replace it with defaults");
                if (ior == Json(0)) {
                    expect(!result && result.error().message.find("IOR 0") != std::string::npos,
                           "unsupported glTF zero-IOR compatibility mode has a specific diagnostic");
                }
            }
            for (const char* name : {"KHR_materials_ior", "KHR_materials_unlit"}) {
                auto malformed = std::string_view(name) == "KHR_materials_ior" ? optical : unlit_only;
                malformed["materials"][0]["extensions"][name] = true;
                const auto source = next_source();
                expect(write_optical_source(source, malformed), "malformed optical extension fixture written");
                const auto result = nane::import_asset(source, options);
                expect(!result && result.error().code == nane::AssetImportErrorCode::invalid_asset_data &&
                           !has_staging_directory(import_root),
                       "glTF/GLB optical extensions must be objects");
            }
            auto undeclared = optical;
            undeclared.erase("extensionsUsed");
            const auto undeclared_source = next_source();
            expect(write_optical_source(undeclared_source, undeclared), "undeclared extension fixture written");
            const auto undeclared_result = nane::import_asset(undeclared_source, options);
            expect(!undeclared_result &&
                       undeclared_result.error().code == nane::AssetImportErrorCode::invalid_asset_data &&
                       !has_staging_directory(import_root),
                   "undeclared optical extensions cannot silently fall back to Assimp defaults");
        }
        const auto valid_container_source = source_root / "optical_container.glb";
        expect(write_optical_source(valid_container_source, optical), "GLB bounds fixture written");
        const auto container_bytes = read_bytes(valid_container_source);
        expect(container_bytes.size() >= 20, "GLB bounds fixture contains the complete header");
        if (container_bytes.size() >= 20) {
            for (const bool truncate : {false, true}) {
                auto malformed = container_bytes;
                if (truncate) {
                    malformed.resize(19);
                } else {
                    // Advertise a JSON payload well outside the copied source,
                    // while retaining the valid outer header and actual length.
                    for (std::size_t byte = 12; byte < 16; ++byte) {
                        malformed[byte] = std::byte{0xFF};
                    }
                    malformed[12] = std::byte{0xFC};
                }
                const auto source = source_root /
                    (truncate ? "truncated_optical.glb" : "oversized_optical_json.glb");
                expect(write_binary(source, malformed), "invalid GLB container fixture written");
                const auto result = nane::import_asset(source, options);
                expect(!result && result.error().code == nane::AssetImportErrorCode::invalid_asset_data &&
                           result.error().message.find("GLB header") != std::string::npos &&
                           !has_staging_directory(import_root),
                       "GLB JSON preflight rejects truncated and oversized chunks before allocation");
            }
        }
    }

    // glTF exports one image for both channels; Assimp exposes three aliases.
    // Check both external .gltf and the embedded GLB path used by Blender.
    auto packed_gltf = nlohmann::json::parse(gltf_text);
    packed_gltf["images"] = {{{"uri", "Painted Texture.PNG"}}};
    packed_gltf["textures"] = {{{"source", 0}}};
    packed_gltf["materials"] = {{{"name", "Packed"}, {"pbrMetallicRoughness", {
        {"metallicFactor", 0.8}, {"roughnessFactor", 0.6},
        {"metallicRoughnessTexture", {{"index", 0}}}}}}};
    packed_gltf["meshes"][0]["primitives"][0]["material"] = 0;
    packed_gltf["materials"][0]["alphaMode"] = "MASK";
    packed_gltf["materials"][0]["alphaCutoff"] = 0.25;
    packed_gltf["materials"][0]["doubleSided"] = true;
    const auto check_packed_import = [&](const auto &result) {
        expect(static_cast<bool>(result), "packed PBR model imports");
        if (!result) {
            std::cerr << result.error().message << '\n';
            return;
        }
        std::size_t texture_count = 0;
        bool found_packed = false;
        for (const auto &file : result->files) {
            if (file.kind == ImportedAssetKind::texture) {
                ++texture_count;
                const auto metadata = read_json(asset_root / file.relative_path);
                expect(metadata.value("usage", std::string{}) == "metallic_roughness" &&
                           metadata.value("color_space", std::string{}) == "linear",
                       "packed import has explicit linear glTF channel semantic");
            }
            if (file.kind == ImportedAssetKind::material) {
                const auto metadata = read_json(asset_root / file.relative_path);
                const auto &textures = metadata.at("textures");
                if (textures.contains("metallic_roughness")) {
                    found_packed = true;
                    expect(metadata.value("alpha_mode", std::string{}) == "mask" &&
                               metadata.value("double_sided", false) &&
                               std::abs(metadata.value("alpha_cutoff", 0.0F) - 0.25F) < 0.0001F,
                           "glTF masked two-sided material imports coverage and cutoff");
                    expect(textures.size() == 1 &&
                               std::abs(metadata["pbr"]["metallic"].template get<float>() - 0.8F) < 0.0001F &&
                               std::abs(metadata["pbr"]["roughness"].template get<float>() - 0.6F) < 0.0001F,
                           "packed aliases deduplicate while preserving multiplicative factors");
                }
            }
        }
        expect(found_packed && texture_count == 1, "one packed image produces one cooked texture");
    };
    const auto packed_source = source_root / "packed_triangle.gltf";
    expect(write_text(packed_source, packed_gltf.dump()), "packed glTF fixture written");
    check_packed_import(nane::import_asset(packed_source, options));

    std::vector<std::byte> packed_buffer(gltf_buffer.begin(), gltf_buffer.end());
    while (packed_buffer.size() % 4 != 0) packed_buffer.push_back(std::byte{});
    const auto image_offset = packed_buffer.size();
    const auto image_bytes = read_bytes(image_source);
    packed_buffer.insert(packed_buffer.end(), image_bytes.begin(), image_bytes.end());
    packed_gltf["buffers"][0].erase("uri");
    packed_gltf["buffers"][0]["byteLength"] = packed_buffer.size();
    packed_gltf["bufferViews"].push_back({{"buffer", 0}, {"byteOffset", image_offset},
                                         {"byteLength", image_bytes.size()}});
    packed_gltf["images"] = {{{"bufferView", 2}, {"mimeType", "image/png"}}};
    auto packed_json = packed_gltf.dump();
    while (packed_json.size() % 4 != 0) packed_json.push_back(' ');
    while (packed_buffer.size() % 4 != 0) packed_buffer.push_back(std::byte{});
    std::vector<std::byte> glb;
    const auto append_u32 = [&](std::uint32_t value) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            glb.push_back(static_cast<std::byte>((value >> shift) & 255U));
    };
    append_u32(0x46546C67U);
    append_u32(2);
    append_u32(static_cast<std::uint32_t>(28 + packed_json.size() + packed_buffer.size()));
    append_u32(static_cast<std::uint32_t>(packed_json.size()));
    append_u32(0x4E4F534AU);
    for (const char value : packed_json) glb.push_back(static_cast<std::byte>(value));
    append_u32(static_cast<std::uint32_t>(packed_buffer.size()));
    append_u32(0x004E4942U);
    glb.insert(glb.end(), packed_buffer.begin(), packed_buffer.end());
    const auto packed_glb_source = source_root / "embedded_packed_triangle.glb";
    expect(write_binary(packed_glb_source, glb), "packed GLB fixture written");
    check_packed_import(nane::import_asset(packed_glb_source, options));

    const std::filesystem::path fallback_material_source =
        source_root / "fallback.mtl";
    const std::filesystem::path fallback_model_source =
        source_root / "fallback.obj";
    constexpr std::string_view fallback_model_text =
        "mtllib unavailable.mtl\n"
        "o FallbackTriangle\n"
        "v 0.0 0.0 0.0\n"
        "v 1.0 0.0 0.0\n"
        "v 0.0 1.0 0.0\n"
        "usemtl Painted\n"
        "f 1 2 3\n";
    expect(
        write_text(fallback_material_source, material_text) &&
            write_text(fallback_model_source, fallback_model_text),
        "OBJ stem MTL fallback fixture is authored");
    const auto fallback_model_import =
        nane::import_asset(fallback_model_source, options);
    bool fallback_material_copied = false;
    bool fallback_authored_material_found = false;
    if (fallback_model_import) {
        for (const nane::ImportedAssetFile& file :
             fallback_model_import->files) {
            if (file.kind == ImportedAssetKind::source &&
                file.relative_path.filename() == "fallback.mtl") {
                fallback_material_copied = true;
            }
            if (file.kind != ImportedAssetKind::material) {
                continue;
            }
            const nlohmann::json material =
                read_json(asset_root / file.relative_path);
            fallback_authored_material_found =
                material.value("name", std::string{}) == "Painted" &&
                std::abs(
                    material["pbr"].value("roughness", 1.0F) -
                    std::sqrt(2.0F / 66.0F)) < 0.0001F;
        }
    }
    expect(
        static_cast<bool>(fallback_model_import) &&
            fallback_material_copied &&
            fallback_authored_material_found &&
            !fallback_model_import->warnings.empty(),
        "missing declared OBJ library uses the Assimp stem MTL fallback");

    const std::filesystem::path missing_texture_material =
        source_root / "missing_texture.mtl";
    constexpr std::string_view missing_texture_material_text =
        "newmtl MissingTextureMaterial\n"
        "Kd 0.10 0.20 0.30\n"
        "map_Kd textures/not_exported.png\n";
    const std::filesystem::path missing_texture_model =
        source_root / "missing_texture.obj";
    constexpr std::string_view missing_texture_model_text =
        "mtllib missing_texture.mtl\n"
        "o MissingTextureTriangle\n"
        "v 0.0 0.0 0.0\n"
        "v 1.0 0.0 0.0\n"
        "v 0.0 1.0 0.0\n"
        "usemtl MissingTextureMaterial\n"
        "f 1 2 3\n";
    expect(
        write_text(
            missing_texture_material,
            missing_texture_material_text) &&
            write_text(
                missing_texture_model,
                missing_texture_model_text),
        "OBJ with a missing optional texture is authored");
    const auto missing_texture_import =
        nane::import_asset(missing_texture_model, options);
    if (!missing_texture_import) {
        std::cerr
            << "missing texture import error: "
            << missing_texture_import.error().message << " ["
            << missing_texture_import.error().path.string() << "]\n";
    }
    expect(
        static_cast<bool>(missing_texture_import) &&
            !missing_texture_import->warnings.empty() &&
            !result_has_kind(
                *missing_texture_import,
                ImportedAssetKind::texture),
        "missing optional texture keeps geometry and reports a warning");

    const std::filesystem::path limited_model_source =
        source_root / "limited_model.obj";
    expect(
        write_text(limited_model_source, model_text),
        "limited model fixture is authored");
    nane::ImportAssetOptions model_limit_options = options;
    model_limit_options.maximum_model_vertices = 2U;
    const auto model_limit_import =
        nane::import_asset(
            limited_model_source, model_limit_options);
    expect(
        !model_limit_import &&
            model_limit_import.error().code ==
                AssetImportErrorCode::asset_too_complex &&
            !std::filesystem::exists(
                import_root / "limited_model") &&
            !has_staging_directory(import_root),
        "model complexity limit fails transactionally");

    // Authored directly for this test. It contains one mesh and one material
    // object in the FBX itself, with no external MTL or texture dependency.
    constexpr std::string_view ascii_fbx =
        "; FBX 7.4.0 project file\n"
        "FBXHeaderExtension:  {\n"
        "    FBXHeaderVersion: 1003\n"
        "    FBXVersion: 7400\n"
        "    Creator: \"nane authored asset import test\"\n"
        "}\n"
        "GlobalSettings:  {\n"
        "    Version: 1000\n"
        "    Properties70:  {\n"
        "        P: \"UpAxis\", \"int\", \"Integer\", \"\",1\n"
        "        P: \"UpAxisSign\", \"int\", \"Integer\", \"\",1\n"
        "        P: \"FrontAxis\", \"int\", \"Integer\", \"\",2\n"
        "        P: \"FrontAxisSign\", \"int\", \"Integer\", \"\",-1\n"
        "        P: \"CoordAxis\", \"int\", \"Integer\", \"\",0\n"
        "        P: \"CoordAxisSign\", \"int\", \"Integer\", \"\",1\n"
        "        P: \"UnitScaleFactor\", \"double\", \"Number\", \"\",1\n"
        "    }\n"
        "}\n"
        "Documents:  {\n"
        "    Count: 1\n"
        "    Document: 1, \"Scene\", \"Scene\" {\n"
        "        Properties70:  {\n"
        "            P: \"SourceObject\", \"object\", \"\", \"\"\n"
        "            P: \"ActiveAnimStackName\", \"KString\", \"\", \"\", \"\"\n"
        "        }\n"
        "        RootNode: 0\n"
        "    }\n"
        "}\n"
        "Definitions:  {\n"
        "    Version: 100\n"
        "    Count: 3\n"
        "    ObjectType: \"Geometry\" { Count: 1 }\n"
        "    ObjectType: \"Model\" { Count: 1 }\n"
        "    ObjectType: \"Material\" { Count: 1 }\n"
        "}\n"
        "Objects:  {\n"
        "    Geometry: 1000, \"Geometry::Triangle\", \"Mesh\" {\n"
        "        GeometryVersion: 124\n"
        "        Vertices: *9 {\n"
        "            a: 0,0,0,1,0,0,0,1,0\n"
        "        }\n"
        "        PolygonVertexIndex: *3 {\n"
        "            a: 0,1,-3\n"
        "        }\n"
        "        LayerElementNormal: 0 {\n"
        "            Version: 101\n"
        "            Name: \"\"\n"
        "            MappingInformationType: \"ByPolygonVertex\"\n"
        "            ReferenceInformationType: \"Direct\"\n"
        "            Normals: *9 {\n"
        "                a: 0,0,1,0,0,1,0,0,1\n"
        "            }\n"
        "        }\n"
        "        LayerElementMaterial: 0 {\n"
        "            Version: 101\n"
        "            Name: \"\"\n"
        "            MappingInformationType: \"AllSame\"\n"
        "            ReferenceInformationType: \"IndexToDirect\"\n"
        "            Materials: *1 { a: 0 }\n"
        "        }\n"
        "        Layer: 0 {\n"
        "            Version: 100\n"
        "            LayerElement:  {\n"
        "                Type: \"LayerElementNormal\"\n"
        "                TypedIndex: 0\n"
        "            }\n"
        "            LayerElement:  {\n"
        "                Type: \"LayerElementMaterial\"\n"
        "                TypedIndex: 0\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    Model: 2000, \"Model::Triangle\", \"Mesh\" {\n"
        "        Version: 232\n"
        "        Properties70:  {\n"
        "            P: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",0,0,0\n"
        "            P: \"Lcl Rotation\", \"Lcl Rotation\", \"\", \"A\",0,0,0\n"
        "            P: \"Lcl Scaling\", \"Lcl Scaling\", \"\", \"A\",1,1,1\n"
        "        }\n"
        "        Shading: T\n"
        "        Culling: \"CullingOff\"\n"
        "    }\n"
        "    Material: 3000, \"Material::EmbeddedPaint\", \"\" {\n"
        "        Version: 102\n"
        "        ShadingModel: \"phong\"\n"
        "        MultiLayer: 0\n"
        "        Properties70:  {\n"
        "            P: \"DiffuseColor\", \"Color\", \"\", \"A\",0.2,0.4,0.6\n"
        "            P: \"DiffuseFactor\", \"Number\", \"\", \"A\",1\n"
        "            P: \"TransparencyFactor\", \"Number\", \"\", \"A\",0\n"
        "            P: \"Shininess\", \"Number\", \"\", \"A\",32\n"
        "        }\n"
        "    }\n"
        "}\n"
        "Connections:  {\n"
        "    C: \"OO\",1000,2000\n"
        "    C: \"OO\",2000,0\n"
        "    C: \"OO\",3000,2000\n"
        "}\n";
    const std::filesystem::path fbx_source =
        source_root / "embedded_material.fbx";
    expect(
        write_text(fbx_source, ascii_fbx),
        "authored ASCII FBX fixture is written");
    const auto fbx_import =
        nane::import_asset(fbx_source, options);
    if (!fbx_import) {
        std::cerr
            << "FBX import error: "
            << fbx_import.error().message << " ["
            << fbx_import.error().path.string() << "]\n";
    }
    expect(
        static_cast<bool>(fbx_import),
        "authored ASCII FBX with an embedded material imports");
    if (fbx_import) {
        bool embedded_material_found = false;
        for (const nane::ImportedAssetFile& file :
             fbx_import->files) {
            if (file.kind != ImportedAssetKind::material) {
                continue;
            }
            const nlohmann::json material =
                read_json(asset_root / file.relative_path);
            if (material.value(
                    "name", std::string{}) != "EmbeddedPaint") {
                continue;
            }
            const auto& color = material["pbr"]["base_color"];
            embedded_material_found =
                color.is_array() && color.size() == 4U &&
                std::abs(
                    color.at(0U).get<float>() - 0.2F) < 0.0001F &&
                std::abs(
                    color.at(1U).get<float>() - 0.4F) < 0.0001F &&
                std::abs(
                    color.at(2U).get<float>() - 0.6F) < 0.0001F;
        }
        expect(
            fbx_import->source_kind ==
                    AssetSourceKind::model_fbx &&
                result_has_kind(
                    *fbx_import, ImportedAssetKind::model) &&
                embedded_material_found,
            "FBX model and embedded material become separate assets");
    }

    // Audio (.wav) asset import and corrupt audio preflight rejection
    {
        std::vector<std::byte> wav_bytes;
        const auto push_u16 = [&](const std::uint16_t v) {
            wav_bytes.push_back(static_cast<std::byte>(v & 0xFFU));
            wav_bytes.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
        };
        const auto push_u32 = [&](const std::uint32_t v) {
            for (unsigned shift = 0U; shift < 32U; shift += 8U) {
                wav_bytes.push_back(
                    static_cast<std::byte>((v >> shift) & 0xFFU));
            }
        };
        const auto push_tag = [&](const char (&tag)[5]) {
            for (int i = 0; i < 4; ++i) {
                wav_bytes.push_back(
                    static_cast<std::byte>(static_cast<unsigned char>(tag[i])));
            }
        };
        constexpr std::uint32_t frames = 4'800U;
        constexpr std::uint32_t data_len = frames * 2U;
        push_tag("RIFF");
        push_u32(36U + data_len);
        push_tag("WAVE");
        push_tag("fmt ");
        push_u32(16U);
        push_u16(1U);
        push_u16(1U);
        push_u32(48'000U);
        push_u32(96'000U);
        push_u16(2U);
        push_u16(16U);
        push_tag("data");
        push_u32(data_len);
        for (std::uint32_t i = 0U; i < frames; ++i) {
            push_u16(static_cast<std::uint16_t>(
                static_cast<std::int16_t>((i % 64U < 32U) ? 8000 : -8000)));
        }

        const auto wav_source = source_root / "UI ClickBeep.wav";
        expect(
            write_binary(wav_source, wav_bytes),
            "valid PCM WAV source fixture written");
        expect(
            nane::asset_source_is_supported(wav_source) &&
                nane::classify_asset_source(wav_source) ==
                    nane::AssetSourceKind::audio_wav,
            "classify_asset_source recognizes .wav as AssetSourceKind::audio_wav");
        const auto wav_import = nane::import_asset(wav_source, options);
        expect(
            static_cast<bool>(wav_import) &&
                wav_import->source_kind == nane::AssetSourceKind::audio_wav &&
                result_has_kind(*wav_import, nane::ImportedAssetKind::audio) &&
                result_has_kind(
                    *wav_import, nane::ImportedAssetKind::source),
            "importing .wav produces .naneaudio.json manifest and copied source file");
        if (wav_import) {
            for (const auto& f : wav_import->files) {
                if (f.kind != nane::ImportedAssetKind::audio) {
                    continue;
                }
                const auto meta = read_json(asset_root / f.relative_path);
                expect(
                    meta.value("version", 0U) == 1U &&
                        meta.value("sample_rate", 0U) == 48'000U &&
                        meta.value("channels", 0U) == 1U &&
                        meta.value("frame_count", 0ULL) == frames,
                    "cooked .naneaudio.json stores inspected sample_rate, channels, and frame_count");
            }
        }

        const auto bad_wav = source_root / "corrupt_tone.wav";
        expect(
            write_text(bad_wav, "NOT_A_WAV_HEADER"),
            "corrupt WAV fixture written");
        const auto bad_wav_import = nane::import_asset(bad_wav, options);
        expect(
            !bad_wav_import &&
                bad_wav_import.error().code ==
                    nane::AssetImportErrorCode::invalid_asset_data &&
                !has_staging_directory(import_root),
            "corrupt audio file is rejected transactionally without staging residue");
    }

    if (failures != 0) {
        std::cerr << failures << " asset import test(s) failed\n";
        return 1;
    }
    std::cout << "All asset importer tests passed\n";
    return 0;
}
