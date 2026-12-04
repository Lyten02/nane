#pragma once
#include "cooked_texture_asset.hpp"
// KTX2 stores these numeric VkFormat values in the file header.

namespace nane {
struct BcFormatEntry {
    CookedTexturePixelFormat format;
    std::uint32_t linear, srgb;
};
using BcPixel = CookedTexturePixelFormat;
inline constexpr BcFormatEntry bc_formats[]{
    {BcPixel::bc1_rgb, 131U, 132U},
    {BcPixel::bc1_rgba, 133U, 134U},
    {BcPixel::bc2, 135U, 136U},
    {BcPixel::bc3, 137U, 138U},
    {BcPixel::bc4_unorm, 139U, 0U},
    {BcPixel::bc4_snorm, 140U, 0U},
    {BcPixel::bc5, 141U, 0U},
    {BcPixel::bc5_snorm, 142U, 0U},
    {BcPixel::bc6h_ufloat, 143U, 0U},
    {BcPixel::bc6h_sfloat, 144U, 0U},
    {BcPixel::bc7_unorm, 145U, 146U},
};
inline std::uint32_t ktx2_bc_format(BcPixel pixel, CookedTextureColorSpace space) noexcept {
    for (const auto& entry : bc_formats) {
        if (entry.format == pixel)
            return space == CookedTextureColorSpace::srgb ? entry.srgb : entry.linear;
    }
    return 0U;
}
} // namespace nane
