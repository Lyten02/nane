#pragma once

#include "vulkan_common.hpp"

#include <SDL3/SDL.h>
#include <vk_mem_alloc.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace nane {

struct QueueFamilySelection {
    std::uint32_t graphics = VK_QUEUE_FAMILY_IGNORED;
    std::uint32_t present = VK_QUEUE_FAMILY_IGNORED;

    [[nodiscard]] bool complete() const noexcept {
        return graphics != VK_QUEUE_FAMILY_IGNORED &&
               present != VK_QUEUE_FAMILY_IGNORED;
    }
};

class VulkanContext final {
public:
    VulkanContext() = default;
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;
    VulkanContext(VulkanContext&&) = delete;
    VulkanContext& operator=(VulkanContext&&) = delete;

    void initialize(SDL_Window* window, bool validation_requested, bool request_mesh_shaders = false);
    void shutdown() noexcept;

    [[nodiscard]] VkInstance instance() const noexcept { return instance_; }
    [[nodiscard]] VkPhysicalDevice physical_device() const noexcept { return physical_device_; }
    [[nodiscard]] VkDevice device() const noexcept { return device_; }
    [[nodiscard]] VkSurfaceKHR surface() const noexcept { return surface_; }
    [[nodiscard]] VkQueue graphics_queue() const noexcept { return graphics_queue_; }
    [[nodiscard]] VkQueue present_queue() const noexcept { return present_queue_; }
    [[nodiscard]] std::uint32_t compute_family() const noexcept { return compute_family_; }
    [[nodiscard]] VkQueue compute_queue() const noexcept { return compute_queue_; }
    [[nodiscard]] bool compute_low_priority() const noexcept { return compute_low_priority_; }
    [[nodiscard]] VmaAllocator allocator() const noexcept { return allocator_; }
    [[nodiscard]] const QueueFamilySelection& queue_families() const noexcept {
        return queue_families_;
    }
    [[nodiscard]] const VkPhysicalDeviceProperties& properties() const noexcept {
        return properties_;
    }
    [[nodiscard]] bool validation_enabled() const noexcept { return validation_enabled_; }
    [[nodiscard]] std::uint32_t timestamp_valid_bits() const noexcept {
        return timestamp_valid_bits_;
    }
    [[nodiscard]] float timestamp_period() const noexcept {
        return properties_.limits.timestampPeriod;
    }
    [[nodiscard]] bool fsr3_device_compatible() const noexcept {
        return fsr3_device_compatible_;
    }
    [[nodiscard]] bool fsr3_fp16_enabled() const noexcept {
        return fsr3_fp16_enabled_;
    }

    void set_debug_name(
        VkObjectType type,
        std::uint64_t handle,
        const char* name) const noexcept;
    [[nodiscard]] bool indirect_first_instance() const noexcept {
        return indirect_first_instance_;
    }
    [[nodiscard]] bool fill_mode_non_solid() const noexcept { return fill_mode_non_solid_; }
    [[nodiscard]] bool indexed_materials() const noexcept { return indexed_materials_; }
    [[nodiscard]] bool indirect_count() const noexcept { return indirect_count_; }
    [[nodiscard]] bool task_shaders() const noexcept { return task_shaders_; }
    [[nodiscard]] bool mesh_shaders_enabled() const noexcept { return mesh_shaders_enabled_; }
    [[nodiscard]] const VkPhysicalDeviceMeshShaderPropertiesEXT& mesh_limits() const noexcept { return mesh_limits_; }
    [[nodiscard]] bool multi_draw_indirect() const noexcept {
        return multi_draw_indirect_;
    }
    [[nodiscard]] bool tessellation_shader_supported() const noexcept {
        return tessellation_shader_supported_;
    }
    [[nodiscard]] bool fragment_primitive_id() const noexcept { return fragment_primitive_id_; }
    [[nodiscard]] bool independent_blend_enabled() const noexcept {
        return independent_blend_enabled_;
    }
    [[nodiscard]] bool sampler_anisotropy_enabled() const noexcept {
        return sampler_anisotropy_enabled_;
    }
    [[nodiscard]] bool texture_compression_bc_enabled() const noexcept {
        return texture_compression_bc_enabled_;
    }
    [[nodiscard]] float max_sampler_anisotropy() const noexcept {
        return max_sampler_anisotropy_;
    }

private:
  bool indirect_first_instance_ = false;
  bool mesh_shaders_enabled_ = false;
  bool task_shaders_ = false;
  VkPhysicalDeviceMeshShaderPropertiesEXT mesh_limits_{};
  bool multi_draw_indirect_ = false;
  bool indirect_count_ = false;
  bool indexed_materials_ = false;
  bool fill_mode_non_solid_ = false;
  bool tessellation_shader_supported_ = false;
  bool fragment_primitive_id_ = false;
  bool independent_blend_enabled_ = false;
  bool sampler_anisotropy_enabled_ = false;
  bool texture_compression_bc_enabled_ = false;
  float max_sampler_anisotropy_ = 1.0F;
  void create_instance(SDL_Window *window, bool validation_requested);
  void create_debug_messenger();
  void create_surface(SDL_Window *window);
  void select_physical_device();
  void create_device(bool request_mesh_shaders);
  void create_allocator();

  [[nodiscard]] QueueFamilySelection find_queue_families(VkPhysicalDevice device) const;
  [[nodiscard]] bool supports_required_device_features(VkPhysicalDevice device,
                                                       QueueFamilySelection &families) const;

  VkInstance instance_ = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT debug_messenger_ = VK_NULL_HANDLE;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue graphics_queue_ = VK_NULL_HANDLE;
  VkQueue present_queue_ = VK_NULL_HANDLE;
  std::uint32_t compute_family_ = VK_QUEUE_FAMILY_IGNORED;
  VkQueue compute_queue_ = VK_NULL_HANDLE;
  bool compute_low_priority_ = false;
  VmaAllocator allocator_ = VK_NULL_HANDLE;
  QueueFamilySelection queue_families_{};
  VkPhysicalDeviceProperties properties_{};
  bool validation_enabled_ = false;
  bool fsr3_device_compatible_ = false;
  bool fsr3_fp16_enabled_ = false;
  std::uint32_t timestamp_valid_bits_ = 0;
};

} // namespace nane
