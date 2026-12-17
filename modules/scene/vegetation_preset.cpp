#include "vegetation_preset.hpp"
#include "gpu_grass.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace nane {
namespace {
using Json = nlohmann::json;
constexpr std::array<std::string_view, 4> cover_names{"forest", "understory", "sward", "flowers"};

template <glm::length_t N> Json numbers(const glm::vec<N, float>& v) {
    Json out = Json::array();
    for (int i = 0; i < N; ++i)
        out.push_back(v[i]);
    return out;
}
template <glm::length_t N> bool read_numbers(const Json& j, glm::vec<N, float>& v) {
    if (!j.is_array() || j.size() != N) return false;
    for (int i = 0; i < N; ++i) {
        if (!j[i].is_number()) return false;
        v[i] = j[i].get<float>();
        if (!std::isfinite(v[i])) return false;
    }
    return true;
}
bool valid_vec(glm::vec2 v, float low, float high) noexcept {
    return v.x >= low && v.x <= high && v.y >= low && v.y <= high;
}

struct Ellipse {
    glm::vec2 center, radii;
    float c, s;
    std::string_view flowers;
    // A conservative signed distance bound. Its sign is exact for points,
    // including rotated ellipses; its magnitude cannot skip a boundary tree.
    float margin(glm::vec2 p) const noexcept {
        const auto d = p - center;
        const glm::vec2 local{c * d.x + s * d.y, c * d.y - s * d.x};
        return (glm::length(local / radii) - 1.F) * std::min(radii.x, radii.y);
    }
};
} // namespace

bool valid_planting_controls(const VegetationPreset& p) noexcept {
    if (!(p.density >= 0.F && p.density <= 1.F) || !valid_vec(p.extent, 0.1F, 65536.F) ||
        !valid_vec(p.center, -1.e6F, 1.e6F) || !valid_vec(p.mask_offset, -1.e6F, 1.e6F) ||
        p.clearings.size() > max_planting_clearings)
        return false;
    return std::ranges::all_of(p.clearings, [](const PlantingClearing& h) {
        return h.name.size() <= 128 && valid_vec(h.center, -1.e6F, 1.e6F) && valid_vec(h.radii, .1F, 32768.F) &&
               std::isfinite(h.angle_degrees) && (h.flowers.empty() || valid_scene_asset_path(h.flowers));
    });
}

Json encode_vegetation_preset(const VegetationPreset& p) {
    Json j{{"version", 1},
           {"density", p.density},
           {"seed", p.seed},
           {"center", numbers(p.center)},
           {"size", numbers(p.extent)},
           {"mask_offset", numbers(p.mask_offset)},
           {"clearings", Json::array()},
           {"stands", Json::array()},
           {"patches", Json::array()}};
    for (const auto& h : p.clearings)
        j["clearings"].push_back({{"name", h.name},
                                  {"center", numbers(h.center)},
                                  {"radii", numbers(h.radii)},
                                  {"angle", h.angle_degrees},
                                  {"flowers", h.flowers}});
    for (const auto& stand : p.sources->stands) {
        Json trees = Json::array();
        for (const auto& t : stand.trees) {
            Json m = Json::array();
            for (int k = 0; k < 4; ++k)
                m.push_back(numbers(t.transform[k]));
            trees.push_back({{"asset", t.asset}, {"matrix", std::move(m)}});
        }
        j["stands"].push_back({{"density_models", stand.density_models}, {"trees", std::move(trees)}});
    }
    for (const auto& patch : p.sources->patches) {
        Json r{{"asset", patch.asset},
               {"origin", numbers(patch.origin)},
               {"cover", cover_names[static_cast<unsigned>(patch.cover)]},
               {"layer", encode_vegetation_layer(*patch.layer)}};
        if (patch.stand >= 0) r["stand"] = patch.stand;
        if (patch.detail_aa != ObjectAntiAliasing::asset)
            r["detail_aa"] = patch.detail_aa == ObjectAntiAliasing::coverage ? "coverage" : "off";
        j["patches"].push_back(std::move(r));
    }
    return j;
}

