#include "gpu_buffer.hpp"

#include "vulkan_common.hpp"

#include <cstring>
#include <iostream>
#include <string>
#include <utility>

namespace nane {

GpuBuffer::~GpuBuffer() {
    destroy();
}

GpuBuffer::GpuBuffer(GpuBuffer&& other) noexcept {
    *this = std::move(other);
}

GpuBuffer& GpuBuffer::operator=(GpuBuffer&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    destroy();
    context_ = std::exchange(other.context_, nullptr);
    buffer_ = std::exchange(other.buffer_, VK_NULL_HANDLE);
    allocation_ = std::exchange(other.allocation_, VK_NULL_HANDLE);
    size_ = std::exchange(other.size_, 0);
    mapped_data_ = std::exchange(other.mapped_data_, nullptr);
    return *this;
}

void GpuBuffer::create(
    VulkanContext& context,
    const VkDeviceSize size,
    const VkBufferUsageFlags usage,
    const VmaMemoryUsage memory_usage,
    const VmaAllocationCreateFlags allocation_flags,
    const std::string_view debug_name,
    const VkDeviceSize min_alignment,
    const bool share_compute) {
    destroy();
    context_ = &context;
    size_ = size;

    const std::uint32_t families[]{context.queue_families().graphics, context.compute_family()};
    const bool concurrent = share_compute && context.compute_queue() != VK_NULL_HANDLE &&
                            context.compute_family() != context.queue_families().graphics;
    const VkBufferCreateInfo buffer_info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent ? 2U : 0U,
        .pQueueFamilyIndices = concurrent ? families : nullptr,
    };
    const VmaAllocationCreateInfo allocation_info{
        .flags = allocation_flags,
        .usage = memory_usage,
    };
    VmaAllocationInfo result_info{};
    if (min_alignment > 0) {
        VK_CHECK(vmaCreateBufferWithAlignment(
            context.allocator(),
            &buffer_info,
            &allocation_info,
            min_alignment,
            &buffer_,
            &allocation_,
            &result_info));
    } else {
        VK_CHECK(vmaCreateBuffer(
            context.allocator(),
            &buffer_info,
            &allocation_info,
            &buffer_,
            &allocation_,
            &result_info));
    }
    mapped_data_ = result_info.pMappedData;

    if (!debug_name.empty()) {
        const std::string name(debug_name);
        context.set_debug_name(
            VK_OBJECT_TYPE_BUFFER,
            handle_value(buffer_),
            name.c_str());
        vmaSetAllocationName(context.allocator(), allocation_, name.c_str());
    }
}

void GpuBuffer::destroy() noexcept {
    if (buffer_ != VK_NULL_HANDLE && context_ != nullptr) {
        vmaDestroyBuffer(context_->allocator(), buffer_, allocation_);
    }
    context_ = nullptr;
    buffer_ = VK_NULL_HANDLE;
    allocation_ = VK_NULL_HANDLE;
    size_ = 0;
    mapped_data_ = nullptr;
}

void GpuBuffer::write(
    const std::span<const std::byte> bytes,
    const VkDeviceSize offset) {
    if (mapped_data_ == nullptr || offset > size_ ||
        bytes.size_bytes() > size_ - offset) {
        fatal("Attempted invalid write to GPU buffer.");
    }
    std::memcpy(
        static_cast<std::byte*>(mapped_data_) + offset,
        bytes.data(),
        bytes.size_bytes());
    VK_CHECK(vmaFlushAllocation(
        context_->allocator(),
        allocation_,
        offset,
        static_cast<VkDeviceSize>(bytes.size_bytes())));
}

void GpuBuffer::write_ranges(const std::span<const std::byte> bytes,
                             const std::span<const VkBufferCopy> ranges) {
    if (ranges.empty()) return;
    VkDeviceSize low = size_, high = 0;
    for (const auto& range : ranges) {
        const auto offset = range.srcOffset;
        if (!mapped_data_ || !range.size || offset > size_ || range.size > size_ - offset ||
            offset > bytes.size() || range.size > bytes.size() - offset)
            fatal("Attempted invalid ranged write to GPU buffer.");
        std::memcpy(static_cast<std::byte*>(mapped_data_) + offset, bytes.data() + offset, range.size);
        if (offset < low) low = offset;
        if (offset + range.size > high) high = offset + range.size;
    }
    VK_CHECK(vmaFlushAllocation(context_->allocator(), allocation_, low, high - low));
}

void GpuBuffer::invalidate(
    const VkDeviceSize offset,
    const VkDeviceSize requested_size) {
    if (mapped_data_ == nullptr || offset > size_) {
        fatal("Attempted invalid invalidate of GPU buffer.");
    }
    const VkDeviceSize size = requested_size == VK_WHOLE_SIZE
        ? size_ - offset
        : requested_size;
    if (size > size_ - offset) {
        fatal("Attempted invalid invalidate of GPU buffer.");
    }
    VK_CHECK(vmaInvalidateAllocation(
        context_->allocator(), allocation_, offset, size));
}
std::span<const std::byte> GpuBuffer::read_completed_bytes(VkDeviceSize size) {
    size = size == VK_WHOLE_SIZE ? size_ : size;
    invalidate(0, size);
    return {static_cast<const std::byte *>(mapped_data_), static_cast<std::size_t>(size)};
}

} // namespace nane
