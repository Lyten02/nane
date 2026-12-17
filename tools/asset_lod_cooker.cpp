#include "cooked_model_asset.hpp"
#include "model_lod.hpp"
#include "png_encoder.hpp"
#include "octahedral_impostor_baker.hpp"
#include "texture_compression.hpp"
#include <charconv>
#include "spherical_impostor_baker.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using Json = nlohmann::json;
constexpr std::size_t geometry_budget = 512ULL * 1024 * 1024 - 512;
constexpr auto missing = std::numeric_limits<std::uint32_t>::max();
Json read_json(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit);
    if (!file) throw std::runtime_error("Cannot open " + path.string());
    return Json::parse(file);
}
void write_json(const std::filesystem::path &path, const Json &json) {
    auto temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file << json.dump(2) << '\n';
    }
    std::filesystem::rename(temporary, path);
}
template<class T> void write(std::ofstream &file, const T &value) {
    static_assert(std::endian::native == std::endian::little);
    file.write(reinterpret_cast<const char *>(&value), sizeof(value));
}
nane::CookedModelAsset load(const std::filesystem::path &root, const std::filesystem::path &path) {
    auto result = nane::load_cooked_model_asset(root, path);
    if (!result) throw std::runtime_error(path.string() + ": " + result.error().message);
    return std::move(result).value();
}
Json describe(const nane::CookedModelAsset &model, const std::filesystem::path &path) {
    std::array<std::uint64_t,nane::model_lod_count> triangles{};
    std::array<float,nane::model_lod_count> errors{};
    for (const auto &mesh : model.submeshes) {
        for (std::size_t i = 0; i < nane::model_lod_count; ++i) {
            triangles[i] += mesh.lod_count[i] / 3;
            errors[i] = std::max(errors[i], mesh.lod_error[i]);
        }
    }
    return {{"asset",path.generic_string()},{"triangles",triangles},{"errors",errors},
            {"geometry_bytes",model.vertices.size()*48+model.indices.size()*4}};
}
void cook(const std::filesystem::path &root, const std::filesystem::path &path,
          nane::CookedModelAsset model, const nane::ModelLodUvPolicy uv_policy) {
    if (model.is_skinned() || model.prebaked_lods)
        throw std::runtime_error("Offline LOD cooking requires a static source mesh: " + path.string());
    model.generate_lods = true;
    nane::prepare_model_lods(model, root, uv_policy);
    auto metadata = read_json(root/path);
    auto name = path.filename().string();
    name.resize(name.size()-std::string_view(".naneasset.json").size());
    Json references = Json::array();
    float previous_error = 0;
    for (std::size_t level = 1; level < nane::model_lod_count; ++level) {
        std::vector<nane::CookedModelVertex> vertices;
        std::vector<std::uint32_t> indices, remap(model.vertices.size(),missing);
        Json sections = Json::array();
        float max_error = 0.0F;
        double weighted_error = 0.0;
        std::uint64_t total_base_indices = 0U;
        for (const auto &part : model.submeshes) {
            const auto first = indices.size();
            for (std::uint32_t i = 0; i < part.lod_count[level]; ++i) {
                const auto old = model.indices[part.lod_first[level]+i];
                if (remap[old] == missing) {
                    remap[old] = static_cast<std::uint32_t>(vertices.size());
                    vertices.push_back(model.vertices[old]);
                }
                indices.push_back(remap[old]);
            }
            if (indices.size() == first) throw std::runtime_error("LOD lost a material section");
            max_error = std::max(max_error, part.lod_error[level]);
            weighted_error += static_cast<double>(part.lod_error[level]) *
                static_cast<double>(part.index_count);
            total_base_indices += part.index_count;
            sections.push_back({{"name",part.name},{"first_index",first},
                {"index_count",indices.size()-first},{"material_index",part.material_index},
                {"material",metadata["materials"][part.material_index]},
                {"geometric_error",part.lod_error[level]}});
        }
        float error = total_base_indices > 0U
            ? static_cast<float>(weighted_error / static_cast<double>(total_base_indices))
            : max_error;
        const auto lod_name = name+"_LOD"+std::to_string(level);
        const auto mesh_relative = std::filesystem::path("meshes")/(lod_name+".nanemesh");
        const auto destination = root/path.parent_path()/mesh_relative;
        std::filesystem::create_directories(destination.parent_path());
        {
            std::ofstream file(destination,std::ios::binary|std::ios::trunc);
            file.exceptions(std::ios::badbit|std::ios::failbit);
            file.write("VCRMESH\0",8);
            write(file,std::uint32_t{1});write(file,std::uint32_t{48});
            write(file,std::uint64_t{vertices.size()});write(file,std::uint64_t{indices.size()});
            write(file,static_cast<std::uint32_t>(sections.size()));write(file,std::uint32_t{0});
            for (const auto &section : sections) {
                write(file,section["first_index"].get<std::uint64_t>());
                write(file,section["index_count"].get<std::uint64_t>());
                write(file,section["material_index"].get<std::uint32_t>());write(file,std::uint32_t{0});
            }
            file.write(reinterpret_cast<const char *>(vertices.data()),static_cast<std::streamsize>(vertices.size()*48));
            file.write(reinterpret_cast<const char *>(indices.data()),static_cast<std::streamsize>(indices.size()*4));
        }
        auto lod = metadata;
        lod.erase("lods");
        lod["name"] = lod_name;
        lod["generate_lods"] = false;
        lod["mesh"] = mesh_relative.generic_string();
        lod["geometry"]["vertex_count"] = vertices.size();
        lod["geometry"]["index_count"] = indices.size();
        lod["submeshes"] = sections;
        // Collision must be rebuilt from the derivative geometry, never inherit
        // triangle arrays/bounds authored for another mesh representation.
        lod.erase("collision");
        const auto lod_relative = path.parent_path()/(lod_name+".naneasset.json");
        write_json(root/lod_relative,lod);
        static_cast<void>(load(root,lod_relative));
        error = std::max(error,previous_error+1.0e-6F);
        references.push_back({{"model",lod_relative.generic_string()},{"geometric_error",error}});
        previous_error = error;
    }
    if (model.vegetation && !metadata.contains("detail_aa")) metadata["detail_aa"] = "coverage";
    metadata["generate_lods"] = true;
    metadata["lods"] = references;
    write_json(root/path,metadata);
    std::cout << describe(model,path).dump() << std::endl;
}
// Recognize derivatives from older cooker versions. Hand-authored chains keep
// their own budgets and material sections unless explicitly passed to "cook".
bool generated_chain(const std::filesystem::path& root, const std::filesystem::path& path,
                     const nane::CookedModelAsset& model) {
    const auto stem = path.stem().stem().string();
    for (std::size_t i = 0; i < model.lods.size(); ++i) {
        const auto expected = path.parent_path() / (stem + "_LOD" + std::to_string(i + 1U) + ".naneasset.json");
        if (model.lods[i].model != expected) return false;
        const auto metadata = read_json(root / expected);
        if (!std::ranges::all_of(metadata.at("submeshes"), [](const auto& part) {
                return part.contains("geometric_error");
            })) return false;
    }
    return true;
}