std::shared_ptr<const VegetationPreset> decode_vegetation_preset(const Json& j) {
    // Scene and prefab I/O catch field/type exceptions and keep the previous document intact.
    auto p = std::make_shared<VegetationPreset>();
    auto src = std::make_shared<PlantingSources>();
    if (j.at("version") != 1 || !j.at("seed").is_number_unsigned() ||
        j.at("seed").get<std::uint64_t>() > std::numeric_limits<unsigned>::max() ||
        !read_numbers(j.at("center"), p->center) || !read_numbers(j.at("size"), p->extent) ||
        !read_numbers(j.at("mask_offset"), p->mask_offset))
        return {};
    p->density = j.at("density").get<float>();
    p->seed = j.at("seed").get<unsigned>();
    const auto& holes = j.at("clearings");
    if (!holes.is_array() || holes.size() > max_planting_clearings) return {};
    for (const auto& h : holes) {
        PlantingClearing c;
        c.name = h.at("name").get<std::string>();
        c.flowers = h.value("flowers", std::string{});
        c.angle_degrees = h.at("angle").get<float>();
        if (!read_numbers(h.at("center"), c.center) || !read_numbers(h.at("radii"), c.radii)) return {};
        p->clearings.push_back(std::move(c));
    }
    if (!valid_planting_controls(*p)) return {};
    const auto& stands = j.at("stands");
    if (!stands.is_array() || stands.size() > 128) return {};
    for (const auto& r : stands) {
        PlantingStand stand;
        if (!r.at("density_models").is_array() || r.at("density_models").size() != 2) return {};
        stand.density_models = r.at("density_models").get<decltype(stand.density_models)>();
        if (!std::ranges::all_of(stand.density_models, [](const auto& s) { return valid_scene_asset_path(s); }))
            return {};
        const auto& trees = r.at("trees");
        if (!trees.is_array() || trees.empty() || trees.size() > 512) return {};
        for (const auto& entry : trees) {
            PlantingTree t;
            t.asset = entry.at("asset").get<std::string>();
            const auto& m = entry.at("matrix");
            if (!valid_scene_asset_path(t.asset) || !m.is_array() || m.size() != 4) return {};
            for (int k = 0; k < 4; ++k)
                if (!read_numbers(m[k], t.transform[k])) return {};
            if (t.transform[0].w != 0 || t.transform[1].w != 0 || t.transform[2].w != 0 || t.transform[3].w != 1)
                return {};
            stand.root_radius = std::max(stand.root_radius, std::hypot(t.transform[3].x, t.transform[3].z));
            stand.trees.push_back(std::move(t));
        }
        src->stands.push_back(std::move(stand));
    }
    const auto& patches = j.at("patches");
    if (!patches.is_array() || patches.empty() || patches.size() > 4096) return {};
    for (const auto& r : patches) {
        PlantingPatch a;
        a.asset = r.at("asset").get<std::string>();
        const auto cover = std::ranges::find(cover_names, r.at("cover").get<std::string>());
        const auto aa = r.value("detail_aa", std::string{"asset"});
        if (aa != "off" && aa != "coverage" && aa != "asset") return {};
        a.detail_aa = aa == "off"        ? ObjectAntiAliasing::off
                      : aa == "coverage" ? ObjectAntiAliasing::coverage
                                         : ObjectAntiAliasing::asset;
        a.stand = r.value("stand", -1);
        if (a.stand < -1 || a.stand >= static_cast<int>(stands.size()) || cover == cover_names.end() ||
            !valid_scene_asset_path(a.asset) || !read_numbers(r.at("origin"), a.origin) ||
            !(a.layer = decode_vegetation_layer(r.at("layer"))))
            return {};
        a.cover = static_cast<PlantingCover>(cover - cover_names.begin());
        if (a.stand >= 0 && (a.cover != PlantingCover::forest || a.layer->tile_pitch <= 0)) return {};
        src->patches.push_back(std::move(a));
    }
    p->sources = std::move(src);
    return p;
}

