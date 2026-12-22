#include "model_lod.hpp"
#include "texture_alpha_sampling.hpp"
#include "texture_compression.hpp"
#include <meshoptimizer.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace nane {
namespace {

struct QuantizedPosition {
    std::int64_t x = 0;
    std::int64_t y = 0;
    std::int64_t z = 0;
    std::uint32_t vertex = 0U;

    [[nodiscard]] bool same_position(const QuantizedPosition& other) const noexcept {
        return x == other.x && y == other.y && z == other.z;
    }
};

[[nodiscard]] std::vector<std::uint32_t> build_position_ids(
    std::span<const CookedModelVertex> vertices) {
    std::vector<QuantizedPosition> sorted;
    sorted.reserve(vertices.size());
    for (std::uint32_t index = 0U; index < vertices.size(); ++index) {
        const auto& pos = vertices[index].position;
        sorted.push_back({
            static_cast<std::int64_t>(std::llround(static_cast<double>(pos[0]) * 10000.0)),
            static_cast<std::int64_t>(std::llround(static_cast<double>(pos[1]) * 10000.0)),
            static_cast<std::int64_t>(std::llround(static_cast<double>(pos[2]) * 10000.0)),
            index,
        });
    }
    std::ranges::sort(sorted, [](const QuantizedPosition& a, const QuantizedPosition& b) {
        if (a.x != b.x) return a.x < b.x;
        if (a.y != b.y) return a.y < b.y;
        if (a.z != b.z) return a.z < b.z;
        return a.vertex < b.vertex;
    });
    std::vector<std::uint32_t> position_ids(vertices.size(), 0U);
    std::uint32_t next_id = 0U;
    for (std::size_t i = 0U; i < sorted.size(); ++i) {
        if (i != 0U && !sorted[i].same_position(sorted[i - 1U])) {
            ++next_id;
        }
        position_ids[sorted[i].vertex] = next_id;
    }
    return position_ids;
}

[[nodiscard]] std::uint32_t find_root(
    std::vector<std::uint32_t>& parent, std::uint32_t node) noexcept {
    while (parent[node] != node) {
        parent[node] = parent[parent[node]];
        node = parent[node];
    }
    return node;
}

void unite_nodes(
    std::vector<std::uint32_t>& parent, std::uint32_t a, std::uint32_t b) noexcept {
    const std::uint32_t ra = find_root(parent, a);
    const std::uint32_t rb = find_root(parent, b);
    if (ra != rb) {
        parent[std::max(ra, rb)] = std::min(ra, rb);
    }
}

[[nodiscard]] std::uint32_t expand_bits_10(std::uint32_t v) noexcept {
    v &= 0x3FFU;
    v = (v * 0x00010001U) & 0xFF0000FFU;
    v = (v * 0x00000101U) & 0x0F00F00FU;
    v = (v * 0x00000011U) & 0xC30C30C3U;
    v = (v * 0x00000005U) & 0x49249249U;
    return v;
}

[[nodiscard]] std::uint32_t morton_3d(
    const std::array<float, 3U>& p,
    const std::array<float, 3U>& bmin,
    const std::array<float, 3U>& inv_extent) noexcept {
    const auto q = [&](std::size_t axis) {
        const float normalized =
            std::clamp((p[axis] - bmin[axis]) * inv_extent[axis], 0.0F, 1.0F);
        return static_cast<std::uint32_t>(std::min(normalized * 1023.0F, 1023.0F));
    };
    return expand_bits_10(q(0)) | (expand_bits_10(q(1)) << 1U) | (expand_bits_10(q(2)) << 2U);
}

struct MicroCardComponent {
    std::array<float, 3U> centroid{};
    std::array<float, 3U> low{}, high{};
    float scale_limit = std::numeric_limits<float>::max();
    double area = 0.0;
    std::uint32_t tri_begin = 0U;
    std::uint32_t tri_count = 0U;
    std::uint32_t morton = 0U;
};

// An upright five-vertex strip has two pairs across the blade and a single tip.
// Widen each pair about its midpoint so simplification keeps the roots and height.
[[nodiscard]] bool find_blade_midpoints(
    const CookedModelAsset& model, std::span<const std::uint32_t> triangles,
    std::vector<std::array<float, 3>>& midpoints) {
    std::array<std::uint32_t, 5> ids{};
    std::size_t count = 0;
    for (const auto first : triangles) {
        for (unsigned corner = 0; corner < 3; ++corner) {
            const auto id = model.indices[first + corner];
            const auto known = std::span{ids}.first(count);
            if (std::ranges::find(known, id) != known.end()) continue;
            if (count == ids.size()) return false;
            ids[count++] = id;
        }
    }
    if (count != ids.size()) return false;
    const auto position = [&](auto id) -> const auto& { return model.vertices[id].position; };
    std::ranges::sort(ids, {}, [&](auto id) { return position(id)[1]; });
    const float height = position(ids[4])[1] - position(ids[0])[1];
    if (height <= 0 || position(ids[2])[1] <= position(ids[1])[1] ||
        position(ids[4])[1] <= position(ids[3])[1]) return false;
    for (unsigned pair : {0U, 2U}) {
        const auto& a = position(ids[pair]);
        const auto& b = position(ids[pair + 1]);
        if (std::abs(a[1] - b[1]) > height * 0.001F ||
            std::hypot(a[0] - b[0], a[2] - b[2]) > height * 0.25F) return false;
        midpoints[ids[pair]] = midpoints[ids[pair + 1]] =
            {(a[0] + b[0]) * 0.5F, a[1], (a[2] + b[2]) * 0.5F};
    }
    midpoints[ids[4]] = position(ids[4]);
    return true;
}

constexpr float phi = 1.618034F;
constexpr std::array<glm::vec3, 12> crown_directions{{{-1, phi, 0},
                                                {1, phi, 0},
                                                {-1, -phi, 0},
                                                {1, -phi, 0},
                                                {0, -1, phi},
                                                {0, 1, phi},
                                                {0, -1, -phi},
                                                {0, 1, -phi},
                                                {phi, 0, -1},
                                                {phi, 0, 1},
                                                {-phi, 0, -1},
                                                {-phi, 0, 1}}};
constexpr std::array<unsigned, 60> crown_faces{
    0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4,  11, 10, 2,  10, 7, 6, 7, 1, 8,
    3, 9,  4, 3, 4, 2, 3, 2, 6, 3, 6, 8,  3, 8,  9,  4, 9, 5, 2, 4,  11, 6,  2,  10, 8,  6, 7, 9, 8, 1};
struct CrownClump {
    std::array<float, crown_directions.size()> furthest{};
    std::array<glm::vec3, crown_directions.size()> support{};
    std::array<std::uint32_t, crown_directions.size()> source_vertices{};
    glm::vec3 centroid{0.0F};
    glm::vec2 uv{};
    // Original triangle whose UV chart straddles the leaf cutout.
    std::array<unsigned, 3> chart_vertices{};
    float chart_area = 0.F;
    float best_alpha = -1.0F;
    float leaf_area = 0.0F;
};

std::vector<CrownClump> sample_crown(const CookedModelAsset& model, const CookedModelMaterial& material,
        const std::optional<CookedTextureAsset>& opacity, std::span<const unsigned> source,
        glm::vec3 low, glm::vec3 high, unsigned nx, unsigned ny, unsigned nz, std::size_t sample_limit) {
    const glm::vec3 extent = high - low;
    if (std::min({extent.x, extent.y, extent.z}) <= std::max({extent.x, extent.y, extent.z}) * 0.001F)
        return {};
    const auto position = [&](unsigned i) {
        const auto& p = model.vertices[i].position;
        return glm::vec3(p[0], p[1], p[2]);
    };
    std::vector<CrownClump> clumps(nx * ny * nz);
    const glm::vec3 cell_size = (high - low) / glm::vec3(nx, ny, nz);
    const float face_area =
        std::max({cell_size.x * cell_size.y, cell_size.z * cell_size.y, cell_size.x * cell_size.z});
    const float cutoff = static_cast<float>(material.coverage >> 16U) / 65535.0F;
    // Four equal-area subtriangles, including small leaf charts near the edges.
    constexpr std::array<glm::vec3, 4> weights{{{4, 1, 1}, {1, 4, 1}, {1, 1, 4}, {2, 2, 2}}};
    const auto triangles = source.size() / 3;
    const auto samples = std::min(triangles, sample_limit);
    for (std::size_t i = 0; i < samples; ++i) {
        // Stratify over the Morton-sorted LOD0 range, including each interval's area.
        const auto begin = i * triangles / samples;
        const auto width = (i + 1) * triangles / samples - begin;
        const auto hash = static_cast<unsigned>(i) * 2654435761U;
        const auto tri = 3 * (begin + (width == 1 ? 0 : (hash ^ (hash >> 16)) % width));
        const auto a = position(source[tri]), b = position(source[tri + 1]), c = position(source[tri + 2]);
        const float area = glm::length(glm::cross(b - a, c - a)) * (0.125F * static_cast<float>(width));
        if (area <= 0.0F) continue;
        const auto uv = [&](unsigned corner) {
            const auto& t = model.vertices[source[tri + corner]].texcoord;
            return glm::vec2(t[0], t[1]);
        };
        const auto ta = uv(0), tb = uv(1), tc = uv(2);
        std::array<unsigned, 4> occupied{};
        unsigned hits = 0;
        for (auto w : weights) {
            w /= 6.0F;
            const auto texcoord = ta * w.x + tb * w.y + tc * w.z;
            const float alpha =
                material.factors.base_color.a *
                (opacity ? sample_rgba8_alpha_repeat_bilinear(*opacity, texcoord.x, 1.0F - texcoord.y)
                         : 1.0F);
            if (alpha < cutoff || alpha <= 0.0F) continue;
            const auto p = a * w.x + b * w.y + c * w.z;
            const auto grid = glm::clamp((p - low) / cell_size, glm::vec3(0), glm::vec3(nx, ny, nz));
            const auto x = std::min(static_cast<unsigned>(grid.x), nx - 1);
            const auto y = std::min(static_cast<unsigned>(grid.y), ny - 1);
            const auto z = std::min(static_cast<unsigned>(grid.z), nz - 1);
            const auto cell = (y * nz + z) * nx + x;
            occupied[hits++] = cell;
            auto& clump = clumps[cell];
            for (std::size_t k = 0; k < crown_directions.size(); ++k) {
                const float projection = glm::dot(crown_directions[k], grid);
                if (clump.leaf_area == 0 || projection > clump.furthest[k]) {
                    clump.support[k] = p;
                    clump.furthest[k] = projection;
                    clump.source_vertices[k] = source[tri + (w.y > w.x ? 1 : w.z > w.x ? 2 : 0)];
                }
            }
            clump.centroid += p * area;
            clump.leaf_area += area;
            if (alpha > clump.best_alpha) {
                clump.best_alpha = alpha;
                clump.uv = texcoord;

            }
        }
        // A fully opaque atlas island cannot reproduce a branch silhouette when enlarged.
        if (opacity && hits > 0 && hits < weights.size()) {
            const float uv_area = std::abs((tb.x-ta.x)*(tc.y-ta.y) - (tb.y-ta.y)*(tc.x-ta.x));
            for (unsigned j = 0; j < hits; ++j) {
                auto& clump = clumps[occupied[j]];
                if (uv_area > clump.chart_area) {
                    clump.chart_area = uv_area;
                    clump.chart_vertices = {source[tri], source[tri + 1], source[tri + 2]};
                }
            }
        }
    }
    std::erase_if(clumps, [&](const CrownClump& clump) {
        return clump.leaf_area <= face_area * 0.25F || (opacity && clump.chart_area <= 1.0e-8F);
    });
    std::ranges::sort(clumps, std::greater{}, &CrownClump::leaf_area);
    return clumps;
}

void write_crown_interiors(CookedModelAsset& model, std::span<const CrownClump> clumps,
                           float radius, bool textured, std::size_t cursor) {
    for (const auto& clump : clumps) {
        const auto center = clump.centroid / clump.leaf_area;
        const auto base = static_cast<unsigned>(model.vertices.size());
        if (textured) {
            for (std::size_t i = 0; i < crown_faces.size(); ++i) {
                const auto p = glm::mix(center, clump.support[crown_faces[i]], radius);
                auto vertex = model.vertices[clump.chart_vertices[i % 3]];
                vertex.position = {p.x, p.y, p.z};
                model.indices[cursor++] = static_cast<unsigned>(model.vertices.size());
                model.vertices.push_back(vertex);
            }
            continue;
        }
        for (std::size_t k = 0; k < crown_directions.size(); ++k) {
            const auto p = glm::mix(center, clump.support[k], radius);
            auto vertex = model.vertices[clump.source_vertices[k]];
            vertex.position = {p.x, p.y, p.z};
            vertex.texcoord = {clump.uv.x, clump.uv.y};
            model.vertices.push_back(vertex);
        }
        for (const auto corner : crown_faces)
            model.indices[cursor++] = base + corner;
    }
}

// Inner clumps use the same leaf material in color, depth and shadow passes.
// Their support points come from visible LOD0 leaves. The surviving cutout
// cards still provide the fine contour outside each clump.
void add_crown_interiors(CookedModelAsset& model, CookedModelSubmesh& mesh,
                         const std::optional<CookedTextureAsset>& opacity, std::size_t max_indices) {
    const auto& material = model.materials[mesh.material_index];
    if (material.base_color_texture && !opacity) return;
    const auto source = std::span{model.indices}.subspan(mesh.first_index, mesh.index_count);
    const auto position = [&](unsigned i) {
        const auto& p = model.vertices[i].position;
        return glm::vec3(p[0], p[1], p[2]);
    };
    glm::vec3 low = position(source.front()), high = low;
    for (const auto i : source) {
        low = glm::min(low, position(i));
        high = glm::max(high, position(i));
    }
    const unsigned nx = source.size() >= 30'000 ? 5 : 3;
    const unsigned ny = source.size() >= 30'000 ? 8 : 5;
    const unsigned nz = nx;
    const auto clumps = sample_crown(model, material, opacity, source, low, high, nx, ny, nz, source.size() / 3);
    const auto clump_budget = source.size() / (crown_faces.size() * 10);
    constexpr std::array<float, model_lod_count> radius{0, 0, 0.40F, 0.70F, 0.86F, 0.97F};
    for (std::size_t level = 2; level < model_lod_count; ++level) {
        const auto first = mesh.lod_first[level], count = mesh.lod_count[level];
        const auto previous = mesh.lod_count[level - 1];
        if (first == mesh.lod_first[level - 1]) {
            mesh.lod_count[level] = previous;
            continue;
        }
        if (count >= previous) continue;
        // Small plants should not spend their entire coarse mesh budget on interior faces.
        const auto n = std::min({clumps.size(), (previous - count - 1) / crown_faces.size(), clump_budget});
        const auto added = n * crown_faces.size();
        if (!n || model.indices.size() > max_indices - added ||
            model.vertices.size() > 32'000'000U - n * (opacity ? crown_faces.size() : crown_directions.size()))
            continue;
        // Seed depth with the crown interior before shading the surrounding cutouts.
        // Only this submesh's generated ranges follow this one in the index buffer.
        model.indices.insert(model.indices.begin() + first, added, 0U);
        for (auto& offset : mesh.lod_first) {
            if (offset > first) offset += static_cast<unsigned>(added);
        }
        write_crown_interiors(model, std::span{clumps}.first(n), radius[level], opacity.has_value(), first);
        mesh.lod_count[level] += static_cast<unsigned>(added);
    }
}

[[nodiscard]] bool try_prepare_microcard_foliage_lods(
    CookedModelAsset& model,
    CookedModelSubmesh& mesh,
    std::size_t original_vertex_count,
    std::span<const std::uint32_t> position_ids,
    float scale,
    float epsilon,
    std::size_t max_indices,
    std::vector<unsigned>& scratch, const std::optional<CookedTextureAsset>& opacity, bool blade_strips) {
    const std::uint32_t first = static_cast<std::uint32_t>(mesh.first_index);
    const std::uint32_t count = static_cast<std::uint32_t>(mesh.index_count);
    const std::uint32_t tri_count = count / 3U;
    if (!model.skin_vertices.empty()) {
        return false;
    }

    std::vector<std::uint32_t> parent(original_vertex_count);
    for (std::uint32_t i = 0U; i < original_vertex_count; ++i) {
        parent[i] = i;
    }
    for (std::uint32_t t = 0U; t < tri_count; ++t) {
        const std::uint32_t base = first + t * 3U;
        const std::uint32_t p0 = position_ids[model.indices[base + 0U]];
        const std::uint32_t p1 = position_ids[model.indices[base + 1U]];
        const std::uint32_t p2 = position_ids[model.indices[base + 2U]];
        unite_nodes(parent, p0, p1);
        unite_nodes(parent, p0, p2);
    }

    constexpr std::uint32_t unmapped = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> root_to_component(original_vertex_count, unmapped);
    std::vector<std::uint32_t> tri_component(tri_count, 0U);
    std::vector<std::uint32_t> component_tri_counts;
    component_tri_counts.reserve(tri_count);
    for (std::uint32_t t = 0U; t < tri_count; ++t) {
        const std::uint32_t p0 = position_ids[model.indices[first + t * 3U]];
        const std::uint32_t root = find_root(parent, p0);
        std::uint32_t comp = root_to_component[root];
        if (comp == unmapped) {
            comp = static_cast<std::uint32_t>(component_tri_counts.size());
            root_to_component[root] = comp;
            component_tri_counts.push_back(0U);
        }
        tri_component[t] = comp;
        ++component_tri_counts[comp];
    }

    const std::uint32_t component_count =
        static_cast<std::uint32_t>(component_tri_counts.size());
    if (blade_strips && (component_count < 16U ||
        !std::ranges::all_of(component_tri_counts, [](auto n) { return n == 3U; }))) return false;
    if ((!blade_strips && component_count < 128U) ||
        *std::ranges::max_element(component_tri_counts) > 64U ||
        static_cast<std::size_t>(tri_count) > static_cast<std::size_t>(component_count) * 16ULL) {
        return false;
    }

    std::vector<std::uint32_t> comp_offsets(component_count + 1U, 0U);
    for (std::uint32_t c = 0U; c < component_count; ++c) {
        comp_offsets[c + 1U] = comp_offsets[c] + component_tri_counts[c];
    }
    std::vector<std::uint32_t> comp_write = comp_offsets;
    std::vector<std::uint32_t> packed_tris(tri_count, 0U);
    for (std::uint32_t t = 0U; t < tri_count; ++t) {
        packed_tris[comp_write[tri_component[t]]++] = first + t * 3U;
    }

    std::array<float, 3U> bmin{
        std::numeric_limits<float>::max(),
        std::numeric_limits<float>::max(),
        std::numeric_limits<float>::max(),
    };
    std::array<float, 3U> bmax{
        std::numeric_limits<float>::lowest(),
        std::numeric_limits<float>::lowest(),
        std::numeric_limits<float>::lowest(),
    };
    const auto& material = model.materials[mesh.material_index];
    const float cutoff = static_cast<float>(material.coverage >> 16U) / 65535.0F;
    // Equal-area strata on the UV triangle. Origins and UV seams stay in the
    // source chart, including the authoring-to-texture V flip used in the shader.
    const auto coverage = [&](std::uint32_t base) {
        if (!opacity) return 1.0;
        const auto& a = model.vertices[model.indices[base]].texcoord;
        const auto& b = model.vertices[model.indices[base + 1]].texcoord;
        const auto& c = model.vertices[model.indices[base + 2]].texcoord;
        unsigned passed = 0;
        for (unsigned y = 0; y < 4; ++y) {
            const float r = std::sqrt((static_cast<float>(y) + 0.5F) * 0.25F);
            for (unsigned x = 0; x < 4; ++x) {
                const float t = (static_cast<float>(x) + 0.5F) * 0.25F;
                const float u = (1-r)*a[0] + r*((1-t)*b[0] + t*c[0]);
                const float v = (1-r)*a[1] + r*((1-t)*b[1] + t*c[1]);
                passed += sample_rgba8_alpha_repeat_bilinear(*opacity, u, 1-v) *
                              material.factors.base_color.a >= cutoff;
            }
        }
        return static_cast<double>(passed) / 16.0;
    };
    std::vector<std::array<float, 3>> blade_midpoints;
    if (blade_strips) {
        blade_midpoints.resize(original_vertex_count);
        for (std::uint32_t c = 0; c < component_count; ++c) {
            if (!find_blade_midpoints(model, std::span{packed_tris}.subspan(
                    comp_offsets[c], component_tri_counts[c]), blade_midpoints)) return false;
        }
    }
    std::vector<MicroCardComponent> components(component_count);
    double total_area = 0.0;
    for (std::uint32_t c = 0U; c < component_count; ++c) {
        auto& comp = components[c];
        comp.low.fill(std::numeric_limits<float>::max());
        comp.high.fill(std::numeric_limits<float>::lowest());
        comp.tri_begin = comp_offsets[c];
        comp.tri_count = component_tri_counts[c];
        std::array<double, 3U> weighted_center{};
        std::array<double, 3U> mean_center{};
        double area_sum = 0.0;
        for (std::uint32_t k = 0U; k < comp.tri_count; ++k) {
            const std::uint32_t base = packed_tris[comp.tri_begin + k];
            const auto& p0 = model.vertices[model.indices[base + 0U]].position;
            const auto& p1 = model.vertices[model.indices[base + 1U]].position;
            const auto& p2 = model.vertices[model.indices[base + 2U]].position;
            for (const auto& p : {p0, p1, p2}) {
                for (std::size_t a = 0U; a < 3U; ++a) {
                    comp.low[a] = std::min(comp.low[a], p[a]);
                    comp.high[a] = std::max(comp.high[a], p[a]);
                    bmin[a] = std::min(bmin[a], p[a]);
                    bmax[a] = std::max(bmax[a], p[a]);
                }
            }
            const double ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
            const double vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
            const double cx = uy * vz - uz * vy;
            const double cy = uz * vx - ux * vz;
            const double cz = ux * vy - uy * vx;
            const double area = 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz) * coverage(base);
            for (std::size_t a = 0U; a < 3U; ++a) {
                const double tri_c = (static_cast<double>(p0[a]) + p1[a] + p2[a]) / 3.0;
                weighted_center[a] += tri_c * area;
                mean_center[a] += tri_c;
            }
            area_sum += area;
        }
        comp.area = area_sum;
        total_area += area_sum;
        const double inv_tris = 1.0 / static_cast<double>(comp.tri_count);
        for (std::size_t a = 0U; a < 3U; ++a) {
            comp.centroid[a] = static_cast<float>(
                area_sum > 1.0e-9 ? weighted_center[a] / area_sum : mean_center[a] * inv_tris);
        }
    }

