#pragma once

#include "vulkan_context.hpp"

#include <cstddef>
#include <span>
#include <string_view>

namespace nane {

class GpuBuffer final {
public:
    GpuBuffer() = default;
    ~GpuBuffer();

    GpuBuffer(const GpuBuffer&) = delete;
    GpuBuffer& operator=(const GpuBuffer&) = delete;
    GpuBuffer(GpuBuffer&& other) noexcept;
    GpuBuffer& operator=(GpuBuffer&& other) noexcept;

    void create(
        VulkanContext& context,
        VkDeviceSize size,
        VkBufferUsageFlags usage,
        VmaMemoryUsage memory_usage,
        VmaAllocationCreateFlags allocation_flags = 0,
        std::string_view debug_name = {},
        VkDeviceSize min_alignment = 0,
        bool share_compute = false);
    void destroy() noexcept;

    void write(std::span<const std::byte> bytes, VkDeviceSize offset = 0);
    // Source and mapped destination have the same logical layout.
    void write_ranges(std::span<const std::byte> bytes, std::span<const VkBufferCopy> ranges);
    void invalidate(
        VkDeviceSize offset = 0,
        VkDeviceSize size = VK_WHOLE_SIZE);
    // Caller owns a completed GPU write (for example via the frame fence).
    [[nodiscard]] std::span<const std::byte> read_completed_bytes(VkDeviceSize size);

    [[nodiscard]] VkBuffer handle() const noexcept { return buffer_; }
    [[nodiscard]] VmaAllocation allocation() const noexcept { return allocation_; }
    [[nodiscard]] VkDeviceSize size() const noexcept { return size_; }
    [[nodiscard]] void* mapped_data() const noexcept { return mapped_data_; }
    [[nodiscard]] explicit operator bool() const noexcept {
        return buffer_ != VK_NULL_HANDLE;
    }

private:
    VulkanContext* context_ = nullptr;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VmaAllocation allocation_ = VK_NULL_HANDLE;
    VkDeviceSize size_ = 0;
    void* mapped_data_ = nullptr;
};

} // namespace nane
