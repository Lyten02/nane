#include "gui_window.hpp"
#include "gui_resources.hpp"
#include "device_object.hpp"
#include "swapchain.hpp"
#include "image_barrier.hpp"
#include <imgui_impl_vulkan.h>

namespace nane {
struct GuiWindow::State {
    static constexpr std::size_t frames_in_flight = 2U;

    struct FrameSlot {
        DeviceObject<VkCommandPool> command_pool{};
        VkCommandBuffer command_buffer = VK_NULL_HANDLE;
        DeviceObject<VkSemaphore> image_available{};
        DeviceObject<VkFence> in_flight{};
    };
    VulkanContext context_{};
    Swapchain swapchain_{};
    std::array<FrameSlot, frames_in_flight> frames_{};
    DeviceObject<VkCommandPool> upload_command_pool_{};
    std::vector<DeviceObject<VkSemaphore>> present_semaphores_{};
    VkFormat format{};
    VkPresentModeKHR preference{};
    std::uint32_t image_index{};
    std::size_t frame_index_{};
    bool resize_requested_{};
    bool gui_started{};
    void initialize_frames();
    void rebuild_semaphores();
    bool acquire();
    bool present(ImDrawData* draw_data, std::array<float, 4> clear);
};

GuiWindow::GuiWindow() = default;
GuiWindow::~GuiWindow() { shutdown(); }
void GuiWindow::initialize(SDL_Window* window, bool validation, PresentPreference mode) {
    state_ = std::make_unique<State>();
    state_->context_.initialize(window, validation);
    state_->preference = mode == PresentPreference::mailbox ? VK_PRESENT_MODE_MAILBOX_KHR :
        mode == PresentPreference::fifo ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    state_->swapchain_.initialize(state_->context_, window, state_->preference, false);
    state_->initialize_frames();
    state_->rebuild_semaphores();
}
bool GuiWindow::ready() const noexcept { return state_ && state_->upload_command_pool_.get(); }
void GuiWindow::initialize_gui() {
    state_->format = state_->swapchain_.color_format();
    state_->gui_started = true;
    initialize_gui_pipeline(state_->context_, state_->format, static_cast<std::uint32_t>(state_->swapchain_.images().size()), 512, false);
}
void GuiWindow::shutdown_gui() noexcept {
    if (state_ && state_->gui_started) {
        if (ImGui::GetCurrentContext() && ImGui::GetIO().BackendRendererUserData) ImGui_ImplVulkan_Shutdown();
        state_->gui_started = false;
    }
}
bool GuiWindow::wait_idle() const noexcept {
    if (!(state_ && state_->context_.device())) return true;
    const auto result = vkDeviceWaitIdle(state_->context_.device());
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "Device wait failed: %d\n", result);
        return false;
    }
    return true;
}
void GuiWindow::shutdown() noexcept {
    if (!state_) return;
    static_cast<void>(wait_idle());
    shutdown_gui();
    state_.reset();
}
GuiWindow::Resize GuiWindow::resize() {
    auto& state = *state_;
    VK_CHECK(vkDeviceWaitIdle(state.context_.device()));
    const auto count = state.swapchain_.images().size();
    if (!state.swapchain_.recreate(state.preference)) return Resize::deferred;
    const bool changed = state.swapchain_.images().size() != count || state.swapchain_.color_format() != state.format;
    state.rebuild_semaphores();
    state.resize_requested_ = false;
    return changed ? Resize::format_changed : Resize::ready;
}
bool GuiWindow::upload(RenderPreview& preview, const IconRgbaImage& image, std::string_view label, std::string& error) {
    if (!preview.state_) preview.state_ = std::make_unique<RenderPreview::State>();
    return preview.state_->texture.upload(state_->context_, state_->upload_command_pool_.get(), image, label, error);
}
bool GuiWindow::begin_frame() { return state_->acquire(); }
bool GuiWindow::end_frame(ImDrawData* data, std::array<float, 4> clear) { return state_->present(data, clear); }

void GuiWindow::State::initialize_frames() {
    const VkDevice device = context_.device();
    const VkCommandPoolCreateInfo upload_pool_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = context_.queue_families().graphics,
    };
    VK_CHECK(vkCreateCommandPool(
        device,
        &upload_pool_info,
        nullptr,
        upload_command_pool_.put(device, vkDestroyCommandPool)));

    for (std::size_t i = 0U; i < frames_in_flight; ++i) {
        FrameSlot& slot = frames_[i];
        const VkCommandPoolCreateInfo pool_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = context_.queue_families().graphics,
        };
        VK_CHECK(vkCreateCommandPool(
            device,
            &pool_info,
            nullptr,
            slot.command_pool.put(device, vkDestroyCommandPool)));

        const VkCommandBufferAllocateInfo alloc_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = slot.command_pool.get(),
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1U,
        };
        VK_CHECK(vkAllocateCommandBuffers(
            device, &alloc_info, &slot.command_buffer));

        const VkSemaphoreCreateInfo sem_info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        };
        VK_CHECK(vkCreateSemaphore(
            device,
            &sem_info,
            nullptr,
            slot.image_available.put(device, vkDestroySemaphore)));

        const VkFenceCreateInfo fence_info{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        };
        VK_CHECK(vkCreateFence(
            device,
            &fence_info,
            nullptr,
            slot.in_flight.put(device, vkDestroyFence)));
    }
}