    if (total_area <= 0.0) return false;
    if (opacity && !blade_strips) {
        // Small needles can fill their share of the crown. A broad branch card must
        // not grow across the tree or be flattened against its bounds.
        const float crown_diameter = std::min(bmax[1] - bmin[1], std::max(bmax[0] - bmin[0], bmax[2] - bmin[2]));
        for (auto& comp : components) {
            float width = 0.F;
            for (std::size_t a = 0; a < 3; ++a) {
                width = std::max(width, comp.high[a] - comp.low[a]);
                const float left = comp.centroid[a] - comp.low[a], right = comp.high[a] - comp.centroid[a];
                if (left > 1.e-6F) comp.scale_limit = std::min(comp.scale_limit, (comp.centroid[a] - bmin[a]) / left);
                if (right > 1.e-6F) comp.scale_limit = std::min(comp.scale_limit, (bmax[a] - comp.centroid[a]) / right);
            }
            const float diameter_limit = .14F * crown_diameter / std::max(width, 1.e-6F);
            comp.scale_limit = std::max(1.F, std::min(comp.scale_limit, diameter_limit));
        }
    }
    const std::array<float, 3U> inv_extent{
        1.0F / std::max(bmax[0] - bmin[0], 1.0e-5F),
        1.0F / std::max(bmax[1] - bmin[1], 1.0e-5F),
        1.0F / std::max(bmax[2] - bmin[2], 1.0e-5F),
    };
    for (auto& comp : components) {
        comp.morton = morton_3d(comp.centroid, bmin, inv_extent);
    }
    std::ranges::sort(components, [](const MicroCardComponent& a, const MicroCardComponent& b) {
        if (a.morton != b.morton) return a.morton < b.morton;
        return a.tri_begin < b.tri_begin;
    });