void cook_impostor(const std::filesystem::path& root, const std::filesystem::path& path,
                   const nane::CookedModelAsset& model) {
    const auto views = nane::bake_tree_views(model, root);
    const auto stem = path.stem().stem().string() + "_Sphere";
    const auto package = root / path.parent_path();
    const auto texture_dir = std::filesystem::path("textures");
    std::filesystem::create_directories(package / texture_dir);
    const auto write_atlas = [&](std::string name, const auto& pixels, int width, int height,
                                 const char* usage, const char* color_space) {
        const auto png = nane::encode_png_rgba(pixels, width, height);
        if (!png) throw std::runtime_error(png.error);
        const auto source = texture_dir / (name + ".png");
        const auto atlas = texture_dir / (name + ".nanetexture.json");
        auto temp = package / source;
        temp += ".tmp";
        {
            std::ofstream file(temp, std::ios::binary | std::ios::trunc);
            file.exceptions(std::ios::badbit | std::ios::failbit);
            file.write(reinterpret_cast<const char*>(png.bytes.data()), static_cast<std::streamsize>(png.bytes.size()));
        }
        std::filesystem::rename(temp, package / source);
        write_json(package/atlas, {{"schema","nane.asset"},{"version",1},{"kind","texture"},{"name",name},
            {"usage",usage},{"color_space",color_space},{"decode","deferred"},{"clamp_to_edge",true},
            {"source",source.generic_string()}});
        return atlas.generic_string();
    };
    auto metadata = read_json(root/path);
    const auto c = views.center, r = views.radii;
    metadata["spherical_impostor"] = {
        {"atlas",write_atlas(stem,views.rgba,views.width,views.height,"base_color","srgb")},
        {"normal_depth",write_atlas(stem+"_NormalDepth",views.normal_depth,views.light_width,views.light_height,"normal","linear")},
        {"surface",write_atlas(stem+"_Surface",views.surface,views.light_width,views.light_height,"metallic_roughness","linear")},
        {"center",{c.x,c.y,c.z}}, {"half_extents",{r.x,r.y,r.z}}};
    write_json(root/path,metadata);
    std::cout << path.generic_string() << ": 32 baked views, 20 shell triangles" << std::endl;
}

