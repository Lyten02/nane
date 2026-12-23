#include "asset_preparation.hpp"
#include "cooked_model_asset.hpp"
#include "exposure.hpp"
#include "fly_camera.hpp"
#include "png_encoder.hpp"
#include "renderer.hpp"
#include "fatal.hpp"
#include "scene_document.hpp"
#include "skeletal_animation.hpp"

#include <SDL3/SDL.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using Json = nlohmann::json;

struct SdlLifetime final {
    SdlLifetime() {
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            nane::fatal(SDL_GetError());
        }
    }
    ~SdlLifetime() noexcept {
        SDL_Quit();
    }
    SdlLifetime(const SdlLifetime&) = delete;
    SdlLifetime& operator=(const SdlLifetime&) = delete;
};

struct WindowDeleter final {
    void operator()(SDL_Window* const window) const noexcept {
        if (window != nullptr) {
            SDL_DestroyWindow(window);
        }
    }
};

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        std::error_code error;
        const std::filesystem::path base = std::filesystem::temp_directory_path(error);
        if (error) {
            return;
        }
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (std::size_t attempt = 0U; attempt < 128U; ++attempt) {
            const std::filesystem::path candidate =
                base / ("nane_renderer_skinning_tests_" + std::to_string(token) + "_" +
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

    ~TemporaryDirectory() noexcept {
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_{};
};

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        throw std::runtime_error("Assertion failed: " + std::string(message));
    }
}

void append_u32(std::vector<std::byte>& output, const std::uint32_t value) {
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    }
}

void append_u64(std::vector<std::byte>& output, const std::uint64_t value) {
    append_u32(output, static_cast<std::uint32_t>(value));
    append_u32(output, static_cast<std::uint32_t>(value >> 32U));
}