    // Each Morton interval elects its largest complete card. Splitting an interval
    // adds its other child's representative, so coarser crowns are nested and
    // retain foliage throughout the crown even with mixed needles and branch cards.
    const auto leaf_base = std::bit_ceil(static_cast<std::size_t>(component_count));
    std::vector<std::uint32_t> winners(2U * leaf_base, unmapped);
    for (std::uint32_t i = 0; i < component_count; ++i) winners[leaf_base + i] = i;
    for (auto i = leaf_base; --i > 0;) {
        const auto left = winners[2U * i], right = winners[2U * i + 1U];
        winners[i] = right == unmapped || (left != unmapped && components[left].area * components[right].tri_count >=
                components[right].area * components[left].tri_count)
            ? left : right;
    }
    std::vector<std::uint32_t> priority_order{winners[1]};
    priority_order.reserve(component_count);
    for (std::size_t i = 1; i < leaf_base; ++i) {
        const auto left = winners[2U * i], right = winners[2U * i + 1U];
        if (right != unmapped) priority_order.push_back(winners[i] == left ? right : left);
    }

    constexpr std::array microcard_ratios{1.0F, 0.32F, 0.14F, 0.065F, 0.028F, 0.012F};
    constexpr std::array microcard_max_scale{1.0F, 2.2F, 3.4F, 5.0F, 7.5F, 11.0F};
    constexpr std::array microcard_visual_error_caps{0.0F, 0.00060F, 0.0013F, 0.0028F, 0.006F, 0.014F};
    constexpr std::array blade_ratios{1.0F, 0.82F, 0.63F, 0.44F, 0.29F, 0.18F};
    constexpr std::array blade_visual_errors{0.0F, 0.012F, 0.032F, 0.065F, 0.12F, 0.22F};
    const auto& ratios = blade_strips ? blade_ratios : microcard_ratios;
    const auto& visual_errors = blade_strips ? blade_visual_errors : microcard_visual_error_caps;
    constexpr std::size_t max_vertices = 32'000'000U;

