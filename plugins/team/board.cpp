#include "team.hpp"
#include "preview.hpp"
#include "gui_window.hpp"
#include "project_plugins.hpp"
#include "project_system.hpp"
#include "runtime_assets.hpp"
#include "editor_ui_kit.hpp"
#include <imgui_impl_sdl3.h>
#include <bit>
#include <iostream>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {
using namespace nane;
struct Board {
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window{nullptr, SDL_DestroyWindow};
    GuiWindow gui;
    EditorUiKit kit;
    team::Preview preview;
    ~Board() noexcept {
        if (gui.ready()) {
            static_cast<void>(gui.wait_idle());
            preview.reset();
            gui.shutdown_gui();
        }
        if (ImGui::GetCurrentContext()) {
            if (ImGui::GetIO().BackendPlatformUserData) ImGui_ImplSDL3_Shutdown();
            kit.shutdown();
            ImGui::DestroyContext();
        }
        gui.shutdown();
        window.reset();
        SDL_Quit();
    }
    int run(const team::Service& api, const std::filesystem::path& root) {
        auto session = api.create(root.c_str());
        if (!session) throw std::runtime_error("Unable to open Team project");
        if (!SDL_Init(SDL_INIT_VIDEO)) throw std::runtime_error(SDL_GetError());
        const auto name = root.filename().u8string();
        const auto title = std::string("Team Board  /  ") + reinterpret_cast<const char*>(name.c_str());
        window.reset(
            SDL_CreateWindow(title.c_str(), 1152, 768,
                             Renderer::window_flags() | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY));
        if (!window) throw std::runtime_error(SDL_GetError());
        SDL_SetWindowMinimumSize(window.get(), 660, 460);
        gui.initialize(window.get(), NANE_VALIDATION_DEFAULT, PresentPreference::fifo);
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        kit.initialize();
        if (!RenderGui::initialize_platform(window.get())) throw std::runtime_error(SDL_GetError());
        gui.initialize_gui();
        bool resize = false;
        Uint64 active = SDL_GetTicks();
        for (;;) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                ImGui_ImplSDL3_ProcessEvent(&event);
                if ((event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) &&
                    api.flush(*session))
                    return 0;
                if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) resize = true;
                active = SDL_GetTicks();
            }
            if ((SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED) || SDL_GetTicks() - active > 850) {
                SDL_WaitEventTimeout(nullptr, 250);
                continue;
            }
            if (resize) {
                const auto status = gui.resize();
                if (status == GuiWindow::Resize::deferred) {
                    SDL_WaitEventTimeout(nullptr, 50);
                    continue;
                }
                if (status == GuiWindow::Resize::format_changed) {
                    preview.reset();
                    gui.shutdown_gui();
                    gui.initialize_gui();
                }
            }
            if (!gui.begin_frame()) {
                resize = true;
                continue;
            }
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            team::Frame frame;
            frame.mode = team::Mode::board;
            frame.host = this;
            frame.preview = [](void* ptr, const char* key, int w, int h, const unsigned char* pixels) noexcept {
                auto& board = *static_cast<Board*>(ptr);
                return board.preview.get(board.gui, key, w, h, pixels);
            };
            api.draw(*session, frame);
            ImGui::Render();
            resize = gui.end_frame(ImGui::GetDrawData(), {.06F, .07F, .09F, 1});
        }
    }
};
struct Unload {
    void operator()(HMODULE dll) const noexcept { FreeLibrary(dll); }
};
} // namespace

// A bare UID can be resolved offline across the launcher's registered projects.
static std::filesystem::path locate(std::wstring_view uid) {
    if (uid.size() != 32 || uid.find_first_not_of(L"0123456789abcdef") != uid.npos)
        throw std::runtime_error("Invalid Team UID");
    const auto env = [](const wchar_t* key) {
        std::wstring value(32768, L'\0');
        const auto count = GetEnvironmentVariableW(key, value.data(), static_cast<DWORD>(value.size()));
        return count && count < value.size() ? std::filesystem::path(value.substr(0, count))
                                             : std::filesystem::path{};
    };
    auto registry = env(L"NANE_PROJECT_REGISTRY");
    if (registry.empty()) {
        auto home = env(L"NANE_LAUNCHER_HOME");
        if (home.empty()) home = env(L"LOCALAPPDATA") / "nane/launcher";
        registry = home / nane::project_registry_filename;
    }
    nane::ProjectRegistry projects;
    std::string error;
    if (!std::filesystem::is_regular_file(registry) || !projects.load_or_initialize(registry, error))
        throw std::runtime_error("Project registry unavailable. Use --project DIR --get UID.");
    std::filesystem::path found;
    for (const auto& p : projects.entries()) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p.project_directory / "team" / (std::wstring(uid) + L".json"), ec))
            continue;
        if (!found.empty()) throw std::runtime_error("Multiple copies of UID. Use --project DIR --get UID.");
        found = p.project_directory;
    }
    if (found.empty())
        throw std::runtime_error("UID not found in registered projects. Use --project DIR --get UID.");
    return found;
}

int wmain(int argc, wchar_t** argv) try {
    using namespace nane;
    const bool lookup = argc == 3 && std::wstring_view(argv[1]) == L"--get";
    if (!lookup && (argc < 3 || std::wstring_view(argv[1]) != L"--project"))
        throw std::runtime_error(
            "nane_board --project DIR [--list | --get UID | --promote UID [COLUMN] | "
            "--move UID COLUMN | --assign UID NAME | --task TITLE [COLUMN] | --add-column NAME DESCRIPTION]");
    const auto root = lookup ? locate(argv[2]) : std::filesystem::canonical(argv[2]);
    const auto directory = executable_directory();
    if (!directory) throw std::runtime_error("Cannot locate engine binaries");
    const auto& bin = *directory;
    const auto packages = plugins::resolve(plugins::read_project(root), bin);
    if (!packages.contains("team") || !packages.at("team").value("standard", false) ||
        !packages.at("team").value("enabled", false))
        throw std::runtime_error("Enable the standard Team plugin first");
    const auto file = plugins::standard_binary(bin, "team");
    if (plugins::digest(file) != packages.at("team").at("binary").get_ref<const std::string&>())
        throw std::runtime_error("Team DLL checksum mismatch");
    // Open only the engine's verified Team DLL. No game module or project DLLs.
    std::unique_ptr<std::remove_pointer_t<HMODULE>, Unload> dll(
        LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (!dll) throw std::runtime_error("Cannot load Team DLL");
    const auto query = std::bit_cast<decltype(&nane_plugin_v2)>(GetProcAddress(dll.get(), "nane_plugin_v2"));
    const auto* plugin = query ? query() : nullptr;
    if (!plugin || plugin->bytes < sizeof(NanePluginV2) || plugin->service_count != 1 || !plugin->services ||
        plugin->services->version != 1 || plugin->services->bytes != sizeof(team::Service) ||
        std::string_view(plugin->services->name) != "nane.team")
        throw std::runtime_error("Team ABI mismatch");
    const auto& api = *static_cast<const team::Service*>(plugin->services->table);
    if (api.imgui_version != IMGUI_VERSION_NUM) throw std::runtime_error("Team UI version mismatch");
    if (lookup) return api.command(root.c_str(), 2, argv + 1);
    if (argc > 3) return api.command(root.c_str(), argc - 3, argv + 3);
    return Board{}.run(api, root);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
