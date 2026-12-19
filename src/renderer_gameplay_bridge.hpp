#pragma once

#include "gameplay_session.hpp"
#include "renderer.hpp"

#include <algorithm>

namespace nane {

// The canvas metrics and the GPU texture must always refer to the same atlas.
// The host owns the project atlas across Play/Stop and gameplay session resets.
[[nodiscard]] inline bool configure_project_overlay_font(
    const std::filesystem::path& asset_root,
    std::optional<GameUiFontAtlas>& storage,
    GameplaySession& session,
    Renderer& renderer,
    std::string& error) {
    if (!asset_root.empty()) {
        const auto path = asset_root / "ui/game.nanefont.json";
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) {
            error = "Unable to inspect the project font: " + ec.message();
            return false;
        }
        if (exists && !load_game_ui_font_atlas_file(path, storage.emplace(), &error)) {
            return false;
        }
        if (!exists) storage.reset();
    } else {
        storage.reset();
    }
    const auto& font = storage ? *storage : default_game_ui_font_atlas();
    session.overlay_canvas().set_font_atlas(&font);
    renderer.set_game_ui_font_atlas(font);
    return true;
}

[[nodiscard]] inline SkeletalAssetProvider make_renderer_skeletal_provider(
    Renderer* const renderer) noexcept {
#if NANE_EDITOR_ENABLED
    if (renderer == nullptr) {
        return {};
    }
    return SkeletalAssetProvider{
        .asset_context = renderer,
        .pose_context = renderer,
        .find_skeleton = +[](const void* const ctx,
                             const std::string_view path) noexcept
                             -> const CookedSkeletonAsset* {
            return static_cast<const Renderer*>(ctx)->find_model_skeleton(path);
        },
        .find_animations = +[](const void* const ctx,
                               const std::string_view path) noexcept
                               -> const std::vector<AnimationClip>* {
            return static_cast<const Renderer*>(ctx)
                ->find_model_animations(path);
        },
        .submit_pose = +[](void* const ctx,
                           const SceneNodeId id,
                           const std::string_view path,
                           const std::span<const glm::mat4> skin) {
            static_cast<Renderer*>(ctx)->set_skinned_model_pose(id, path, skin);
        },
        .remove_pose = +[](void* const ctx,
                           const SceneNodeId id) noexcept {
            static_cast<Renderer*>(ctx)->remove_skinned_model_pose(id);
        },
    };
#else
    (void)renderer;
    return {};
#endif
}

[[nodiscard]] inline GameplayRendererBridge make_gameplay_renderer_bridge(
    Renderer& renderer) noexcept {
#if NANE_EDITOR_ENABLED
    return GameplayRendererBridge{
        .context = &renderer,
        .bounds_provider = ModelBoundsProvider{
            .context = &renderer,
            .query = +[](const void* const ctx,
                         const SceneNodeId id) noexcept
                         -> std::optional<Bounds> {
                return static_cast<const Renderer*>(ctx)
                    ->editor_node_bounds(id);
            },
        },
        .collision_provider = ModelCollisionProvider{
            .context = &renderer,
            .query = +[](const void* const ctx,
                         const std::string_view path) noexcept
                         -> const CookedModelCollision* {
                return static_cast<const Renderer*>(ctx)
                    ->editor_model_collision(path);
            },
        },
        .transform_sink = RuntimeTransformSink{
            .context = &renderer,
            .apply = +[](void* const ctx,
                         const SceneNodeId id,
                         const TransformRows rows) noexcept -> bool {
                return static_cast<Renderer*>(ctx)
                    ->set_runtime_transform(id, rows);
            },
        },
        .skeletal_provider = make_renderer_skeletal_provider(&renderer),
        .query_output_extent = +[](const void* const ctx) noexcept
                                   -> glm::uvec2 {
            const RenderExtent ext =
                static_cast<const Renderer*>(ctx)->output_extent();
            return glm::uvec2{
                std::max(1U, ext.width),
                std::max(1U, ext.height),
            };
        },
        .submit_overlay_vertices = +[](void* const ctx,
                                       const std::span<const GameUiVertex> verts) {
            static_cast<Renderer*>(ctx)->set_game_overlay_vertices(verts);
        },
        .clear_skinned_poses = +[](void* const ctx) noexcept {
            static_cast<Renderer*>(ctx)->clear_skinned_model_poses();
        },
        .set_vertical_fov_degrees = +[](void* const ctx,
                                        const float degrees) noexcept {
            static_cast<Renderer*>(ctx)->set_vertical_fov_degrees(degrees);
        },
        .set_camera_exposure_offset_ev = +[](void* const ctx,
                                             const float offset_ev) noexcept {
            static_cast<Renderer*>(ctx)->set_camera_exposure_offset_ev(offset_ev);
        },
        .set_camera_focus_state = +[](void* const ctx,
                                      const CameraFocusState& state) noexcept {
            static_cast<Renderer*>(ctx)->set_camera_focus_state(state);
        },
        .notify_camera_cut = +[](void* const ctx) noexcept {
            static_cast<Renderer*>(ctx)->notify_camera_cut();
        },
        .emit_particle_burst = +[](void* ctx, const ParticleLayer& layer, const glm::mat4& world) noexcept {
            return static_cast<Renderer*>(ctx)->emit_particle_burst(layer, world);
        },
        .clear_particle_bursts = +[](void* ctx) noexcept {
            static_cast<Renderer*>(ctx)->clear_particle_bursts();
        },
        .snow_height = +[](const void* ctx, glm::vec2 xz) noexcept {
            return static_cast<const Renderer*>(ctx)->snow_height(xz);
        },
        .press_snow = +[](void* ctx, glm::vec3 sole, glm::vec2 forward, float pressure) noexcept {
            return static_cast<Renderer*>(ctx)->press_snow(sole, forward, pressure);
        },
        .lighting_hour = +[](const void* ctx) noexcept -> double {
            return static_cast<const Renderer*>(ctx)->lighting_settings().hour;
        },
        .set_runtime_lights = +[](void* ctx, std::span<const RuntimePointLight> lights, float scale) noexcept {
            return static_cast<Renderer*>(ctx)->set_runtime_lights(lights, scale);
        },
        .precipitation = +[](const void* ctx) noexcept {
            const auto& weather = static_cast<const Renderer*>(ctx)->weather();
            return Precipitation{weather.snowfall(), weather.snow().blizzard, weather.rainfall()};
        },
        .set_surface_data = +[](void* ctx, SurfaceData map) noexcept {
            return static_cast<Renderer*>(ctx)->set_surface_data(map);
        },
        .set_snow_tile = +[](void* ctx, SnowTile tile) noexcept {
            return static_cast<Renderer*>(ctx)->set_snow_tile(tile);
        },
    };
#else
    (void)renderer;
    return {};
#endif
}

} // namespace nane