    std::vector<std::uint32_t> kept_ranks;
    std::vector<std::uint32_t> vertex_stamp(original_vertex_count, 0U);
    std::vector<std::uint32_t> vertex_remap(original_vertex_count, 0U);
    std::uint32_t current_stamp = 0U;
    std::uint32_t previous_count = count;
    float previous_error = 0.0F;

    for (unsigned level = 1U; level < model_lod_count; ++level) {
        const std::uint32_t target_tris = std::max<std::uint32_t>(
            4U,
            static_cast<std::uint32_t>(
                std::llround(static_cast<double>(tri_count) * ratios[level])));
        kept_ranks.clear();
        std::uint32_t kept_tris = 0U;
        double kept_area = 0.0;
        for (const std::uint32_t rank : priority_order) {
            kept_ranks.push_back(rank);
            kept_tris += components[rank].tri_count;
            kept_area += components[rank].area;
            if (kept_tris >= target_tris) {
                break;
            }
        }
        const std::uint32_t kept_indices = kept_tris * 3U;
        if (kept_indices == 0U || kept_indices >= previous_count ||
            model.indices.size() > max_indices - kept_indices) {
            mesh.lod_first[level] = mesh.lod_first[level - 1U];
            mesh.lod_count[level] = previous_count;
            mesh.lod_error[level] = previous_error + epsilon;
            previous_error = mesh.lod_error[level];
            continue;
        }
        std::ranges::sort(kept_ranks);
        const double area_ratio = total_area / std::max(kept_area, 1.0e-6);
        const float card_scale = std::clamp(
            static_cast<float>(blade_strips ? area_ratio : std::sqrt(area_ratio)),
            1.0F,
            microcard_max_scale[level]);

        // Each kept index can at worst emit one cloned vertex inside its card component.
        if (kept_indices > max_vertices || model.vertices.size() > max_vertices - kept_indices) {
            mesh.lod_first[level] = mesh.lod_first[level - 1U];
            mesh.lod_count[level] = previous_count;
            mesh.lod_error[level] = previous_error + epsilon;
            previous_error = mesh.lod_error[level];
            continue;
        }

        scratch.clear();
        scratch.reserve(kept_indices);
        for (const std::uint32_t rank : kept_ranks) {
            const auto& comp = components[rank];
            const float component_scale = std::min(card_scale, comp.scale_limit);
            if (++current_stamp == 0U) {
                std::ranges::fill(vertex_stamp, 0U);
                current_stamp = 1U;
            }
            for (std::uint32_t k = 0U; k < comp.tri_count; ++k) {
                const std::uint32_t base = packed_tris[comp.tri_begin + k];
                for (std::uint32_t corner = 0U; corner < 3U; ++corner) {
                    const std::uint32_t src = model.indices[base + corner];
                    if (vertex_stamp[src] != current_stamp) {
                        vertex_stamp[src] = current_stamp;
                        vertex_remap[src] = static_cast<std::uint32_t>(model.vertices.size());
                        CookedModelVertex cloned = model.vertices[src];
                        const auto& center = blade_strips ? blade_midpoints[src] : comp.centroid;
                        for (std::size_t a = 0U; a < 3U; ++a) {
                            if (blade_strips && a == 1U) continue;
                            const float offset = cloned.position[a] - center[a];
                            cloned.position[a] = std::clamp(
                                center[a] + offset * component_scale, bmin[a], bmax[a]);
                        }
                        model.vertices.push_back(cloned);
                    }
                    scratch.push_back(vertex_remap[src]);
                }
            }
        }

        const float level_error = std::max(
            previous_error + epsilon, visual_errors[level] * scale);
        mesh.lod_first[level] = static_cast<std::uint32_t>(model.indices.size());
        mesh.lod_count[level] = kept_indices;
        mesh.lod_error[level] = level_error;
        const auto old_size = model.indices.size();
        model.indices.resize(old_size + kept_indices);
        meshopt_optimizeVertexCache(
            model.indices.data() + old_size,
            scratch.data(),
            kept_indices,
            model.vertices.size());
        previous_count = kept_indices;
        previous_error = level_error;
    }
    return true;
}

// Very distant cards become a skinned volume. Each sector uses support points
// from its own locks, retaining the crown, swept fringe and a separate low tail.
bool prepare_hair_shell(CookedModelAsset& model, CookedModelSubmesh& mesh,
                        std::size_t level, std::size_t index_limit) {
    constexpr unsigned sectors = 8, bands = 3;
    constexpr std::array<unsigned, 24> faces{2,4,0, 2,1,4, 2,5,1, 2,0,5,
                                             3,0,4, 3,4,1, 3,1,5, 3,5,0};
    struct Cell {
        std::array<float, 6> extent{};
        std::array<unsigned, 6> support{};
        std::array<float, 2> uv{};
        float best_area{};
        bool populated{};
    };
    std::array<Cell, sectors * bands> cells{};
    const auto position = [&](unsigned index) {
        const auto& p = model.vertices[index].position;
        return glm::vec3(p[0], p[1], p[2]);
    };
    const auto range = std::span<const unsigned>(model.indices).subspan(mesh.first_index, mesh.index_count);
    glm::vec3 lo = position(range.front()), hi = lo;
    for (const auto i : range) {
        lo = glm::min(lo, position(i));
        hi = glm::max(hi, position(i));
    }
    const auto center = .5F * (lo + hi);
    const float height = std::max(hi.y - lo.y, 1.e-6F);
    for (std::size_t tri = 0; tri < range.size(); tri += 3) {
        const auto a = position(range[tri]), b = position(range[tri + 1]), c = position(range[tri + 2]);
        const auto p = (a + b + c) / 3.F;
        const float angle = std::atan2(p.z - center.z, p.x - center.x);
        const auto sector = std::min(sectors - 1, static_cast<unsigned>((angle + 3.141593F) * (sectors / 6.283186F)));
        const auto band = std::min(bands - 1, static_cast<unsigned>(std::max(0.F, (p.y - lo.y) / height) * bands));
        auto& cell = cells[band * sectors + sector];
        const auto normal = glm::cross(b - a, c - a);
        const float area = glm::dot(normal, normal);
        if (area <= 0.F) continue;
        if (area > cell.best_area) {
            cell.best_area = area;
            for (unsigned k = 0; k < 2; ++k)
                cell.uv[k] = (model.vertices[range[tri]].texcoord[k] + model.vertices[range[tri+1]].texcoord[k] +
                              model.vertices[range[tri+2]].texcoord[k]) / 3.F;
        }
        for (unsigned corner = 0; corner < 3; ++corner) {
            const auto i = range[tri + corner];
            const auto v = position(i);
            for (unsigned k = 0; k < 6; ++k) {
                const float d = (k % 2 ? -1.F : 1.F) * v[k / 2];
                if (!cell.populated || d > cell.extent[k]) {
                    cell.extent[k] = d;
                    cell.support[k] = i;
                }
            }
            cell.populated = true;
        }
    }
    const auto occupied = static_cast<unsigned>(std::ranges::count(cells, true, &Cell::populated));
    const auto count = occupied * faces.size();
    if (!count || count >= mesh.lod_count[level - 1] ||
        count > index_limit - model.indices.size() ||
        model.vertices.size() > 32'000'000U - occupied * 6U) return false;
    mesh.lod_first[level] = static_cast<unsigned>(model.indices.size());
    for (const auto& cell : cells) {
        if (!cell.populated) continue;
        const auto first = static_cast<unsigned>(model.vertices.size());
        for (const auto source : cell.support) {
            auto v = model.vertices[source];
            const auto skin = model.skin_vertices[source];
            v.texcoord = cell.uv;
            model.vertices.push_back(v);
            model.skin_vertices.push_back(skin);
        }
        for (const auto i : faces)
            model.indices.push_back(first + i);
    }
    mesh.lod_count[level] = static_cast<unsigned>(count);
    return true;
}