void cook_card(const std::filesystem::path& root, const std::filesystem::path& path,
               const nane::CookedModelAsset& model, const nane::ImpostorBakeOptions& options) {
    using namespace nane;
    auto views = bake_impostor_card(model,root,options);
    const std::string type(impostor_names[static_cast<unsigned>(options.type)]);
    const auto stem = path.stem().stem().string() + "_" + type;
    const auto package = root / path.parent_path();
    std::filesystem::create_directories(package / "textures");
    std::uint64_t bytes = 0;
    const auto atlas = [&](std::string name, std::vector<std::uint8_t> pixels,
                           CookedTextureSemantic semantic, const char* usage) {
        const bool color = semantic == CookedTextureSemantic::base_color;
        const auto texture = "textures/"+name+".nanetexture.json";
        const auto source = "textures/"+name+(options.bc7 ? ".nanetex" : ".png");
        Json doc{{"schema","nane.asset"},{"version",1},{"kind","texture"},{"name",name},{"usage",usage},
                 {"color_space",color ? "srgb" : "linear"},{"clamp_to_edge",true},{"source",source}};
        std::vector<std::uint8_t> payload;
        if (options.bc7) {
            CookedTextureAsset image;
            image.semantic = semantic;
            image.color_space = color ? CookedTextureColorSpace::srgb : CookedTextureColorSpace::linear;
            image.width = image.height = static_cast<unsigned>(views.width);
            image.row_stride_bytes = image.width*4;
            image.pixels = std::move(pixels);
            std::string error;
            unsigned levels{};
            if (!cook_texture_to_nanetex(image, color ? .5F : 0.F, CookedTexturePixelFormat::bc7_unorm,
                                         payload,levels,error)) throw std::runtime_error(error);
            bytes += payload.size()-nanetex_header_bytes;
            doc["storage"]="bc7";
        } else {
            auto png = encode_png_rgba(pixels,views.width,views.height);
            if (!png) throw std::runtime_error(png.error);
            payload.assign(png.bytes.begin(),png.bytes.end());
            for (int n=views.width; n; n/=2) bytes += std::uint64_t(n)*n*4;
            doc["decode"]="deferred";
        }
        auto temp = package / source;
        temp += ".tmp";
        {
            std::ofstream file(temp, std::ios::binary | std::ios::trunc);
            file.exceptions(std::ios::badbit | std::ios::failbit);
            file.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
            file.close();
        }
        std::filesystem::rename(temp,package/source);
        write_json(package/texture,doc);
        return texture;
    };
    const auto c=views.center, r=views.radii;
    Json geometry{{"type",impostor_geometry_names[static_cast<unsigned>(options.geometry)]}};
    for (auto p : views.points) geometry["points"].push_back({p.x,p.y});
    const bool strips = options.geometry == ImpostorGeometry::horizontal_strips;
    if (strips) geometry["strip_count"] = views.points.size()/4;
    auto metadata = read_json(root/path);
    auto& variants = metadata["impostors"];
    variants["version"]=1;
    const auto previous = std::ranges::find(model.impostors,options.type,&ImpostorCard::type);
    variants[type] = {{"grid",options.grid},{"tile_size",impostor_tile},{"geometry",std::move(geometry)},
        {"center",{c.x,c.y,c.z}},{"half_extents",{r.x,r.y,r.z}},
        {"atlas",atlas(stem,std::move(views.rgba),CookedTextureSemantic::base_color,"base_color")},
        {"normal_depth",atlas(stem+"_NormalDepth",std::move(views.normal_depth),CookedTextureSemantic::normal,"normal")},
        {"surface",atlas(stem+"_Surface",std::move(views.surface),CookedTextureSemantic::metallic_roughness,"metallic_roughness")}};
    if (previous!=model.impostors.end() && previous->diameter_scale!=1.F)
        variants[type]["diameter_scale"] = previous->diameter_scale;
    write_json(root/path,metadata);
    std::cout << path.generic_string() << ": " << type << " " << options.grid*options.grid << " views, "
              << (strips ? views.points.size()/2 : views.points.size()-2) << " triangles, estimated atlas VRAM "
              << bytes << " bytes incl. mips (" << (options.bc7 ? "BC7" : "RGBA8") << ")\n";
}

