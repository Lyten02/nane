#pragma once
#include "crash_log.hpp"

#include <stdexcept>
#include <string>
#include <string_view>

namespace nane {
[[noreturn]] inline void fatal(const std::string_view message) {
    // Failure is outside the successful hot path. Both executables catch at
    // main(), allowing application/device resources to unwind first.
    record_crash_diagnostic(message);
    throw std::runtime_error(std::string(message));
}

} // namespace nane
