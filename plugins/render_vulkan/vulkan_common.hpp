#pragma once

#include "fatal.hpp"

#include <volk.h>

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <cstdint>

namespace nane {

inline void check_vk(
    const VkResult result,
    const char* expression,
    const char* file,
    const int line) {
    if (result != VK_SUCCESS) {
        const std::string message =
            std::string(expression) + " failed with VkResult " +
            std::to_string(static_cast<int>(result)) +
            " at " + file + ':' + std::to_string(line);
        std::cerr << "Vulkan call failed: " << expression << " -> "
                  << static_cast<int>(result) << " at " << file << ':' << line << '\n';
        record_crash_diagnostic(message);
        throw std::runtime_error(
            std::string(expression) + " failed with VkResult " +
            std::to_string(static_cast<int>(result)));
    }
}

template <typename Handle>
[[nodiscard]] std::uint64_t handle_value(const Handle handle) noexcept {
    if constexpr (std::is_pointer_v<Handle>) {
        return static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(handle));
    } else {
        return static_cast<std::uint64_t>(handle);
    }
}

} // namespace nane

#define VK_CHECK(expression) ::nane::check_vk((expression), #expression, __FILE__, __LINE__)
