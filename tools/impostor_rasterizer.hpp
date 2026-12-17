#pragma once
#include "spherical_impostor_baker.hpp"
#include "octahedral_impostor_baker.hpp"
#include "model_lod.hpp"
#include <glm/glm.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>

namespace nane {
namespace {
constexpr int samples = 2;
constexpr int side = static_cast<int>(impostor_tile) * samples;
static_assert(BakedTreeViews::tile == impostor_tile);

glm::vec3 position(const CookedModelVertex& v) { return {v.position[0], v.position[1], v.position[2]}; }
float orient(glm::vec2 a, glm::vec2 b) { return a.x*b.y - a.y*b.x; }
std::uint8_t srgb(float linear) {
    const float c = std::clamp(linear, 0.F, 1.F);
    const float s = c <= .0031308F ? 12.92F*c : 1.055F*std::pow(c, 1.F/2.4F) - .055F;
    return static_cast<std::uint8_t>(std::lround(s * 255.F));
}
glm::vec4 sample_color(const CookedTextureAsset& img, glm::vec2 uv, const std::array<float,256>& linear) {
    uv = glm::fract(uv) * glm::vec2(img.width, img.height) - .5F;
    const glm::ivec2 ij(glm::floor(uv));
    const auto f = glm::fract(uv);
    const auto texel = [&](int x, int y) {
        x = (x + static_cast<int>(img.width)) % static_cast<int>(img.width);
        y = (y + static_cast<int>(img.height)) % static_cast<int>(img.height);
        const auto offset = static_cast<std::size_t>(y) * img.row_stride_bytes + static_cast<std::size_t>(x)*4;
        const auto* t = img.pixels.data()+offset;
        return glm::vec4(linear[t[0]], linear[t[1]], linear[t[2]], static_cast<float>(t[3])/255.F);
    };
    return glm::mix(glm::mix(texel(ij.x,ij.y), texel(ij.x+1,ij.y), f.x),
                    glm::mix(texel(ij.x,ij.y+1), texel(ij.x+1,ij.y+1), f.x), f.y);
}
struct Maps {
    std::optional<CookedTextureAsset> color, normal, orm;
};

struct Surface {
    std::span<const unsigned> indices;
    const CookedModelMaterial& material;
    const Maps& maps;
};

struct Hit {
    glm::vec3 color{}, normal{};
    glm::vec4 surface{};
};

glm::vec3 unit_vector(glm::vec3 value, glm::vec3 fallback) {
    const float length2 = glm::dot(value, value);
    return length2 > 1.e-12F ? value / std::sqrt(length2) : fallback;
}

glm::vec3 xyz(const auto& v) { return {v[0], v[1], v[2]}; }

glm::vec3 shading_normal(const CookedModelVertex& a, const CookedModelVertex& b,
                         const CookedModelVertex& c, glm::vec3 weights, glm::vec3 map, float face) {
    const auto interpolate = [&](const auto& x, const auto& y, const auto& z) {
        return xyz(x)*weights.x + xyz(y)*weights.y + xyz(z)*weights.z;
    };
    const auto n = unit_vector(interpolate(a.normal,b.normal,c.normal), glm::vec3(0,1,0));
    const auto tangent = interpolate(a.tangent,b.tangent,c.tangent);
    const auto fallback = std::abs(n.z) < .999F ? glm::vec3(0,0,1) : glm::vec3(0,1,0);
    const auto t = unit_vector(tangent - n*glm::dot(tangent,n), unit_vector(glm::cross(fallback,n), glm::vec3(1,0,0)));
    const float handedness = weights.x*a.tangent[3] + weights.y*b.tangent[3] + weights.z*c.tangent[3];
    const auto bitangent = glm::cross(n,t) * (handedness < 0.F ? -1.F : 1.F);
    return face * unit_vector(t*map.x + bitangent*map.y + n*map.z,n);
}

std::uint8_t unorm(float x) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(x,0.F,1.F)*255.F));
}

// Extend only within this view. Bilinear/mip samples near a cutout must see the
// neighbouring leaf's attributes, even when the neighbouring texel has zero coverage.
template<int Tile, class Copy>
void extend_edges(const std::array<bool, Tile*Tile>& covered, Copy copy) {
    std::array<int, Tile*Tile> queue{};
    auto filled = covered;
    int count = 0;
    for (int i=0; i<Tile*Tile; ++i) if (filled[i]) queue[count++] = i;
    for (int head=0; head<count; ++head) {
        const int i = queue[head], x = i%Tile, y = i/Tile;
        const auto visit = [&](int j) {
            if (!filled[j]) { copy(i,j); filled[j]=true; queue[count++]=j; }
        };
        if (x>0) visit(i-1);
        if (x+1<Tile) visit(i+1);
        if (y>0) visit(i-Tile);
        if (y+1<Tile) visit(i+Tile);
    }
}

