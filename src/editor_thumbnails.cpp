#include "editor_thumbnails.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <glm/glm.hpp>

namespace nane::thumbnails {
namespace {

// Orthographic previews use the model's base factors. No texture streaming,
// runtime scene mutation or extra render targets are needed.
bool rasterize(IconRgbaImage& atlas, unsigned slot, const CookedModelAsset& mesh) {
    if (mesh.vertices.empty() || slot >= capacity) return false;
    const glm::vec3 eye = glm::normalize(glm::vec3(1.0F, 0.7F, 1.4F));
    const glm::vec3 right = glm::normalize(glm::cross(glm::vec3(0, 1, 0), eye));
    const glm::vec3 up = glm::cross(eye, right);
    std::vector<glm::vec3> points;
    points.reserve(mesh.vertices.size());
    glm::vec3 lo(std::numeric_limits<float>::max()), hi(-lo);
    for (const auto& vertex : mesh.vertices) {
        const auto& p = vertex.position;
        const glm::vec3 v(p[0], p[1], p[2]);
        if (!(glm::all(glm::lessThan(glm::abs(v), glm::vec3(1.e12F))))) return false;
        const glm::vec3 projected(glm::dot(v, right), -glm::dot(v, up), glm::dot(v, eye));
        lo = glm::min(lo, projected);
        hi = glm::max(hi, projected);
        points.push_back(projected);
    }
    const float extent = std::max(hi.x - lo.x, hi.y - lo.y);
    if (extent < 1.e-7F) return false;
    for (auto& point : points)
        point = (point - (lo + hi) * 0.5F) * ((side - 6.0F) / extent) + glm::vec3(side * 0.5F);
    std::array<float, side * side> depth;
    depth.fill(-std::numeric_limits<float>::infinity());
    bool filled = false;
    const auto edge = [](glm::vec2 a, glm::vec2 b, glm::vec2 p) {
        return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
    };
    // Reject pathological overlap instead of blocking the import queue.
    unsigned budget = 3000000;
    for (const auto& part : mesh.submeshes) {
        if (part.first_index > mesh.indices.size() || part.index_count > mesh.indices.size() - part.first_index ||
            part.material_index >= mesh.materials.size()) return false;
        const glm::vec3 base(mesh.materials[part.material_index].factors.base_color);
        if (!glm::all(glm::lessThan(glm::abs(base), glm::vec3(1.e6F)))) return false;
        const auto end = part.first_index + part.index_count;
        for (auto i = part.first_index; i + 2 < end; i += 3) {
            const auto ia = mesh.indices[i], ib = mesh.indices[i+1], ic = mesh.indices[i+2];
            if (std::max({ia, ib, ic}) >= points.size()) return false;
            const auto a = points[ia], b = points[ib], c = points[ic];
            const float area = edge(a, b, c);
            if (std::abs(area) < 1.e-5F) continue;
            const auto first = glm::clamp(glm::ivec2(glm::min(a, glm::min(b, c))), 0, int(side)-1);
            const auto last = glm::clamp(glm::ivec2(glm::max(a, glm::max(b, c))), 0, int(side)-1);
            const auto cost = static_cast<unsigned>((last.x-first.x+1) * (last.y-first.y+1));
            if (cost > budget) return false;
            budget -= cost;
            glm::vec3 normal = glm::normalize(glm::cross(b-a, c-a));
            if (normal.z < 0) normal = -normal;
            const float light = 0.22F + 0.78F * std::max(0.0F, glm::dot(normal, glm::vec3(-0.45F, -0.76F, 0.45F)));
            const auto color = glm::clamp(base * light, glm::vec3(0.012F), glm::vec3(1.0F)) * 255.0F;
            for (int y = first.y; y <= last.y; ++y) for (int x = first.x; x <= last.x; ++x) {
                const glm::vec2 p(static_cast<float>(x)+0.5F, static_cast<float>(y)+0.5F);
                const float u = edge(b, c, p) / area, v = edge(c, a, p) / area, w = 1.0F-u-v;
                if (std::min({u, v, w}) < -1.e-5F) continue;
                const float z = a.z*u + b.z*v + c.z*w;
                auto& old = depth[static_cast<unsigned>(y)*side + static_cast<unsigned>(x)];
                if (old >= z) continue;
                old = z;
                const unsigned row = (slot / columns) * side + static_cast<unsigned>(y);
                const unsigned column = (slot % columns) * side + static_cast<unsigned>(x);
                const unsigned offset = (row * atlas.width + column) * 4;
                for (int k = 0; k < 3; ++k) atlas.pixels[offset+static_cast<unsigned>(k)] = static_cast<std::uint8_t>(color[k]);
                atlas.pixels[offset+3] = 255;
                filled = true;
            }
        }
    }
    return filled;
}

} // namespace

Atlas prepare(const Request& request, std::stop_token stop) {
    Atlas result{};
    result.revision = request.revision;
    result.pixels.width = result.pixels.height = side * columns;
    result.pixels.pixels.resize(side * side * capacity * 4);
    CookedModelLoadOptions limits;
    limits.maximum_mesh_file_bytes = 12U * 1024U * 1024U;
    limits.maximum_vertices = 160000;
    limits.maximum_indices = 480000;
    limits.maximum_submeshes = 256;
    limits.maximum_materials = 128;
    limits.maximum_model_metadata_bytes = 512U * 1024U;
    limits.maximum_total_material_metadata_bytes = 2U * 1024U * 1024U;
    for (const auto& [index, path] : request.models) {
        if (stop.stop_requested()) break;
        if (index >= capacity) continue;
        const auto model = load_cooked_model_asset(request.root, path, limits);
        if (model && rasterize(result.pixels, index, *model))
            result.populated |= std::uint64_t{1} << index;
    }
    return result;
}
} // namespace nane::thumbnails