// Studio ribbons connect consecutive left/right pairs. Select one representative
// per block of follicles, widening it around the original centerline. The High
// range stays intact and every coarse vertex inherits the original skin weights.
bool prepare_strand_lods(CookedModelAsset& model, CookedModelSubmesh& mesh,
                         float scale, std::size_t max_indices) {
    const auto first = static_cast<std::size_t>(mesh.first_index);
    const auto count = static_cast<std::size_t>(mesh.index_count);
    if (!count || count % 6U || model.skin_vertices.size() != model.vertices.size()) return false;
    const auto segments = count / 6U;
    std::vector<std::size_t> starts{0};
    for (std::size_t q = 0; q < segments; ++q) {
        const auto* quad = model.indices.data() + first + 6U * q;
        if (quad[2] != quad[3] || quad[1] != quad[4]) return false;
        if (q && (quad[0] != quad[-4] || quad[1] != quad[-1])) starts.push_back(q);
    }
    const auto strands = starts.size();
    starts.push_back(segments);
    const bool cards = (model.materials[mesh.material_index].coverage & material_coverage_alpha_mask_bit) != 0U;
    // A textured lock already represents many fibers. Thin the authored locks
    // progressively while keeping enough curve samples around the crown.
    const auto block = cards ? std::array<std::size_t, 6>{1, 2, 4, 8, 16, 32}
                             : std::array<std::size_t, 6>{1, 12, 32, 80, 192, 384};
    const auto subdivisions = cards ? std::array<std::size_t, 6>{0, 10, 8, 5, 3, 2}
                                    : std::array<std::size_t, 6>{0, 4, 3, 3, 2, 2};
    const auto width = cards ? std::array{1.F, 1.25F, 1.70F, 2.5F, 3.5F, 4.F}
                             : std::array{1.F, 5.F, 9.F, 14.F, 22.F, 32.F};
    const auto errors = cards ? std::array{0.F, .00020F, .00046F, .00115F, .0027F, .0064F}
                              : std::array{0.F, .00068F, .00145F, .0031F, .0061F, .0122F};
    // Dedicated facial or stubble sections have much shorter fibers than a
    // full hairstyle. Their strand density stops resolving at a smaller range.
    bool micro_fibers = !cards;
    const float short_length = .032F * scale;
    for (std::size_t s = 0; micro_fibers && s < strands; ++s) {
        const auto& root = model.vertices[model.indices[first + 6 * starts[s]]].position;
        const auto& tip = model.vertices[model.indices[first + 6 * (starts[s + 1] - 1) + 2]].position;
        float distance_sq = 0.F;
        for (unsigned axis = 0; axis < 3; ++axis)
            distance_sq += (tip[axis] - root[axis]) * (tip[axis] - root[axis]);
        micro_fibers = distance_sq <= short_length * short_length;
    }
    constexpr std::size_t max_vertices = 32'000'000U;
    for (std::size_t level = 1; level < model_lod_count; ++level) {
        mesh.lod_first[level] = mesh.lod_first[level - 1];
        mesh.lod_count[level] = mesh.lod_count[level - 1];
        mesh.lod_error[level] = errors[level] * std::max(scale, .001F) * (micro_fibers ? .45F : 1.F);
        if (cards && level + 1 == model_lod_count && prepare_hair_shell(model, mesh, level, max_indices)) continue;
        const auto blocks = (strands + block[level] - 1U) / block[level];
        if (blocks * subdivisions[level] * 6U > max_indices - model.indices.size() ||
            model.vertices.size() > max_vertices ||
            blocks * (subdivisions[level] + 1U) * 2U > max_vertices - model.vertices.size()) continue;

        const auto offset = model.indices.size();
        const auto vertex_start = model.vertices.size();
        for (std::size_t base = 0; base < strands; base += block[level]) {
            // Vary the representative within each block to avoid regular stripes.
            const std::uint32_t hash = (static_cast<std::uint32_t>(base) + 1U) * 2654435761U;
            const auto strand = base + (hash >> 12U) % std::min(block[level], strands - base);
            const auto begin = starts[strand];
            const auto length = starts[strand + 1U] - begin;
            const auto keep = std::min(length, subdivisions[level]);
            std::uint32_t previous = 0;
            for (std::size_t k = 0; k <= keep; ++k) {
                const auto q = first + 6U * (begin + (k == keep ? length - 1U : k * length / keep));
                const auto a = model.indices[q + (k == keep ? 2U : 0U)];
                const auto b = model.indices[q + (k == keep ? 5U : 1U)];
                auto left = model.vertices[a], right = model.vertices[b];
                float width_sq = 0.F;
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const float delta = right.position[axis] - left.position[axis];
                    width_sq += delta * delta;
                }
                const float max_width = (cards ? .028F : .015F) * scale;
                const float factor = std::clamp(max_width / std::sqrt(std::max(width_sq, 1.e-16F)),
                                                1.F, width[level]);
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const float extra = .5F * (factor - 1.F) * (right.position[axis] - left.position[axis]);
                    left.position[axis] -= extra;
                    right.position[axis] += extra;
                }
                const auto pair = static_cast<std::uint32_t>(model.vertices.size());
                model.vertices.push_back(left);
                model.vertices.push_back(right);
                const auto skin_a = model.skin_vertices[a], skin_b = model.skin_vertices[b];
                model.skin_vertices.push_back(skin_a);
                model.skin_vertices.push_back(skin_b);
                if (k) model.indices.insert(model.indices.end(),
                    {previous, previous + 1U, pair, pair, previous + 1U, pair + 1U});
                previous = pair;
            }
        }
        if (model.indices.size() - offset >= mesh.lod_count[level]) {
            model.vertices.resize(vertex_start);
            model.skin_vertices.resize(vertex_start);
            model.indices.resize(offset);
        } else {
            mesh.lod_first[level] = static_cast<std::uint32_t>(offset);
            mesh.lod_count[level] = static_cast<std::uint32_t>(model.indices.size() - offset);
        }
    }
    return true;
}
} // namespace

std::optional<CookedTextureAsset> load_model_texture_rgba(
    const std::optional<std::filesystem::path>& reference, const std::filesystem::path& asset_root) {
    if (asset_root.empty() || !reference) return std::nullopt;
    auto texture = load_cooked_texture_asset(asset_root, *reference);
    if (!texture) return std::nullopt;
    if (texture->pixel_format == CookedTexturePixelFormat::rgba8_unorm) return std::move(*texture);
    CookedTextureAsset decoded;
    std::string error;
    if (!decode_bc_mip0_to_rgba8(*texture, decoded.pixels, error)) return std::nullopt;
    decoded.width = texture->width;
    decoded.height = texture->height;
    decoded.row_stride_bytes = decoded.width * 4U;
    return decoded;
}

std::optional<CookedTextureAsset> load_foliage_opacity(
    const CookedModelMaterial& material, const std::filesystem::path& asset_root) {
    return load_model_texture_rgba(material.base_color_texture, asset_root);
}

float append_cluster_crown(CookedModelAsset& model, const CookedModelMaterial& material,
        const std::optional<CookedTextureAsset>& opacity, std::span<const unsigned> base_indices,
        glm::vec3 low, glm::vec3 high, std::size_t remaining_indices, std::size_t proxy_indices) {
    if ((material.base_color_texture && !opacity) || remaining_indices < crown_faces.size()) return 0.F;
    const float removed = 1.F - static_cast<float>(proxy_indices) / static_cast<float>(base_indices.size());
    if (removed <= .45F) return 0.F;
    // A cut represents only this subtree. Sample its original leaves, never an
    // ancestor's fill. Empty cells between lobes stay empty at mixed resolutions.
    const auto clumps = sample_crown(model, material, opacity, base_indices, low, high, 3, 4, 3, 512);
    const auto count = std::min({clumps.size(), remaining_indices / crown_faces.size(), std::size_t{8}});
    if (!count || model.vertices.size() + count * (opacity ? crown_faces.size() : crown_directions.size()) > 32'000'000U) return 0.F;
    const auto first = model.indices.size();
    model.indices.resize(first + count * crown_faces.size());
    const float radius = std::min(1.F, (removed - .35F) * 1.9F);
    const auto selected = std::span{clumps}.first(count);
    write_crown_interiors(model, selected, radius, opacity.has_value(), first);
    // Draw the interior first so its depth can reject the surrounding cutouts.
    std::rotate(model.indices.begin() + (first - proxy_indices), model.indices.begin() + first, model.indices.end());
    float max_radius_squared = 0;
    for (const auto& clump : selected) {
        const auto center = clump.centroid / clump.leaf_area;
        for (const auto& point : clump.support) {
            const auto offset = point - center;
            max_radius_squared = std::max(max_radius_squared, glm::dot(offset, offset));
        }
    }
    // A planar leaf can have almost zero collapse error. Limit the projected
    // size of its new interior surface with the same camera and shadow error budget.
    return .25F * radius * std::sqrt(max_radius_squared);
}

