#include "render_gui.hpp"
#include "render_state.hpp"
#include "gui_resources.hpp"
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

namespace nane {
RenderPreview::RenderPreview(RenderPreview&&) noexcept = default;
RenderPreview& RenderPreview::operator=(RenderPreview&&) noexcept = default;
RenderPreview::RenderPreview() = default;
RenderPreview::~RenderPreview() = default;
void RenderPreview::destroy(bool alive) noexcept { if (state_) state_->texture.destroy(alive); }
bool RenderPreview::valid() const noexcept { return state_ && state_->texture.valid(); }
ImTextureID RenderPreview::imgui_id() const noexcept { return state_ ? state_->texture.imgui_id() : 0; }

void initialize_gui_pipeline(VulkanContext& device, const VkFormat& format, std::uint32_t count,
                             std::uint32_t pool_size, bool platform_viewports) {
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = device.instance();
    info.PhysicalDevice = device.physical_device();
    info.Device = device.device();
    info.QueueFamily = device.queue_families().graphics;
    info.Queue = device.graphics_queue();
    info.DescriptorPoolSize = pool_size;
    info.MinImageCount = 2U;
    info.ImageCount = count;
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &format,
    };
    if (platform_viewports) info.PipelineInfoForViewports = info.PipelineInfoMain;
    info.CheckVkResultFn = [](VkResult result) { VK_CHECK(result); };
    info.MinAllocationSize = 1024U * 1024U;
    if (!ImGui_ImplVulkan_Init(&info)) fatal("Unable to initialize the Vulkan UI renderer");
}

struct RenderGui::State {
    Renderer::State* renderer = nullptr; // observer until shutdown
    DeviceObject<VkCommandPool> uploads;
    VkFormat format{};
    std::uint32_t images{};
};

RenderGui::RenderGui() : state_(std::make_unique<State>()) {}
RenderGui::~RenderGui() { shutdown(); }

bool RenderGui::initialize_platform(SDL_Window* window) { return ImGui_ImplSDL3_InitForVulkan(window); }

bool RenderGui::supports_platform_viewports(const Renderer& renderer) noexcept {
    const auto& queues = renderer.state_->device.queue_families();
    return queues.graphics == queues.present;
}

void RenderGui::initialize(Renderer& renderer, bool platform_viewports) {
    auto& device = renderer.state_->device;
    state_->renderer = renderer.state_.get();
    state_->format = state_->renderer->renderer.swapchain().color_format();
    state_->images = renderer.surface_image_count();
    initialize_gui_pipeline(device, state_->format, state_->images, platform_viewports ? 512U : 256U, platform_viewports);
    state_->renderer->renderer.draw_ui = [](ImDrawData* data, VkCommandBuffer buffer) {
        ImGui_ImplVulkan_RenderDrawData(data, buffer);
    };
}

bool RenderGui::requires_restart(const Renderer& renderer) const noexcept {
    return renderer.surface_image_count() != state_->images ||
           renderer.state_->renderer.swapchain().color_format() != state_->format;
}

void RenderGui::shutdown() noexcept {
    if (!state_->renderer) return;
    state_->renderer->renderer.draw_ui = nullptr;
    if (ImGui::GetCurrentContext() && ImGui::GetIO().BackendRendererUserData) ImGui_ImplVulkan_Shutdown();
    state_->uploads.reset();
    state_->renderer = nullptr;
}

void RenderGui::new_frame() { ImGui_ImplVulkan_NewFrame(); }

ImTextureID RenderGui::register_viewport(const Renderer& renderer) {
    const auto view = renderer.state_->renderer.editor_viewport_image_view();
    if (!view) return 0;
    const auto texture = ImGui_ImplVulkan_AddTexture(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!texture) fatal("Unable to register the viewport texture");
    return reinterpret_cast<std::uintptr_t>(texture);
}

void RenderGui::unregister_texture(ImTextureID& texture) noexcept {
    if (texture && state_->renderer) ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(texture));
    texture = 0;
}

bool RenderGui::upload(RenderPreview& preview, const IconRgbaImage& image, std::string_view label, std::string& error) {
    auto& device = state_->renderer->device;
    if (!state_->uploads.get()) {
        const VkCommandPoolCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = device.queue_families().graphics,
        };
        VK_CHECK(vkCreateCommandPool(device.device(), &info, nullptr, state_->uploads.put(device.device(), vkDestroyCommandPool)));
    }
    if (!preview.state_) preview.state_ = std::make_unique<RenderPreview::State>();
    return preview.state_->texture.upload(device, state_->uploads.get(), image, label, error);
}

} // namespace nane