bool append_vegetation_preset(const NaneScatterV1& scatter, const VegetationPreset& p, const glm::mat4& world, SceneNodeId owner, unsigned& remaining,
                              std::vector<SceneModelInstance>& out) {
    if (!p.sources || !valid_planting_controls(p)) return false;
    if (p.density <= 0.F) return true;
    std::array<Ellipse, max_planting_clearings> ellipses{};
    for (std::size_t i = 0; i < p.clearings.size(); ++i) {
        const auto& c = p.clearings[i];
        const float a = glm::radians(c.angle_degrees);
        ellipses[i] = {p.center + p.mask_offset + c.center, c.radii, std::cos(a), std::sin(a), c.flowers};
    }
    const auto holes = std::span{ellipses}.first(p.clearings.size());
    const auto bounds = [&](glm::vec2 xz) {
        const auto d = p.extent * .5F - glm::abs(xz - p.center);
        return std::min(d.x, d.y);
    };
    const auto forest_margin = [&](glm::vec2 xz) {
        float margin = bounds(xz);
        for (const auto& h : holes)
            margin = std::min(margin, h.margin(xz));
        return margin;
    };
    unsigned patch_index = 0;
    for (const auto& patch : p.sources->patches) {
        const auto patch_id = patch_index++;
        const auto& layer = *patch.layer;
        const bool meadow = patch.cover == PlantingCover::sward || patch.cover == PlantingCover::flowers;
        const glm::vec2 origin{patch.origin.x, patch.origin.z};
        const float patch_radius = .5F * std::hypot(layer.width, layer.depth);
        if (bounds(origin) < -patch_radius) continue;
        const auto fits_meadow = [&](const Ellipse& h) {
            const glm::vec2 half{std::hypot(h.radii.x * h.c, h.radii.y * h.s),
                                 std::hypot(h.radii.x * h.s, h.radii.y * h.c)};
            const auto delta = glm::abs(h.center - origin);
            return (patch.cover == PlantingCover::sward || h.flowers == patch.asset) &&
                   delta.x <= .5F * layer.width + half.x && delta.y <= .5F * layer.depth + half.y;
        };
        if (meadow && std::ranges::none_of(holes, fits_meadow)) continue;
        const unsigned count = vegetation_placement_count(layer);
        if (count > remaining) return false;
        remaining -= count;
        const auto patch_world = glm::translate(world, patch.origin);
        const auto emit = [&](const glm::mat4& local, std::string_view asset, PlacementId id) {
            if (out.size() >= max_scene_nodes) return false;
            const auto matrix = glm::transpose(patch_world * local);
            for (int k = 0; k < 3; ++k)
                for (int axis = 0; axis < 4; ++axis)
                    if (!std::isfinite(matrix[k][axis])) return false;
            out.push_back({matrix[0], matrix[1], matrix[2], asset, {}, patch.detail_aa, owner, id});
            return true;
        };
        for (unsigned i = 0; i < count; ++i) {
            const auto placement = vegetation_placement(scatter, layer, i, layer.tile_pitch > 0.F ? 0U : p.seed, p.mask_offset);
            if (!placement) continue;
            const auto& local = *placement;
            const glm::vec2 xz = origin + glm::vec2(local[3].x, local[3].z);
            const unsigned key = gpu_grass_hash_u32(layer.seed ^ p.seed ^ 0x849a51d3U) + 7U * i;
            const float roll = gpu_grass_hash_unit(key);
            if (patch.stand < 0) {
                if (roll >= p.density || bounds(xz) < 0.F) continue;
                if (patch.cover == PlantingCover::forest && forest_margin(xz) < 0.F) continue;
                if (meadow) {
                    float coverage = 0;
                    for (const auto& h : holes)
                        if (patch.cover == PlantingCover::sward || h.flowers == patch.asset)
                            coverage = std::max(coverage, std::clamp(-h.margin(xz) / 3.F, 0.F, 1.F));
                    if (patch.cover == PlantingCover::flowers) {
                        const float drift = .5F + .25F * std::sin(.145F * xz.x + .077F * xz.y) +
                                            .25F * std::cos(.09F * xz.x - .21F * xz.y);
                        coverage *= drift * drift;
                    }
                    if (gpu_grass_hash_unit(key + 1) >= coverage) continue;
                }
                if (!emit(local, patch.asset, placement_id(patch_id, i))) return false;
                continue;
            }
            const auto& stand = p.sources->stands[patch.stand];
            const float margin = forest_margin(xz);
            const float radius =
                stand.root_radius * std::max(std::hypot(local[0].x, local[0].z), std::hypot(local[2].x, local[2].z));
            if (margin < -radius) continue;
            const std::string* asset = &patch.asset;
            float fraction = 1.F;
            if (p.density < .5F) {
                if (p.density < .25F && roll >= p.density * 4.F) continue;
                fraction = p.density <= .25F || roll >= (p.density - .25F) * 4.F ? .25F : .5F;
            } else if (p.density < 1.F && roll >= (p.density - .5F) * 2.F)
                fraction = .5F;
            if (fraction < 1.F) asset = &stand.density_models[fraction == .25F ? 0 : 1];
            if (margin >= radius) {
                if (!emit(local, *asset, placement_id(patch_id, i))) return false;
            } else {
                const auto kept = std::max<std::size_t>(
                    1, static_cast<std::size_t>(std::nearbyint(static_cast<double>(stand.trees.size()) * fraction)));
                if (kept > 512 || kept > remaining) return false;
                remaining -= static_cast<unsigned>(kept);
                // A conservative tile sphere can cross an edge even when every actual root fits.
                // Keep the batched draw in that case, particularly along straight terrain borders.
                std::array<unsigned, 512> surviving;
                std::size_t survivors = 0;
                for (unsigned t = 0; t < kept; ++t) {
                    const auto root = local * stand.trees[t].transform[3];
                    if (forest_margin(origin + glm::vec2(root.x, root.z)) >= 0.F) surviving[survivors++] = t;
                }
                if (survivors == kept) {
                    if (!emit(local, *asset, placement_id(patch_id, i))) return false;
                } else {
                    for (const auto t : std::span{surviving}.first(survivors)) {
                        const auto& tree = stand.trees[t];
                        if (!emit(local * tree.transform, tree.asset, placement_id(patch_id, i, t + 1U))) return false;
                    }
                }
            }
        }
    }
    return true;
}

} // namespace nane