void optimize_model_geometry(CookedModelAsset &model) {
    // TressFX addresses ordered pairs and their followers by vertex span.
    if (model.tressfx.present()) return;
    if (model.vertices.empty() || model.indices.empty()) return;
    if (model.vertices.size() > std::numeric_limits<std::uint32_t>::max() ||
        std::ranges::any_of(model.indices, [&](auto index) { return index >= model.vertices.size(); })) {
        throw std::invalid_argument("Invalid vertex range for geometry optimization");
    }
    // Deduplicate complete tuples, never positions alone: UV/normal/tangent
    // seams and alpha coverage remain identical. All allocation is cold-path.
    const bool has_skin =
        !model.skin_vertices.empty() &&
        model.skin_vertices.size() == model.vertices.size();
    std::vector<unsigned> remap(model.vertices.size());
    std::size_t shared_count = 0U;
    if (has_skin) {
        const std::array<meshopt_Stream, 2U> streams{
            meshopt_Stream{model.vertices.data(), sizeof(CookedModelVertex), sizeof(CookedModelVertex)},
            meshopt_Stream{model.skin_vertices.data(), sizeof(CookedSkinVertex), sizeof(CookedSkinVertex)},
        };
        shared_count = meshopt_generateVertexRemapMulti(
            remap.data(),
            model.indices.data(),
            model.indices.size(),
            model.vertices.size(),
            streams.data(),
            streams.size());
    } else {
        shared_count = meshopt_generateVertexRemap(
            remap.data(),
            model.indices.data(),
            model.indices.size(),
            model.vertices.data(),
            model.vertices.size(),
            sizeof(CookedModelVertex));
    }
    std::vector<CookedModelVertex> vertices(shared_count);
    meshopt_remapVertexBuffer(vertices.data(), model.vertices.data(), model.vertices.size(),
        sizeof(CookedModelVertex), remap.data());
    std::vector<CookedSkinVertex> skin_vertices{};
    if (has_skin) {
        skin_vertices.resize(shared_count);
        meshopt_remapVertexBuffer(
            skin_vertices.data(),
            model.skin_vertices.data(),
            model.skin_vertices.size(),
            sizeof(CookedSkinVertex),
            remap.data());
    }
    meshopt_remapIndexBuffer(model.indices.data(), model.indices.data(), model.indices.size(), remap.data());

    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
    ranges.reserve(model.submeshes.size() * model_lod_count);
    for (const auto &part : model.submeshes) {
        for (std::size_t level = 0; level < model_lod_count; ++level) {
            const auto first = part.lod_first[level], count = part.lod_count[level];
            if (first > model.indices.size() || count > model.indices.size() - first || count % 3U != 0U)
                throw std::invalid_argument("Invalid LOD range for geometry optimization");
            if (count != 0U) ranges.emplace_back(first, count);
        }
    }
    std::ranges::sort(ranges);
    ranges.erase(std::unique(ranges.begin(), ranges.end()), ranges.end());
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        const auto [first, count] = ranges[i];
        if (i != 0 && std::uint64_t(ranges[i - 1].first) + ranges[i - 1].second > first)
            throw std::invalid_argument("Partially overlapping LOD ranges");
        meshopt_optimizeVertexCache(model.indices.data() + first, model.indices.data() + first,
            count, shared_count);
    }
    // A shared buffer ordered by LOD0 scatters distant LOD fetches throughout
    // the entire source mesh. Start with the coarsest LOD and append the additional detail.
    remap.assign(shared_count, UINT32_MAX);
    std::uint32_t next = 0;
    const auto visit = [&](std::uint32_t index) {
        if (remap[index] == UINT32_MAX) remap[index] = next++;
    };
    for (std::size_t level = model_lod_count; level-- > 0;) {
        for (const auto &part : model.submeshes) {
            for (std::uint32_t i = 0; i < part.lod_count[level]; ++i)
                visit(model.indices[static_cast<std::size_t>(part.lod_first[level]) + i]);
        }
    }
    for (const auto index : model.indices) visit(index);
    std::vector<CookedModelVertex> ordered_vertices(shared_count);
    meshopt_remapVertexBuffer(ordered_vertices.data(), vertices.data(), shared_count,
        sizeof(CookedModelVertex), remap.data());
    if (has_skin) {
        std::vector<CookedSkinVertex> ordered_skin_vertices(shared_count);
        meshopt_remapVertexBuffer(
            ordered_skin_vertices.data(),
            skin_vertices.data(),
            shared_count,
            sizeof(CookedSkinVertex),
            remap.data());
        model.skin_vertices = std::move(ordered_skin_vertices);
    }
    meshopt_remapIndexBuffer(model.indices.data(), model.indices.data(), model.indices.size(), remap.data());
    model.vertices = std::move(ordered_vertices);
}

