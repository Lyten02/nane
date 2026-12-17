#include "impostor_rasterizer.hpp"

namespace nane {
BakedTreeViews bake_tree_views(const CookedModelAsset& model, const std::filesystem::path& root) {
    BakedTreeViews result;
    rasterize_views(model, root, result, 2.6F, [](int col, int row) {
        constexpr std::array angles{-60.F,0.F,45.F,90.F};
        const float azimuth = 2.F * std::numbers::pi_v<float> * col / BakedTreeViews::columns;
        const float elevation = glm::radians(angles[row]);
        const glm::vec3 dir(std::sin(azimuth)*std::cos(elevation),std::sin(elevation),std::cos(azimuth)*std::cos(elevation));
        return std::pair{dir, glm::vec3(std::cos(azimuth),0,-std::sin(azimuth))};
    });
    return result;
}
} // namespace nane