void GuiWindow::State::rebuild_semaphores() {
    present_semaphores_.clear();
    const std::size_t image_count = swapchain_.images().size();
    present_semaphores_.resize(image_count);
    const VkDevice device = context_.device();
    const VkSemaphoreCreateInfo sem_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    for (std::size_t i = 0U; i < image_count; ++i) {
        VK_CHECK(vkCreateSemaphore(
            device,
            &sem_info,
            nullptr,
            present_semaphores_[i].put(device, vkDestroySemaphore)));
    }
}

bool GuiWindow::State::acquire() {
    FrameSlot& frame = frames_[frame_index_];
    const VkDevice device = context_.device();

    const VkFence fence = frame.in_flight.get();
    VK_CHECK(vkWaitForFences(device, 1U, &fence, VK_TRUE, UINT64_MAX));

    const VkResult acquire = vkAcquireNextImageKHR(
        device,
        swapchain_.handle(),
        UINT64_MAX,
        frame.image_available.get(),
        VK_NULL_HANDLE,
        &image_index);
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        return false;
    }
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
        VK_CHECK(acquire);
    }
    if (acquire == VK_SUBOPTIMAL_KHR) {
        resize_requested_ = true;
    }

    ImGui_ImplVulkan_NewFrame();
    return true;
}

bool GuiWindow::State::present(ImDrawData* draw_data, std::array<float, 4> clear) {
    if (image_index >= present_semaphores_.size()) {
        fatal("Swapchain image index exceeded present semaphore pool.");
    }
    const auto& frame = frames_[frame_index_];
    const auto device = context_.device();
    const auto fence = frame.in_flight.get();
    VK_CHECK(vkResetFences(device, 1U, &fence));
    VK_CHECK(vkResetCommandPool(device, frame.command_pool.get(), 0U));

    const VkCommandBuffer cmd = frame.command_buffer;
    const VkCommandBufferBeginInfo begin_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(vkBeginCommandBuffer(cmd, &begin_info));

    const VkImage color_image = swapchain_.images()[image_index];
    transition_image(
        cmd,
        color_image,
        VK_IMAGE_ASPECT_COLOR_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    const VkExtent2D extent = swapchain_.extent();
    const VkRenderingAttachmentInfo color_attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = swapchain_.image_view(image_index),
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue = VkClearValue{
            .color = VkClearColorValue{{clear[0], clear[1], clear[2], clear[3]}},
        },
    };
    const VkRenderingInfo rendering_info{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = VkRect2D{
            .offset = {0, 0},
            .extent = extent,
        },
        .layerCount = 1U,
        .colorAttachmentCount = 1U,
        .pColorAttachments = &color_attachment,
    };
    vkCmdBeginRendering(cmd, &rendering_info);
    if (draw_data != nullptr) {
        ImGui_ImplVulkan_RenderDrawData(draw_data, cmd);
    }
    vkCmdEndRendering(cmd);

    transition_image(
        cmd,
        color_image,
        VK_IMAGE_ASPECT_COLOR_BIT,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_NONE,
        VK_ACCESS_2_NONE);

    VK_CHECK(vkEndCommandBuffer(cmd));

    const VkSemaphore render_finished = present_semaphores_[image_index].get();
    const VkSemaphoreSubmitInfo wait_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = frame.image_available.get(),
        .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
    };
    const VkCommandBufferSubmitInfo cmd_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cmd,
    };
    const VkSemaphoreSubmitInfo signal_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = render_finished,
        .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
    };
    const VkSubmitInfo2 submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = 1U,
        .pWaitSemaphoreInfos = &wait_info,
        .commandBufferInfoCount = 1U,
        .pCommandBufferInfos = &cmd_info,
        .signalSemaphoreInfoCount = 1U,
        .pSignalSemaphoreInfos = &signal_info,
    };
    VK_CHECK(vkQueueSubmit2(
        context_.graphics_queue(), 1U, &submit_info, fence));

    const VkSwapchainKHR sc_handle = swapchain_.handle();
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1U,
        .pWaitSemaphores = &render_finished,
        .swapchainCount = 1U,
        .pSwapchains = &sc_handle,
        .pImageIndices = &image_index,
    };
    const VkResult present =
        vkQueuePresentKHR(context_.present_queue(), &present_info);
    if (present != VK_ERROR_OUT_OF_DATE_KHR && present != VK_SUBOPTIMAL_KHR) VK_CHECK(present);
    frame_index_ = (frame_index_ + 1U) % frames_in_flight;
    return resize_requested_ || present == VK_ERROR_OUT_OF_DATE_KHR || present == VK_SUBOPTIMAL_KHR;
}
} // namespace nane