void inspect(const std::filesystem::path &root, const std::filesystem::path &path) {
    auto model = load(root,path);
    if (model.prebaked_lods) {
        std::cout << describe(model, path).dump() << std::endl;
        return;
    }
    if (model.lods.empty()) nane::prepare_model_lods(model, root);
    else {
        std::vector<nane::CookedModelAsset> levels;
        for (const auto &reference : model.lods) levels.push_back(load(root,reference.model));
        nane::prepare_authored_model_lods(model,levels,geometry_budget,root);
    }
    std::cout << describe(model,path).dump() << std::endl;
}
}
int main(int argc,char **argv) {
    try {
        const std::string_view command = argc >= 2 ? argv[1] : "";
        if (argc < 4 || (command != "cook" && command != "cook-preserve-uv" &&
                        command != "inspect" && command != "cook-vegetation" && command != "cook-impostor"))
            throw std::runtime_error("Usage: nane_asset_lod_cooker cook|cook-preserve-uv|inspect|cook-vegetation|cook-impostor ASSET_ROOT MODEL...");
        const auto uv_policy = command == "cook-preserve-uv" ? nane::ModelLodUvPolicy::preserve_mapping
                                                             : nane::ModelLodUvPolicy::standard;
        const std::filesystem::path root(argv[2]);
        nane::ImpostorBakeOptions options;
        int first = 3;
        while (command == "cook-impostor" && first < argc && std::string_view(argv[first]).starts_with("--")) {
            const std::string_view key(argv[first++]);
            if (first >= argc) throw std::invalid_argument("Missing bake option value.");
            const std::string_view value(argv[first++]);
            if (key == "--type") {
                const auto type = nane::parse_impostor_option<nane::ImpostorType>(value,nane::impostor_names);
                if (!type || *type == nane::ImpostorType::off || *type == nane::ImpostorType::per_model) throw std::invalid_argument("Invalid impostor type.");
                options.type = *type;
            } else if (key == "--geometry") {
                const auto geometry = nane::parse_impostor_option<nane::ImpostorGeometry>(value,nane::impostor_geometry_names);
                if (!geometry) throw std::invalid_argument("Invalid impostor geometry.");
                options.geometry = *geometry;
            } else if (key == "--grid" || key == "--strips") {
                auto& n = key == "--grid" ? options.grid : options.strips;
                const auto end = value.data()+value.size();
                const auto parsed = std::from_chars(value.data(),end,n);
                if (parsed.ec != std::errc{} || parsed.ptr != end) throw std::invalid_argument("Invalid grid or strip count.");
            } else if (key == "--format" && (value == "bc7" || value == "rgba8")) options.bc7 = value == "bc7";
            else throw std::invalid_argument("Invalid bake option " + std::string(key));
        }
        if (first == argc) throw std::invalid_argument("No models specified.");
        for (int i = first; i < argc; ++i) {
            const std::filesystem::path path(argv[i]);
            if (command == "inspect") {
                inspect(root, path);
                continue;
            }
            auto model = load(root, path);
            if (command == "cook-impostor") {
                if (nane::is_card(options.type)) cook_card(root,path,model,options);
                else cook_impostor(root, path, model);
                continue;
            }
            if (command == "cook-vegetation" && (!model.vegetation || !model.generate_lods ||
                model.is_skinned() || model.prebaked_lods || !generated_chain(root, path, model))) continue;
            cook(root, path, std::move(model), uv_policy);
            if (command == "cook-vegetation") inspect(root, path);
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
