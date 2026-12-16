#include "project_plugin_host.hpp"
#include "project_plugins.hpp"
#include "runtime_assets.hpp"
#define NANE_PLUGIN_HOST
#include "nane_plugin.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "game_host_path.hpp"
#include <bit>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>

namespace nane {
namespace {
struct Unload {
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};
using Library = std::unique_ptr<std::remove_pointer_t<HMODULE>, Unload>;
void plugin_log(const char* message) noexcept {
    if (message) std::fprintf(stderr, "[plugin] %s\n", message);
}
} // namespace

struct ProjectPluginHost::State {
    struct Loaded {
        Library library;
        NanePluginV1 api;
        std::span<const NaneService> tables{}; // immutable storage in library
    };
    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;
    NanePluginHost host{};
    NanePluginHostV2 host_v2{};
    std::vector<Loaded> loaded;

    static const NaneService* at(const void* context, uint32_t index) noexcept {
        if (!context) return nullptr;
        for (const auto& plugin : static_cast<const State*>(context)->loaded) {
            if (index < plugin.tables.size()) return &plugin.tables[index];
            index -= static_cast<uint32_t>(plugin.tables.size());
        }
        return nullptr;
    }

    static const void* find(const void* context, const char* name, uint32_t version, uint32_t bytes) noexcept {
        if (!context || !name) return nullptr;
        for (const auto& plugin : static_cast<const State*>(context)->loaded) {
            for (const auto& service : plugin.tables) {
                if (service.version == version && service.bytes >= bytes &&
                    std::strcmp(service.name, name) == 0) return service.table;
            }
        }
        return nullptr;
    }

    void validate(const NanePluginV2& api, const std::string& id) const {
        if (api.service_count > 64 || (api.service_count && !api.services))
            throw std::runtime_error(id + ": invalid service list");
        const std::span<const NaneService> tables{api.services, api.service_count};
        for (size_t i = 0; i < tables.size(); ++i) {
            const auto& s = tables[i];
            if (!s.name || !*s.name || std::strlen(s.name) > 128 || !s.table || !s.bytes || !s.version)
                throw std::runtime_error(id + ": invalid service descriptor");
            if (find(this, s.name, s.version, 0))
                throw std::runtime_error(id + ": another plugin already provides " + s.name);
            for (size_t j = 0; j < i; ++j)
                if (tables[j].version == s.version && std::strcmp(tables[j].name, s.name) == 0)
                    throw std::runtime_error(id + ": duplicate service " + s.name);
        }
    }

    ~State() noexcept {
        // Dependencies stay resident while their consumers shut down.
        while (!loaded.empty()) {
            if (const auto stop = loaded.back().api.stop) stop();
            loaded.pop_back();
        }
    }
};

ProjectPluginHost::ProjectPluginHost() noexcept = default;
ProjectPluginHost::~ProjectPluginHost() noexcept = default;

void ProjectPluginHost::load(const std::filesystem::path& root, FramePluginServices& services, bool editor) {
    if (state_) throw std::logic_error("Stop project services before loading another project");
    auto bin = game_host_directory();
    if (bin.empty()) bin = executable_directory().value_or(std::filesystem::path{});
    if (!root.empty() && !bin.empty() && std::filesystem::exists(root) && std::filesystem::equivalent(root, bin))
        bin = plugins::checked_child(bin, "engine");
    const auto packages = plugins::resolve(plugins::read_project(root), bin);
    const auto ids = plugins::active(packages);
    if (ids.empty()) return;
    plugins::check_engine(packages, ids, NANE_PLUGIN_ENGINE_VERSION);
    auto next = std::make_unique<State>();
    next->host = {1, NANE_PLUGIN_ENGINE_VERSION, editor, plugin_log, &services};
    next->host_v2 = {sizeof(NanePluginHostV2), NANE_PLUGIN_ENGINE_VERSION, editor, plugin_log, {next.get(), State::find, State::at}};
    next->loaded.reserve(ids.size());
    for (const auto& id : ids) {
        const auto& p = packages.at(id);
        if (!p.contains("binary")) throw std::runtime_error(id + ": build the plugin before startup");
        const auto dll = p.value("standard", false) ? plugins::standard_binary(bin, id) : plugins::binary_path(root, p);
        if (plugins::digest(dll) != p.at("binary").get_ref<const std::string&>())
            throw std::runtime_error(id + ": DLL checksum mismatch");
        Library lib(LoadLibraryExW(dll.c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!lib) throw std::runtime_error(id + ": cannot load DLL, Win32 " + std::to_string(GetLastError()));
        if (const auto query2 = std::bit_cast<decltype(&nane_plugin_v2)>(GetProcAddress(lib.get(), "nane_plugin_v2"))) {
            const auto* api = query2();
            if (!api || api->bytes < sizeof(NanePluginV2) || !api->id || !api->version || id != api->id ||
                p.at("version").get_ref<const std::string&>() != api->version)
                throw std::runtime_error(id + ": invalid v2 ABI, id or version");
            next->validate(*api, id);
            if (api->start && !api->start(&next->host_v2)) throw std::runtime_error(id + ": startup failed");
            // Capacity was reserved before start. Commit cannot allocate or throw.
            next->loaded.push_back({std::move(lib),
                {api->id, api->version, nullptr, api->before_update, api->after_render, api->stop},
                {api->services, api->service_count}});
            continue;
        }
        const auto query = std::bit_cast<decltype(&nane_plugin_v1)>(GetProcAddress(lib.get(), "nane_plugin_v1"));
        const auto* api = query ? query() : nullptr;
        if (!api || !api->id || !api->version || id != api->id ||
            p.at("version").get_ref<const std::string&>() != api->version)
            throw std::runtime_error(id + ": DLL does not match plugin ABI, id or version");
        if (api->start && !api->start(&next->host)) throw std::runtime_error(id + ": startup failed");
        next->loaded.push_back({std::move(lib), *api});
    }
    state_ = std::move(next);
}

NaneServices ProjectPluginHost::services() const noexcept {
    return state_ ? state_->host_v2.services : NaneServices{};
}

void ProjectPluginHost::update(float seconds) const noexcept {
    if (state_)
        for (const auto& plugin : state_->loaded)
            if (const auto callback = plugin.api.before_update) callback(seconds);
}

void ProjectPluginHost::render(const PluginFrame& frame) const noexcept {
    if (state_)
        for (const auto& plugin : state_->loaded)
            if (const auto callback = plugin.api.after_render) callback(frame.editor_preview, frame.submitted);
}
} // namespace nane
