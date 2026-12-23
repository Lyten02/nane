#pragma once
#include "nane_services.h"
#include "nane_snow_cover.hpp"
#include "punctual_light.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace nane {

class AudioEngine;
class GameplaySession;
class InputActionSystem;
class SceneDocument;

inline constexpr std::uint32_t nane_game_module_api_version = 2U;
inline constexpr const char* nane_game_module_entry_symbol =
    "nane_get_game_module_api";

[[nodiscard]] constexpr std::uint32_t nane_current_module_abi_stamp() noexcept {
    // Public scene, animation clip and gameplay runtime layouts are part of the C++ module ABI.
    std::uint32_t stamp = 24U << 24U;
#if defined(_DEBUG)
    stamp |= 1U << 0U;
#endif
#if defined(_DLL)
    stamp |= 1U << 1U;
#endif
#if defined(_ITERATOR_DEBUG_LEVEL)
    stamp |= (static_cast<std::uint32_t>(_ITERATOR_DEBUG_LEVEL) & 0xFU) << 4U;
#endif
    stamp |= (static_cast<std::uint32_t>(sizeof(std::string)) & 0xFFU) << 8U;
    stamp |= (static_cast<std::uint32_t>(sizeof(std::filesystem::path)) & 0xFFU) << 16U;
    return stamp;
}

// Optional export, independent of gameplay instantiation and the v2 API layout.
// Both spans are borrowed for this call only. Return a count above capacity to
// reject the whole batch. The editor evaluates the scale on live clock changes.
struct RuntimePointLight;
struct SceneModelInstance;
struct GameLightingPreview {
    std::size_t (*collect)(std::span<const SceneModelInstance>, std::span<RuntimePointLight>) noexcept;
    float (*scale)(double hour) noexcept;
};
inline constexpr const char* game_lighting_preview_symbol = "nane_get_lighting_preview_v1";
using GetGameLightingPreviewFn = const GameLightingPreview* (*)() noexcept;

using GameModuleInstanceId = std::uint64_t;

// Optional SelectSpotShadowsFn export. The instance is the game's in Play,
// or the V2 light preview's in Edit. The host never retains project-owned data.
inline constexpr const char* game_spot_visibility_symbol = "nane_spot_visibility_v1";
inline constexpr const char* game_spot_shadow_symbol = "nane_select_spot_shadows_v1";

// Optional stateful replacement for v1. All references and spans are borrowed
// for one call. Synchronize geometry on scene changes, then emit into a bounded
// buffer using the current editor camera and lighting clock.
struct LightingPreviewFrame {
    double hour;
    float x, y, z;
    float forward_x, forward_y, forward_z;
    float snowfall;
};
struct GameLightingPreviewV2 {
    GameModuleInstanceId (*create)() noexcept;
    void (*destroy)(GameModuleInstanceId) noexcept;
    bool (*sync)(GameModuleInstanceId, const std::filesystem::path&, const SceneDocument&,
                 std::span<const SceneModelInstance>) noexcept;
    std::size_t (*frame)(GameModuleInstanceId, const LightingPreviewFrame&,
                         std::span<RuntimePointLight>, float& scale) noexcept;
};
using GetGameLightingPreviewV2Fn = const GameLightingPreviewV2* (*)() noexcept;
inline constexpr const char* game_lighting_preview_v2_symbol = "nane_get_lighting_preview_v2";

// Opt-in edit preview. The provider keeps its own simulation and geometry,
// never instantiates a session and releases its instance before DLL unload.
// Geometry spans are borrowed for sync. Outputs are copied before the next call.
struct SurfaceData;
struct SnowTile;
struct SnowPreviewFrame {
    double hour, day_seconds;
    float dt, x, z;
    float snow, blizzard, rain;
    bool animate;
};
struct SnowPreviewResult {
    bool map_changed{}, tile_changed{};
    float ground{};
};
struct GameSnowPreview {
    GameModuleInstanceId (*create)() noexcept;
    void (*destroy)(GameModuleInstanceId) noexcept;
    bool (*sync)(GameModuleInstanceId, const std::filesystem::path&, std::span<const SceneModelInstance>,
                 std::uint64_t scene_id) noexcept;
    SnowPreviewResult (*frame)(GameModuleInstanceId, const SnowCoverSettings&, const SnowPreviewFrame&,
                               SurfaceData&, SnowTile&) noexcept;
    std::span<const SnowControl> controls{};
};
inline constexpr const char* game_snow_preview_symbol = "nane_get_snow_preview_v1";
using GetGameSnowPreviewFn = const GameSnowPreview* (*)() noexcept;

struct GameModuleHostContext {
    const std::filesystem::path* project_root = nullptr;
    const std::filesystem::path* asset_root = nullptr;
    SceneDocument* scene = nullptr;
    GameplaySession* session = nullptr;
    AudioEngine* audio_engine = nullptr;
    InputActionSystem* input_actions = nullptr;
    NaneServices services{}; // borrowed until the game module unloads
};

