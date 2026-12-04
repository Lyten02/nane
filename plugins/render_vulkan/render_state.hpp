#pragma once
#include "vulkan_renderer.hpp"

namespace nane {
struct Renderer::State {
    explicit State(SkyPanorama panorama) : renderer(std::move(panorama)) {}
    VulkanContext device;
    VulkanRenderer renderer;
};
} // namespace nane
