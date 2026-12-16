#pragma once

#include <filesystem>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <stdexcept>
#include <string>

namespace nane {
inline std::filesystem::path module_directory(HMODULE module) {
    std::wstring path(32768, L'\0');
    const auto size = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) throw std::runtime_error("Cannot locate the game host");
    path.resize(size);
    return std::filesystem::path(path).parent_path();
}
} // namespace nane
#endif

namespace nane {
// A development executable can be in a different directory from the renderer.
// Look up the loaded image, never the current working directory or PATH.
inline std::filesystem::path game_host_directory() {
#ifdef _WIN32
    if (const auto host = GetModuleHandleW(L"nane_game_host.dll"))
        return module_directory(host);
#endif
    return {};
}
} // namespace nane