void append_f32(std::vector<std::byte>& output, const float value) {
    append_u32(output, std::bit_cast<std::uint32_t>(value));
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

[[nodiscard]] std::vector<std::byte> make_mesh_bytes(
    const std::span<const TestVertex> vertices,
    const std::span<const std::uint32_t> indices,
    const std::span<const TestSubmesh> submeshes) {
    std::vector<std::byte> output;
    constexpr std::array<char, 8U> magic{'V', 'C', 'R', 'M', 'E', 'S', 'H', '\0'};
    for (const char ch : magic) {
        output.push_back(static_cast<std::byte>(ch));
    }
    append_u32(output, nane::cooked_mesh_binary_version);
    append_u32(output, nane::cooked_mesh_vertex_stride);
    append_u64(output, vertices.size());
    append_u64(output, indices.size());
    append_u32(output, static_cast<std::uint32_t>(submeshes.size()));
    append_u32(output, 0U);
    for (const TestSubmesh& submesh : submeshes) {
        append_u64(output, submesh.first_index);
        append_u64(output, submesh.index_count);
        append_u32(output, submesh.material_index);
        append_u32(output, 0U);
    }
    for (const TestVertex& vertex : vertices) {
        for (const float value : vertex.position) append_f32(output, value);
        for (const float value : vertex.normal) append_f32(output, value);
        for (const float value : vertex.texcoord) append_f32(output, value);
        for (const float value : vertex.tangent) append_f32(output, value);
    }
    for (const std::uint32_t index : indices) {
        append_u32(output, index);
    }
    return output;
}

[[nodiscard]] bool write_bytes(
    const std::filesystem::path& path,
    const std::span<const std::byte> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(
        reinterpret_cast<const char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

[[nodiscard]] bool write_json(const std::filesystem::path& path, const Json& json) {
    const std::string text = json.dump(2);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(output);
}

void add_quad_patch(
    std::vector<TestVertex>& vertices,
    std::vector<std::uint32_t>& indices,
    std::vector<nane::CookedSkinVertex>& skin_vertices,
    const float half_extent,
    const float z_offset,
    const std::uint16_t bone_index) {
    const std::uint32_t base_vertex = static_cast<std::uint32_t>(vertices.size());
    constexpr std::uint32_t grid = 4U;
    for (std::uint32_t row = 0U; row <= grid; ++row) {
        const float v = static_cast<float>(row) / static_cast<float>(grid);
        const float y = -half_extent + 2.0F * half_extent * v;
        for (std::uint32_t col = 0U; col <= grid; ++col) {
            const float u = static_cast<float>(col) / static_cast<float>(grid);
            const float x = -half_extent + 2.0F * half_extent * u;
            vertices.push_back(TestVertex{
                .position = {x, y, z_offset},
                .normal = {0.0F, 0.0F, 1.0F},
                .texcoord = {u, v},
                .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
            });
            nane::CookedSkinVertex sv{};
            sv.joints = {bone_index, 0U, 0U, 0U};
            sv.weights = {1.0F, 0.0F, 0.0F, 0.0F};
            skin_vertices.push_back(sv);
        }
    }
    const std::uint32_t stride = grid + 1U;
    for (std::uint32_t row = 0U; row < grid; ++row) {
        for (std::uint32_t col = 0U; col < grid; ++col) {
            const std::uint32_t i00 = base_vertex + row * stride + col;
            const std::uint32_t i10 = i00 + 1U;
            const std::uint32_t i01 = i00 + stride;
            const std::uint32_t i11 = i01 + 1U;
            indices.push_back(i00);
            indices.push_back(i10);
            indices.push_back(i11);
            indices.push_back(i00);
            indices.push_back(i11);
            indices.push_back(i01);
        }
    }
}

void write_skinned_hero_asset(
    const std::filesystem::path& asset_root,
    std::uint32_t& out_vertex_count) {
    const std::filesystem::path dir = asset_root / "hero";
    std::filesystem::create_directories(dir / "mesh");
    std::filesystem::create_directories(dir / "materials");

    std::vector<TestVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<nane::CookedSkinVertex> skin_vertices;
    // Patch 0 (25 verts, 96 indices) on bone 0 ("root"), Patch 1 (25 verts, 96 indices) on bone 1 ("limb").
    // Total 50 vertices / 192 indices (>= 96 so prepare_model_lods generates distinct multi-LOD chains).
    add_quad_patch(vertices, indices, skin_vertices, 0.15F, 0.0F, 0U);
    add_quad_patch(vertices, indices, skin_vertices, 0.85F, 0.05F, 1U);
    out_vertex_count = static_cast<std::uint32_t>(vertices.size());

    const std::array<TestSubmesh, 1U> submeshes{{
        TestSubmesh{
            .first_index = 0U,
            .index_count = indices.size(),
            .material_index = 0U,
        },
    }};

    nane::CookedSkeletonAsset skeleton{};
    skeleton.root_motion_bone_index = 0;
    skeleton.bones.push_back(nane::SkeletonBone{
        .name = "root",
        .parent_index = -1,
        .inverse_bind_matrix = glm::mat4(1.0F),
    });
    skeleton.bones.push_back(nane::SkeletonBone{
        .name = "limb",
        .parent_index = 0,
        .inverse_bind_matrix = glm::mat4(1.0F),
    });

    std::string skin_err;
    const bool skin_ok =
        nane::write_cooked_skin_file(dir / "hero.naneskin", skeleton, skin_vertices, skin_err);
    require(skin_ok, "write_cooked_skin_file succeeds: " + skin_err);

    require(
        write_bytes(dir / "mesh" / "hero.nanemesh", make_mesh_bytes(vertices, indices, submeshes)),
        "write hero.nanemesh");

    const Json material{
        {"schema", "nane.asset"},
        {"version", 1U},
        {"kind", "material"},
        {"name", "HeroRed"},
        {"double_sided", true},
        {"pbr",
         {
             {"base_color", {1.0F, 0.06F, 0.04F, 1.0F}},
             {"metallic", 0.0F},
             {"roughness", 0.5F},
             {"ambient_occlusion", 1.0F},
         }},
        {"textures", Json::object()},
    };
    require(
        write_json(dir / "materials" / "0_painted.nanematerial.json", material),
        "write hero material");

    // Deliberately omit authored "lods" so prepare_model_lods preserves skinning data
    // AND generates multi-LOD lod_count[0..3] > 0.
    const Json metadata{
        {"schema", "nane.asset"},
        {"version", 1U},
        {"kind", "model"},
        {"name", "hero"},
        {"mesh", "mesh/hero.nanemesh"},
        {"skeleton", "hero.naneskin"},
        {"geometry",
         {
             {"vertex_count", vertices.size()},
             {"index_count", indices.size()},
             {"index_type", "uint32"},
             {"primitive", "triangles"},
             {"vertex_stride", nane::cooked_mesh_vertex_stride},
         }},
        {"materials", {"materials/0_painted.nanematerial.json"}},
        {"submeshes",
         {
             {
                 {"name", "hero_submesh"},
                 {"first_index", 0U},
                 {"index_count", indices.size()},
                 {"material_index", 0U},
                 {"material", "materials/0_painted.nanematerial.json"},
             },
         }},
    };
    require(write_json(dir / "hero.naneasset.json", metadata), "write hero.naneasset.json");
    Json studio = metadata;
    studio["skinned_lods"] = true;
    studio["detail_aa"] = "coverage";
    require(write_json(dir / "studio.naneasset.json", studio), "write studio skinned fixture");

    // A bound plait, an eight-particle guide, and a follower. The guide
    // group has seven idle lanes, which must still reach every barrier.
    auto hair_material=material;
    hair_material["pbr"]["model"]="strand_hair";
    require(write_json(dir/"materials"/"hair.nanematerial.json",hair_material),"write hair material");
    auto hair=metadata;
    hair["generate_lods"]=false;
    hair["materials"][0]="materials/hair.nanematerial.json";
    hair["submeshes"][0]["material"]=hair["materials"][0];
    hair["mesh"]="mesh/hair.nanemesh";
    std::vector<TestVertex> strips;
    std::vector<std::uint32_t> tris;
    for (unsigned i=0;i<3;++i) {
        const unsigned rows=i?8U:9U;
        for (unsigned j=0;j<rows;++j) {
            const auto k=static_cast<std::uint32_t>(strips.size());
            const float v=float(j)/float(rows-1);
            for (unsigned q=0;q<2;++q) {
                const float x=.11F*(float(q)-.5F)+.12F*(float(i)-1);
                strips.push_back({{x,.4F-.8F*v,.01F*float(i)},{0,0,1},{float(q),v},{0,-1,0,1}});
            }
            if (j) tris.insert(tris.end(),{k-2,k-1,k,k,k-1,k+1});
        }
    }
    const std::array parts{TestSubmesh{0,tris.size(),0}};
    require(write_bytes(dir/"mesh"/"hair.nanemesh",make_mesh_bytes(strips,tris,parts)),"write TressFX strips");
    hair["geometry"]["index_count"]=tris.size();
    hair["submeshes"][0]["index_count"]=tris.size();
    hair["tressfx"]={{"version",1},{"first_vertex",18},{"guides",1},{"followers",1},
                     {"wind",10},{"distance",30}};
    const auto load_hair=[&](const Json& doc) {
        require(write_json(dir/"hair.naneasset.json",doc),"write hair fixture");
        return nane::load_cooked_model_asset(asset_root,"hero/hair.naneasset.json");
    };
    const auto single=load_hair(hair);
    require(single && single->tressfx.guides==1 && single->tressfx.history_vertices()==16,
            "a single TressFX strip group loads");
    auto dense=hair;
    dense["tressfx"].update(Json{{"version",3},{"particles",16},{"followers",0}});
    const auto sampled=load_hair(dense);
    require(sampled && sampled->tressfx.history_vertices()==32U,"TressFX v3 extended sampling");
    dense["tressfx"]["contacts"]=Json::array({{{"vertex",4},{"radius",.054F},{"inset",.05F}}});
    const auto anchored=load_hair(dense);
    require(anchored && anchored->tressfx.contact_bytes()==12 && anchored->tressfx.contacts.front().vertex==4,
            "TressFX sphere follows an independent skinned vertex");
    const Json invalid_contacts{{"vertex",18},{"radius",.007F},{"inset",-.03F}};
    for (const auto& [field,value]:invalid_contacts.items()) {
        auto invalid=dense;
        invalid["tressfx"]["contacts"][0][field]=value;
        require(!load_hair(invalid),"reject invalid collider "+field);
    }
    auto crowded=dense;
    for (int k=0;k<32;++k) crowded["tressfx"]["contacts"].push_back(dense["tressfx"]["contacts"][0]);
    require(!load_hair(crowded),"TressFX contact limit");
    for (const int samples:{0,4,15,17,32,64}) {
        dense["tressfx"]["particles"]=samples;
        require(!load_hair(dense),"invalid sampling or truncated strip must be rejected");
    }
    const Json bad{{"version",3},{"guides",0},{"first_vertex",19},{"followers",2},
                   {"damping",-1},{"wind",33},{"gravity",4},{"stiffness",2},{"clearance",.05F}};
    for (const auto& [k,v]:bad.items()) {
        auto invalid=hair;
        invalid["tressfx"][k]=v;
        require(!load_hair(invalid),"reject bad TressFX "+k);
    }
    auto wrong=metadata;
    wrong["generate_lods"]=false;
    wrong["tressfx"]=hair["tressfx"];
    require(!load_hair(wrong),"TressFX cannot deform non-hair surfaces");
    auto mixed=hair;
    auto& fx=mixed.at("tressfx");
    fx.update(Json{{"version",3},{"particles",8}});
    fx["attached"]=Json::array({{{"first_vertex",0},{"particles",9},{"guides",1},{"fibers",3},{"radius",.00004F}}});
    const auto with_face=load_hair(mixed);
    require(with_face && with_face->tressfx.attached_fibers()==3 && with_face->tressfx.history_vertices()==16,
            "attached hair does not add history to the dynamic strips");
    const Json bad_attached{{"first_vertex",1},{"guides",0},{"particles",1},{"fibers",9},{"radius",-1}};
    for (const auto& [k,v]:bad_attached.items()) {
        auto invalid=mixed;
        invalid["tressfx"]["attached"][0][k]=v;
        require(!load_hair(invalid),"reject invalid attached strip "+k);
    }
    fx.update(Json{{"first_vertex",0},{"guides",0},{"followers",0},{"fiber_distance",16},{"fibers",0}});
    fx["attached"].push_back({{"first_vertex",18},{"particles",8},{"guides",2},{"fibers",5},{"radius",.00003F}});
    const auto attached=load_hair(mixed);
    require(attached && attached->tressfx.attached_fibers()==13 && !attached->tressfx.history_vertices(),
            "expression-driven hair can render without simulated scalp hair");
    require(write_json(dir/"attached.naneasset.json",mixed),"write facial fixture");
    fx["attached"][1]["first_vertex"]=17;
    require(!load_hair(mixed),"reject overlapping facial strips");
    hair["tressfx"]["version"]=2;
    require(!load_hair(hair),"TressFX v2 requires attachment spans");
    hair["tressfx"]["bindings"]=Json::array({{{"first_vertex",0},{"vertex_count",18},{"guide",0}}});
    const Json bad_binding{{"first_vertex",18},{"vertex_count",19},{"guide",1}};
    for (const auto& [k,v]:bad_binding.items()) {
        auto invalid=hair;
        invalid["tressfx"]["bindings"][0][k]=v;
        require(!load_hair(invalid),"reject bad attachment "+k);
    }
    auto overlapping=hair;
    overlapping["tressfx"]["bindings"].push_back(hair["tressfx"]["bindings"][0]);
    require(!load_hair(overlapping),"attachments cannot share output vertices");
    const auto plait=load_hair(hair);
    require(plait && plait->tressfx.bindings.size()==1 && plait->tressfx.rest_begin()==0,
            "TressFX plait binding loads");
    hair["tressfx"]["fibers"]=6;
    require(!load_hair(hair),"old TressFX files cannot silently enable strand detail");
    hair["tressfx"].update(Json{{"version",3},{"particles",8},{"fiber_distance",16}});
    auto& bands=hair["tressfx"]["bindings"][0]["bands"];
    for (unsigned int i=0; i<3; ++i)
        bands.push_back({{"offset",i*6U},{"rows",2},{"stride",3}});
    const Json bad_ring{{"rows",1},{"stride",4},{"offset",5}};
    for (const auto& [k,v]:bad_ring.items()) {
        auto invalid=hair;
        invalid["tressfx"]["bindings"][0]["bands"][1][k]=v;
        require(!load_hair(invalid),"reject invalid plait ring "+k);
    }
    for (const Json& value : {Json::array(),Json::array({bands[0]}),Json(42)}) {
        auto invalid=hair;
        invalid["tressfx"]["bindings"][0]["bands"]=value;
        require(!load_hair(invalid),"reject incomplete plait surfaces");
    }
    const Json bad_fiber{{"fibers",33},{"fiber_radius",0},{"fiber_distance",21}};
    for (const auto& [k,v]:bad_fiber.items()) {
        auto invalid=hair;
        invalid["tressfx"][k]=v;
        require(!load_hair(invalid),"reject bad TressFX fiber parameter "+k);
    }
    const auto decorated=load_hair(hair);
    require(decorated && decorated->tressfx.fibers==6 && decorated->tressfx.guide_submesh==0 &&
            decorated->tressfx.fiber_strips()==4 && decorated->tressfx.fiber_count()==6 &&
            decorated->tressfx.history_vertices()==16U,"generated fibers use the strip material without extra history");
    auto crossed=hair;
    crossed["tressfx"]["contacts"]=dense["tressfx"]["contacts"];
    require(!load_hair(crossed),"reject a TressFX collider driven by a bound plait");
    require(bool(load_hair(hair)),"restore valid plait");
    const auto upload=nane::prepare_model_asset(asset_root,"hero/hair.naneasset.json");
    // Seven segments of the driver and one per lobe need independent
    // indices. Even full-width vertices must fit in a fresh staging arena.
    require(upload.model && upload.fiber_indices.size()==60 && upload.fiber_first_index==0,
            "TressFX draw stream must be prepared before upload");
    const auto bytes=upload.model->vertices.size()*sizeof(nane::CookedModelVertex)+
        (upload.model->indices.size()+upload.fiber_indices.size())*sizeof(std::uint32_t)+
        upload.model->skin_vertices.size()*sizeof(nane::CookedSkinVertex);
    require(upload.upload_bytes>=bytes+4*256U,"TressFX staging must include every aligned buffer");
    const auto reuse=nane::prepare_model_asset(asset_root,"hero/attached.naneasset.json");
    require(reuse.model && reuse.fiber_indices.empty() && reuse.fiber_first_index==0,
            "contiguous skinned facial hair reuses the LOD0 stream");

    skeleton.bones.push_back(nane::SkeletonBone{
        .name = "morph:raise", .parent_index = -1, .inverse_bind_matrix = glm::mat4(1.0F)});
    require(nane::write_cooked_skin_file(dir / "face.naneskin", skeleton, skin_vertices, skin_err),
            "write morph palette");
    Json face = metadata;
    face["skeleton"] = "face.naneskin";
    face["generate_lods"] = false;
    face["morphs"] = "face.nanemorph";
    require(write_json(dir / "face.naneasset.json", face), "write morph metadata");
    std::vector<std::byte> deltas;
    append_u32(deltas, 0x31524d4eU);
    append_u32(deltas, out_vertex_count);
    append_u32(deltas, 1U);
    append_u32(deltas, 2U);
    for (std::uint32_t v = 0U; v < out_vertex_count; ++v) {
        append_u32(deltas, 0x3e000000U); // Two half floats, X=0 and Y=1.5.
        append_u32(deltas, 0U);
        append_u32(deltas, 0U);
    }
    std::vector<std::uint8_t> payload;
    const auto load = [&] {
        require(write_bytes(dir / "face.nanemorph", deltas), "write morph deltas");
        return nane::load_model_with_morphs(asset_root, "hero/face.naneasset.json", {}, payload);
    };
    deltas[12] = std::byte{1};
    require(!load(), "a limb cannot serve as a morph control");
    deltas[12] = std::byte{2};
    deltas.back() = std::byte{0x7c};
    require(!load(), "infinite normal rejected");
    deltas.pop_back();
    require(!load(), "truncated targets rejected");
    deltas.push_back(std::byte{0});
    require(load() && payload.size() == deltas.size(), "valid targets loaded after malformed ones");
}

[[nodiscard]] nane::TransformRows make_rows(
    const glm::vec3 translation,
    const glm::vec3 scale = glm::vec3(1.0F)) noexcept {
    return nane::TransformRows{
        .x = glm::vec4(scale.x, 0.0F, 0.0F, translation.x),
        .y = glm::vec4(0.0F, scale.y, 0.0F, translation.y),
        .z = glm::vec4(0.0F, 0.0F, scale.z, translation.z),
    };
}

[[nodiscard]] std::uint64_t sum_green_dominance(
    const nane::ScreenshotCapture& shot,
    const std::uint32_t x0,
    const std::uint32_t y0,
    const std::uint32_t x1,
    const std::uint32_t y1) noexcept {
    std::uint64_t total = 0U;
    const std::uint32_t cx1 = std::min(x1, shot.width);
    const std::uint32_t cy1 = std::min(y1, shot.height);
    for (std::uint32_t y = y0; y < cy1; ++y) {
        for (std::uint32_t x = x0; x < cx1; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * shot.width + x) * 4U;
            const int r = static_cast<int>(shot.rgba[idx + 0U]);
            const int g = static_cast<int>(shot.rgba[idx + 1U]);
            const int b = static_cast<int>(shot.rgba[idx + 2U]);
            const int dom = g - std::max(r, b);
            if (dom > 12) {
                total += static_cast<std::uint64_t>(dom);
            }
        }
    }
    return total;
}

[[nodiscard]] std::uint64_t sum_red_dominance(
    const nane::ScreenshotCapture& shot,
    const std::uint32_t x0,
    const std::uint32_t y0,
    const std::uint32_t x1,
    const std::uint32_t y1) noexcept {
    std::uint64_t total = 0U;
    const std::uint32_t cx1 = std::min(x1, shot.width);
    const std::uint32_t cy1 = std::min(y1, shot.height);
    for (std::uint32_t y = y0; y < cy1; ++y) {
        for (std::uint32_t x = x0; x < cx1; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * shot.width + x) * 4U;
            const int r = static_cast<int>(shot.rgba[idx + 0U]);
            const int g = static_cast<int>(shot.rgba[idx + 1U]);
            const int b = static_cast<int>(shot.rgba[idx + 2U]);
            const int dom = r - std::max(g, b);
            if (dom > 12) {
                total += static_cast<std::uint64_t>(dom);
            }
        }
    }
    return total;
}

void run() {
    TemporaryDirectory temp_assets;
    require(!temp_assets.path().empty(), "temporary asset directory created");

    std::uint32_t hero_vertex_count = 0U;
    write_skinned_hero_asset(temp_assets.path(), hero_vertex_count);
    require(hero_vertex_count == 50U, "hero asset has 50 vertices");

    SdlLifetime sdl;
    std::unique_ptr<SDL_Window, WindowDeleter> window(SDL_CreateWindow(
        "Renderer Skinning Regression Test",
        320,
        240,
        nane::Renderer::window_flags() | SDL_WINDOW_HIDDEN));
    require(window != nullptr, std::string("SDL_CreateWindow failed: ") + SDL_GetError());

    nane::Renderer renderer;

    const nane::LightingSettings lighting{
        .dynamic = true,
        .voxel_gi = false,
        .cycle = false,
        .hour = 14.0,
    };
    renderer.initialize(
        window.get(), nane::default_validation_enabled,
        nane::PresentPreference::immediate,
        nane::RunMode::scene,
        64U,
        64U,
        nane::AntiAliasingSettings{.method = nane::AntiAliasingMethod::off},
        true,
        false,
        true,
        lighting);
    require(renderer.set_local_light_backend(nane::LocalLightBackend::forward),
            "set forward local light backend");
    require(renderer.set_exposure_settings(nane::ExposureSettings{}),
            "set fixed exposure settings");

    const nane::FlyCamera camera(
        glm::vec3(0.0F, 0.0F, 0.0F),
        -1.57079632679F,
        0.0F);
    const glm::mat4 view_matrix = camera.view_matrix();

    auto pump_events = [&renderer]() {
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_WINDOW_RESIZED ||
                event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
                renderer.request_resize();
            }
        }
    };

    auto render_frames = [&](const std::size_t count) {
        std::size_t drawn = 0U;
        for (std::size_t attempt = 0U; attempt < count + 8U && drawn < count; ++attempt) {
            pump_events();
            nane::FrameTimings timings{};
            if (renderer.draw_frame(timings, view_matrix, nullptr)) {
                ++drawn;
            }
        }
        require(drawn == count, "rendered requested frame count");
    };

    if (renderer.output_extent().width == 0U || renderer.output_extent().height == 0U) {
        SDL_ShowWindow(window.get());
        pump_events();
        renderer.request_resize();
        render_frames(2U);
    }
    require(renderer.output_extent().width > 0U && renderer.output_extent().height > 0U,
            "swapchain output extent is non-zero");

    auto capture_frame = [&]() {
        require(renderer.request_screenshot(), "request_screenshot");
        for (std::size_t attempt = 0U; attempt < 8U; ++attempt) {
            pump_events();
            nane::FrameTimings timings{};
            static_cast<void>(renderer.draw_frame(timings, view_matrix, nullptr));
            if (auto shot = renderer.take_completed_screenshot()) {
                require(static_cast<bool>(*shot), "screenshot capture succeeded: " + shot->error);
                return *shot;
            }
        }
        throw std::runtime_error("Timed out waiting for completed screenshot");
    };

    // Build authored scene.
    nane::SceneDocument doc;
    static_cast<void>(doc.create_node("Sky", nane::SceneNodeKind::environment));
    static_cast<void>(doc.create_node("Sun", nane::SceneNodeKind::directional_light));

    const nane::SceneNodeId key_light = doc.create_node("KeyLight", nane::SceneNodeKind::point_light);
    if (auto node = doc.node(key_light)) {
        node->get().transform.translation = glm::vec3(0.0F, 0.0F, -1.5F);
        node->get().light = nane::PunctualLight{
            .color = glm::vec3(1.0F, 1.0F, 1.0F),
            .intensity_candela = 800.0F,
            .range = 30.0F,
        };
    }

    const nane::SceneNodeId ground = doc.create_node("Ground", nane::SceneNodeKind::ground);
    if (auto node = doc.node(ground)) {
        node->get().transform.translation = glm::vec3(0.0F, -10.0F, -10.0F);
        node->get().transform.scale = glm::vec3(20.0F, 1.0F, 20.0F);
        node->get().material.base_color = glm::vec4(0.08F, 0.08F, 0.1F, 1.0F);
        node->get().material.roughness = 0.9F;
    }

    const glm::vec3 mover_t0_pos(-3.0F, 1.8F, -6.0F);
    const glm::vec3 mover_scale(0.9F, 0.9F, 0.9F);
    const nane::SceneNodeId mover = doc.create_node("Mover", nane::SceneNodeKind::cube);
    if (auto node = doc.node(mover)) {
        node->get().transform.translation = mover_t0_pos;
        node->get().transform.scale = mover_scale;
        node->get().material = nane::PbrMaterial{
            .base_color = glm::vec4(0.04F, 1.0F, 0.04F, 1.0F),
            .metallic = 0.0F,
            .roughness = 0.5F,
            .ambient_occlusion = 1.0F,
        };
    }

    auto add_character = [&](std::string name, const glm::vec3 pos) {
        const nane::SceneNodeId id = doc.create_node(std::move(name), nane::SceneNodeKind::model);
        if (auto node = doc.node(id)) {
            node->get().asset_path = "hero/hero.naneasset.json";
            node->get().transform.translation = pos;
        }
        return id;
    };

    const nane::SceneNodeId char_0 = add_character("Char0", glm::vec3(-1.4F, 0.0F, -6.0F));
    const nane::SceneNodeId char_1 = add_character("Char1", glm::vec3(+1.4F, 0.0F, -6.0F));
    const nane::SceneNodeId char_2 = add_character("Char2", glm::vec3(0.0F, -2.2F, -25.0F));

    std::vector<nane::SceneGpuInstance> cube_instances;
    std::vector<nane::SceneModelInstance> model_instances;
    std::vector<nane::ScenePunctualLight> light_instances;
    const nane::SceneRenderView authored_view =
        doc.build_render_view(cube_instances, model_instances, light_instances);

    const nane::TransformRows t0 = make_rows(mover_t0_pos, mover_scale);
    const nane::TransformRows t1 = make_rows(glm::vec3(-3.0F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t2 = make_rows(glm::vec3(+3.0F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t2b = make_rows(glm::vec3(+2.8F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t3 = make_rows(glm::vec3(0.0F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t4 = make_rows(glm::vec3(-2.2F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t5 = make_rows(glm::vec3(+2.2F, 1.8F, -6.0F), mover_scale);

    const auto make_pose = [](const glm::vec3 limb_offset) {
        return std::array<glm::mat4, 2U>{
            glm::mat4(1.0F),
            glm::translate(glm::mat4(1.0F), limb_offset),
        };
    };

    std::vector<nane::VisibilitySettings::Backend> backends{
        nane::VisibilitySettings::Backend::cpu,
    };
    if (renderer.gpu_visibility_available()) {
        backends.push_back(nane::VisibilitySettings::Backend::gpu);
    } else {
        std::cout << "Warning: GPU visibility not supported on this device; running CPU backend only.\n";
    }

    for (const nane::VisibilitySettings::Backend backend : backends) {
        const bool is_gpu = backend == nane::VisibilitySettings::Backend::gpu;
        std::cout << "Testing visibility backend: " << (is_gpu ? "gpu" : "cpu") << '\n';

        renderer.clear_skinned_model_poses();
        renderer.invalidate_editor_scene();

        nane::VisibilitySettings vis{};
        vis.frustum = true;
        vis.occlusion = is_gpu;
        vis.lod = true;
        vis.dynamic_shadows = true;
        vis.backend = backend;
        vis.coarse_front_to_back = true;
        renderer.set_visibility_settings(vis);

        std::string scene_err;
        const bool scene_ok =
            renderer.update_editor_scene(authored_view, temp_assets.path(), scene_err);
        require(scene_ok, "update_editor_scene succeeds: " + scene_err);
        require(!renderer.editor_scene_needs_sync(), "editor_scene_needs_sync is false");

        render_frames(3U);
        require(std::string_view(renderer.visibility_backend()) == (is_gpu ? "gpu" : "cpu"),
                "visibility_backend matches requested backend");

        // A. Pre-pose static LOD state & baseline screenshot.
        {
            const auto d2 = renderer.inspect_rendered_node(char_2);
            require(d2.has_model_draw && !d2.uses_skinned_pool && d2.draw_vertex_offset == 0,
                    "pre-pose char_2 is unskinned with offset 0");
            if (is_gpu) {
                require(d2.has_visibility_group && d2.group_force_lod0 == 0U &&
                            d2.group_lod_counts[1] > 0U && d2.indirect_index_counts[1] > 0U,
                        "pre-pose GPU visibility group has multi-LOD chains for char_2");
            }
            require(renderer.set_runtime_transform(mover, t1), "pre-pose set_runtime_transform(mover, t1)");
            render_frames(2U);
            const auto dm = renderer.inspect_rendered_node(mover);
            require(dm.in_runtime_transforms && dm.in_scene_packet && dm.packet_current == t1,
                    "pre-pose mover packet_current == t1");
        }
        const nane::ScreenshotCapture shot_t1 = capture_frame();

        // B. First skin activation on 3 instances + independent poses + live rigid transform T2.
        const auto pose_up = make_pose(glm::vec3(0.0F, +1.5F, 0.0F));
        const auto pose_down = make_pose(glm::vec3(0.0F, -1.5F, 0.0F));
        const auto pose_side = make_pose(glm::vec3(+0.8F, 0.0F, 0.0F));
        renderer.set_skinned_model_pose(char_0, "hero/hero.naneasset.json", pose_up);
        renderer.set_skinned_model_pose(char_1, "hero/hero.naneasset.json", pose_down);
        renderer.set_skinned_model_pose(char_2, "hero/hero.naneasset.json", pose_side);

        // Must preserve runtime_transforms_ and editor_scene_revision_!
        require(!renderer.editor_scene_needs_sync(),
                "skin activation must not trigger full editor_scene_needs_sync");
        require(renderer.set_runtime_transform(mover, t2),
                "set_runtime_transform(mover, t2) succeeds immediately after first skinning");

        render_frames(4U);
        require(renderer.skinning_active_node_count() == 3U, "3 skinned slots active");

        const auto dm_t2 = renderer.inspect_rendered_node(mover);
        require(dm_t2.in_runtime_transforms && dm_t2.in_scene_packet &&
                    dm_t2.packet_current == t2 && dm_t2.packet_previous == t2,
                "mover packet_current and packet_previous converged to T2");

        const auto d0_b = renderer.inspect_rendered_node(char_0);
        const auto d1_b = renderer.inspect_rendered_node(char_1);
        const auto d2_b = renderer.inspect_rendered_node(char_2);
        require(d0_b.uses_skinned_pool && d0_b.draw_vertex_offset == 0,
                "char_0 uses skinned pool offset 0");
        require(d1_b.uses_skinned_pool &&
                    d1_b.draw_vertex_offset == static_cast<std::int32_t>(hero_vertex_count),
                "char_1 uses skinned pool offset 50");
        require(d2_b.uses_skinned_pool &&
                    d2_b.draw_vertex_offset == static_cast<std::int32_t>(hero_vertex_count * 2U),
                "char_2 uses skinned pool offset 100");
        if (is_gpu) {
            const std::array<nane::Renderer::RenderedNodeDiagnostics, 3U> diags{d0_b, d1_b, d2_b};
            for (std::size_t idx = 0U; idx < diags.size(); ++idx) {
                const auto expected_offset =
                    static_cast<std::int32_t>(idx * hero_vertex_count);
                require(diags[idx].has_visibility_group &&
                            diags[idx].group_vertex_offset == expected_offset &&
                            diags[idx].indirect_vertex_offsets[0] == expected_offset &&
                            diags[idx].group_force_lod0 == 1U &&
                            diags[idx].group_lod_counts[1] == 0U &&
                            diags[idx].group_lod_counts[2] == 0U &&
                            diags[idx].group_lod_counts[3] == 0U &&
                            diags[idx].indirect_index_counts[1] == 0U &&
                            diags[idx].indirect_index_counts[2] == 0U &&
                            diags[idx].indirect_index_counts[3] == 0U,
                        "GPU visibility group & indirect commands match skinned LOD0-only slot");
            }
            const auto stats = renderer.visibility_statistics();
            require(stats.lod_instances[1] == 0U && stats.lod_instances[2] == 0U &&
                        stats.lod_instances[3] == 0U,
                    "skinned models never fall into LOD > 0 in GPU visibility stats");
        }

        const nane::ScreenshotCapture shot_t2 = capture_frame();
        const std::uint32_t w = shot_t2.width;
        const std::uint32_t h = shot_t2.height;
        require(shot_t1.width == w && shot_t1.height == h, "matching screenshot extents");

        const std::uint64_t t1_green_left = sum_green_dominance(shot_t1, 0U, 0U, w / 3U, h / 2U);
        const std::uint64_t t1_green_right =
            sum_green_dominance(shot_t1, (2U * w) / 3U, 0U, w, h / 2U);
        const std::uint64_t t2_green_left = sum_green_dominance(shot_t2, 0U, 0U, w / 3U, h / 2U);
        const std::uint64_t t2_green_right =
            sum_green_dominance(shot_t2, (2U * w) / 3U, 0U, w, h / 2U);
        require(t1_green_left > 5000U && t1_green_right < t1_green_left / 10U,
                "shot_t1 renders mover in upper-left");
        require(t2_green_right > 5000U && t2_green_left < t2_green_right / 10U,
                "shot_t2 renders mover in upper-right after skinning activation");

        const std::uint64_t c0_red_upper =
            sum_red_dominance(shot_t2, (w * 25U) / 100U, 0U, (w * 46U) / 100U, h / 2U);
        const std::uint64_t c0_red_lower =
            sum_red_dominance(shot_t2, (w * 25U) / 100U, h / 2U, (w * 46U) / 100U, h);
        const std::uint64_t c1_red_upper =
            sum_red_dominance(shot_t2, (w * 54U) / 100U, 0U, (w * 75U) / 100U, h / 2U);
        const std::uint64_t c1_red_lower =
            sum_red_dominance(shot_t2, (w * 54U) / 100U, h / 2U, (w * 75U) / 100U, h);
        require(c0_red_upper > 5000U && c0_red_upper > c0_red_lower * 4U,
                "char_0 limb shifted upward (+Y) in rendered pixels");
        require(c1_red_lower > 5000U && c1_red_lower > c1_red_upper * 4U,
                "char_1 limb shifted downward (-Y) using its own skinned vertex offset");

        // C. Steady-state pose animation across 2+ frames without revision churn.
        const std::uint64_t skin_rev_before = renderer.skinned_draw_revision();
        const std::uint64_t gpu_rev_before = renderer.gpu_scene_revision();
        for (int step = 0; step < 3; ++step) {
            const float delta = 0.05F * static_cast<float>(step + 1);
            renderer.set_skinned_model_pose(
                char_0, "hero/hero.naneasset.json", make_pose(glm::vec3(0.0F, 1.5F - delta, 0.0F)));
            renderer.set_skinned_model_pose(
                char_1, "hero/hero.naneasset.json", make_pose(glm::vec3(0.0F, -1.5F + delta, 0.0F)));
            require(renderer.set_runtime_transform(mover, t2b),
                    "steady-state runtime transform update succeeds");
            render_frames(1U);
        }
        require(renderer.skinned_draw_revision() == skin_rev_before,
                "steady-state pose updates do not bump skinned_draw_revision");
        require(renderer.gpu_scene_revision() == gpu_rev_before,
                "steady-state pose updates do not bump gpu_scene_revision");

        // D. Middle slot removal & compaction (char_1 removed -> char_2 compacts 100 -> 50).
        renderer.remove_skinned_model_pose(char_1);
        require(renderer.set_runtime_transform(mover, t3),
                "set_runtime_transform(mover, t3) succeeds after remove_skinned_model_pose");
        render_frames(3U);

        require(renderer.skinning_active_node_count() == 2U, "2 skinned slots remain after removal");
        require(renderer.inspect_rendered_node(mover).packet_current == t3,
                "mover packet_current == t3 after compaction");
        const auto d0_d = renderer.inspect_rendered_node(char_0);
        const auto d1_d = renderer.inspect_rendered_node(char_1);
        const auto d2_d = renderer.inspect_rendered_node(char_2);
        require(d0_d.uses_skinned_pool && d0_d.draw_vertex_offset == 0,
                "char_0 remains at offset 0");
        require(!d1_d.uses_skinned_pool && d1_d.draw_vertex_offset == 0,
                "removed char_1 reverts to unskinned pool");
        require(d2_d.uses_skinned_pool &&
                    d2_d.draw_vertex_offset == static_cast<std::int32_t>(hero_vertex_count),
                "char_2 compacts from offset 100 to 50");
        if (is_gpu) {
            require(d1_d.group_force_lod0 == 0U && d1_d.group_lod_counts[1] > 0U &&
                        d1_d.indirect_index_counts[1] > 0U,
                    "removed char_1 restores multi-LOD GPU visibility group");
            require(d2_d.group_vertex_offset == static_cast<std::int32_t>(hero_vertex_count) &&
                        d2_d.indirect_vertex_offsets[0] ==
                            static_cast<std::int32_t>(hero_vertex_count) &&
                        d2_d.group_force_lod0 == 1U,
                    "compacted char_2 updates GPU visibility group and indirect baseVertex to 50");
        }

        // E. Pause / Resume.
        render_frames(3U);
        const auto dm_pause = renderer.inspect_rendered_node(mover);
        require(dm_pause.packet_current == t3 && dm_pause.packet_previous == t3,
                "pause preserves live transform T3 instead of snapping to authored T0");

        require(renderer.set_runtime_transform(mover, t4), "resume set_runtime_transform(mover, t4)");
        renderer.set_skinned_model_pose(char_0, "hero/hero.naneasset.json", pose_up);
        renderer.set_skinned_model_pose(char_2, "hero/hero.naneasset.json", pose_side);
        render_frames(2U);
        require(renderer.inspect_rendered_node(mover).packet_current == t4,
                "resume advances mover to T4");

        // F. clear_skinned_model_poses vs Editor Stop (invalidate_editor_scene).
        renderer.clear_skinned_model_poses();
        require(renderer.skinning_active_node_count() == 0U,
                "clear_skinned_model_poses clears all active slots");
        require(renderer.set_runtime_transform(mover, t5),
                "clear_skinned_model_poses preserves runtime transforms for T5");
        render_frames(2U);
        require(renderer.inspect_rendered_node(mover).packet_current == t5,
                "mover renders T5 after clear_skinned_model_poses");
        for (const nane::SceneNodeId cid : {char_0, char_1, char_2}) {
            const auto dc = renderer.inspect_rendered_node(cid);
            require(!dc.uses_skinned_pool && dc.draw_vertex_offset == 0,
                    "cleared character draws revert to unskinned offset 0");
            if (is_gpu) {
                require(dc.group_force_lod0 == 0U && dc.group_vertex_offset == 0,
                        "cleared character GPU group reverts to unskinned");
            }
        }

        renderer.invalidate_editor_scene();
        require(renderer.editor_scene_needs_sync(),
                "invalidate_editor_scene sets editor_scene_needs_sync");
        std::string stop_err;
        const bool stop_ok =
            renderer.update_editor_scene(authored_view, temp_assets.path(), stop_err);
        require(stop_ok, "editor Stop rebuilds authored scene: " + stop_err);
        render_frames(2U);
        require(renderer.inspect_rendered_node(mover).packet_current == t0,
                "editor Stop restores authored transform T0");

        auto preview = nane::prepare_model_asset(temp_assets.path(), std::string(doc.node(char_2)->get().asset_path));
        require(preview.model.has_value(), "prepare studio model before touching resident resources");
        preview.textures.emplace_back().error = "missing preview texture";
        require(!renderer.replace_editor_preview_model(preview, stop_err) &&
                    stop_err.find("missing preview texture") != std::string::npos &&
                    renderer.inspect_rendered_node(char_2).has_model_draw,
                "an incomplete preview keeps the current scene drawable");
        preview.textures.pop_back();
        require(renderer.replace_editor_preview_model(preview, stop_err), "upload prepared preview: " + stop_err);
        require(renderer.update_editor_scene(authored_view, temp_assets.path(), stop_err),
                "restore authored instances using the prepared preview: " + stop_err);
        render_frames(2U);
        require(renderer.inspect_rendered_node(char_2).has_model_draw, "prepared preview binds to the scene");

        renderer.reset_editor_asset_cache();
        render_frames(3U);
        require(renderer.editor_scene_needs_sync() && renderer.instance_count() == 0U &&
                    renderer.triangle_count() == 0U && !renderer.inspect_rendered_node(char_2).has_model_draw,
                "cache reset leaves a drawable empty scene until the next submission");
        require(renderer.update_editor_scene(authored_view, temp_assets.path(), stop_err),
                "resubmit the same authored revision after cache reset: " + stop_err);
        render_frames(2U);
        require(renderer.inspect_rendered_node(char_2).has_model_draw,
                "the model renders again after the assets are reloaded");
    }

    if (renderer.gpu_visibility_available()) {
        constexpr std::string_view model_path = "hero/studio.naneasset.json";
        doc.node(char_2)->get().asset_path = model_path;
        doc.mark_content_changed();
        const auto studio_view = doc.build_render_view(cube_instances, model_instances, light_instances);
        std::string error;
        require(renderer.update_editor_scene(studio_view, temp_assets.path(), error), "load studio LOD fixture: " + error);
        const auto pose = make_pose(glm::vec3(0.0F, 0.2F, 0.0F));
        renderer.set_skinned_model_pose(char_2, model_path, pose);
        render_frames(3U);
        const auto diag = renderer.inspect_rendered_node(char_2);
        require(diag.uses_skinned_pool && diag.has_visibility_group && !diag.group_force_lod0 &&
                diag.indirect_index_counts.back() > 0U &&
                diag.indirect_vertex_offsets.back() == diag.draw_vertex_offset,
                "studio character has a skinned LOD5 indirect draw with the current pose offset");
        renderer.clear_skinned_model_poses();
    }

    // Opposite scalar weights must move independent instances in opposite directions.
    {
        constexpr std::string_view path = "hero/face.naneasset.json";
        doc.node(char_0)->get().asset_path = path;
        doc.node(char_1)->get().asset_path = path;
        doc.mark_content_changed();
        const auto view = doc.build_render_view(cube_instances, model_instances, light_instances);
        std::string error;
        require(renderer.update_editor_scene(view, temp_assets.path(), error), "load morph fixture: " + error);
        const auto morph = [](const float weight) {
            return std::array{glm::mat4(1.F), glm::mat4(1.F),
                glm::translate(glm::mat4(1.F), glm::vec3(weight, 0.F, 0.F))};
        };
        renderer.set_skinned_model_pose(char_0, path, morph(1.F));
        renderer.set_skinned_model_pose(char_1, path, morph(-1.F));
        render_frames(3U);
        const auto shot = capture_frame();
        const auto half = shot.height / 2U;
        const auto above = [&](unsigned x) {
            return sum_red_dominance(shot, shot.width*x/100U, 0U, shot.width*(x+21)/100U, half);
        };
        const auto below = [&](unsigned x) {
            return sum_red_dominance(shot, shot.width*x/100U, half, shot.width*(x+21)/100U, shot.height);
        };
        require(above(25) > 5000U && above(25) > below(25)*4U, "positive morph moves left patch up");
        require(below(54) > 5000U && below(54) > above(54)*4U, "negative morph moves right patch down");
        renderer.clear_skinned_model_poses();
    }

    {
        constexpr std::string_view path="hero/hair.naneasset.json";
        doc.node(char_0)->get().asset_path=path;
        doc.node(char_1)->get().asset_path=path;
        doc.mark_content_changed();
        const auto view=doc.build_render_view(cube_instances,model_instances,light_instances);
        std::string error;
        require(renderer.update_editor_scene(view,temp_assets.path(),error),"load TressFX fixtures: "+error);
        const auto pose=make_pose(glm::vec3(0.F));
        renderer.set_skinned_model_pose(char_0,path,pose);
        renderer.set_skinned_model_pose(char_1,path,pose);
        render_frames(5U);
        const auto left=renderer.inspect_rendered_node(char_0);
        const auto right=renderer.inspect_rendered_node(char_1);
        const char* setting=SDL_getenv("NANE_TRESSFX");
        const bool disabled=setting && std::string_view(setting)=="0";
        require(left.uses_skinned_pool && right.uses_skinned_pool &&
                right.draw_vertex_offset-left.draw_vertex_offset==(disabled?50:66),
                "pair of TressFX instances reserve disjoint motion history");
        using nane::HairMode;
        const auto original_hair = renderer.hair_render_settings();
        const auto original_counts = renderer.hair_draw_stats();
        require(!renderer.set_hair_render_settings({HairMode::full,-.25F}) &&
                !renderer.set_hair_render_settings({HairMode::mesh,1.1F}) &&
                !renderer.set_hair_render_settings({static_cast<HairMode>(255),1.F}) &&
                renderer.hair_render_settings()==original_hair,"reject invalid hair controls atomically");
        require(renderer.set_hair_render_settings({HairMode::mesh}),"switch off hair without reloading");
        render_frames(4U);
        require(!renderer.hair_draw_stats().guides && !renderer.hair_draw_stats().fibers,
                "baked view skips hair simulation and all fine hairs");
        require(renderer.set_hair_render_settings({HairMode::motion})==!disabled,
                "respect startup simulation capability");
        render_frames(4U);
        require(renderer.hair_draw_stats().guides==(disabled?0U:2U) &&
                renderer.hair_draw_stats().fibers==0,"restore motion on frozen skeletons");
        if (original_hair.mode==HairMode::full) {
            require(renderer.set_hair_render_settings({HairMode::full,.5F}),"switch fiber budget");
            render_frames(3U);
            require(original_counts.fibers>0 && renderer.hair_draw_stats().fibers*2==original_counts.fibers,
                    "halve the actual child instance count with no asset upload");
        } else {
            require(!renderer.set_hair_render_settings({HairMode::full}),"honor disabled hair resources");
        }
        require(renderer.set_hair_render_settings(original_hair),"restore original hair controls");
        render_frames(3U);
        require(renderer.inspect_rendered_node(char_1).draw_vertex_offset==right.draw_vertex_offset &&
                renderer.hair_draw_stats().fibers==original_counts.fibers,
                "quality switches preserve allocations and draw counts");
        // Move the scene node while its bone palette stays frozen, then
        // cross the simulation distance and return to a fresh history.
        auto turn=make_rows(glm::vec3(1.4F,0.F,-6.F));
        require(renderer.set_runtime_transform(char_1,turn),"prime hair node transform");
        render_frames(2U);
        turn.x={.9998F,-.02F,0.F,1.415F};
        turn.y={.02F,.9998F,0.F,0.F};
        require(renderer.set_runtime_transform(char_1,turn),"move hair node");
        render_frames(2U);
        require(renderer.set_runtime_transform(char_1,make_rows({1.4F,0.F,-38.F})),"far hair");
        render_frames(3U);
        require(renderer.set_runtime_transform(char_1,turn),"near hair");
        render_frames(3U);
        renderer.remove_skinned_model_pose(char_0);
        renderer.set_skinned_model_pose(char_1,path,make_pose(glm::vec3(.1F,0,0)));
        render_frames(4U);
        require(renderer.inspect_rendered_node(char_1).draw_vertex_offset==0,
                "TressFX history is rebuilt after palette compaction");
        renderer.clear_skinned_model_poses();
        constexpr std::string_view attached="hero/attached.naneasset.json";
        doc.node(char_0)->get().asset_path=attached;
        doc.node(char_1)->get().asset_path=attached;
        doc.mark_content_changed();
        require(renderer.update_editor_scene(doc.build_render_view(cube_instances,model_instances,light_instances),
                                             temp_assets.path(),error),"load attached fibres: "+error);
        renderer.set_skinned_model_pose(char_0,attached,pose);
        renderer.set_skinned_model_pose(char_1,attached,pose);
        render_frames(4U);
        require(renderer.inspect_rendered_node(char_1).draw_vertex_offset==50,
                "facial strips keep both palettes adjacent without a history allocation");
        if (original_hair.mode==HairMode::full) {
            // Each actor has one strip with three fibers and two with five.
            // At 50% the pair of five-fiber strips must split into 3 + 2.
            require(renderer.hair_draw_stats().fibers==26,"two independent 13-fiber faces");
            for (const auto& [fraction,total] : std::array{
                    std::pair{.5F,14U}, std::pair{.25F,6U}, std::pair{.08F,2U},
                    std::pair{0.F,0U}, std::pair{1.F,26U}}) {
                require(renderer.set_hair_render_settings({HairMode::full,fraction}),"scale facial hair");
                render_frames(3U);
                require(renderer.hair_draw_stats().fibers==total,"round fiber budget once per actor");
            }
        }
        renderer.clear_skinned_model_poses();
    }

    // G. Forward transparent dielectric glass blending (no Bayer screen-door checkerboard).
    {
        const auto write_quad_model = [&](const std::string_view model_name,
                                          const std::string_view material_name,
                                          const float half_extent,
                                          const std::array<float, 4U>& base_color,
                                          const float roughness,
                                          const std::string_view alpha_mode,
                                          const bool is_glass,
                                          const bool double_sided) {
            const std::filesystem::path dir = temp_assets.path() / model_name;
            std::filesystem::create_directories(dir / "mesh");
            std::filesystem::create_directories(dir / "materials");

            std::vector<TestVertex> vertices;
            std::vector<std::uint32_t> indices;
            std::vector<nane::CookedSkinVertex> unused_skin;
            add_quad_patch(vertices, indices, unused_skin, half_extent, 0.0F, 0U);
            const std::array<TestSubmesh, 1U> submeshes{{
                TestSubmesh{
                    .first_index = 0U,
                    .index_count = indices.size(),
                    .material_index = 0U,
                },
            }};
            require(
                write_bytes(dir / "mesh" / "quad.nanemesh", make_mesh_bytes(vertices, indices, submeshes)),
                "write static quad nanemesh");

            Json material{
                {"schema", "nane.asset"},
                {"version", 1U},
                {"kind", "material"},
                {"name", material_name},
                {"alpha_mode", alpha_mode},
                {"glass", is_glass},
                {"double_sided", double_sided},
                {"pbr",
                 {
                     {"base_color", {base_color[0], base_color[1], base_color[2], base_color[3]}},
                     {"metallic", 0.0F},
                     {"roughness", roughness},
                     {"ambient_occlusion", 1.0F},
                 }},
                {"textures", Json::object()},
            };
            if (alpha_mode=="mask") {
                // A green perforated sheet over red. White texels to one
                // side of the aperture enter the shell at depth zero.
                constexpr std::uint32_t size=64;
                for (const bool height:{false,true}) {
                    const std::string usage=height?"displacement":"base_color";
                    std::vector<std::uint8_t> pixels(size*size*4,255);
                    for (std::uint32_t y=0;y<size;++y) for (std::uint32_t x=0;x<size;++x) {
                        const auto offset=4*(y*size+x);
                        if (height) pixels[offset]=x<32?255:16;
                        else if (x>=24 && x<40) pixels[offset+3]=148;
                    }
                    const auto png=nane::encode_png_rgba(pixels,size,size);
                    require(png && write_bytes(dir/(usage+".png"),std::as_bytes(std::span(png.bytes))),
                            "write SPOM test pixels");
                    const auto ref=usage+".nanetexture.json";
                    require(write_json(dir/ref,{{"schema","nane.asset"},{"version",1},{"kind","texture"},
                        {"name",usage},{"usage",usage},{"source",usage+".png"},{"decode","deferred"},
                        {"color_space",height?"linear":"srgb"}}),"write SPOM test texture");
                    material["textures"][usage]=ref;
                }
                material["alpha_cutoff"]=.50F;
                material["spom"]={{"displacement_scale",.80F},{"displacement_center",0.F},{"max_steps",32}};
            }
            require(
                write_json(dir / "materials" / "0_surface.nanematerial.json", material),
                "write static quad material");

            const Json metadata{
                {"schema", "nane.asset"},
                {"version", 1U},
                {"kind", "model"},
                {"name", model_name},
                {"mesh", "mesh/quad.nanemesh"},
                {"generate_lods", false},
                {"geometry",
                 {
                     {"vertex_count", vertices.size()},
                     {"index_count", indices.size()},
                     {"index_type", "uint32"},
                     {"primitive", "triangles"},
                     {"vertex_stride", nane::cooked_mesh_vertex_stride},
                 }},
                {"materials", {"materials/0_surface.nanematerial.json"}},
                {"submeshes",
                 {
                     {
                         {"name", "quad_submesh"},
                         {"first_index", 0U},
                         {"index_count", indices.size()},
                         {"material_index", 0U},
                         {"material", "materials/0_surface.nanematerial.json"},
                     },
                 }},
            };
            require(
                write_json(dir / (std::string(model_name) + ".naneasset.json"), metadata),
                "write static quad naneasset.json");
        };

        write_quad_model(
            "opaque_bg",
            "OpaqueRed",
            2.0F,
            {1.0F, 0.05F, 0.03F, 1.0F},
            0.8F,
            "opaque",
            false,
            true);
        write_quad_model(
            "blue_glass",
            "BlueGlass",
            2.5F,
            {0.08F, 0.55F, 0.95F, 0.35F},
            0.06F,
            "blend",
            true,
            true);

        write_quad_model("relief","Perforated",2.5F,{.025F,.96F,.025F,.8F},.76F,"mask",false,true);
        const auto build_glass_scene = [&](const bool include_glass) {
            nane::SceneDocument glass_doc;
            static_cast<void>(glass_doc.create_node("Sky", nane::SceneNodeKind::environment));
            static_cast<void>(glass_doc.create_node("Sun", nane::SceneNodeKind::directional_light));
            const nane::SceneNodeId light_id =
                glass_doc.create_node("KeyLight", nane::SceneNodeKind::point_light);
            if (auto node = glass_doc.node(light_id)) {
                node->get().transform.translation = glm::vec3(0.0F, 0.0F, -1.5F);
                node->get().light = nane::PunctualLight{
                    .color = glm::vec3(1.0F, 1.0F, 1.0F),
                    .intensity_candela = 900.0F,
                    .range = 30.0F,
                };
            }
            const nane::SceneNodeId bg_id =
                glass_doc.create_node("BgQuad", nane::SceneNodeKind::model);
            if (auto node = glass_doc.node(bg_id)) {
                node->get().asset_path = "opaque_bg/opaque_bg.naneasset.json";
                node->get().transform.translation = glm::vec3(0.0F, 0.0F, -5.5F);
            }
            if (include_glass) {
                const nane::SceneNodeId glass_id =
                    glass_doc.create_node("GlassQuad", nane::SceneNodeKind::model);
                if (auto node = glass_doc.node(glass_id)) {
                    node->get().asset_path = "blue_glass/blue_glass.naneasset.json";
                    node->get().transform.translation = glm::vec3(0.0F, 0.0F, -4.0F);
                }
            }
            return glass_doc;
        };

        struct PatchMetrics final {
            double mean_r = 0.0;
            double mean_g = 0.0;
            double mean_b = 0.0;
            double mean_neighbor_diff = 0.0;
        };
        const auto measure_center_patch = [](const nane::ScreenshotCapture& shot) {
            const std::uint32_t cx = shot.width / 2U;
            const std::uint32_t cy = shot.height / 2U;
            const std::uint32_t x0 = cx > 8U ? cx - 8U : 0U;
            const std::uint32_t y0 = cy > 8U ? cy - 8U : 0U;
            const std::uint32_t x1 = std::min(shot.width, x0 + 16U);
            const std::uint32_t y1 = std::min(shot.height, y0 + 16U);
            std::uint64_t sum_r = 0U;
            std::uint64_t sum_g = 0U;
            std::uint64_t sum_b = 0U;
            std::uint64_t sample_count = 0U;
            std::uint64_t diff_sum = 0U;
            std::uint64_t diff_pairs = 0U;
            const auto pixel_idx = [&](const std::uint32_t x, const std::uint32_t y) {
                return (static_cast<std::size_t>(y) * shot.width + x) * 4U;
            };
            const auto abs_u8 = [](const std::uint8_t a, const std::uint8_t b) noexcept {
                return static_cast<std::uint64_t>(a > b ? (a - b) : (b - a));
            };
            for (std::uint32_t y = y0; y < y1; ++y) {
                for (std::uint32_t x = x0; x < x1; ++x) {
                    const std::size_t idx = pixel_idx(x, y);
                    sum_r += shot.rgba[idx + 0U];
                    sum_g += shot.rgba[idx + 1U];
                    sum_b += shot.rgba[idx + 2U];
                    ++sample_count;
                    if (x + 1U < x1) {
                        const std::size_t right = pixel_idx(x + 1U, y);
                        diff_sum += abs_u8(shot.rgba[idx + 0U], shot.rgba[right + 0U]);
                        diff_sum += abs_u8(shot.rgba[idx + 1U], shot.rgba[right + 1U]);
                        diff_sum += abs_u8(shot.rgba[idx + 2U], shot.rgba[right + 2U]);
                        diff_pairs += 3U;
                    }
                    if (y + 1U < y1) {
                        const std::size_t down = pixel_idx(x, y + 1U);
                        diff_sum += abs_u8(shot.rgba[idx + 0U], shot.rgba[down + 0U]);
                        diff_sum += abs_u8(shot.rgba[idx + 1U], shot.rgba[down + 1U]);
                        diff_sum += abs_u8(shot.rgba[idx + 2U], shot.rgba[down + 2U]);
                        diff_pairs += 3U;
                    }
                }
            }
            require(sample_count > 0U && diff_pairs > 0U, "center patch is non-empty");
            return PatchMetrics{
                .mean_r = static_cast<double>(sum_r) / static_cast<double>(sample_count),
                .mean_g = static_cast<double>(sum_g) / static_cast<double>(sample_count),
                .mean_b = static_cast<double>(sum_b) / static_cast<double>(sample_count),
                .mean_neighbor_diff =
                    static_cast<double>(diff_sum) / static_cast<double>(diff_pairs),
            };
        };

        for (const nane::VisibilitySettings::Backend backend : backends) {
            const bool is_gpu = backend == nane::VisibilitySettings::Backend::gpu;
            renderer.invalidate_editor_scene();
            nane::VisibilitySettings vis{};
            vis.frustum = true;
            vis.occlusion = is_gpu;
            vis.lod = true;
            vis.dynamic_shadows = true;
            vis.backend = backend;
            vis.coarse_front_to_back = true;
            renderer.set_visibility_settings(vis);

            std::vector<nane::SceneGpuInstance> cubes_bg;
            std::vector<nane::SceneModelInstance> models_bg;
            std::vector<nane::ScenePunctualLight> lights_bg;
            nane::SceneDocument doc_bg = build_glass_scene(false);
            const nane::SceneRenderView view_bg =
                doc_bg.build_render_view(cubes_bg, models_bg, lights_bg);
            std::string sync_err;
            require(renderer.update_editor_scene(view_bg, temp_assets.path(), sync_err),
                    "sync opaque background scene: " + sync_err);
            render_frames(3U);
            const nane::ScreenshotCapture shot_bg = capture_frame();
            const PatchMetrics m_bg = measure_center_patch(shot_bg);
            require(m_bg.mean_r > 80.0 && m_bg.mean_r > m_bg.mean_b + 30.0,
                    "opaque background quad renders bright red before glass overlay");

            std::vector<nane::SceneGpuInstance> cubes_glass;
            std::vector<nane::SceneModelInstance> models_glass;
            std::vector<nane::ScenePunctualLight> lights_glass;
            nane::SceneDocument doc_glass = build_glass_scene(true);
            const nane::SceneRenderView view_glass =
                doc_glass.build_render_view(cubes_glass, models_glass, lights_glass);
            require(renderer.update_editor_scene(view_glass, temp_assets.path(), sync_err),
                    "sync transparent glass scene: " + sync_err);
            render_frames(3U);
            const nane::ScreenshotCapture shot_glass = capture_frame();
            const PatchMetrics m_glass = measure_center_patch(shot_glass);
            require(m_glass.mean_r > 35.0 && m_glass.mean_r < m_bg.mean_r,
                    "dielectric glass transmits attenuated red background behind it");
            require(m_glass.mean_b > m_bg.mean_b + 12.0 && m_glass.mean_g > m_bg.mean_g + 8.0,
                    "dielectric glass contributes cyan-blue tint/reflection over background");
            require(m_glass.mean_neighbor_diff < 6.0,
                    "transparent glass blends smoothly without Bayer screen-door checkerboard");
            if (is_gpu && renderer.fsr3_available()) {
                require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::fsr3), "activate scaled FSR");
                render_frames(6);
                const auto scaled = measure_center_patch(capture_frame());
                require(scaled.mean_r > 35.0 && scaled.mean_g > m_bg.mean_g + 8.0,
                        "scaled FSR keeps the textured surface behind glass");
                require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::off), "restore native rendering");
            }

            // Test a material that does not use the strand lighting model.
            // The texture alpha alone is above the cutoff in the hole, but
            // multiplying by the material factor puts it below the cutoff.
            renderer.invalidate_editor_scene();
            auto cutout=build_glass_scene(false);
            const auto sheet=cutout.create_node("Relief",nane::SceneNodeKind::model);
            auto& surface=cutout.node(sheet)->get();
            surface.asset_path="relief/relief.naneasset.json";
            surface.transform.translation={0.F,0.F,-4.F};
            const auto view=cutout.build_render_view(cubes_glass,models_glass,lights_glass);
            require(renderer.update_editor_scene(view,temp_assets.path(),sync_err),"load cutout relief: "+sync_err);
            const std::array point{nane::RuntimePointLight{.position={.45F,.45F,-1.8F},.range=10.F}};
            const auto authored_count=renderer.local_light_count();
            auto plain=point.front();
            plain.source_radius=nane::RuntimePointLight::unshadowed;
            plain.position.x=150.F;
            std::vector<nane::RuntimePointLight> mixed(2*nane::max_shadowed_runtime_lights,plain);
            mixed.back()=point.front();
            require(renderer.set_runtime_lights(mixed,1.F) && renderer.local_light_count()==authored_count+mixed.size(),
                    "surface lights share the scene buffer without consuming shadow slots");
            render_frames(3U);
            mixed.front().scattering=.1F;
            require(!renderer.set_runtime_lights(mixed,1.F),"surface lights reject volumetric scattering");
            std::fill(mixed.begin(),mixed.end(),point.front());
            require(!renderer.set_runtime_lights(mixed,1.F) && renderer.local_light_count()==authored_count+mixed.size(),
                    "shadow overflow preserves mixed batch");
            mixed.assign(nane::maximum_local_lights+1,plain);
            require(!renderer.set_runtime_lights(mixed,1.F),"surface lights respect the total scene budget");
            require(renderer.set_runtime_lights(std::span{&plain,1U},1.F),"remove all cached cube lights");
            render_frames(3U);
            require(renderer.set_runtime_lights(point,1.F),"enable point shadow atlas");
            const auto initial=renderer.depth_prepass();
            for (const auto mode:{nane::DepthPrepass::off,nane::DepthPrepass::full}) {
                require(renderer.set_depth_prepass(mode),"change SPOM prepass");
                render_frames(5U);
                for (int i=0;i<120 && renderer.resident_editor_texture_count()<2;++i) render_frames(1U);
                const auto shot=capture_frame();
                const auto center=measure_center_patch(shot);
                require(center.mean_r>80 && center.mean_r>center.mean_g+30,
                        "masked SPOM hole reveals the red background through the prepass");
                for (const auto x:{shot.width/3,2*shot.width/3}) {
                    const auto i=4*(std::size_t(shot.height/2)*shot.width+x);
                    require(shot.rgba[i+1]>shot.rgba[i]+25,"both relief heights keep opaque green texels");
                }
            }
            require(renderer.set_depth_prepass(initial,false),"restore depth mode");
            require(renderer.set_runtime_lights({},1.F),"clear point shadow atlas");
        }
    }

    // A flat surface reflects a light at (0, 0, -6) near (0, -1, -3).
    // No volume, GI, visible light mesh or moving wave can account for this highlight.
    for (const auto kind : {nane::SceneNodeKind::ocean, nane::SceneNodeKind::lake}) {
        renderer.set_lighting_paused(true);
        renderer.invalidate_editor_scene();
        nane::SceneDocument water;
        auto& surface = water.node(water.create_node("Water", kind))->get();
        surface.transform.translation = {0.F, -1.F, -4.F};
        surface.ocean.wave_height = 0.F;
        surface.ocean.foam = 0.F;
        surface.ocean.transparency = 0.F;
        surface.ocean.width = surface.ocean.length = 20.F;
        std::string error;
        const auto view = water.build_render_view(cube_instances, model_instances, light_instances);
        require(renderer.update_editor_scene(view, temp_assets.path(), error), "load water: " + error);
        const std::array lamp{nane::RuntimePointLight{
            .position = {0.F, 0.F, -6.F}, .range = 8.F, .color = {1.F, 0.F, 0.F},
            .intensity_candela = 250.F, .source_radius = nane::RuntimePointLight::unshadowed,
            .voxel_gi = false}};
        render_frames(3);
        const auto baseline = capture_frame();
        const auto red_changes = [&](const nane::ScreenshotCapture& shot) {
            require(shot.width == baseline.width && shot.height == baseline.height, "water capture extents");
            unsigned changed = 0;
            for (auto y = shot.height / 2; y < shot.height; ++y) {
                for (auto x = shot.width / 4; x < 3 * shot.width / 4; ++x) {
                    const auto offset = (std::size_t(y) * shot.width + x) * 4;
                    if (shot.rgba[offset] > baseline.rgba[offset] + 12) ++changed;
                }
            }
            return changed;
        };
        for (const auto backend : {nane::LocalLightBackend::forward, nane::LocalLightBackend::clustered}) {
            require(renderer.set_local_light_backend(backend), "choose water light backend");
            require(renderer.set_runtime_lights(lamp, 1.F), "enable reflected lamp");
            render_frames(3);
            const auto lit = capture_frame();
            require(red_changes(lit) > 15, "water reflects the red point light");
            if (renderer.set_bloom_enabled(true)) {
                render_frames(3);
                require(red_changes(capture_frame()) > red_changes(lit), "bloom spreads the reflected highlight");
                if (kind == nane::SceneNodeKind::ocean && backend == nane::LocalLightBackend::clustered) {
                    auto reflective = surface.ocean;
                    reflective.shore_reflections = 0.8F;
                    renderer.set_ocean_surface(reflective);
                    renderer.set_camera_focus_state({.active = true, .focus_distance_meters = 2.F});
                    require(renderer.set_exposure_settings({.mode = nane::ExposureMode::automatic}),
                            "meter the scene before bloom");
                    render_frames(4);
                    const auto combined = capture_frame();
                    require(combined.width == lit.width && combined.height == lit.height &&
                            renderer.exposure_state().invalid_sample_count == 0,
                            "shore reflections, focus and bloom preserve finite HDR input");
                    require(renderer.set_smaa_mode(nane::SmaaMode::t2x) &&
                            renderer.set_anti_aliasing(nane::AntiAliasingMethod::smaa), "enable temporal SMAA");
                    render_frames(5);
                    require(capture_frame().width == lit.width, "bloom scratch can be reused by temporal SMAA");
                    if (renderer.fsr3_available()) {
                        require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::fsr3), "switch bloom to FSR");
                        render_frames(5);
                        require(capture_frame().height == lit.height, "FSR reconstructs after bloom");
                    }
                    require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::off) &&
                            renderer.set_smaa_mode(nane::SmaaMode::x1), "restore AA after bloom");
                    require(renderer.set_exposure_settings({}), "restore fixed exposure");
                    renderer.set_camera_focus_state({});
                    renderer.set_ocean_surface(surface.ocean);
                }
                require(renderer.set_bloom_enabled(false), "disable bloom");
            }
            require(renderer.set_runtime_lights({}, 1.F), "remove reflected lamp");
            render_frames(3);
            require(red_changes(capture_frame()) == 0, "removing the lamp clears the highlight");
        }
        require(renderer.set_local_light_backend(nane::LocalLightBackend::forward), "restore forward lighting");
        renderer.set_lighting_paused(false);
    }

    {
        // Freeze the emitter clock so both simulation paths are compared at the same age.
        renderer.set_lighting_paused(true);
        renderer.invalidate_editor_scene();
        nane::SceneDocument effects;
        const auto layer = nane::particle_preset(nane::ParticlePreset::smoke);
        const auto smoke = effects.create_node("Smoke", nane::SceneNodeKind::particle_emitter);
        auto& node = effects.node(smoke)->get();
        node.vfx = layer.settings;
        node.vfx.seed = 65535;
        node.material.base_color = layer.color;
        node.transform.translation = {0, -1.4F, -5};
        std::string error;
        const auto sync = [&] {
            effects.mark_content_changed();
            const auto view = effects.build_render_view(cube_instances, model_instances, light_instances);
            require(renderer.update_editor_scene(view, temp_assets.path(), error), "sync particle emitter: " + error);
            render_frames(3);
        };
        const auto different_pixels = [](const auto& a, const auto& b, int tolerance) {
            require(a.width == b.width && a.height == b.height, "particle capture extents match");
            unsigned pixels = 0;
            for (std::size_t i = 0; i < a.rgba.size(); i += 4) {
                for (int channel = 0; channel < 3; ++channel) {
                    if (std::abs(int(a.rgba[i + channel]) - int(b.rgba[i + channel])) > tolerance) {
                        ++pixels;
                        break;
                    }
                }
            }
            return pixels;
        };
        sync();
        const auto gpu = capture_frame();
        node.vfx.cpu_simulation = true;
        sync();
        require(different_pixels(gpu, capture_frame(), 2) < 10, "CPU and GPU cloud sprites agree at a fixed time");
        node.visible = false;
        sync();
        const auto empty = capture_frame();
        require(different_pixels(gpu, empty, 8) > 100, "smoke changes visible pixels");
        const auto bolt = nane::particle_preset(nane::ParticlePreset::lightning);
        require(renderer.emit_particle_burst(bolt, glm::translate(glm::mat4(1.F), glm::vec3(0, -1.4F, -5))),
                "spawn a bolt in a scene without visible emitters");
        render_frames(3);
        require(different_pixels(empty, capture_frame(), 12) > 70, "gameplay bolt produces a visible ribbon");
        renderer.clear_particle_bursts();
        render_frames(3);
        require(different_pixels(empty, capture_frame(), 2) < 10, "clearing bursts restores the original image");
        renderer.set_lighting_paused(false);
    }

    std::cout << "nane_renderer_skinning_tests passed all checks\n";
}

} // namespace

int main() {
    try {
        run();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "nane_renderer_skinning_tests failed: " << error.what() << '\n';
        return 1;
    }
}
