// No static imports from nane or SDL. Choose the project override before the
// Windows loader resolves the host and game module's nane_engine.dll import.
#include "game_host_path.hpp"
#include "desktop_stdio.hpp"
#include <bit>
#include <fstream>
#include <iostream>
#include <memory>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace {
namespace fs = std::filesystem;
struct Unload {
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};
using Library = std::unique_ptr<std::remove_pointer_t<HMODULE>, Unload>;

Library load(const fs::path& path) {
    Library result(LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (!result) {
        const auto code = GetLastError();
        std::wcerr << L"Cannot load " << path.native() << L" (Windows " << code << L")\n";
        throw std::system_error(static_cast<int>(code), std::system_category());
    }
    return result;
}

fs::path engine_bin(const fs::path& exe) {
    const auto binding = exe / L".nane" / L"engine-bin.txt";
    if (!fs::exists(binding)) return exe; // Engine executable or standalone Ship.
    if (fs::file_size(binding) > 131072) throw std::runtime_error("Oversized engine path");
    std::string text;
    std::ifstream input(binding);
    if (!std::getline(input, text) || text.find('\0') != std::string::npos)
        throw std::runtime_error("Invalid .nane/engine-bin.txt");
    const fs::path bin(std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
    if (!bin.is_absolute()) throw std::runtime_error("Expected an absolute path in .nane/engine-bin.txt");
    return bin;
}

fs::path explicit_project(int argc, char** argv, const fs::path& fallback) {
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--project" && i + 1 < argc) arg = argv[++i];
        else if (arg.starts_with("--project=")) arg.remove_prefix(10);
        else continue;
        if (!arg.empty()) return fs::absolute(fs::path(
            std::u8string_view(reinterpret_cast<const char8_t*>(arg.data()), arg.size())));
    }
    return fallback;
}
} // namespace

int main(int argc, char** argv) {
    nane::initialize_desktop_stdio();
    try {
        const auto exe = nane::module_directory(nullptr);
        const auto bin = engine_bin(exe);
        const auto project = explicit_project(argc, argv, exe);
        const auto local = project / L"nane_engine.dll";
        const bool override = fs::exists(project / L"project.naneproject.json") && fs::exists(local);
        const auto core = override ? local : bin / L"nane_engine.dll";
        const auto host = (override && fs::exists(project / L"nane_game_host.dll") ? project : bin)
            / L"nane_game_host.dll";
        // A core-only override may still require SDL from the selected Release.
        // Explicitly load that build's SDL before either module resolves it.
        Library sdl;
        if (fs::is_regular_file(host.parent_path() / L"SDL3.dll"))
            sdl = load(host.parent_path() / L"SDL3.dll");
        const auto engine = load(core);
        const auto runtime = load(host);
        using Entry = int (*)(int, char**);
        const auto run = std::bit_cast<Entry>(GetProcAddress(runtime.get(), "nane_run_game"));
        if (!run) throw std::runtime_error("Missing nane_run_game in the selected game host");
        if (GetEnvironmentVariableW(L"NANE_TRACE_RUNTIME", nullptr, 0)) {
            std::wcerr << L"Engine: " << core.native() << L"\nGame host: " << host.native() << L'\n';
        }
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "Nane startup failed: " << e.what() << '\n';
        return 1;
    }
}
