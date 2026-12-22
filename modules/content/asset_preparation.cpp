#include "asset_preparation.hpp"
#include "job_system.hpp"
#include "texture_compression.hpp"
#include "model_lod.hpp"
#include "gpu_grass.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace nane {
namespace {
struct StringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(const std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

using TransparentStringSet =
    std::unordered_set<std::string, StringHash, std::equal_to<>>;
using TransparentStringIndexMap =
    std::unordered_map<std::string, std::size_t, StringHash, std::equal_to<>>;

[[nodiscard]] float srgb_to_linear_channel(const float c) noexcept {
    const float clamped = std::clamp(c, 0.0F, 1.0F);
    return clamped <= 0.04045F
        ? clamped / 12.92F
        : std::pow((clamped + 0.055F) / 1.055F, 2.4F);
}

[[nodiscard]] const std::array<float, 256>& srgb_to_linear_lut() noexcept {
    static const std::array<float, 256> lut = []() {
        std::array<float, 256> table{};
        for (std::size_t i = 0U; i < table.size(); ++i) {
            table[i] = srgb_to_linear_channel(static_cast<float>(i) / 255.0F);
        }
        return table;
    }();
    return lut;
}

void append_impostor_material(CookedModelAsset& model, const CookedModelSubmesh& part,
                              const SphericalImpostor& proxy, bool card) {
    CookedModelMaterial material{};
    material.name = part.name;
    material.base_color_texture = proxy.atlas;
    material.factors.base_color = glm::vec4(1);
    material.factors.roughness = 1.F;
    material.coverage = material_coverage_alpha_mask_bit | material_coverage_detail_aa_bit | (32768U << 16U);
    if (proxy.normal_depth && proxy.surface) {
        material.normal_texture = proxy.normal_depth;
        material.metallic_roughness_texture = proxy.surface;
        material.coverage |= material_impostor_lighting_bit | material_coverage_packed_ao_bit;
        material.factors.metallic = 1.F; // The surface atlas already contains final material factors.
        material.factors.model = MaterialModel::subsurface;
        material.factors.subsurface_profile = SubsurfaceProfile::foliage;
        material.factors.subsurface_strength = 1.F;
        const auto leaves = std::ranges::find_if(model.materials, [](const auto& source) {
            return source.factors.subsurface_profile == SubsurfaceProfile::foliage;
        });
        if (leaves != model.materials.end()) material.factors.ior = leaves->factors.ior;
    }
    if (card) material.coverage |= material_coverage_two_sided_bit;
    model.materials.push_back(std::move(material));
}

// Circumscribe the normalized source sphere. The atlas mask determines the visible silhouette.
void append_spherical_impostor(CookedModelAsset& model, ClusterLodForest& clusters) {
    const auto& proxy = *model.spherical_impostor;
    constexpr float phi = 1.618033989F;
    constexpr std::array<glm::vec3, spherical_impostor_vertex_count> points{{{-1,phi,0},{1,phi,0},{-1,-phi,0},{1,-phi,0},
        {0,-1,phi},{0,1,phi},{0,-1,-phi},{0,1,-phi},{phi,0,-1},{phi,0,1},{-phi,0,-1},{-phi,0,1}}};
    constexpr std::array<unsigned, 60> faces{0,11,5, 0,5,1, 0,1,7, 0,7,10, 0,10,11,
        1,5,9, 5,11,4, 11,10,2, 10,7,6, 7,1,8, 3,9,4, 3,4,2, 3,2,6, 3,6,8, 3,8,9,
        4,9,5, 2,4,11, 6,2,10, 8,6,7, 9,8,1};
    const auto first_vertex = static_cast<unsigned>(model.vertices.size());
    for (const auto point : points) {
        const auto unit = glm::normalize(point);
        const auto p = proxy.center + unit * 1.259F * proxy.radii;
        const auto n = glm::normalize(unit / proxy.radii);
        const auto t = glm::normalize(glm::cross(std::abs(n.y) < .9F ? glm::vec3(0,1,0) : glm::vec3(1,0,0), n));
        model.vertices.push_back({{p.x,p.y,p.z}, {n.x,n.y,n.z}, {}, {t.x,t.y,t.z,1}});
    }
    CookedModelSubmesh part{.first_index = model.indices.size(), .index_count = faces.size(),
        .material_index = static_cast<unsigned>(model.materials.size()), .name = "Spherical impostor"};
    part.lod_first[0] = static_cast<unsigned>(part.first_index);
    part.lod_count[0] = static_cast<unsigned>(part.index_count);
    part.lod_error.fill(std::numeric_limits<float>::infinity());
    part.lod_error[0] = 0.F;
    for (auto index : faces) model.indices.push_back(first_vertex + index);
    append_impostor_material(model,part,proxy,false);
    if (!clusters.empty()) {
        clusters.push_back({ClusterLodNode{.center_error = glm::vec4(proxy.center, 0),
            .extent = glm::vec4(1.259F * proxy.radii, 0), .first_index = part.lod_first[0],
            .index_count = part.lod_count[0], .end = 1, .leaves = 1}});
    }
    model.submeshes.push_back(std::move(part));
}

void append_card(CookedModelAsset& model, ClusterLodForest& clusters, const ImpostorCard& card) {
    CookedModelSubmesh part{.first_index = model.indices.size(),
        .material_index = static_cast<unsigned>(model.materials.size()), .name = "Octahedral impostor"};
    // One-hot barycentrics in the unused position slot permit true triangle wireframe
    // without optional non-solid fill. UV is the vertex position in the rotating plane.
    const auto end = static_cast<unsigned>(card.points.size());
    const auto step = card.geometry == ImpostorGeometry::horizontal_strips ? 4U : end;
    for (unsigned first = 0; first<end; first+=step)
        for (unsigned i=first+1; i+1<first+step; ++i) {
            const std::array triangle{first,i+1,i};
            for (unsigned j=0; j<3; ++j) {
                const auto uv = card.points[triangle[j]];
                CookedModelVertex v{{}, {0,0,1}, {uv.x,uv.y}, {1,0,0,1}};
                v.position[j] = 1.F;
                model.indices.push_back(static_cast<unsigned>(model.vertices.size()));
                model.vertices.push_back(v);
            }
        }
    part.index_count = model.indices.size()-part.first_index;
    part.lod_first[0] = static_cast<unsigned>(part.first_index);
    part.lod_count[0] = static_cast<unsigned>(part.index_count);
    part.lod_error.fill(std::numeric_limits<float>::infinity());
    part.lod_error[0] = 0.F;
    append_impostor_material(model,part,{card.atlas,card.center,card.radii,card.normal_depth,card.surface},true);
    if (!clusters.empty()) {
        clusters.push_back({ClusterLodNode{.center_error = glm::vec4(card.center,0),
            .extent = glm::vec4(1.6F*card.radii,0), .first_index=part.lod_first[0],
            .index_count=part.lod_count[0], .end=1, .leaves=1}});
    }
    model.submeshes.push_back(std::move(part));
}

// Derive the draw stream before sizing either the background upload or the
// synchronous staging batch. Animation and facial detail share this buffer.
// The validated model contract bounds every product below.
void prepare_fiber_indices(PreparedModel& out, const CookedModelAsset& model) {
    const auto& fx=model.tressfx;
    if (!fx.fibers && fx.attached.empty()) return;
    std::size_t count=fx.fibers?std::size_t(fx.guides)*6U*(fx.particles-1U):0U;
    for (const auto& binding : fx.bindings)
        for (const auto& band : binding.bands)
            if (band.rows) count+=std::size_t{band.strips()}*6U*(band.rows-1U);
    for (const auto& g : fx.attached) count+=std::size_t{g.guides}*6U*(g.particles-1U);
    std::vector<std::uint32_t> fiber_indices;
    fiber_indices.reserve(count);
    const auto strips=[&](std::uint32_t base,std::uint32_t guides,std::uint32_t knots,std::uint32_t group) {
        for (std::uint32_t guide=0;guide<guides;++guide) {
            const auto start = base + guide*2U*knots*group;
            for (std::uint32_t j=1;j<knots;++j) {
                const auto i = start+2U*(j-1U);
                fiber_indices.insert(fiber_indices.end(),{i,i+1,i+2,i+2,i+1,i+3});
            }
        }
    };
    if (fx.fibers) strips(fx.first_vertex,fx.guides,fx.particles,1U+fx.followers);
    for (const auto& binding : fx.bindings) {
        for (const auto& band : binding.bands) {
            for (std::uint32_t col=0;col<band.strips();++col) {
                auto a=binding.first_vertex+band.offset+2U*col;
                for (std::uint32_t row=1; row<band.rows; ++row) {
                    const auto b=a+band.stride;
                    fiber_indices.insert(fiber_indices.end(),{a,a+1,b,b,a+1,b+1});
                    a=b;
                }
            }
        }
    }
    for (const auto& g:fx.attached) strips(g.first_vertex,g.guides,g.particles,1U);
    assert(!fiber_indices.empty() && fiber_indices.size()==count);
    // Reuse a contiguous LOD0 run without uploading a second copy.
    const auto& part=model.submeshes.at(fx.guide_submesh);
    const auto indices=std::span(model.indices).subspan(part.first_index,part.index_count);
    const auto at=std::ranges::find(indices,fiber_indices.front());
    const auto offset=static_cast<std::size_t>(at-indices.begin());
    if (count<=indices.size()-offset && part.first_index+offset<=UINT32_MAX-count &&
        std::equal(fiber_indices.begin(),fiber_indices.end(),at))
        out.fiber_first_index=static_cast<std::uint32_t>(part.first_index+offset);
    else out.fiber_indices=std::move(fiber_indices);
}

[[nodiscard]] bool prepare_model_geometry(PreparedModel &result, CookedModelAsset &out_model, bool clustered) {
    CookedModelLoadOptions options;
    options.maximum_mesh_file_bytes = maximum_prepared_asset_bytes;
    options.maximum_submeshes = 4096;
    options.maximum_materials = 4096;
    auto loaded = load_model_with_morphs(result.root, result.path, options, result.morphs);
    if (!loaded) {
        result.error = loaded.error().message;
        return false;
    }
    auto model = std::move(loaded).value();
    const bool clusterable = !model.is_skinned() && std::ranges::none_of(model.materials, [](const auto& material) {
        return material.tessellation.enabled() || material.factors.model == MaterialModel::gpu_grass ||
               (material.coverage & material_coverage_transparent_mask) != 0;
    });
    if (clustered && clusterable) {
        result.clusters = prepare_cluster_lod(model, result.root);
    } else if (!model.prebaked_lods) {
        if (model.lods.empty()) {
            prepare_model_lods(model, result.root);
        } else {
            std::vector<CookedModelAsset> levels(model.lods.size());
            std::size_t geometry_bytes = model.vertices.size() * sizeof(CookedModelVertex) +
                                         model.indices.size() * sizeof(std::uint32_t);
            constexpr auto geometry_budget = maximum_prepared_asset_bytes - 512;
            for (std::size_t i = 0; i < levels.size(); ++i) {
                if (geometry_bytes > geometry_budget) {
                    result.error = "Authored LOD exceeds the 512 MiB upload budget";
                    return false;
                }
                const auto remaining = geometry_budget - geometry_bytes;
                auto lod_options = options;
                lod_options.maximum_mesh_file_bytes = remaining;
                lod_options.maximum_vertices = std::min<std::uint64_t>(
                    options.maximum_vertices, remaining / sizeof(CookedModelVertex));
                lod_options.maximum_indices = std::min<std::uint64_t>(
                    options.maximum_indices, remaining / sizeof(std::uint32_t));
                auto lod = load_cooked_model_asset(result.root, model.lods[i].model, lod_options);
                if (!lod) {
                    result.error = "Authored LOD: " + lod.error().message;
                    return false;
                }
                if (!lod->lods.empty()) {
                    result.error = "Authored LOD cannot reference further LODs";
                    return false;
                }
                geometry_bytes += lod->vertices.size() * sizeof(CookedModelVertex) +
                                  lod->indices.size() * sizeof(std::uint32_t);
                levels[i] = std::move(lod).value();
            }
            prepare_authored_model_lods(model, levels, geometry_budget, result.root);
        }
        if (result.morphs.empty()) optimize_model_geometry(model);
    }
    if (model.is_skinned()) model.impostors.clear();
    for (const auto& card : model.impostors) append_card(model,result.clusters,card);
    if (model.spherical_impostor && !model.is_skinned()) append_spherical_impostor(model, result.clusters);
    else model.spherical_impostor.reset();
    for (const auto &submesh : model.submeshes) {
        if (submesh.material_index < model.materials.size() &&
            model.materials[submesh.material_index].factors.model == MaterialModel::gpu_grass &&
            !validate_gpu_grass_submesh(model.vertices, model.indices, submesh, result.error)) {
            return false;
        }
    }
    constexpr std::size_t max_bytes = maximum_prepared_asset_bytes;
    if (model.vertices.size() > max_bytes / sizeof(CookedModelVertex)) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    std::size_t upload_bytes = model.vertices.size() * sizeof(CookedModelVertex);
    if (model.indices.size() > (max_bytes - upload_bytes) / sizeof(std::uint32_t)) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    upload_bytes += model.indices.size() * sizeof(std::uint32_t);
    if (model.skin_vertices.size() > (max_bytes - upload_bytes) / sizeof(CookedSkinVertex)) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    upload_bytes += model.skin_vertices.size() * sizeof(CookedSkinVertex);
    if (result.morphs.size() > max_bytes - upload_bytes) {
        result.error = "Morph data exceeds the prepared model upload budget";
        return false;
    }
    upload_bytes += result.morphs.size();
    if (model.tressfx.contact_bytes()>max_bytes-upload_bytes) {
        result.error = "Hair colliders exceed the prepared model upload budget";
        return false;
    }
    upload_bytes+=model.tressfx.contact_bytes();
    prepare_fiber_indices(result,model);
    if (result.fiber_indices.size() > (max_bytes - upload_bytes) / sizeof(std::uint32_t)) {
        result.error = "Hair indices exceed the prepared model upload budget";
        return false;
    }
    upload_bytes += result.fiber_indices.size()*sizeof(std::uint32_t);
    const std::size_t overhead = (model.skin_vertices.empty() ? 0ULL : 256ULL) +
                                 (result.fiber_indices.empty() ? 0ULL : 256ULL) + 512ULL;
    if (overhead > max_bytes - upload_bytes) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    result.upload_bytes = upload_bytes + overhead;
    out_model = std::move(model);
    return true;
}

void prepare_optional_meshlets(PreparedModel& entry, const CookedModelAsset& model, MeshShaderMode mode) {
    // Keep the ordinary geometry and textures resident first. An optional topology cache
    // must not consume the space needed to stage an existing material.
    if (mode == MeshShaderMode::off || entry.upload_bytes >= maximum_prepared_asset_bytes - 256U) return;
    entry.meshlets = prepare_meshlets(model, mode, maximum_prepared_asset_bytes - entry.upload_bytes - 256U);
    if (!entry.meshlets.words.empty())
        entry.upload_bytes += entry.meshlets.words.size() * sizeof(std::uint32_t) + 256U;
}

[[nodiscard]] glm::vec3 compute_texture_average_linear(const CookedTextureAsset &texture) noexcept {
    if (texture.average_linear.has_value()) {
        const auto &avg = *texture.average_linear;
        return glm::vec3(avg[0], avg[1], avg[2]);
    }
    if (texture.pixel_format == CookedTexturePixelFormat::rgba8_unorm) {
        const auto &pixels = texture.pixels;
        if (pixels.size() >= 4U) {
            glm::vec3 sum(0.0F);
            const auto &lut = srgb_to_linear_lut();
            const bool is_srgb = texture.color_space == CookedTextureColorSpace::srgb;
            const auto count = std::min<std::size_t>(1024U, pixels.size() / 4U);
            for (std::size_t sample = 0U; sample < count; ++sample) {
                const auto offset = (sample * (pixels.size() / 4U) / count) * 4U;
                for (unsigned c = 0U; c < 3U; ++c) {
                    const std::uint8_t byte_val = pixels[offset + c];
                    sum[static_cast<int>(c)] += is_srgb
                        ? lut[byte_val]
                        : static_cast<float>(byte_val) / 255.0F;
                }
            }
            return sum / static_cast<float>(count);
        }
    }
    return glm::vec3(1.0F);
}

template <typename Fn>
void for_each_material_texture_request(const CookedModelMaterial &material, Fn &&fn) {
    const bool is_alpha_masked =
        (material.coverage & material_coverage_alpha_mask_bit) != 0U;
    const bool is_alpha_transparent =
        (material.coverage & material_coverage_transparent_mask) != 0U;
    const std::uint32_t packed_cutoff = material.coverage >> 16U;
    const float alpha_cutoff = is_alpha_masked
        ? ((packed_cutoff > 0U)
               ? (static_cast<float>(packed_cutoff) / 65535.0F)
               : 0.5F)
        : 0.0F;
    fn(material.base_color_texture,
       is_alpha_masked || is_alpha_transparent,
       alpha_cutoff);
    fn(material.normal_texture, false, 0.0F);
    fn(material.metallic_roughness_texture, false, 0.0F);
    fn(material.displacement_texture, false, 0.0F);
    fn(material.emissive_texture, false, 0.0F);
    fn(material.landscape_detail_texture, false, 0.0F);
}

} // namespace

void build_texture_mip_chain(
    const CookedTextureAsset &base,
    const float alpha_cutoff,
    PreparedTexture &entry,
    std::size_t &in_out_upload_bytes) {
    if (base.width <= 1U && base.height <= 1U) {
        return;
    }
    if (base.pixel_format != CookedTexturePixelFormat::rgba8_unorm || base.width == 0U || base.height == 0U ||
        base.width > std::numeric_limits<std::size_t>::max() / 4U / base.height) {
        return;
    }
    const std::size_t mip0_texels =
        static_cast<std::size_t>(base.width) * static_cast<std::size_t>(base.height);
    const std::size_t mip0_bytes = mip0_texels * 4U;
    if (mip0_texels == 0U ||
        base.pixels.size() != mip0_bytes ||
        (base.row_stride_bytes != 0U && base.row_stride_bytes != static_cast<std::size_t>(base.width) * 4U)) {
        return;
    }

    // Fast path: leave fully opaque textures (alpha == 255 everywhere) untouched
    // so GPU blit generation handles them without extra CPU work or staging.
    bool has_non_opaque_alpha = false;
    for (std::size_t i = 0U; i < mip0_texels; ++i) {
        if (base.pixels[i * 4U + 3U] < 255U) {
            has_non_opaque_alpha = true;
            break;
        }
    }
    if (!has_non_opaque_alpha) {
        return;
    }

    std::uint32_t mip_levels = 1U;
    for (std::uint32_t extent = std::max(base.width, base.height); extent > 1U; extent >>= 1U) {
        ++mip_levels;
    }
    if (mip_levels < 2U) {
        return;
    }

    std::size_t total_bytes = 0U;
    std::uint32_t lw = base.width;
    std::uint32_t lh = base.height;
    for (std::uint32_t lvl = 0U; lvl < mip_levels; ++lvl) {
        if (lw > (maximum_prepared_asset_bytes - total_bytes) / 4U / lh) {
            return;
        }
        const std::size_t level_bytes =
            static_cast<std::size_t>(lw) * static_cast<std::size_t>(lh) * 4U;
        total_bytes += level_bytes;
        lw = std::max(1U, lw >> 1U);
        lh = std::max(1U, lh >> 1U);
    }
    if (total_bytes < mip0_bytes) {
        return;
    }

    const std::size_t previous_extra_bytes =
        entry.mip_chain_rgba.size() > mip0_bytes
            ? (entry.mip_chain_rgba.size() - mip0_bytes)
            : 0U;
    const std::size_t extra_bytes = total_bytes - mip0_bytes;
    if (extra_bytes > previous_extra_bytes) {
        const std::size_t delta = extra_bytes - previous_extra_bytes;
        if (in_out_upload_bytes > maximum_prepared_asset_bytes ||
            delta > maximum_prepared_asset_bytes - in_out_upload_bytes) {
            return;
        }
        in_out_upload_bytes += delta;
    } else {
        in_out_upload_bytes -= std::min(in_out_upload_bytes, previous_extra_bytes - extra_bytes);
    }

    entry.mip_chain_rgba.resize(total_bytes);
    entry.mip_byte_offsets.clear();
    entry.mip_byte_offsets.reserve(mip_levels);
    entry.mip_byte_offsets.push_back(0U);
    std::copy(base.pixels.begin(), base.pixels.end(), entry.mip_chain_rgba.begin());

    std::size_t offset = mip0_bytes;
    visit_filtered_texture_mips(base, alpha_cutoff,
        [&](std::uint32_t, std::uint32_t, std::uint32_t, std::span<const std::uint8_t> texels) {
            entry.mip_byte_offsets.push_back(offset);
            std::copy(texels.begin(), texels.end(), entry.mip_chain_rgba.data() + offset);
            offset += texels.size();
        });
    assert(offset == total_bytes);
}

PreparedModel prepare_model_asset(std::filesystem::path root, std::string path,
    const std::span<const std::string> resident_textures, bool clustered, MeshShaderMode mesh_shaders) {
    PreparedModel result{.root = std::move(root), .path = std::move(path)};
    try {
        CookedModelAsset model{};
        if (!prepare_model_geometry(result, model, clustered)) {
            return result;
        }
        std::vector<float> texture_mip_cutoffs;
        const auto texture = [&](const std::optional<std::filesystem::path> &reference,
                                 const bool build_mips_if_partial_alpha = false,
                                 const float alpha_cutoff = 0.0F) {
            if (!reference) {
                return;
            }
            const auto key = reference->lexically_normal().generic_string();
            const bool is_resident =
                std::ranges::find(resident_textures, key) != resident_textures.end();
            if (is_resident) {
                return;
            }
            const auto existing = std::ranges::find_if(
                result.textures, [&](const auto &t) { return t.path == key; });
            if (existing != result.textures.end()) {
                const auto existing_index =
                    static_cast<std::size_t>(existing - result.textures.begin());
                const bool needs_upgrade =
                    build_mips_if_partial_alpha &&
                    (texture_mip_cutoffs[existing_index] < 0.0F ||
                     (alpha_cutoff > 0.0F && texture_mip_cutoffs[existing_index] <= 0.0F));
                if (existing->texture.has_value() && needs_upgrade) {
                    build_texture_mip_chain(
                        *existing->texture, alpha_cutoff, *existing, result.upload_bytes);
                    texture_mip_cutoffs[existing_index] = alpha_cutoff;
                }
                return;
            }
            PreparedTexture entry{.path = key};
            CookedTextureLoadOptions texture_options;
            texture_options.maximum_decoded_bytes = std::min<std::size_t>(
                128ULL * 1024 * 1024, maximum_prepared_asset_bytes - result.upload_bytes);
            auto decoded = load_cooked_texture_asset(result.root, *reference, texture_options);
            float applied_cutoff = -1.0F;
            if (!decoded) {
                entry.error = decoded.error().message;
            } else if (decoded->pixels.size() + 256 >
                       maximum_prepared_asset_bytes - result.upload_bytes) {
                entry.error = "Prepared textures exceed the 512 MiB upload budget";
            } else {
                result.upload_bytes += decoded->pixels.size() + 256;
                entry.average_linear = compute_texture_average_linear(*decoded);
                entry.alpha_distribution = texture_alpha_distribution(*decoded);
                entry.texture = std::move(decoded).value();
                if (build_mips_if_partial_alpha &&
                    entry.texture->pixel_format == CookedTexturePixelFormat::rgba8_unorm) {
                    build_texture_mip_chain(
                        *entry.texture, alpha_cutoff, entry, result.upload_bytes);
                    applied_cutoff = alpha_cutoff;
                }
            }
            result.textures.push_back(std::move(entry));
            texture_mip_cutoffs.push_back(applied_cutoff);
        };
        for (const auto &material : model.materials) {
            for_each_material_texture_request(material, texture);
        }
        prepare_optional_meshlets(result, model, clustered ? MeshShaderMode::off : mesh_shaders);
        result.model = std::move(model);
    } catch (const std::exception &e) {
        result.error = e.what();
    }
    return result;
}

BatchPreparedAssets prepare_model_assets_batch(
    const std::filesystem::path &root,
    const std::span<const std::string> model_paths,
    const std::span<const std::string> resident_textures, bool clustered, MeshShaderMode mesh_shaders) {
    BatchPreparedAssets batch{};
    if (model_paths.empty()) {
        return batch;
    }

    struct ModelTextureRequest {
        std::filesystem::path reference{};
        std::string key{};
        bool needs_mips = false;
        float alpha_cutoff = 0.0F;
    };

    batch.models.resize(model_paths.size());
    std::vector<std::vector<ModelTextureRequest>> per_model_tex_reqs(model_paths.size());

    // Pass 1: Parallel Geometry & LOD prep into disjoint per-model slots.
    parallel_for_jobs(model_paths.size(), [&](const std::size_t i) {
        PreparedModel &entry = batch.models[i];
        entry.root = root;
        entry.path = model_paths[i];
        try {
            CookedModelAsset model{};
            if (!prepare_model_geometry(entry, model, clustered)) {
                return;
            }
            auto &reqs = per_model_tex_reqs[i];
            reqs.reserve(model.materials.size() * 2U);
            for (const auto &material : model.materials) {
                for_each_material_texture_request(
                    material,
                    [&reqs](const std::optional<std::filesystem::path> &reference,
                            const bool needs_mips,
                            const float alpha_cutoff) {
                        if (!reference) {
                            return;
                        }
                        reqs.push_back(ModelTextureRequest{
                            .reference = *reference,
                            .key = reference->lexically_normal().generic_string(),
                            .needs_mips = needs_mips,
                            .alpha_cutoff = alpha_cutoff,
                        });
                    });
            }
            prepare_optional_meshlets(entry, model, clustered ? MeshShaderMode::off : mesh_shaders);
            entry.model = std::move(model);
        } catch (const std::exception &e) {
            entry.model.reset();
            entry.error = e.what();
        }
    }, model_paths.size());

    // Pass 2: Deduplicate unique texture jobs across all valid models.
    TransparentStringSet resident_tex_set;
    resident_tex_set.reserve(resident_textures.size());
    for (const auto &tex_path : resident_textures) {
        resident_tex_set.insert(tex_path);
    }

    struct UniqueTextureJob {
        std::filesystem::path reference{};
        std::string key{};
        bool needs_mips = false;
        float alpha_cutoff = 0.0F;
    };
    std::vector<UniqueTextureJob> unique_jobs;
    TransparentStringIndexMap unique_job_map;
    for (std::size_t i = 0U; i < batch.models.size(); ++i) {
        if (!batch.models[i].model) {
            continue;
        }
        for (const auto &req : per_model_tex_reqs[i]) {
            const bool already_resident = resident_tex_set.contains(req.key);
            if (already_resident) {
                continue;
            }
            const auto [it, inserted] = unique_job_map.emplace(req.key, unique_jobs.size());
            if (inserted) {
                unique_jobs.push_back(UniqueTextureJob{
                    .reference = req.reference,
                    .key = req.key,
                    .needs_mips = req.needs_mips,
                    .alpha_cutoff = req.alpha_cutoff > 0.0F ? req.alpha_cutoff : 0.0F,
                });
            } else {
                UniqueTextureJob &job = unique_jobs[it->second];
                job.needs_mips = job.needs_mips || req.needs_mips;
                if (req.alpha_cutoff > 0.0F &&
                    (job.alpha_cutoff <= 0.0F || req.alpha_cutoff < job.alpha_cutoff)) {
                    job.alpha_cutoff = req.alpha_cutoff;
                }
            }
        }
    }

    // Decode each missing texture and prepare its filtered mip chain.
    std::vector<std::optional<PreparedTexture>> tex_results(unique_jobs.size());
    parallel_for_jobs(unique_jobs.size(), [&](const std::size_t j) {
        const UniqueTextureJob &job = unique_jobs[j];
        try {
            CookedTextureLoadOptions texture_options;
            texture_options.maximum_decoded_bytes =
                std::min<std::size_t>(128ULL * 1024 * 1024, maximum_prepared_asset_bytes);
            auto decoded = load_cooked_texture_asset(root, job.reference, texture_options);
            PreparedTexture entry{.path = job.key};
            if (!decoded) {
                entry.error = decoded.error().message;
            } else if (decoded->pixels.size() > maximum_prepared_asset_bytes - 256U) {
                entry.error = "Prepared textures exceed the 512 MiB upload budget";
            } else {
                std::size_t tex_upload_bytes = decoded->pixels.size() + 256U;
                entry.average_linear = compute_texture_average_linear(*decoded);
                entry.alpha_distribution = texture_alpha_distribution(*decoded);
                entry.texture = std::move(decoded).value();
                if (job.needs_mips &&
                    entry.texture->pixel_format == CookedTexturePixelFormat::rgba8_unorm) {
                    build_texture_mip_chain(*entry.texture, job.alpha_cutoff, entry, tex_upload_bytes);
                }
            }
            tex_results[j] = std::move(entry);
        } catch (const std::exception &e) {
            tex_results[j] = PreparedTexture{.path = job.key, .error = e.what()};
        }
    }, model_paths.size());

    for (std::size_t j = 0U; j < unique_jobs.size(); ++j) {
        if (tex_results[j].has_value()) {
            batch.shared_textures.push_back(std::move(*tex_results[j]));
        }
    }

    return batch;
}
void AssetPreparation::start() {
    if (worker_.joinable()) {
        return;
    }
    stopping_ = false;
    worker_ = std::jthread([this] {
        for (;;) {
            Request request;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this] {
                    return stopping_ || std::ranges::any_of(
                                            requests_, [](const auto &r) { return r.has_value(); });
                });
                if (stopping_) {
                    return;
                }
                auto request_slot =
                    std::ranges::find_if(requests_, [](const auto &r) { return r.has_value(); });
                if (request_slot == requests_.end() || !request_slot->has_value()) {
                    continue;
                }
                request = std::move(request_slot->value());
                request_slot->reset();
            }
            auto result = prepare_model_asset(std::move(request.root), std::move(request.path),
                                              request.resident_textures, request.clustered, request.mesh_shaders);
            {
                std::lock_guard lock(mutex_);
                if (stopping_) {
                    return;
                }
                auto slot =
                    std::ranges::find_if(results_, [](const auto &r) { return !r.has_value(); });
                assert(slot != results_.end());
                slot->emplace(std::move(result));
                ready_.fetch_add(1, std::memory_order_release);
            }
        }
    });
}
void AssetPreparation::stop() noexcept {
    if (!worker_.joinable()) {
        return;
    }
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    worker_.join();
    for (auto &r : requests_) {
        r.reset();
    }
    for (auto &r : results_) {
        r.reset();
    }
    ready_.store(0, std::memory_order_relaxed);
    outstanding_ = 0;
}
bool AssetPreparation::request(std::filesystem::path root, std::string path,
    std::vector<std::string> resident_textures, bool clustered, MeshShaderMode mesh_shaders) {
    std::lock_guard lock(mutex_);
    if (stopping_ || !worker_.joinable() || outstanding_ == requests_.size()) {
        return false;
    }
    const auto slot = std::ranges::find_if(requests_, [](const auto &r) { return !r.has_value(); });
    slot->emplace(Request{std::move(root), std::move(path), std::move(resident_textures), clustered, mesh_shaders});
    high_water_ = std::max(high_water_, static_cast<std::size_t>(++outstanding_));
    wake_.notify_one();
    return true;
}
std::optional<PreparedModel> AssetPreparation::poll() {
    // Idle steady state never takes the worker mutex. Acquire publishes a
    // completed result; mutex protects transfer and reuse of its bounded slot.
    if (ready_.load(std::memory_order_acquire) == 0) {
        return {};
    }
    std::lock_guard lock(mutex_);
    auto slot = std::ranges::find_if(results_, [](const auto &r) { return r.has_value(); });
    auto result = std::move(*slot);
    slot->reset();
    ready_.fetch_sub(1, std::memory_order_relaxed);
    --outstanding_;
    return result;
}
} // namespace nane