void rasterize(const Surface& surface, const std::vector<CookedModelVertex>& vertices,
               const std::vector<glm::vec3>& projected, std::vector<float>& depth,
               std::vector<Hit>& hits, const std::array<float,256>& linear,
               const std::array<float,256>& unorm_lut) {
    const auto& mat = surface.material;
    const bool masked = (mat.coverage & material_coverage_alpha_mask_bit) != 0;
    const auto packed = mat.coverage >> 16U;
    const float cutoff = packed ? static_cast<float>(packed) / 65535.F : .5F;
    for (std::size_t i = 0; i < surface.indices.size(); i += 3) {
        const auto ix = surface.indices.subspan(i,3);
        const auto a = projected[ix[0]], b = projected[ix[1]], c = projected[ix[2]];
        const glm::vec2 ab(b-a), ac(c-a);
        const float det = orient(ab,ac);
        if (std::abs(det) <= .000001F) continue;
        if (!(mat.coverage & material_coverage_two_sided_bit) && det > 0.F) continue;
        const glm::vec2 lo(glm::min(a, glm::min(b,c))), hi(glm::max(a, glm::max(b,c)));
        const glm::ivec2 first = glm::max(glm::ivec2(glm::ceil(lo - .5F)), glm::ivec2(0));
        const glm::ivec2 last = glm::min(glm::ivec2(glm::floor(hi - .5F)), glm::ivec2(side-1));
        for (int y = first.y; y <= last.y; ++y) for (int x = first.x; x <= last.x; ++x) {
            const glm::vec2 ap = glm::vec2(x+.5F,y+.5F) - glm::vec2(a);
            const float u = orient(ap,ac)/det, v = orient(ab,ap)/det, w = 1.F-u-v;
            if (u < 0.F || v < 0.F || w < 0.F) continue;
            const float z = w*a.z + u*b.z + v*c.z;
            const auto dst = static_cast<std::size_t>(y*side+x);
            if (z <= depth[dst]) continue;
            glm::vec4 color = mat.factors.base_color;
            const auto uv_at = [&](unsigned j) { const auto& t = vertices[j].texcoord; return glm::vec2(t[0],1.F-t[1]); };
            const auto uv = w*uv_at(ix[0]) + u*uv_at(ix[1]) + v*uv_at(ix[2]);
            if (surface.maps.color) color *= sample_color(*surface.maps.color, uv, linear);
            if (masked && color.a < cutoff) continue;
            const auto map = surface.maps.normal
                ? glm::vec3(sample_color(*surface.maps.normal, uv, unorm_lut))*2.F-1.F : glm::vec3(0,0,1);
            const auto orm = surface.maps.orm ? sample_color(*surface.maps.orm, uv, unorm_lut) : glm::vec4(1);
            const auto& pbr = mat.factors;
            depth[dst] = z;
            hits[dst] = {glm::vec3(color),
                shading_normal(vertices[ix[0]],vertices[ix[1]],vertices[ix[2]], {w,u,v}, map, det>0.F ? -1.F : 1.F),
                {pbr.ambient_occlusion * ((mat.coverage & material_coverage_packed_ao_bit) ? orm.r : 1.F),
                 pbr.roughness * orm.g, pbr.metallic * orm.b,
                 pbr.subsurface_profile == SubsurfaceProfile::foliage ? pbr.subsurface_strength : 0.F}};
        }
    }
}
// Keep the 8x4 legacy directions and raster samples bit-for-bit independent of the new mapping.
template<class Views, class Direction>
void rasterize_views(const CookedModelAsset& model, const std::filesystem::path& root, Views& result,
                     float width, Direction direction) {
    if (model.is_skinned() || model.submeshes.empty())
        throw std::invalid_argument("Impostors require a static model.");
    std::vector<Maps> textures(model.materials.size());
    for (std::size_t i=0; i<textures.size(); ++i) {
        const auto& mat = model.materials[i];
        if (mat.coverage & material_coverage_transparent_mask || mat.tessellation.enabled() ||
            mat.factors.model == MaterialModel::gpu_grass)
            throw std::invalid_argument("Impostors require opaque or cutout static surfaces.");
        const auto load = [&](const std::optional<std::filesystem::path>& ref) {
            auto image = load_model_texture_rgba(ref,root);
            if (ref && !image) throw std::runtime_error("Could not bake texture " + ref->string());
            return image;
        };
        textures[i] = {load(mat.base_color_texture), load(mat.normal_texture), load(mat.metallic_roughness_texture)};
    }
    std::vector<Surface> surfaces;
    glm::vec3 lo(std::numeric_limits<float>::max()), hi(-lo);
    for (const auto& part : model.submeshes) {
        const auto ix = std::span(model.indices).subspan(part.first_index, part.index_count);
        surfaces.push_back({ix, model.materials[part.material_index], textures[part.material_index]});
        for (const auto j : ix) {
            const auto p = position(model.vertices[j]);
            lo = glm::min(lo,p);
            hi = glm::max(hi,p);
        }
    }
    result.center = (lo+hi)*.5F;
    result.radii = glm::max((hi-lo)*.5F,glm::vec3(.001F));
    float max_radius = 0.F;
    for (const auto& part : surfaces) for (auto j : part.indices) {
        const auto q = (position(model.vertices[j])-result.center)/result.radii;
        max_radius = std::max(max_radius,glm::dot(q,q));
    }
    if (!(max_radius > 0.F)) throw std::runtime_error("Empty impostor geometry.");
    result.radii *= std::sqrt(max_radius);
    std::vector<glm::vec3> normalized(model.vertices.size()), projected(model.vertices.size());
    for (const auto& part : surfaces) for (auto j : part.indices)
        normalized[j] = (position(model.vertices[j])-result.center)/result.radii;
    std::vector<float> depth(side*side);
    std::vector<Hit> hits(side*side);
    result.rgba.resize(result.width*result.height*4);
    result.normal_depth.resize(result.light_width*result.light_height*4);
    result.surface.resize(result.normal_depth.size());
    std::array<float,256> linear{}, unorm_lut{};
    for (std::size_t i=0; i<linear.size(); ++i) {
        const float s = static_cast<float>(i)/255.F;
        unorm_lut[i] = s;
        linear[i] = s <= .04045F ? s/12.92F : std::pow((s+.055F)/1.055F,2.4F);
    }
    for (int row=0; row<result.rows; ++row) for (int col=0; col<result.columns; ++col) {
        const auto [dir,right] = direction(col,row);
        const auto up = glm::cross(dir,right);
        for (std::size_t i=0; i<normalized.size(); ++i) {
            const auto q = normalized[i];
            projected[i] = {(glm::dot(q,right)/width+.5F)*side,
                            (.5F-glm::dot(q,up)/width)*side, glm::dot(q,dir)};
        }
        std::ranges::fill(depth, -std::numeric_limits<float>::infinity());
        for (const auto& surface : surfaces) rasterize(surface,model.vertices,projected,depth,hits,linear,unorm_lut);
        std::array<bool, Views::tile*Views::tile> covered_color{};
        std::array<bool, Views::light_tile*Views::light_tile> covered_light{};
        const auto offset = [&](int i, int tile) {
            return 4*((row*tile+i/tile)*(tile*result.columns)+col*tile+i%tile);
        };
        for (int y=0; y<Views::tile; ++y) for (int x=0; x<Views::tile; ++x) {
            glm::vec3 color(0);
            unsigned covered=0;
            for (int sy=0; sy<samples; ++sy) for (int sx=0; sx<samples; ++sx) {
                const int sample = (samples*y+sy)*side+samples*x+sx;
                if (std::isfinite(depth[sample])) { color += hits[sample].color; ++covered; }
            }
            if (!covered) continue;
            covered_color[y*Views::tile+x] = true;
            color /= static_cast<float>(covered);
            const int out = offset(y*Views::tile+x,Views::tile);
            result.rgba[out] = srgb(color.r);
            result.rgba[out+1] = srgb(color.g);
            result.rgba[out+2] = srgb(color.b);
            result.rgba[out+3] = static_cast<std::uint8_t>((255*covered + samples*samples/2)/(samples*samples));
        }
        extend_edges<Views::tile>(covered_color, [&](int from, int to) {
            std::copy_n(result.rgba.data()+offset(from,Views::tile),3,result.rgba.data()+offset(to,Views::tile));
        });
        // Average only visible samples, in linear space. A shortened mean normal
        // deliberately retains the angular spread of multiple unresolved leaves.
        constexpr int step = side / Views::light_tile;
        for (int y=0; y<Views::light_tile; ++y) for (int x=0; x<Views::light_tile; ++x) {
            glm::vec4 normal_depth(0), parameters(0);
            unsigned count = 0;
            for (int dy=0; dy<step; ++dy) for (int dx=0; dx<step; ++dx) {
                const int i = (step*y+dy)*side+step*x+dx;
                if (!std::isfinite(depth[i])) continue;
                normal_depth += glm::vec4(hits[i].normal,depth[i]);
                parameters += hits[i].surface;
                ++count;
            }
            if (!count) continue;
            const int i = y*Views::light_tile+x, out = offset(i,Views::light_tile);
            covered_light[i] = true;
            normal_depth = normal_depth*(.5F/static_cast<float>(count))+.5F;
            parameters /= static_cast<float>(count);
            for (int channel=0; channel<4; ++channel) {
                result.normal_depth[out+channel] = unorm(normal_depth[channel]);
                result.surface[out+channel] = unorm(parameters[channel]);
            }
        }
        extend_edges<Views::light_tile>(covered_light, [&](int from, int to) {
            const auto src = offset(from,Views::light_tile), dst = offset(to,Views::light_tile);
            std::copy_n(result.normal_depth.data()+src,4,result.normal_depth.data()+dst);
            std::copy_n(result.surface.data()+src,4,result.surface.data()+dst);
        });
    }
}

} // namespace

} // namespace nane