struct NaneGameModuleApi {
    std::uint32_t api_version = nane_game_module_api_version;
    std::uint32_t abi_stamp = nane_current_module_abi_stamp();
    const char* module_name = "";
    GameModuleInstanceId (*create_instance)() noexcept = nullptr;
    void (*destroy_instance)(GameModuleInstanceId instance) noexcept = nullptr;
    bool (*configure_session)(
        GameModuleInstanceId instance,
        const GameModuleHostContext& host,
        char* error_buf,
        std::size_t error_buf_cap) noexcept = nullptr;
};

using NaneGetGameModuleApiFn = const NaneGameModuleApi* (*)() noexcept;

template <typename GameClass>
class GameModuleRegistry final {
public:
    [[nodiscard]] GameModuleInstanceId create() noexcept {
        try {
            auto instance = std::make_unique<GameClass>();
            for (std::size_t i = 0U; i < slots_.size(); ++i) {
                if (!slots_[i]) {
                    slots_[i] = std::move(instance);
                    return static_cast<GameModuleInstanceId>(i + 1U);
                }
            }
            slots_.push_back(std::move(instance));
            return static_cast<GameModuleInstanceId>(slots_.size());
        } catch (...) {
            return 0U;
        }
    }

    [[nodiscard]] GameClass* find(
        const GameModuleInstanceId instance_id) noexcept {
        if (instance_id == 0U) {
            return nullptr;
        }
        const std::size_t index = static_cast<std::size_t>(instance_id - 1U);
        if (index >= slots_.size()) {
            return nullptr;
        }
        return slots_[index].get();
    }

    void destroy(const GameModuleInstanceId instance_id) noexcept {
        if (instance_id == 0U) {
            return;
        }
        const std::size_t index = static_cast<std::size_t>(instance_id - 1U);
        if (index < slots_.size()) {
            slots_[index].reset();
        }
    }

private:
    std::vector<std::unique_ptr<GameClass>> slots_{};
};

} // namespace nane

#if defined(_WIN32)
#define NANE_GAME_MODULE_EXPORT extern "C" __declspec(dllexport)
#else
#define NANE_GAME_MODULE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

#define NANE_DEFINE_GAME_MODULE(GameClass, ModuleNameLiteral)                  \
    namespace {                                                               \
    inline ::nane::GameModuleRegistry<GameClass>& nane_game_module_registry() { \
        static ::nane::GameModuleRegistry<GameClass> registry;                 \
        return registry;                                                      \
    }                                                                         \
    } /* namespace */                                                         \
    NANE_GAME_MODULE_EXPORT const ::nane::NaneGameModuleApi*                    \
    nane_get_game_module_api() noexcept {                                      \
        static const ::nane::NaneGameModuleApi api{                             \
            .api_version = ::nane::nane_game_module_api_version,                \
            .abi_stamp = ::nane::nane_current_module_abi_stamp(),               \
            .module_name = (ModuleNameLiteral),                               \
            .create_instance = +[]() noexcept -> ::nane::GameModuleInstanceId { \
                return nane_game_module_registry().create();                   \
            },                                                                \
            .destroy_instance = +[](const ::nane::GameModuleInstanceId id)     \
                                    noexcept {                                \
                nane_game_module_registry().destroy(id);                       \
            },                                                                \
            .configure_session = +[](const ::nane::GameModuleInstanceId id,    \
                                     const ::nane::GameModuleHostContext& host, \
                                     char* const error_buf,                   \
                                     const ::std::size_t error_buf_cap)       \
                                     noexcept -> bool {                       \
                const auto write_err =                                        \
                    [error_buf, error_buf_cap](const char* const msg) noexcept { \
                        if (error_buf == nullptr || error_buf_cap == 0U) {    \
                            return;                                           \
                        }                                                     \
                        const ::std::size_t len =                             \
                            msg != nullptr ? ::std::strlen(msg) : 0U;         \
                        const ::std::size_t copy_len =                        \
                            ::std::min(len, error_buf_cap - 1U);              \
                        if (copy_len > 0U) {                                  \
                            ::std::memcpy(error_buf, msg, copy_len);          \
                        }                                                     \
                        error_buf[copy_len] = '\0';                           \
                    };                                                        \
                write_err("");                                                \
                GameClass* const instance =                                   \
                    nane_game_module_registry().find(id);                      \
                if (instance == nullptr) {                                    \
                    write_err("Invalid project game module instance.");       \
                    return false;                                             \
                }                                                             \
                try {                                                         \
                    ::std::string local_err;                                  \
                    if (!instance->configure_module(host, local_err)) {       \
                        write_err(local_err.c_str());                         \
                        return false;                                         \
                    }                                                         \
                    return true;                                              \
                } catch (const ::std::exception& ex) {                        \
                    write_err(ex.what());                                     \
                    return false;                                             \
                } catch (...) {                                               \
                    write_err(                                                \
                        "Unknown exception while configuring game module.");  \
                    return false;                                             \
                }                                                             \
            },                                                                \
        };                                                                    \
        return &api;                                                          \
    }
