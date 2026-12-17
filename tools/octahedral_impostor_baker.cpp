#include "impostor_rasterizer.hpp"

namespace nane {
namespace {
// Y up. Match octFrame in octahedral_impostor.glsl including the lower fold and poles.
std::pair<glm::vec3,glm::vec3> frame_at(glm::vec2 p, bool hemi) {
    if (hemi) p = glm::vec2(p.x+p.y, p.y-p.x)*.5F;
    const float y = 1.F-std::abs(p.x)-std::abs(p.y);
    if (!hemi && y < 0.F)
        p = {std::copysign(1.F-std::abs(p.y),p.x),std::copysign(1.F-std::abs(p.x),p.y)};
    const auto dir = glm::normalize(glm::vec3(p.x, hemi ? std::max(0.F,y) : y, p.y));
    return {dir,unit_vector({dir.z,0,-dir.x}, {1,0,0})};
}

std::vector<glm::vec2> silhouette(const BakedCard& views, const ImpostorBakeOptions& options) {
    constexpr int tile = BakedCard::tile;
    constexpr int guard = 3; // Bilinear support and the bounded depth reprojection.
    std::array<int,tile> left{}, right{};
    left.fill(tile);
    for (int y=0; y<views.height; ++y) for (int x=0; x<views.width; ++x) {
        if (!views.rgba[4*(y*views.width+x)+3]) continue;
        for (int j=std::max(0,y%tile-guard); j<=std::min(tile-1,y%tile+guard); ++j) {
            left[j] = std::min(left[j],std::max(0,x%tile-guard));
            right[j] = std::max(right[j],std::min(tile,x%tile+1+guard));
        }
    }
    if (std::ranges::max(right) == 0) throw std::runtime_error("No covered impostor texels.");
    if (options.geometry == ImpostorGeometry::quad) return {{0,0},{1,0},{1,1},{0,1}};
    std::vector<glm::vec2> points;
    const bool hull = options.geometry == ImpostorGeometry::convex_hull;
    const int count = hull ? tile : static_cast<int>(options.strips);
    for (int i=0; i<count; ++i) {
        const int first = i*tile/count, end = (i+1)*tile/count;
        const int lo = *std::min_element(left.begin()+first,left.begin()+end);
        const int hi = *std::max_element(right.begin()+first,right.begin()+end);
        if (lo>=hi) continue;
        for (const auto v : {glm::vec2(lo,first),glm::vec2(hi,first),glm::vec2(hi,end),glm::vec2(lo,end)})
            points.push_back(v/float(tile));
    }
    if (!hull) return points;
    std::ranges::sort(points, [](auto a,auto b){ return a.x==b.x ? a.y<b.y : a.x<b.x; });
    points.erase(std::unique(points.begin(),points.end()),points.end());
    std::vector<glm::vec2> polygon;
    for (int pass=0; pass<2; ++pass) {
        const auto start = polygon.size();
        for (const auto p : points) {
            while (polygon.size() >= start+2) {
                const auto a = polygon[polygon.size()-2], b = polygon.back();
                if (orient(b-a,p-a)>0.F) break;
                polygon.pop_back();
            }
            polygon.push_back(p);
        }
        polygon.pop_back();
        std::ranges::reverse(points);
    }
    return polygon;
}
} // namespace

BakedCard bake_impostor_card(const CookedModelAsset& model, const std::filesystem::path& root,
                              const ImpostorBakeOptions& options) {
    if (!is_card(options.type) || options.grid<4 || options.grid>16 ||
        !options.strips || options.strips>max_impostor_strips)
        throw std::invalid_argument("Expected a 4..16 octahedral grid and 1..16 strips.");
    BakedCard result;
    result.rows = result.columns = static_cast<int>(options.grid);
    result.width = result.height = result.light_width = result.light_height = result.rows*result.tile;
    rasterize_views(model, root, result, 2.25F, [&](int col, int row) {
        const auto p = glm::vec2(col,row)*(2.F/float(options.grid-1))-1.F;
        return frame_at(p,options.type == ImpostorType::hemi_octahedral);
    });
    result.points = silhouette(result,options);
    return result;
}
} // namespace nane