void prepare_authored_model_lods(CookedModelAsset &model,
                                std::span<const CookedModelAsset> levels,
                                const std::size_t maximum_geometry_bytes,
                                const std::filesystem::path& asset_root) {
    if ((levels.size() < 2 || levels.size() >= model_lod_count) || model.lods.size() != levels.size()) {
        throw std::invalid_argument("Authored LOD requires LOD1/LOD2 through optional LOD5");
    }
    const auto supplied_count = levels.size() + 1;
    float previous_error = 0;
    for (const auto &reference : model.lods) {
        if (!std::isfinite(reference.geometric_error) ||
            reference.geometric_error <= previous_error) {
            throw std::invalid_argument("Authored LOD errors must be positive and increasing");
        }
        previous_error = reference.geometric_error;
    }
    std::unordered_map<std::string, std::size_t> materials;
    for (std::size_t i = 0; i < model.materials.size(); ++i) {
        if (model.materials[i].name.empty() ||
            !materials.emplace(model.materials[i].name, i).second) {
            throw std::invalid_argument("Authored LOD requires unique LOD0 material names");
        }
    }
    // Store indices, not borrowed pointers, while validating every source before
    // allocating the combined buffers. All output remains local until commit.
    using Buckets = std::vector<std::vector<std::size_t>>;
    std::array<Buckets, model_lod_count> buckets;
    const auto source = [&](std::size_t level) -> const CookedModelAsset & {
        return level == 0 ? model : levels[level - 1];
    };
    std::size_t vertex_count = 0, index_count = 0, bytes = 0;
    for (std::size_t level = 0; level < supplied_count; ++level) {
        const auto &asset = source(level);
        if (asset.vertices.empty() || asset.indices.empty() ||
            (level != 0 && !asset.lods.empty())) {
            throw std::invalid_argument("Authored LOD must be nonempty and cannot reference further LODs");
        }
        constexpr auto max_range = std::numeric_limits<std::uint32_t>::max();
        if (asset.vertices.size() > max_range - vertex_count ||
            asset.indices.size() > max_range - index_count ||
            asset.vertices.size() > (maximum_geometry_bytes - bytes) / sizeof(CookedModelVertex)) {
            throw std::length_error("Authored LOD exceeds geometry capacity");
        }
        bytes += asset.vertices.size() * sizeof(CookedModelVertex);
        if (asset.indices.size() > (maximum_geometry_bytes - bytes) / sizeof(std::uint32_t)) {
            throw std::length_error("Authored LOD exceeds geometry capacity");
        }
        bytes += asset.indices.size() * sizeof(std::uint32_t);
        vertex_count += asset.vertices.size();
        index_count += asset.indices.size();
        buckets[level].resize(model.materials.size());
        std::vector<std::size_t> material_map;
        std::unordered_set<std::string> names;
        for (const auto &material : asset.materials) {
            const auto found = materials.find(material.name);
            if (found == materials.end() || !names.insert(material.name).second) {
                throw std::invalid_argument("Authored LOD material name is unknown or ambiguous");
            }
            material_map.push_back(found->second);
        }
        std::uint64_t expected_first = 0;
        for (std::size_t i = 0; i < asset.submeshes.size(); ++i) {
            const auto &mesh = asset.submeshes[i];
            if (mesh.first_index != expected_first || mesh.index_count == 0 ||
                mesh.index_count % 3 != 0 || mesh.first_index > asset.indices.size() ||
                mesh.index_count > asset.indices.size() - mesh.first_index ||
                mesh.material_index >= material_map.size()) {
                throw std::invalid_argument("Invalid authored LOD submesh range");
            }
            expected_first += mesh.index_count;
            buckets[level][material_map[mesh.material_index]].push_back(i);
        }
        if (expected_first != asset.indices.size() ||
            std::ranges::any_of(asset.indices, [&](auto i) { return i >= asset.vertices.size(); })) {
            throw std::invalid_argument("Invalid authored LOD indices");
        }
    }
    for (std::size_t material = 0; material < model.materials.size(); ++material) {
        if (buckets[0][material].empty() &&
            std::ranges::any_of(buckets | std::views::take(supplied_count),
                [&](const auto &bucket) { return !bucket[material].empty(); })) {
            throw std::invalid_argument("Authored LOD material needs geometry in LOD0");
        }
    }
    if (model.vegetation && model.generate_lods && supplied_count < model_lod_count) {
        const auto base = model.metadata_relative_path.stem().stem().string();
        bool generated = !base.empty();
        for (std::size_t i = 0; generated && i < levels.size(); ++i) {
            const auto expected = model.metadata_relative_path.parent_path() /
                (base + "_LOD" + std::to_string(i + 1U) + ".naneasset.json");
            generated = model.lods[i].model == expected && std::ranges::all_of(
                levels[i].submeshes, [](const auto& part) { return part.authored_geometric_error.has_value(); });
        }
        if (generated) {
            // A previous cooker may already have lost most leaves in the last
            // derivative. Rebuild from intact LOD0 when reading those packages.
            auto rebuilt = model;
            prepare_model_lods(rebuilt, asset_root);
            if (rebuilt.vertices.size() <= maximum_geometry_bytes / sizeof(CookedModelVertex) &&
                rebuilt.indices.size() <= (maximum_geometry_bytes - rebuilt.vertices.size() *
                    sizeof(CookedModelVertex)) / sizeof(std::uint32_t)) {
                model = std::move(rebuilt);
                return;
            }
        }
    }
    std::vector<CookedModelVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<CookedModelSubmesh> submeshes;
    vertices.reserve(vertex_count);
    indices.reserve(index_count);
    submeshes.reserve(model.materials.size());
    std::array<std::uint32_t, model_lod_count> vertex_offsets{};
    for (std::size_t level = 0; level < supplied_count; ++level) {
        vertex_offsets[level] = static_cast<std::uint32_t>(vertices.size());
        const auto &asset = source(level);
        vertices.insert(vertices.end(), asset.vertices.begin(), asset.vertices.end());
    }
    // One draw group per LOD0 material. Blender may split or merge primitives
    // independently in every LOD, so submesh names/order are not correspondence.
    for (std::size_t material = 0; material < model.materials.size(); ++material) {
        if (buckets[0][material].empty()) {
            continue;
        }
        CookedModelSubmesh mesh{
            .material_index = static_cast<std::uint32_t>(material),
            .name = model.materials[material].name,
        };
        mesh.lod_error.fill(std::numeric_limits<float>::infinity());
        mesh.lod_error[0] = 0.0F;
        for (std::size_t level = 1; level < supplied_count; ++level) {
            const auto &asset = source(level);
            bool has_submesh_error = false;
            float submesh_error = 0.0F;
            for (const auto submesh_index : buckets[level][material]) {
                if (const auto authored_error =
                        asset.submeshes[submesh_index].authored_geometric_error) {
                    submesh_error = has_submesh_error
                                        ? std::max(submesh_error, *authored_error)
                                        : *authored_error;
                    has_submesh_error = true;
                }
            }
            const float candidate =
                has_submesh_error ? submesh_error : model.lods[level - 1].geometric_error;
            mesh.lod_error[level] =
                std::max(candidate, mesh.lod_error[level - 1] + 1.0e-6F);
        }
        for (std::size_t level = 0; level < supplied_count; ++level) {
            mesh.lod_first[level] = static_cast<std::uint32_t>(indices.size());
            const auto &asset = source(level);
            for (const auto submesh_index : buckets[level][material]) {
                const auto &part = asset.submeshes[submesh_index];
                for (auto i = part.first_index; i < part.first_index + part.index_count; ++i) {
                    indices.push_back(asset.indices[static_cast<std::size_t>(i)] + vertex_offsets[level]);
                }
            }
            mesh.lod_count[level] = static_cast<std::uint32_t>(indices.size()) - mesh.lod_first[level];
        }
        mesh.first_index = mesh.lod_first[0];
        mesh.index_count = mesh.lod_count[0];
        submeshes.push_back(std::move(mesh));
    }
    const std::size_t wanted_levels = model.vegetation ? model_lod_count : std::max(supplied_count, std::size_t{4});
    if (supplied_count < wanted_levels) {
        // Keep artist-authored levels intact. Derive only the missing distant
        // levels and upload only vertices actually used by these ranges.
        auto last = levels.back();
        last.vegetation = model.vegetation;
        last.generate_lods = true;
        prepare_model_lods(last, asset_root);
        const auto source_vertices = levels.back().vertices.size();
        const auto first_vertex = vertex_offsets[supplied_count - 1U];
        std::vector<std::uint32_t> extra_remap(last.vertices.size() - source_vertices, UINT32_MAX);
        for (std::size_t level = supplied_count; level < wanted_levels; ++level) {
            const auto step = level - supplied_count + 1U;
            // Additional levels are optional for a vegetation package that already
            // fills the upload budget. Keep every previously accepted range.
            if (model.vegetation) {
                std::uint64_t indices_needed = 0;
                std::uint64_t vertices_needed = 0;
                for (const auto& part : last.submeshes) {
                    indices_needed += part.lod_count[step];
                    for (const auto id : std::span{last.indices}.subspan(part.lod_first[step], part.lod_count[step])) {
                        if (id >= source_vertices && extra_remap[id - source_vertices] == UINT32_MAX)
                            ++vertices_needed;
                    }
                }
                if (indices_needed * sizeof(std::uint32_t) + vertices_needed * sizeof(CookedModelVertex) >
                        maximum_geometry_bytes - bytes || vertices_needed > UINT32_MAX - vertices.size() ||
                    indices_needed > UINT32_MAX - indices.size()) break;
            }
            for (auto& mesh : submeshes) {
                mesh.lod_first[level] = static_cast<std::uint32_t>(indices.size());
                float extra_error = 0;
                for (const auto& part : last.submeshes) {
                    if (last.materials[part.material_index].name != model.materials[mesh.material_index].name)
                        continue;
                    const auto count = part.lod_count[step];
                    if (count > (maximum_geometry_bytes - bytes) / sizeof(std::uint32_t) ||
                        count > UINT32_MAX - indices.size())
                        throw std::length_error("Generated authored LOD exceeds index capacity");
                    bytes += static_cast<std::size_t>(count) * sizeof(std::uint32_t);
                    for (auto id : std::span{last.indices}.subspan(part.lod_first[step], count)) {
                        if (id < source_vertices) {
                            indices.push_back(first_vertex + id);
                        } else {
                            auto& output = extra_remap[id - source_vertices];
                            if (output == UINT32_MAX) {
                                if (maximum_geometry_bytes - bytes < sizeof(CookedModelVertex) || vertices.size() >= UINT32_MAX)
                                    throw std::length_error("Generated authored LOD exceeds vertex capacity");
                                bytes += sizeof(CookedModelVertex);
                                output = static_cast<std::uint32_t>(vertices.size());
                                vertices.push_back(last.vertices[id]);
                            }
                            indices.push_back(output);
                        }
                    }
                    extra_error = std::max(extra_error, part.lod_error[step]);
                }
                mesh.lod_count[level] = static_cast<std::uint32_t>(indices.size()) - mesh.lod_first[level];
                mesh.lod_error[level] = std::max(mesh.lod_error[level - 1U] + 1.0e-5F,
                                                 mesh.lod_error[supplied_count - 1U] + extra_error);
            }
        }
    }
    // Authored derivatives commonly reuse exact LOD0 vertices. Share identical
    // position/normal/UV/tangent tuples across the chain. This is lossless and keeps attribute seams intact.
    std::vector<unsigned> remap(vertices.size());
    const auto shared_count = meshopt_generateVertexRemap(remap.data(), indices.data(), indices.size(),
        vertices.data(), vertices.size(), sizeof(CookedModelVertex));
    std::vector<CookedModelVertex> shared_vertices(shared_count);
    meshopt_remapVertexBuffer(shared_vertices.data(), vertices.data(), vertices.size(),
        sizeof(CookedModelVertex), remap.data());
    meshopt_remapIndexBuffer(indices.data(), indices.data(), indices.size(), remap.data());
    model.vertices = std::move(shared_vertices);
    model.indices = std::move(indices);
    model.submeshes = std::move(submeshes);
    model.skin_vertices.clear();
    model.skeleton.bones.clear();
    model.skeleton_relative_path.clear();
}

