#include "game_module_loader.hpp"

#include "gameplay_session.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace nane {
namespace {

std::atomic<std::uint64_t> g_shadow_copy_serial{0U};

[[nodiscard]] std::string path_to_utf8_local(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

void close_native_library(void* const handle) noexcept {
#if defined(_WIN32)
    if (handle != nullptr) {
        static_cast<void>(FreeLibrary(static_cast<HMODULE>(handle)));
    }
#else
    if (handle != nullptr) {
        static_cast<void>(::dlclose(handle));
    }
#endif
}

#if defined(_WIN32)
class ScopedNativeLibrary final {
public:
    ScopedNativeLibrary() noexcept = default;
    explicit ScopedNativeLibrary(const HMODULE handle) noexcept
        : handle_(handle) {}
    ~ScopedNativeLibrary() noexcept {
        reset();
    }

    ScopedNativeLibrary(const ScopedNativeLibrary&) = delete;
    ScopedNativeLibrary& operator=(const ScopedNativeLibrary&) = delete;

    ScopedNativeLibrary(ScopedNativeLibrary&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    ScopedNativeLibrary& operator=(ScopedNativeLibrary&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] HMODULE get() const noexcept {
        return handle_;
    }

    [[nodiscard]] void* release() noexcept {
        return static_cast<void*>(std::exchange(handle_, nullptr));
    }

    void reset() noexcept {
        if (handle_ != nullptr) {
            static_cast<void>(FreeLibrary(handle_));
            handle_ = nullptr;
        }
    }

private:
    HMODULE handle_ = nullptr;
};

class ScopedDllDirectoryCookie final {
public:
    ScopedDllDirectoryCookie() noexcept = default;
    explicit ScopedDllDirectoryCookie(const wchar_t* const directory) noexcept
        : cookie_(directory != nullptr ? AddDllDirectory(directory) : nullptr) {}
    ~ScopedDllDirectoryCookie() noexcept {
        reset();
    }

    ScopedDllDirectoryCookie(const ScopedDllDirectoryCookie&) = delete;
    ScopedDllDirectoryCookie& operator=(const ScopedDllDirectoryCookie&) = delete;

    void reset() noexcept {
        if (cookie_ != nullptr) {
            static_cast<void>(RemoveDllDirectory(cookie_));
            cookie_ = nullptr;
        }
    }

private:
    DLL_DIRECTORY_COOKIE cookie_ = nullptr;
};
#else
class ScopedNativeLibrary final {
public:
    explicit ScopedNativeLibrary(void* const handle) noexcept
        : handle_(handle) {}
    ~ScopedNativeLibrary() noexcept {
        reset();
    }

    ScopedNativeLibrary(const ScopedNativeLibrary&) = delete;
    ScopedNativeLibrary& operator=(const ScopedNativeLibrary&) = delete;

    [[nodiscard]] void* get() const noexcept {
        return handle_;
    }

    [[nodiscard]] void* release() noexcept {
        return std::exchange(handle_, nullptr);
    }

    void reset() noexcept {
        close_native_library(std::exchange(handle_, nullptr));
    }

private:
    void* handle_ = nullptr;
};
#endif

[[nodiscard]] unsigned long current_process_id() noexcept {
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

#if defined(_WIN32)
constexpr const char* shadow_copy_suffix = ".dll";
#else
constexpr const char* shadow_copy_suffix = ".so";
#endif

} // namespace

LoadedGameModule::~LoadedGameModule() noexcept {
    unload(nullptr);
}

LoadedGameModule::LoadedGameModule(LoadedGameModule&& other) noexcept
    : preview_(std::exchange(other.preview_, nullptr)),
      dynamic_preview_(std::exchange(other.dynamic_preview_, nullptr)),
      lighting_id_(std::exchange(other.lighting_id_, 0U)),
      editor_service_(std::exchange(other.editor_service_, nullptr)),
      select_spots_(std::exchange(other.select_spots_, nullptr)),
      spot_visibility_(std::exchange(other.spot_visibility_, nullptr)),
      snow_(std::exchange(other.snow_, nullptr)),
      snow_id_(std::exchange(other.snow_id_, 0U)),
      library_handle_(std::exchange(other.library_handle_, nullptr)),
      api_(std::exchange(other.api_, nullptr)),
      instance_id_(std::exchange(other.instance_id_, 0U)),
      bound_session_(std::exchange(other.bound_session_, nullptr)),
      module_name_(std::move(other.module_name_)),
      source_path_(std::move(other.source_path_)),
      shadow_copy_path_(std::move(other.shadow_copy_path_)) {}

LoadedGameModule& LoadedGameModule::operator=(
    LoadedGameModule&& other) noexcept {
    if (this != &other) {
        unload(nullptr);
        preview_ = std::exchange(other.preview_, nullptr);
        dynamic_preview_ = std::exchange(other.dynamic_preview_, nullptr);
        lighting_id_ = std::exchange(other.lighting_id_, 0U);
        editor_service_ = std::exchange(other.editor_service_, nullptr);
        select_spots_ = std::exchange(other.select_spots_, nullptr);
        spot_visibility_ = std::exchange(other.spot_visibility_, nullptr);
        snow_ = std::exchange(other.snow_, nullptr);
        snow_id_ = std::exchange(other.snow_id_, 0U);
        library_handle_ = std::exchange(other.library_handle_, nullptr);
        api_ = std::exchange(other.api_, nullptr);
        instance_id_ = std::exchange(other.instance_id_, 0U);
        bound_session_ = std::exchange(other.bound_session_, nullptr);
        module_name_ = std::move(other.module_name_);
        source_path_ = std::move(other.source_path_);
        shadow_copy_path_ = std::move(other.shadow_copy_path_);
    }
    return *this;
}

bool LoadedGameModule::load(
    const std::filesystem::path& dll_path,
    const GameModuleHostContext& host,
    const bool shadow_copy_dll,
    std::string& error) {
    error.clear();
    unload(host.session);

    if (host.session == nullptr || host.scene == nullptr || host.asset_root == nullptr) {
        error = "Game module host context is incomplete.";
        return false;
    }
    if (!open(dll_path, shadow_copy_dll, error)) return false;
    instance_id_ = api_->create_instance();
    if (instance_id_ == 0U) {
        unload();
        error = "Project game module failed to allocate a game instance.";
        return false;
    }
    bound_session_ = host.session;
    std::array<char, 512> cfg_error_buf{};
    if (!api_->configure_session(instance_id_, host, cfg_error_buf.data(), cfg_error_buf.size())) {
        unload();
        cfg_error_buf.back() = 0;
        error = cfg_error_buf[0] != 0
            ? std::string(cfg_error_buf.data())
            : std::string("Project game module configure_session returned false.");
        return false;
    }
    return true;
}

std::span<const SnowControl> LoadedGameModule::snow_controls() const noexcept {
    if (snow_) return snow_->controls;
    if (!is_loaded()) return {};
    // Gameplay can expose the same authoring schema without creating a preview.
#if defined(_WIN32)
    const auto proc = GetProcAddress(static_cast<HMODULE>(library_handle_), game_snow_preview_symbol);
#else
    const auto proc = ::dlsym(library_handle_, game_snow_preview_symbol);
#endif
    const auto* provider = proc ? reinterpret_cast<GetGameSnowPreviewFn>(proc)() : nullptr;
    if (!provider || !valid_snow_controls(provider->controls)) return {};
    return provider->controls;
}

bool LoadedGameModule::load_editor_preview(const std::filesystem::path& dll_path, bool lights, bool snow, std::string& error) {
    unload();
    error.clear();
    if (!open(dll_path, true, error)) return false;
    const auto find = [&](const char* name) noexcept {
#if defined(_WIN32)
        return GetProcAddress(static_cast<HMODULE>(library_handle_), name);
#else
        return ::dlsym(library_handle_, name);
#endif
    };
    if (lights) {
        if (const auto v2 = find(game_lighting_preview_v2_symbol)) {
            dynamic_preview_ = reinterpret_cast<GetGameLightingPreviewV2Fn>(v2)();
            if (dynamic_preview_ && dynamic_preview_->create && dynamic_preview_->destroy &&
                dynamic_preview_->sync && dynamic_preview_->frame)
                lighting_id_ = dynamic_preview_->create();
        } else if (const auto v1 = find(game_lighting_preview_symbol)) {
            preview_ = reinterpret_cast<GetGameLightingPreviewFn>(v1)();
        }
        if (!lighting_id_ && (!preview_ || !preview_->collect || !preview_->scale)) {
            unload();
            error = "Project game module has no compatible lighting preview export.";
            return false;
        }
    }
    if (snow) {
        const auto proc = find(game_snow_preview_symbol);
        snow_ = proc ? reinterpret_cast<GetGameSnowPreviewFn>(proc)() : nullptr;
        const bool compatible = snow_ && snow_->create && snow_->destroy && snow_->sync && snow_->frame &&
                                valid_snow_controls(snow_->controls);
        snow_id_ = compatible ? snow_->create() : 0U;
        if (!snow_id_) {
            snow_ = nullptr;
            error = "Project game module has no compatible snow preview export.";
            if (!preview_ && !lighting_id_) unload();
            return false;
        }
    }
    return true;
}

bool LoadedGameModule::open(
    const std::filesystem::path& dll_path, const bool shadow_copy_dll, std::string& error) {
    if (dll_path.empty()) {
        error = "Project game module path is empty.";
        return false;
    }

    std::error_code ec;
    const auto status = std::filesystem::symlink_status(dll_path, ec);
    if (ec || !std::filesystem::is_regular_file(status) ||
        std::filesystem::is_symlink(status)) {
        error = "Project game module DLL does not exist or is a symbolic link: " +
                path_to_utf8_local(dll_path);
        return false;
    }

    std::filesystem::path resolved_source =
        std::filesystem::weakly_canonical(dll_path, ec);
    if (ec) {
        resolved_source = dll_path;
    }

    std::filesystem::path load_target = resolved_source;
    std::filesystem::path created_shadow{};
    if (shadow_copy_dll) {
        ec.clear();
        const std::filesystem::path temp_root =
            std::filesystem::temp_directory_path(ec) / "nane_live_modules";
        if (ec) {
            error = "Unable to resolve temporary directory for module shadow copy: " +
                    ec.message();
            return false;
        }
        const auto root_status = std::filesystem::symlink_status(temp_root, ec);
        if (!ec && std::filesystem::is_symlink(root_status)) {
            error = "Refusing shadow copy through symbolic link directory: " +
                    path_to_utf8_local(temp_root);
            return false;
        }
        ec.clear();
        std::filesystem::create_directories(temp_root, ec);
        if (ec) {
            error = "Unable to create module shadow-copy directory: " +
                    ec.message();
            return false;
        }
        const auto post_status = std::filesystem::symlink_status(temp_root, ec);
        if (ec || !std::filesystem::is_directory(post_status) ||
            std::filesystem::is_symlink(post_status)) {
            error = "Shadow-copy directory is invalid or is a symbolic link: " +
                    path_to_utf8_local(temp_root);
            return false;
        }
        const std::uint64_t serial =
            g_shadow_copy_serial.fetch_add(1U, std::memory_order_relaxed) + 1U;
        const std::string stem = resolved_source.stem().empty()
            ? std::string("game_module")
            : path_to_utf8_local(resolved_source.stem());
        const std::string filename =
            stem + "_" + std::to_string(current_process_id()) + "_" +
            std::to_string(serial) + shadow_copy_suffix;
        created_shadow = temp_root / filename;
        if (!std::filesystem::copy_file(
                resolved_source,
                created_shadow,
                std::filesystem::copy_options::overwrite_existing,
                ec) ||
            ec) {
            error = "Unable to create shadow copy of game module DLL: " +
                    ec.message();
            return false;
        }
        load_target = created_shadow;
    }

#if defined(_WIN32)
    const std::filesystem::path source_dir = resolved_source.parent_path();
    ScopedDllDirectoryCookie dll_dir_cookie(
        (shadow_copy_dll && !source_dir.empty()) ? source_dir.c_str() : nullptr);
    const DWORD flags = shadow_copy_dll
        ? LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
        : (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    ScopedNativeLibrary lib(
        LoadLibraryExW(load_target.c_str(), nullptr, flags));
    dll_dir_cookie.reset();
    if (lib.get() == nullptr) {
        const DWORD last_err = GetLastError();
        if (!created_shadow.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(created_shadow, rm_ec);
        }
        error = "Failed to load project game module '" +
                path_to_utf8_local(resolved_source) + "' (Win32 error " +
                std::to_string(last_err) + ").";
        return false;
    }

    const FARPROC raw_proc =
        GetProcAddress(lib.get(), nane_game_module_entry_symbol);
#else
    // The host already mapped libnane_engine.so, which satisfies the module's
    // dependency by soname. A shadow copy resolves any other dependency through
    // its own RUNPATH, so modules should link only against the engine.
    ScopedNativeLibrary lib(::dlopen(load_target.c_str(), RTLD_NOW | RTLD_LOCAL));
    if (lib.get() == nullptr) {
        const char* const reason = ::dlerror();
        if (!created_shadow.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(created_shadow, rm_ec);
        }
        error = "Failed to load project game module '" +
                path_to_utf8_local(resolved_source) + "' (" +
                (reason != nullptr ? reason : "dlopen failed") + ").";
        return false;
    }

    void* const raw_proc = ::dlsym(lib.get(), nane_game_module_entry_symbol);
#endif
    if (raw_proc == nullptr) {
        lib.reset();
        if (!created_shadow.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(created_shadow, rm_ec);
        }
        error = "Project game module '" + path_to_utf8_local(resolved_source) +
                "' does not export '" + nane_game_module_entry_symbol + "'.";
        return false;
    }

    const auto get_api = reinterpret_cast<NaneGetGameModuleApiFn>(raw_proc);
    const NaneGameModuleApi* const api = get_api();
    if (api == nullptr || api->api_version != nane_game_module_api_version ||
        api->create_instance == nullptr || api->destroy_instance == nullptr ||
        api->configure_session == nullptr) {
        lib.reset();
        if (!created_shadow.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(created_shadow, rm_ec);
        }
        error = "Project game module API version mismatch in '" +
                path_to_utf8_local(resolved_source) +
                "'. Rebuild the project's game module against the current engine SDK.";
        return false;
    }
    if (api->abi_stamp != nane_current_module_abi_stamp()) {
        lib.reset();
        if (!created_shadow.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(created_shadow, rm_ec);
        }
        error = "Project game module CRT/ABI mismatch in '" +
                path_to_utf8_local(resolved_source) +
                "'. Rebuild the project module with the current engine SDK and matching build configuration.";
        return false;
    }

#if defined(_WIN32)
    editor_service_ = reinterpret_cast<NaneEditorServiceAtV1>(GetProcAddress(lib.get(), NANE_EDITOR_SERVICE_SYMBOL));
    select_spots_ = reinterpret_cast<SelectSpotShadowsFn>(GetProcAddress(lib.get(), game_spot_shadow_symbol));
    spot_visibility_ = reinterpret_cast<SpotVisibilityFn>(GetProcAddress(lib.get(), game_spot_visibility_symbol));
#else
    editor_service_ = reinterpret_cast<NaneEditorServiceAtV1>(::dlsym(lib.get(), NANE_EDITOR_SERVICE_SYMBOL));
    select_spots_ = reinterpret_cast<SelectSpotShadowsFn>(::dlsym(lib.get(), game_spot_shadow_symbol));
    spot_visibility_ = reinterpret_cast<SpotVisibilityFn>(::dlsym(lib.get(), game_spot_visibility_symbol));
#endif
    library_handle_ = lib.release();
    api_ = api;
    module_name_ = api->module_name != nullptr ? api->module_name : "";
    source_path_ = std::move(resolved_source);
    shadow_copy_path_ = std::move(created_shadow);
    return true;
}

void LoadedGameModule::unload(GameplaySession* const session) noexcept {
    GameplaySession* const target_session =
        session != nullptr ? session : bound_session_;
    if (target_session != nullptr) {
        target_session->set_extension_callbacks({});
    }
    bound_session_ = nullptr;
    editor_service_ = nullptr;
    select_spots_ = nullptr;
    spot_visibility_ = nullptr;
    if (api_ != nullptr && instance_id_ != 0U && api_->destroy_instance != nullptr) {
        api_->destroy_instance(instance_id_);
    }
    instance_id_ = 0U;
    api_ = nullptr;
    preview_ = nullptr;
    if (dynamic_preview_ && lighting_id_) dynamic_preview_->destroy(lighting_id_);
    dynamic_preview_ = nullptr;
    lighting_id_ = 0;
    if (snow_ && snow_id_) snow_->destroy(snow_id_);
    snow_ = nullptr;
    snow_id_ = 0;
    if (library_handle_ != nullptr) {
        close_native_library(library_handle_);
        library_handle_ = nullptr;
    }
    if (!shadow_copy_path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(shadow_copy_path_, ec);
        shadow_copy_path_.clear();
    }
    module_name_.clear();
    source_path_.clear();
}

} // namespace nane
