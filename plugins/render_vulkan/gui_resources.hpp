#pragma once
#include "render_gui.hpp"
#include "ui_texture_preview.hpp"

namespace nane {
struct RenderPreview::State { UiTexturePreview texture; };
void initialize_gui_pipeline(VulkanContext& device, const VkFormat& format, std::uint32_t count,
                             std::uint32_t pool_size, bool platform_viewports);
} // namespace nane