void prepare_model_lods(CookedModelAsset &model, const std::filesystem::path& asset_root,
                        const ModelLodUvPolicy uv_policy) {
    if (model.vertices.empty() || model.indices.empty()) {
        return;
    }
    constexpr std::size_t max_indices = 64'000'000;
    if (model.indices.size() > max_indices / 2) {
        throw std::length_error("LOD index capacity exceeded");
    }
    const auto original_count = model.indices.size();
    for (auto &mesh : model.submeshes) {
        if (mesh.first_index > original_count ||
            mesh.index_count > original_count - mesh.first_index) {
            throw std::invalid_argument("Invalid LOD source submesh");
        }
        const auto first = static_cast<std::uint32_t>(mesh.first_index);
        const auto count = static_cast<std::uint32_t>(mesh.index_count);
        constexpr auto infinity = std::numeric_limits<float>::infinity();
        mesh.lod_first.fill(first);
        mesh.lod_count = {count};
        mesh.lod_error.fill(infinity);
        mesh.lod_error[0] = 0.0F;
    }
    if (!model.generate_lods) {
        return;
    }
    const float scale = meshopt_simplifyScale(model.vertices.front().position.data(),
                                              model.vertices.size(), sizeof(CookedModelVertex));
    constexpr std::array opaque_weights{0.08F, 0.08F, 0.08F, 0.1F, 0.1F};
    constexpr std::array opaque_seam_weights{0.08F, 0.08F, 0.08F, 0.0F, 0.0F};
    constexpr std::array uv_preserving_weights{0.08F, 0.08F, 0.08F, 2.0F, 2.0F};
    constexpr std::array foliage_weights{0.03F, 0.03F, 0.03F, 0.5F, 0.5F};
    constexpr std::array opaque_ratios{1.0F, 0.45F, 0.19F, 0.075F, 0.027F, 0.009F};
    constexpr std::array opaque_error_limits{0.0F, 0.002F, 0.005F, 0.012F, 0.023F, 0.045F};
    constexpr std::array foliage_error_limits{0.0F, 0.01F, 0.025F, 0.05F, 0.075F, 0.10F};
    // High UV weights keep alpha-card interiors aligned during simplification,
    // while silhouette error is decoupled from UV-weighted attribute metric spikes.
    constexpr std::array foliage_visual_error_caps{0.0F, 0.00085F, 0.00190F, 0.00400F, 0.008F, 0.016F};
    constexpr std::array foliage_ratios{1.0F, 0.60F, 0.32F, 0.15F, 0.07F, 0.035F};
    const std::size_t original_vertex_count = model.vertices.size();
    std::vector<std::uint32_t> position_ids;
    model.indices.reserve(std::min(max_indices, original_count * 3));
    std::vector<unsigned> scratch;
    const bool has_foliage = model.vegetation || (model.metadata_relative_path.empty() &&
        std::ranges::any_of(model.materials, [](const auto& mat) { return is_vegetation_material(mat.factors); }));
    const bool preserve_mapping = uv_policy == ModelLodUvPolicy::preserve_mapping;
    for (auto &mesh : model.submeshes) {
        const auto first = static_cast<std::uint32_t>(mesh.first_index);
        const auto count = static_cast<std::uint32_t>(mesh.index_count);
        const float epsilon = 1.0e-6F * std::max(scale, 1.0F);
        if (mesh.lod_cull_error) {
            for (std::size_t level = 1; level < model_lod_count; ++level)
                mesh.lod_error[level] = *mesh.lod_cull_error;
            continue;
        }
        if (model.skinned_lods && mesh.material_index < model.materials.size() &&
            model.materials[mesh.material_index].factors.model == MaterialModel::strand_hair &&
            prepare_strand_lods(model, mesh, scale, max_indices)) continue;
        const bool textured_hair = mesh.material_index < model.materials.size() &&
            model.materials[mesh.material_index].factors.model == MaterialModel::strand_hair &&
            (model.materials[mesh.material_index].coverage & material_coverage_alpha_mask_bit) != 0U;
        // Procedural blades and strands encode geometry in UVs. Authored locks have conventional UVs.
        if (count < 96 || (mesh.material_index < model.materials.size() &&
            (model.materials[mesh.material_index].factors.model == MaterialModel::gpu_grass ||
             (model.materials[mesh.material_index].factors.model == MaterialModel::strand_hair && !textured_hair)))) {
            mesh.lod_count.fill(count);
            for (unsigned level = 1; level < model_lod_count; ++level)
                mesh.lod_error[level] = static_cast<float>(level) * epsilon;
            continue;
        }
        const bool alpha_masked =
            mesh.material_index < model.materials.size() &&
            (model.materials[mesh.material_index].coverage & 1U) != 0U;
        const bool blade_strips = mesh.material_index < model.materials.size() &&
            has_foliage &&
            (model.materials[mesh.material_index].coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask)) == 0U &&
            count >= 16U * 9U && count <= 512U * 3U && count % 9U == 0U;
        const bool crown = has_foliage && alpha_masked && !preserve_mapping &&
            model.skin_vertices.empty() && !model.skinned_lods;
        const auto opacity = !textured_hair && alpha_masked && !preserve_mapping && (crown || count >= 512U * 3U)
            ? load_foliage_opacity(model.materials[mesh.material_index], asset_root) : std::nullopt;
        if (!textured_hair && !preserve_mapping && ((alpha_masked && count >= 512U * 3U) || blade_strips)) {
            if (position_ids.empty()) {
                position_ids = build_position_ids(
                    std::span{model.vertices}.first(original_vertex_count));
            }
            if (try_prepare_microcard_foliage_lods(
                    model, mesh, original_vertex_count, position_ids,
                    scale, epsilon, max_indices, scratch, opacity, blade_strips)) {
                if (crown) add_crown_interiors(model, mesh, opacity, max_indices);
                continue;
            }
        }
        std::vector<unsigned char> joint_boundary;
        if (model.skinned_lods && model.skin_vertices.size() == model.vertices.size()) {
            // Protect boundaries that articulate under different dominant joints.
            // Every surviving index still addresses the original skinned vertex.
            joint_boundary.resize(model.vertices.size());
            const auto dominant_joint = [&](unsigned index) {
                const auto& skin = model.skin_vertices[index];
                const auto slot = std::max_element(skin.weights.begin(), skin.weights.end()) - skin.weights.begin();
                return skin.joints[slot];
            };
            for (std::size_t i = first; i < first + count; i += 3U) {
                for (std::size_t edge = 0; edge < 3; ++edge) {
                    const auto a = model.indices[i + edge];
                    const auto b = model.indices[i + (edge + 1U) % 3U];
                    if (dominant_joint(a) != dominant_joint(b)) {
                        joint_boundary[a] = joint_boundary[b] = meshopt_SimplifyVertex_Lock;
                    }
                }
            }
        }
        const auto* locks = joint_boundary.empty() ? nullptr : joint_boundary.data();
        scratch.resize(count);
        std::uint32_t previous_count = count;
        float previous_error = 0.0F;
        for (unsigned level = 1; level < model_lod_count; ++level) {
            float error = 0.0F;
            const std::size_t raw_target = alpha_masked
                ? static_cast<std::size_t>(static_cast<double>(count) * foliage_ratios[level])
                : static_cast<std::size_t>(static_cast<double>(count) * opaque_ratios[level]);
            const auto target = std::max<std::size_t>(12, (raw_target / 3) * 3);
            const auto &weights = preserve_mapping ? uv_preserving_weights
                : alpha_masked ? foliage_weights : opaque_weights;
            // Bark is often split into disconnected UV islands. Removing an
            // island can erase a full section of trunk beneath a surviving crown.
            const bool keep_wood = has_foliage && model.skin_vertices.empty() && !alpha_masked &&
                mesh.material_index < model.materials.size() &&
                (model.materials[mesh.material_index].coverage & material_coverage_transparent_mask) == 0U;
            const float error_limit = preserve_mapping ? 0.001F : alpha_masked ? foliage_error_limits[level]
                : opaque_error_limits[level];
            const unsigned options = alpha_masked && !preserve_mapping
                ? static_cast<unsigned>((opacity && !textured_hair ? 0 : meshopt_SimplifyPermissive) |
                    (level >= 4U ? (textured_hair ? meshopt_SimplifyPrune : meshopt_SimplifyLockBorder) : 0))
                : static_cast<unsigned>(meshopt_SimplifyLockBorder);
            auto reduced = meshopt_simplifyWithAttributes(
                scratch.data(), model.indices.data() + first, count,
                model.vertices.front().position.data(), model.vertices.size(),
                sizeof(CookedModelVertex), model.vertices.front().normal.data(),
                sizeof(CookedModelVertex), weights.data(), weights.size(), locks, target,
                error_limit, options, &error);
            // Repeating pavement and atlas surfaces show visible phase shifts if
            // collapses cross UV seams or UV error is ignored to reach the target.
            if (!preserve_mapping && !alpha_masked && (reduced == 0 || reduced > target + 3U)) {
                if (keep_wood && level >= 4U) {
                    // Position clustering joins disconnected bark seams, allowing a
                    // continuous trunk to fit the far LOD budget.
                    reduced = meshopt_simplifySloppy(scratch.data(), model.indices.data() + first, count,
                        model.vertices.front().position.data(), model.vertices.size(), sizeof(CookedModelVertex),
                        nullptr, target, std::min(error_limit, 0.012F), &error);
                } else {
                    reduced = meshopt_simplifyWithAttributes(
                        scratch.data(), model.indices.data() + first, count,
                        model.vertices.front().position.data(), model.vertices.size(),
                        sizeof(CookedModelVertex), model.vertices.front().normal.data(),
                        sizeof(CookedModelVertex), opaque_seam_weights.data(),
                        opaque_seam_weights.size(), locks, target, error_limit,
                        meshopt_SimplifyPermissive | (has_foliage
                            ? (level >= 4U ? meshopt_SimplifyPrune : 0) : meshopt_SimplifyLockBorder), &error);
                }
            }
            if (reduced >= previous_count || reduced == 0 ||
                model.indices.size() > max_indices - reduced) {
                mesh.lod_first[level] = mesh.lod_first[level - 1];
                mesh.lod_count[level] = previous_count;
                mesh.lod_error[level] = previous_error + epsilon;
                previous_error = mesh.lod_error[level];
                continue;
            }
            const float relative_error = alpha_masked
                ? std::min(error, foliage_visual_error_caps[level])
                : std::min(error, opaque_error_limits[level]);
            const float level_error = std::max(previous_error + epsilon, relative_error * scale);
            mesh.lod_first[level] = static_cast<std::uint32_t>(model.indices.size());
            mesh.lod_count[level] = static_cast<std::uint32_t>(reduced);
            mesh.lod_error[level] = level_error;
            const auto old = model.indices.size();
            model.indices.resize(old + reduced);
            meshopt_optimizeVertexCache(model.indices.data() + old, scratch.data(), reduced,
                                        model.vertices.size());
            previous_count = static_cast<std::uint32_t>(reduced);
            previous_error = level_error;
        }
        if (crown) add_crown_interiors(model, mesh, opacity, max_indices);
    }
}
} // namespace nane
