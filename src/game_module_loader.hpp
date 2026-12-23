#pragma once

#include "game_module_api.hpp"
#include "nane_editor_panels.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace nane {

class GameplaySession;

class LoadedGameModule final {
public:
    LoadedGameModule() noexcept = default;
    ~LoadedGameModule() noexcept;

    LoadedGameModule(const LoadedGameModule&) = delete;
    LoadedGameModule& operator=(const LoadedGameModule&) = delete;
    LoadedGameModule(LoadedGameModule&& other) noexcept;
    LoadedGameModule& operator=(LoadedGameModule&& other) noexcept;

    [[nodiscard]] bool load(
        const std::filesystem::path& dll_path,
        const GameModuleHostContext& host,
        bool shadow_copy_dll,
        std::string& error);

    [[nodiscard]] bool load_editor_preview(const std::filesystem::path& dll_path, bool lights, bool snow, std::string& error);
    [[nodiscard]] const GameSnowPreview* snow_preview() const noexcept { return snow_; }
    [[nodiscard]] std::span<const SnowControl> snow_controls() const noexcept;
    [[nodiscard]] GameModuleInstanceId snow_instance() const noexcept { return snow_id_; }
    [[nodiscard]] const GameLightingPreview* lighting_preview() const noexcept { return preview_; }

    [[nodiscard]] const GameLightingPreviewV2* dynamic_lighting_preview() const noexcept { return dynamic_preview_; }
    [[nodiscard]] GameModuleInstanceId lighting_instance() const noexcept { return lighting_id_; }

    [[nodiscard]] SpotShadowSelector spot_shadow_selector() const noexcept {
        const auto id = instance_id_ ? instance_id_ : lighting_id_;
        return {id ? select_spots_ : nullptr, id, !instance_id_, id ? spot_visibility_ : nullptr};
    }

    // Do not retain across module reload, Play/Stop or project changes.
    [[nodiscard]] NaneServices editor_services() const noexcept {
        if (!editor_service_) return {};
        return {this,nullptr,[](const void* context, std::uint32_t index) noexcept {
            const auto& module = *static_cast<const LoadedGameModule*>(context);
            const auto id = module.instance_id_ ? module.instance_id_ : module.lighting_id_;
            return module.editor_service_(id,!module.instance_id_,index);
        }};
    }

    void unload(GameplaySession* session = nullptr) noexcept;

    [[nodiscard]] bool is_loaded() const noexcept {
        return library_handle_ != nullptr && instance_id_ != 0U;
    }

    [[nodiscard]] std::string_view module_name() const noexcept {
        return module_name_;
    }

    [[nodiscard]] const std::filesystem::path& source_path() const noexcept {
        return source_path_;
    }

private:
    [[nodiscard]] bool open(const std::filesystem::path& dll_path, bool shadow_copy_dll, std::string& error);
    const GameLightingPreview* preview_ = nullptr; // observer, valid until DLL unload
    const GameLightingPreviewV2* dynamic_preview_ = nullptr; // borrowed until DLL unload
    GameModuleInstanceId lighting_id_ = 0;
    NaneEditorServiceAtV1 editor_service_ = nullptr; // borrowed until DLL unload
    SpotVisibilityFn spot_visibility_ = nullptr; // borrowed until DLL unload
    SelectSpotShadowsFn select_spots_ = nullptr; // borrowed until DLL unload
    const GameSnowPreview* snow_ = nullptr; // borrowed from the same DLL
    GameModuleInstanceId snow_id_ = 0;
    void* library_handle_ = nullptr;
    const NaneGameModuleApi* api_ = nullptr;
    GameModuleInstanceId instance_id_ = 0U;
    GameplaySession* bound_session_ = nullptr; // non-owning observer
    std::string module_name_{};
    std::filesystem::path source_path_{};
    std::filesystem::path shadow_copy_path_{};
};

} // namespace nane
