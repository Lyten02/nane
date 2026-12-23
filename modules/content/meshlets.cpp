#include "asset_preparation.hpp"

#include <meshoptimizer.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace nane {
PreparedMeshlets prepare_meshlets(const CookedModelAsset& model, MeshShaderMode mode, std::size_t byte_budget) {
    if (mode == MeshShaderMode::off || model.is_skinned()) return {};
    const bool terrain = std::ranges::any_of(model.materials, [](const auto& m) { return m.landscape_detail_texture.has_value(); });
    const bool vegetation = model.vegetation || model.spherical_impostor.has_value() || !model.impostors.empty() ||
        std::ranges::any_of(model.materials, [](const auto& m) { return is_vegetation_material(m.factors); });
    if (!terrain && !vegetation) return {};
    if (mode != MeshShaderMode::on && mode != (terrain ? MeshShaderMode::terrain : MeshShaderMode::vegetation)) return {};

    constexpr std::size_t max_vertices = 64, max_triangles = 96;
    const auto max_words = std::min<std::size_t>(byte_budget / sizeof(std::uint32_t), UINT32_MAX);
    PreparedMeshlets data;
    data.terrain = terrain;
    data.submeshes.resize(model.submeshes.size());
    std::vector<meshopt_Meshlet> meshlets;
    std::vector<unsigned> vertices;
    std::vector<unsigned char> triangles;
    for (std::size_t part = 0; part < model.submeshes.size(); ++part) {
        const auto& source = model.submeshes.at(part);
        auto& ranges = data.submeshes.at(part);
        for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
            const std::size_t first = source.lod_first.at(lod), count = source.lod_count.at(lod);
            if (!count) continue;
            std::size_t previous = 0;
            while (previous < lod && (source.lod_first.at(previous) != first || source.lod_count.at(previous) != count))
                ++previous;
            if (previous < lod) { ranges.at(lod) = ranges.at(previous); continue; }
            if (first > model.indices.size() || count > model.indices.size() - first || count % 3 != 0) return {};
            const auto indices = std::span(model.indices).subspan(first, count);
            if (std::ranges::any_of(indices, [&](auto index) { return index >= model.vertices.size(); })) return {};
            const auto bound = meshopt_buildMeshletsBound(count, max_vertices, max_triangles);
            // Bound temporary memory per worker, with indexed rendering for exceptionally large ranges.
            constexpr auto scratch_per_meshlet = sizeof(meshopt_Meshlet) + max_vertices * sizeof(unsigned) + max_triangles * 3;
            if (bound > (std::size_t{64} * 1024U * 1024U) / scratch_per_meshlet) return {};
            meshlets.resize(bound);
            vertices.resize(bound * max_vertices);
            triangles.resize(bound * max_triangles * 3);
            const auto total = meshopt_buildMeshletsScan(meshlets.data(), vertices.data(), triangles.data(),
                indices.data(), count, model.vertices.size(), max_vertices, max_triangles);
            const auto first_word = data.words.size();
            if (total > (max_words - first_word) / 8U) return {};
            ranges.at(lod) = {static_cast<unsigned>(first_word), static_cast<unsigned>(total)};
            data.words.resize(first_word + total * 8U);
            for (std::size_t i = 0; i < total; ++i) {
                const auto& m = meshlets.at(i);
                if (1U + std::size_t{m.vertex_count} + m.triangle_count > max_words - data.words.size()) return {};
                const auto header = first_word + i * 8U;
                // Keep the eight-word topology ABI. A signed conservative cone
                // precedes each vertex list, including for the indexed fallback.
                const auto cone = meshopt_computeMeshletBounds(vertices.data() + m.vertex_offset,
                    triangles.data() + m.triangle_offset, m.triangle_count, &model.vertices.front().position[0],
                    model.vertices.size(), sizeof(CookedModelVertex));
                const auto octet = [](signed char v) { return static_cast<unsigned>(v) & 255U; };
                data.words.push_back(octet(cone.cone_axis_s8[0]) | (octet(cone.cone_axis_s8[1]) << 8) |
                    (octet(cone.cone_axis_s8[2]) << 16) | (octet(cone.cone_cutoff_s8) << 24));
                data.words.at(header) = static_cast<unsigned>(data.words.size());
                data.words.at(header + 1) = static_cast<unsigned>(data.words.size() + m.vertex_count);
                data.words.at(header + 2) = m.vertex_count;
                data.words.at(header + 3) = m.triangle_count;
                const auto ids = std::span(vertices).subspan(m.vertex_offset, m.vertex_count);
                glm::vec3 low{std::numeric_limits<float>::max()}, high{std::numeric_limits<float>::lowest()};
                for (const auto id : ids) {
                    const auto& v = model.vertices.at(id).position;
                    const glm::vec3 p(v[0], v[1], v[2]);
                    low = glm::min(low, p);
                    high = glm::max(high, p);
                }
                const auto center = low * 0.5F + high * 0.5F;
                const float radius = glm::length(glm::max(high - center, center - low)) * 1.00001F + 0.001F;
                data.words.at(header + 4) = std::bit_cast<unsigned>(center.x);
                data.words.at(header + 5) = std::bit_cast<unsigned>(center.y);
                data.words.at(header + 6) = std::bit_cast<unsigned>(center.z);
                data.words.at(header + 7) = std::bit_cast<unsigned>(radius);
                data.words.insert(data.words.end(), ids.begin(), ids.end());
                for (unsigned t = 0; t < m.triangle_count; ++t) {
                    const auto j = std::size_t{m.triangle_offset} + std::size_t{t} * 3U;
                    data.words.push_back(unsigned(triangles.at(j)) | (unsigned(triangles.at(j + 1)) << 8U) |
                                         (unsigned(triangles.at(j + 2)) << 16U));
                }
            }
        }
    }
    return data;
}
} // namespace nane
