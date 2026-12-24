#pragma once
#include "nane_vegetation.h"
#include "vegetation_wind.hpp"

#include "snow_surface.hpp"
#include "scene_draw_capacity.hpp"

#include "graphics_pipeline.hpp"

#include <deque>

#include "renderer.hpp"

#include "asset_preparation.hpp"
#include "camera_projection.hpp"
#include "cli_options.hpp"
#include "device_object.hpp"
#include "depth_prepass.hpp"
#include "lod_transition.hpp"
#include "frame_context.hpp"
#include "snow_mesher.hpp"
#include "fsr3_upscaler.hpp"
#include "exposure.hpp"
#include "fog.hpp"
#include "weather_presentation.hpp"
#include "ocean_spectrum.hpp"
#include "thunderstorm.hpp"
#include "color_grading.hpp"
#include "subsurface.hpp"
#include "gpu_buffer.hpp"
#include "gpu_texture.hpp"
#include "lighting.hpp"
#include "performance_metrics.hpp"
#include "runtime_scene.hpp"
#include "bounds_hierarchy.hpp"
#include "swapchain.hpp"
#include "upload_batch.hpp"
#include "vulkan_context.hpp"

#include <SDL3/SDL.h>

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#if NANE_EDITOR_ENABLED
#include "cooked_model_asset.hpp"
#include "cooked_texture_asset.hpp"
#include "game_overlay.hpp"
#include "particle_bursts.hpp"
#include "scene_document.hpp"
#include "skeletal_animation.hpp"
struct ImDrawData;
#endif

namespace nane {

class VulkanRenderer final {
public:
    bool overlay_picking = false;
    void (*draw_ui)(ImDrawData*, VkCommandBuffer, const VkRect2D*) = nullptr;
    void set_editor_ui_region(VkRect2D rect, bool visible) noexcept {
        if (visible && !editor_scene_visible_) invalidate_temporal_history();
        editor_scene_visible_ = visible;
        main_scene_rect_ = rect;
        ++main_ui_revision_;
    }
    VulkanRenderer() = default;
    explicit VulkanRenderer(SkyPanorama panorama) noexcept : sky_panorama_(std::move(panorama)) {}
    ~VulkanRenderer();

    VulkanRenderer(const VulkanRenderer&) = delete;
    VulkanRenderer& operator=(const VulkanRenderer&) = delete;

    void initialize(VulkanContext &context, SDL_Window *window,
                    VkPresentModeKHR preferred_present_mode, RunMode initial_mode,
                    std::uint32_t initial_instances, std::uint32_t initial_gpu_workload,
                    AntiAliasingSettings initial_anti_aliasing, bool enable_screenshot_capture,
                    bool enable_editor_output = false, bool enable_authored_scene = false,
                    LightingSettings lighting = {}, RenderFixture fixture = RenderFixture::none,
                    ModelVertexFormat model_vertices = ModelVertexFormat::automatic,
                    const std::filesystem::path& ocean_shader_directory = {}, bool cluster_lod = false,
                    std::uint32_t scene_draw_capacity = default_scene_draw_capacity,
                    MeshShaderMode mesh_shaders = MeshShaderMode::off,
                    const std::filesystem::path& surface_shader_directory = {},
                    const std::optional<SolarDay>& solar_day = {});
    void set_mesh_shader_drawing(bool enabled) noexcept { mesh_drawing_enabled_ = enabled; }
    [[nodiscard]] unsigned snow_grid_triangles() const noexcept { return snow_surface_.grid_triangles(); }
    [[nodiscard]] MeshShaderStats mesh_shader_stats() const noexcept {
        return {mesh_shader_mode_, mesh_draws_, mesh_terrain_draws_, mesh_shader_mode_ != MeshShaderMode::off && mesh_drawing_enabled_,
                use_tasks_ && mesh_draws_ != 0, static_batches_, static_groups_, hiz_dispatches_};
    }
    [[nodiscard]] ModelVertexFormat model_vertex_format_actual() const noexcept {
        return model_vertex_format_actual_;
    }
    [[nodiscard]] bool draw_frame(
        FrameTimings& timings,
        const glm::mat4& view_matrix, SpotShadowSelector spot_selector = {}
#if NANE_EDITOR_ENABLED
        ,
        ImDrawData* editor_draw_data = nullptr
#endif
    );
    void record_metrics(const FrameTimings& timings) noexcept {
        metrics_.record_frame(timings);
    }
    [[nodiscard]] const LightingSettings &lighting_settings() const noexcept {
        return lighting_settings_;
    }
    [[nodiscard]] const SolarOrbit& solar_orbit() const noexcept { return solar_orbit_; }
    [[nodiscard]] const LightingStatistics &lighting_statistics() const noexcept {
        return lighting_statistics_;
    }
    [[nodiscard]] bool set_runtime_lights(std::span<const RuntimePointLight> lights, float scale) noexcept;
    [[nodiscard]] bool set_surface_data(SurfaceData map) noexcept;
    [[nodiscard]] bool set_snow_tile(SnowTile tile) noexcept;
    [[nodiscard]] std::uint32_t local_light_count() const noexcept {
        return static_cast<std::uint32_t>(local_lights_.size());
    }
    [[nodiscard]] bool set_local_light_backend(LocalLightBackend backend) noexcept {
        if (backend != LocalLightBackend::off && backend != LocalLightBackend::forward &&
            backend != LocalLightBackend::clustered && backend != LocalLightBackend::automatic)
            return false;
        if (local_light_backend_ != backend) {
            if (backend == LocalLightBackend::off || local_light_backend_ == LocalLightBackend::off)
                gi_local_dirty_ = true;
            local_light_backend_ = backend;
            ++local_light_revision_;
            if (local_light_revision_ == 0U) ++local_light_revision_;
        }
        return true;
    }
    [[nodiscard]] LocalLightBackend local_light_backend() const noexcept {
        return local_light_backend_;
    }
    [[nodiscard]] LocalLightBackend local_light_backend_actual() const noexcept {
        if (local_light_backend_ == LocalLightBackend::off || local_lights_.empty())
            return LocalLightBackend::off;
        if (local_light_backend_ == LocalLightBackend::automatic)
            return local_lights_.size() >= 64U
                ? LocalLightBackend::clustered
                : LocalLightBackend::forward;
        return local_light_backend_;
    }
    [[nodiscard]] const LocalLightStatistics& local_light_statistics() const noexcept {
        return local_light_statistics_;
    }
    [[nodiscard]] bool gi_provisioned() const noexcept { return gi_provisioned_; }
    [[nodiscard]] bool background_gi_supported() const noexcept { return bg_gi_supported(); }
    [[nodiscard]] bool background_gi_enabled() const noexcept { return bg_gi_enabled(); }
    [[nodiscard]] bool background_clouds_enabled() const noexcept { return bg_cloud_enabled(); }
    [[nodiscard]] bool background_snow_enabled() const noexcept { return bg_snow_enabled(); }
    [[nodiscard]] std::uint32_t gpu_grass_instances() const noexcept { return gpu_grass_instances_; }
    [[nodiscard]] float gpu_grass_wind_seconds() const noexcept { return glm::abs(gpu_grass_wind_seconds_); }
    [[nodiscard]] bool set_lighting_settings(LightingSettings settings) noexcept;
    [[nodiscard]] ToneMapper tone_mapper() const noexcept { return tone_mapper_; }
    [[nodiscard]] DepthPrepass depth_prepass() const noexcept { return depth_prepass_; }
    [[nodiscard]] bool wireframe_supported() const noexcept {
#if NANE_EDITOR_ENABLED
        return authored_scene_enabled_ && context_ && context_->fill_mode_non_solid() && context_->independent_blend_enabled();
#else
        return false;
#endif
    }
    [[nodiscard]] bool wireframe() const noexcept { return wireframe_; }
    void set_studio_grid(float major_metres, float contact_radius) noexcept;
    [[nodiscard]] bool set_wireframe(bool enabled) noexcept {
        if (enabled && !wireframe_supported()) return false;
        if (wireframe_ != enabled) invalidate_temporal_history();
        wireframe_ = enabled;
        return true;
    }
    [[nodiscard]] DepthPrepass depth_prepass_actual() const noexcept {
        if (depth_prepass_ != DepthPrepass::automatic) {
            return depth_prepass_;
        }
        if (mode_ != RunMode::instancing && mode_ != RunMode::gpu_saturation) {
#if NANE_EDITOR_ENABLED
            if (authored_scene_enabled_ && !wireframe_ &&
                dense_foliage_prepass(foliage_card_instances_, is_msaa(anti_aliasing_.method)))
                return DepthPrepass::full;
#endif
            if (local_light_backend_actual() == LocalLightBackend::clustered
#if NANE_EDITOR_ENABLED
                && (!authored_scene_enabled_ ||
                    (visibility_statistics_.submitted > 0U &&
                     visibility_statistics_.triangles <= 2'000'000ULL &&
                     static_cast<std::uint64_t>(alpha_masked_model_instances_) * 2ULL <=
                         total_model_instances_))
#endif
            ) {
                return DepthPrepass::full;
            }
        }
        return DepthPrepass::off;
    }
    [[nodiscard]] LodFadePattern lod_fade_pattern() const noexcept { return lod_fade_pattern_; }
    [[nodiscard]] float lod_fade_seconds() const noexcept { return lod_fade_seconds_; }
    [[nodiscard]] LodFadePattern lod_fade_actual() const noexcept {
#if NANE_EDITOR_ENABLED
        return authored_scene_enabled_ && !cluster_only_scene_ && mode_ != RunMode::instancing && visibility_settings_.lod
            ? lod_fade_pattern_ : LodFadePattern::off;
#else
        return LodFadePattern::off;
#endif
    }
    [[nodiscard]] bool set_lod_fade(LodFadePattern pattern, float seconds) noexcept;
    [[nodiscard]] HairRenderSettings hair_render_settings() const noexcept { return hair_render_settings_; }
    [[nodiscard]] bool set_hair_render_settings(HairRenderSettings settings) noexcept;
    [[nodiscard]] HairDrawStats hair_draw_stats() const noexcept { return hair_draw_stats_; }
    [[nodiscard]] bool set_depth_prepass(
        DepthPrepass mode, bool explicit_override = true) noexcept {
        if (mode != DepthPrepass::off && mode != DepthPrepass::partial &&
            mode != DepthPrepass::full && mode != DepthPrepass::automatic) return false;
        // Retain the original off + no override calling convention for hosts.
        depth_prepass_ = mode == DepthPrepass::off && !explicit_override ? DepthPrepass::automatic : mode;
        return true;
    }
    // Display mapping runs after temporal reconstruction, so switching it does
    // not invalidate scene-linear history or touch any in-flight resources.
    [[nodiscard]] bool set_tone_mapper(ToneMapper mapper) noexcept {
        if (mapper != ToneMapper::reinhard && mapper != ToneMapper::gt7) return false;
        tone_mapper_ = mapper;
        return true;
    }
    [[nodiscard]] const ExposureSettings& exposure_settings() const noexcept {
        return exposure_settings_;
    }
    [[nodiscard]] bool set_exposure_settings(ExposureSettings settings) noexcept {
        if (!valid_exposure_settings(settings)) return false;
        if (exposure_settings_ == settings) return true;
        exposure_settings_ = settings;
        exposure_reset_pending_ = true;
        return true;
    }
    [[nodiscard]] ExposureMode exposure_mode_actual() const noexcept {
        return lighting_settings_.dynamic && mode_ != RunMode::instancing
            ? exposure_settings_.mode : ExposureMode::fixed;
    }
    [[nodiscard]] const ExposureGpuReadback& exposure_state() const noexcept {
        return exposure_readback_;
    }
    void request_exposure_reset() noexcept { exposure_reset_pending_ = true; }
    void set_vertical_fov_degrees(const float degrees) noexcept {
        vertical_fov_degrees_ = std::isfinite(degrees)
            ? std::clamp(degrees, minimum_camera_vertical_fov, maximum_camera_vertical_fov)
            : camera_vertical_fov;
    }
    [[nodiscard]] float vertical_fov_degrees() const noexcept {
        return vertical_fov_degrees_;
    }
    void set_camera_exposure_offset_ev(const float offset_ev) noexcept {
        camera_exposure_offset_ev_ = std::isfinite(offset_ev)
            ? std::clamp(offset_ev, -24.0F, 24.0F)
            : 0.0F;
    }
    [[nodiscard]] float camera_exposure_offset_ev() const noexcept {
        return camera_exposure_offset_ev_;
    }
    void set_camera_focus_state(const CameraFocusState& state) noexcept {
        camera_focus_state_ = state;
    }
    [[nodiscard]] const CameraFocusState& camera_focus_state() const noexcept {
        return camera_focus_state_;
    }
    void notify_camera_cut() noexcept {
        invalidate_temporal_history();
        exposure_reset_pending_ = true;
        lighting_shadow_initialized_ = false;
#if NANE_EDITOR_ENABLED
        shadow_dirty_ = true;
#endif
    }
    [[nodiscard]] ColorGrading color_grading() const noexcept {
        return color_grading_;
    }
    [[nodiscard]] ColorGrading color_grading_actual() const noexcept {
        return lighting_settings_.dynamic && mode_ != RunMode::instancing
            ? color_grading_ : ColorGrading::off;
    }
    [[nodiscard]] ColorGradingLutSize color_grading_lut_size() const noexcept {
        return color_grading_lut_size_;
    }
    [[nodiscard]] bool set_color_grading(
        ColorGrading grading,
        ColorGradingLutSize size) noexcept {
        if ((grading != ColorGrading::off && grading != ColorGrading::trilinear &&
             grading != ColorGrading::tetrahedral) ||
            (size != ColorGradingLutSize::size_32 &&
             size != ColorGradingLutSize::size_64)) return false;
        if (color_grading_ == grading && color_grading_lut_size_ == size) return true;
        color_grading_ = grading;
        color_grading_lut_size_ = size;
        return true;
    }
    [[nodiscard]] bool set_subsurface_mode(SubsurfaceMode mode) noexcept;
    [[nodiscard]] SubsurfaceMode subsurface_mode() const noexcept {
        return subsurface_mode_;
    }
    [[nodiscard]] SubsurfaceMode subsurface_mode_actual() const noexcept {
        return subsurface_mode_ == SubsurfaceMode::full_resolution &&
                   subsurface_resources_provisioned_ &&
                   mode_ != RunMode::instancing
            ? SubsurfaceMode::full_resolution
            : SubsurfaceMode::off;
    }
    [[nodiscard]] bool subsurface_resources_provisioned() const noexcept {
        return subsurface_resources_provisioned_;
    }
    [[nodiscard]] std::uint64_t subsurface_resident_bytes() const noexcept;
    [[nodiscard]] std::uint32_t subsurface_active_material_count() const noexcept;
    [[nodiscard]] std::uint32_t shadow_resolution() const noexcept { return shadow_map_.width(); }
    [[nodiscard]] std::string_view shadow_depth_format() const noexcept {
        return shadow_map_format_ == VK_FORMAT_D32_SFLOAT ? "d32"
             : shadow_map_format_ == VK_FORMAT_D16_UNORM ? "d16" : "unavailable";
    }
    [[nodiscard]] bool shadow_linear_filter() const noexcept { return shadow_map_linear_; }
    [[nodiscard]] bool supports_shadow_resolution(std::uint32_t resolution) const noexcept {
        return valid_shadow_resolution(resolution) && resolution <= max_shadow_resolution_;
    }
    void set_lighting_paused(bool paused) noexcept { lighting_paused_ = paused; }
    void request_resize() noexcept { resize_requested_ = true; }
    void toggle_vsync();
    void set_present_mode(PresentPreference preference);
    void set_vsync(bool enabled);
    void reset_metrics() noexcept { metrics_.reset(); }
    void print_metrics() const;
    void set_mode(RunMode mode) noexcept;
    void set_instance_count(std::uint32_t count) noexcept;
    void set_gpu_workload_iterations(std::uint32_t iterations) noexcept;
    void adjust_load(int direction) noexcept;
    void cycle_anti_aliasing();
    [[nodiscard]] bool set_anti_aliasing(AntiAliasingMethod method) noexcept;
    [[nodiscard]] bool set_smaa_mode(SmaaMode mode) noexcept;
    void set_vegetation_aa(bool enabled) noexcept { vegetation_aa_enabled_ = enabled; }
    [[nodiscard]] bool vegetation_aa_enabled() const noexcept { return vegetation_aa_enabled_; }
    [[nodiscard]] bool vegetation_aa_active() const noexcept;
    [[nodiscard]] bool set_motion_blur_settings(
        MotionBlurSettings settings) noexcept;
    [[nodiscard]] bool set_fog_settings(const FogSettings& settings) noexcept;
    [[nodiscard]] const FogSettings& fog_settings() const noexcept { return fog_settings_; }
    [[nodiscard]] bool bloom_enabled() const noexcept { return bloom_enabled_; }
    [[nodiscard]] bool set_bloom_enabled(bool enabled) noexcept {
        if (enabled && !lens_supported_) return false;
        bloom_enabled_ = enabled;
        return true;
    }
    void bind_project_services(NaneServices services) noexcept {
        weather_ = WeatherSystem(services);
        thunderstorm_ = Thunderstorm(services);
        vegetation_ = nane_service<NaneVegetationV1>(services, "nane.vegetation");
    }
    void reset_weather(const WeatherSettings& weather) noexcept {
        weather_.reset(weather);
        displayed_weather_ = {};
        ocean_time_seconds_ = ocean_phase_seconds_ = 0;
        ocean_spectra_ = {};
        thunderstorm_.reset();
    }
    void set_weather_paused(bool paused) noexcept {
        if (paused && !weather_.paused()) thunderstorm_.reset();
        weather_.set_paused(paused);
    }
    Thunderstorm& thunderstorm() noexcept { return thunderstorm_; }
    const Thunderstorm& thunderstorm() const noexcept { return thunderstorm_; }
    const StormSettings& current_storm() const noexcept { return weather_.storm(); }
    void set_ocean_surface(const OceanSettings& ocean) noexcept;
    [[nodiscard]] WaterSoundMix water_sound(glm::vec3 listener) const noexcept;
    const WeatherSystem& weather() const noexcept { return weather_; }
    bool snow_active() const noexcept { return fog_supported_ && mode_ != RunMode::instancing && displayed_weather_.snowfall > 0; }
    bool rain_active() const noexcept { return fog_supported_ && mode_ != RunMode::instancing && weather_.rainfall() > 0; }
    bool rain_sheltered() const noexcept { return rain_sheltered_; }
    void update_baked_probe_volume(const SceneDocument& scene);
    void update_rain_shelters(const SceneDocument& scene, glm::vec3 camera);
    void set_weather(const WeatherSettings& weather) noexcept { weather_.set(weather); }
    [[nodiscard]] const CloudSettings& current_clouds() const noexcept { return weather_.clouds(); }
    [[nodiscard]] bool clouds_active() const noexcept {
        const auto& clouds = weather_.clouds();
        return clouds.enabled && clouds.coverage > 0 && clouds.density > 0 && fog_supported_ &&
            mode_ != RunMode::instancing;
    }
    [[nodiscard]] bool fog_supported() const noexcept { return fog_supported_; }
    [[nodiscard]] bool fog_active() const noexcept {
        const auto& fog = displayed_weather_.fog;
        return fog_supported_ && fog.enabled && fog.density > 0.F && fog.maximum_opacity > 0.F &&
            mode_ != RunMode::instancing;
    }
    [[nodiscard]] MotionBlurSettings motion_blur_settings() const noexcept {
        return motion_blur_settings_;
    }
    [[nodiscard]] MotionBlurMode motion_blur_mode_actual() const noexcept {
        return mode_ == RunMode::instancing
            ? MotionBlurMode::off : motion_blur_settings_.mode;
    }
    void adjust_anti_aliasing_quality(int direction) noexcept;
    [[nodiscard]] bool request_screenshot() noexcept;
    [[nodiscard]] std::optional<ScreenshotCapture>
        take_completed_screenshot() noexcept;
    void shutdown() noexcept;

    [[nodiscard]] const Swapchain& swapchain() const noexcept {
        return swapchain_;
    }
    [[nodiscard]] PerformanceSnapshot metrics_snapshot(
        bool include_percentile = true) const noexcept {
        return metrics_.snapshot(include_percentile);
    }
    [[nodiscard]] RunMode mode() const noexcept { return mode_; }
    [[nodiscard]] std::uint32_t instance_count() const noexcept;
    [[nodiscard]] std::uint64_t triangle_count() const noexcept;
    [[nodiscard]] std::uint32_t gpu_workload_iterations() const noexcept {
        return gpu_workload_iterations_;
    }
    [[nodiscard]] AntiAliasingSettings anti_aliasing() const noexcept {
        return anti_aliasing_;
    }
    [[nodiscard]] AntiAliasingMethod anti_aliasing_requested_method() const noexcept {
        return anti_aliasing_requested_method_;
    }
    [[nodiscard]] bool supports_msaa(AntiAliasingMethod method) const noexcept;
    [[nodiscard]] std::uint32_t anti_aliasing_sample_count_actual() const noexcept {
        return anti_aliasing_sample_count(anti_aliasing_.method);
    }
    [[nodiscard]] std::uint64_t msaa_resident_bytes() const noexcept;
    [[nodiscard]] std::uint64_t smaa_history_resident_bytes() const noexcept {
        const VkExtent2D extent = scene_output_extent();
        return static_cast<std::uint64_t>(extent.width) * extent.height * 8U *
            max_frames_in_flight;
    }
    [[nodiscard]] bool smaa_history_valid() const noexcept {
        return is_temporal_smaa(anti_aliasing_) && smaa_t2x_history_valid_;
    }
    [[nodiscard]] std::uint32_t smaa_temporal_phase() const noexcept {
        return smaa_t2x_phase_;
    }
    [[nodiscard]] VkExtent2D msaa_target_extent() const noexcept;
    [[nodiscard]] std::string_view msaa_depth_format_name() const noexcept;
    [[nodiscard]] VkExtent2D render_extent() const noexcept {
        return current_render_extent_.width > 0U &&
                current_render_extent_.height > 0U
            ? current_render_extent_
            : scene_output_extent();
    }
    [[nodiscard]] VkExtent2D output_extent() const noexcept {
        return scene_output_extent();
    }
#if NANE_EDITOR_ENABLED
    void set_game_overlay_vertices(std::span<const GameUiVertex> vertices);
    void set_game_ui_font_atlas(const GameUiFontAtlas& atlas);
#endif
    [[nodiscard]] bool fsr3_available() const noexcept {
        return fsr3_upscaler_.available();
    }
    [[nodiscard]] std::string_view fsr3_version() const noexcept {
        return fsr3_upscaler_.version();
    }
    [[nodiscard]] std::string_view anti_aliasing_quality_name() const noexcept {
        if (anti_aliasing_.method == AntiAliasingMethod::smaa) {
            return to_string(anti_aliasing_.smaa_quality);
        }
        if (anti_aliasing_.method == AntiAliasingMethod::fsr3) {
            return to_string(anti_aliasing_.fsr3_quality);
        }
        if (anti_aliasing_.method == AntiAliasingMethod::msaa2x) return "2x";
        if (anti_aliasing_.method == AntiAliasingMethod::msaa4x) return "4x";
        return "n/a";
    }
    [[nodiscard]] std::uint32_t max_instance_capacity() const noexcept {
        return max_instance_capacity_;
    }
    [[nodiscard]] static constexpr std::uint32_t
        max_gpu_workload_iterations() noexcept {
        return 4096U;
    }
    [[nodiscard]] bool screenshot_supported() const noexcept {
        return swapchain_.screenshot_supported();
    }
    [[nodiscard]] bool screenshot_pending() const noexcept {
        return screenshot_requested_ || screenshot_in_flight_;
    }
    [[nodiscard]] bool initialized() const noexcept {
        return context_ != nullptr;
    }
#if NANE_EDITOR_ENABLED
    [[nodiscard]] bool prepare_editor_model(
        const std::filesystem::path& asset_root,
        std::string_view relative_path,
        SceneTransform& recommended_transform,
        std::string& error);
    void enable_async_assets();
    void set_texture_budget(std::uint32_t mib);
    bool weighted_transparency_active() const noexcept { return wboit_last_frame_; }
    VkDeviceSize texture_budget() const noexcept { return texture_budget_; }
    std::uint64_t texture_evictions() const noexcept { return texture_evictions_; }
    std::uint64_t reduced_textures() const noexcept { return reduced_textures_; }
    void set_weighted_transparency(bool enabled) noexcept { use_wboit_ = enabled; }
    // Pump only at the resource/frame boundary, before building draw packets.
    [[nodiscard]] bool poll_assets();
    [[nodiscard]] bool assets_pending() const noexcept {
        return asset_requests_pending_ > 0;
    }
    [[nodiscard]] std::size_t upload_high_water() const noexcept {
        return asset_upload_.high_water();
    }
    [[nodiscard]] bool spom_supported() const noexcept {
        return authored_scene_enabled_;
    }
    [[nodiscard]] std::uint32_t spom_material_count() const noexcept {
        return spom_material_count_;
    }
    [[nodiscard]] bool update_editor_scene(
        const SceneRenderView& view,
        const std::filesystem::path& asset_root,
        std::string& error);
    [[nodiscard]] bool set_runtime_transform(SceneNodeId id, TransformRows transform) noexcept;
    [[nodiscard]] bool emit_particle_burst(const ParticleLayer& layer, const glm::mat4& world) noexcept {
        return authored_scene_enabled_ && fog_supported_ && mode_ == RunMode::scene && particle_bursts_.emit(layer, world);
    }
    std::optional<float> snow_height(glm::vec2 xz) const noexcept { return snow_surface_.height(xz); }
    bool press_snow(glm::vec3 sole, glm::vec2 forward, float pressure) noexcept {
        const bool changed = snow_surface_.press(sole, forward, pressure);
        shadow_dirty_ |= changed;
        return changed;
    }
    void clear_snow_tracks() noexcept { snow_surface_.reset(); shadow_dirty_ |= snow_surface_.enabled(); }
    void clear_particle_bursts() noexcept { particle_bursts_.clear(); }
    void set_visibility_settings(VisibilitySettings settings) noexcept;
    [[nodiscard]] const VisibilitySettings &visibility_settings() const noexcept {
        return visibility_settings_;
    }
    [[nodiscard]] bool gpu_visibility_active() const noexcept {
        return gpu_visibility_active_ && mode_ != RunMode::instancing;
    }
    [[nodiscard]] bool cluster_lod_supported() const noexcept;
    [[nodiscard]] bool cluster_lod_enabled() const noexcept { return cluster_lod_enabled_; }
    [[nodiscard]] bool set_cluster_lod(bool enabled);
    [[nodiscard]] bool gpu_visibility_available() const noexcept {
        return visibility_pipeline_.get() != VK_NULL_HANDLE;
    }
    [[nodiscard]] const char *visibility_backend() const noexcept {
        if (mode_ == RunMode::instancing) {
            return "direct";
        }
        return gpu_visibility_active_ ? (gpu_visibility_bypassed_ ? "direct" : "gpu") : "cpu";
    }
    [[nodiscard]] const char *cpu_culling_path() const noexcept {
        if (mode_ == RunMode::instancing || gpu_visibility_active_ ||
            scene_metadata_.empty() || !visibility_settings_.frustum) return "off";
        return bounds_hierarchy_active_ ? "hierarchy" : "linear";
    }
    [[nodiscard]] bool coarse_depth_order_active() const noexcept {
        return visibility_settings_.coarse_front_to_back && mode_ != RunMode::instancing &&
            (!gpu_visibility_active_ ||
             (!gpu_visibility_bypassed_ && !visibility_commands_.empty() &&
              visibility_groups_.size() <= max_shadow_draw_groups)) &&
            !scene_metadata_.empty();
    }
    [[nodiscard]] unsigned terrain_lod() const noexcept {
        return terrain_lod_;
    }
    [[nodiscard]] const VisibilityStatistics &visibility_statistics() const noexcept {
        return visibility_statistics_;
    }
    [[nodiscard]] std::uint32_t weather_rejected() const noexcept { return weather_rejected_; }
    [[nodiscard]] bool apply_editor_material(
        std::string_view material_relative_path,
        PbrMaterial material,
        MaterialTessellation tessellation,
        std::optional<std::uint32_t> coverage = std::nullopt) noexcept;
    void invalidate_editor_scene() noexcept;
    void reset_editor_asset_cache(bool keep_textures = false);
    // Preview studios own the scene and submit on this thread. CPU decoding and
    // LOD preparation can finish on a worker before replacing the resident model.
    [[nodiscard]] bool replace_editor_preview_model(const PreparedModel& prepared, std::string& error);
    [[nodiscard]] bool prepare_editor_viewport(VkExtent2D extent);
    [[nodiscard]] VkImageView editor_viewport_image_view() const noexcept {
        return editor_viewport_.color.view();
    }
    [[nodiscard]] VkExtent2D editor_viewport_extent() const noexcept {
        return VkExtent2D{
            editor_viewport_.color.width(),
            editor_viewport_.color.height(),
        };
    }
    [[nodiscard]] std::uint64_t editor_viewport_generation() const noexcept {
        return editor_viewport_generation_;
    }
    void set_editor_selection(const SceneDocument& scene, ScenePick active, std::span<const SceneNodeId> others);
    [[nodiscard]] bool request_viewport_pick(const ViewportPick& pick) noexcept;
    [[nodiscard]] std::optional<ViewportPick> take_viewport_pick() noexcept;
    [[nodiscard]] ScenePick pick_editor_instance(
        glm::vec3 ray_origin, glm::vec3 ray_direction, SceneNodeId restrict_to = {}) const noexcept;
    [[nodiscard]] std::optional<SceneNodeId> pick_editor_scene(
        glm::vec3 ray_origin,
        glm::vec3 ray_direction) const noexcept;
    [[nodiscard]] std::optional<Bounds> editor_node_bounds(
        SceneNodeId id, PlacementId placement = 0) const noexcept;
    [[nodiscard]] const CookedModelCollision* editor_model_collision(
        std::string_view relative_path) const noexcept;
    [[nodiscard]] const CookedSkeletonAsset* find_model_skeleton(
        std::string_view relative_path) const noexcept;
    [[nodiscard]] const std::vector<AnimationClip>* find_model_animations(
        std::string_view relative_path) const noexcept;
    void set_skinned_model_pose(
        SceneNodeId node_id,
        std::string_view asset_relative_path,
        std::span<const glm::mat4> skin_matrices);
    void remove_skinned_model_pose(SceneNodeId node_id) noexcept;
    void clear_skinned_model_poses() noexcept;
    [[nodiscard]] std::uint32_t skinning_active_node_count() const noexcept {
        return static_cast<std::uint32_t>(skinned_node_slots_.size());
    }
    [[nodiscard]] std::size_t resident_editor_model_count() const noexcept {
        return editor_model_assets_.size();
    }
    [[nodiscard]] std::size_t resident_editor_texture_count() const noexcept {
        return editor_texture_assets_.size();
    }
    [[nodiscard]] VkDeviceSize editor_model_gpu_bytes() const noexcept {
        return editor_model_gpu_bytes_ + meshlet_gpu_bytes_;
    }
    [[nodiscard]] VkDeviceSize editor_texture_gpu_bytes() const noexcept {
        return editor_texture_gpu_bytes_;
    }
    using RenderedNodeDiagnostics = Renderer::RenderedNodeDiagnostics;
    [[nodiscard]] std::vector<Renderer::ModelLodDraw> visible_model_lods(bool skinned_only) const;
    [[nodiscard]] RenderedNodeDiagnostics inspect_rendered_node(SceneNodeId id) const noexcept;
    [[nodiscard]] std::uint64_t runtime_transform_revision() const noexcept {
        return runtime_transforms_.revision();
    }
    [[nodiscard]] std::uint64_t skinned_draw_revision() const noexcept {
        return skinned_draw_revision_;
    }
    [[nodiscard]] std::uint64_t gpu_scene_revision() const noexcept {
        return gpu_scene_revision_;
    }
    void snap_runtime_transforms() noexcept {
        runtime_transforms_.snap_history();
        prev_committed_runtime_revision_ = 0U;
    }
    [[nodiscard]] bool editor_scene_needs_sync() const noexcept {
        return editor_scene_revision_ == 0U;
    }
    [[nodiscard]] std::uint64_t swapchain_generation() const noexcept {
        return swapchain_generation_;
    }
#endif

private:
    struct AntiAliasingFrameResources {
        struct MsaaTargets {
            GpuTexture selection_mask{};
            GpuTexture color{};
            GpuTexture depth{};
            VkImageLayout color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkImageLayout depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        };
        GpuTexture color{};
        GpuTexture subsurface_base{};
        GpuTexture subsurface_ping{};
        GpuTexture motion_vectors{};
        GpuTexture lens_target{};
        VkImageLayout lens_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkDescriptorSet lens_set = VK_NULL_HANDLE;
        bool lens_swapped = false;
        bool effects_open = false;
        GpuBuffer precipitation{};
        std::uint32_t bound_cloud_density_slot = 0U;
        std::uint32_t bound_cloud_shadow_slot = 0U;
        void swap_lens() noexcept {
            std::swap(color, lens_target);
            std::swap(color_layout, lens_layout);
            std::swap(descriptor_set, lens_set);
            lens_swapped = !lens_swapped;
        }
        GpuTexture depth_attachment{};
        GpuTexture smaa_edges{};
        GpuTexture post_stencil{};
        GpuTexture smaa_weights{};
        GpuTexture fsr_output{};
        GpuTexture motion_tile_max{};
        GpuTexture motion_neighbor_max{};
        MsaaTargets msaa{};
        VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
        VkDescriptorSet fog_set = VK_NULL_HANDLE;
        VkDescriptorSet subsurface_horizontal_set = VK_NULL_HANDLE;
        VkDescriptorSet subsurface_vertical_set = VK_NULL_HANDLE;
        VkImageLayout color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout subsurface_base_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout subsurface_ping_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout motion_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout depth_attachment_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout edges_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout weights_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout fsr_output_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout motion_tile_max_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout motion_neighbor_max_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };
#if NANE_EDITOR_ENABLED
    struct EditorViewportResources {
        GpuTexture selection_mask{};
        GpuTexture color{};
        GpuTexture depth{};
        VkImageLayout color_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    struct JointBounds {
        std::uint32_t joint;
        Bounds bounds;
    };
    struct EditorModelSubmesh {
        std::uint32_t coverage = 0U;
        bool emissive = false;
        std::uint64_t weather_cells = ~std::uint64_t{};
        std::string material_relative_path{};
        PbrMaterial material{};
        VkDescriptorSet material_descriptor_set = VK_NULL_HANDLE;
        MaterialTessellation tessellation{};
        glm::vec4 spom_uv_bounds{0, 0, 1, 1};
        std::uint32_t first_index = 0U;
        std::uint32_t index_count = 0U;
        std::uint32_t spot_first = 0U, spot_count = 0U;
        bool closed_shadow_shell = false;
        bool default_bindings = false;
        std::array<unsigned,4> sampled_maps{};
        unsigned material_record = 0;
        // Rest-pose center and radius for distance LOD, independent of animated culling bounds.
        glm::vec4 lod_sphere{};
        // Positive radius for source parts, negative for the single far shell.
        glm::vec4 impostor_sphere{};
        ImpostorType impostor_type = ImpostorType::off;
        float impostor_diameter_scale = 1.F;
        std::optional<Bounds> geometry_bounds{};
        std::vector<JointBounds> joint_bounds{};
        std::array<std::uint32_t, model_lod_count> lod_vertex_end{};
        std::uint32_t gi_first = 0, gi_count = 0, gi_coarse_count = 0;
        glm::vec3 gi_albedo{1};
        TextureAlphaDistribution gi_alpha{};
        std::array<std::uint32_t, model_lod_count> lod_first{};
        std::array<std::uint32_t, model_lod_count> lod_count{};
        std::array<float, model_lod_count> lod_error{};
        MeshletLods meshlet_lods{};
        std::vector<ClusterLodNode> clusters{};
    };

    [[nodiscard]] static std::size_t spot_index_budget(const CookedModelAsset& model) noexcept {
        return std::min<std::size_t>(65536,model.indices.size()/5);
    }
    struct EditorModelAsset {
        ImpostorType preferred_impostor = ImpostorType::off;
        bool active_card = false;
        std::string relative_path{};
        bool detail_aa = false;
        bool skinned_lods = false;
        TressFxStrands tressfx{};
        GpuBuffer fiber_index_buffer{};
        std::uint32_t fiber_first_index = 0;
        std::vector<CookedCollisionBox> occlusion_boxes{};
        GpuBuffer vertex_buffer{};
        GpuBuffer index_buffer{};
        GpuBuffer meshlet_buffer{};
        VkDeviceAddress meshlet_address = 0, vertex_address = 0;
        bool meshlet_terrain = false;
        GpuBuffer skin_vertex_buffer{};
        VkDescriptorSet skin_asset_set = VK_NULL_HANDLE;
        CookedSkeletonAsset skeleton{};
        std::vector<CookedAnimationReference> animation_refs{};
        std::vector<AnimationClip> animations{};
        std::vector<EditorModelSubmesh> submeshes{};
        SceneTransform recommended_transform{};
        CookedModelCollision collision{};
        VkDeviceSize gpu_bytes = 0U;
        std::uint32_t vertex_count = 0U;
        Bounds bounds{};
        WindBounds wind{};
        bool ready = true;

        [[nodiscard]] bool is_skinned() const noexcept {
            return !skeleton.empty() &&
                   skin_vertex_buffer.handle() != VK_NULL_HANDLE &&
                   vertex_count > 0U;
        }
    };

    // Values are shared with fragment specialization constant 9.
    enum class OpaqueSurface : std::uint8_t { generic = 0, standard = 1, skin = 2, foliage = 3 };

    struct EditorModelDraw {
        bool mesh_shader_eligible = false;
        std::uint32_t coverage = 0U;
        VkDescriptorSet material_descriptor_set = VK_NULL_HANDLE;
        MaterialTessellation tessellation{};
        glm::vec4 spom_uv_bounds{0, 0, 1, 1};
        std::uint32_t asset_index = 0U;
        std::uint32_t first_index = 0U;
        std::uint32_t index_count = 0U;
        std::uint32_t first_instance = 0U;
        std::uint32_t instance_count = 0U;
        std::uint32_t submesh_index = 0U;
        SceneNodeId node_id{};
        std::int32_t vertex_offset = 0;
        bool uses_skinned_pool = false;
        bool static_caster = false;
        OpaqueSurface opaque_surface = OpaqueSurface::generic;
        std::uint8_t lod = 0;
    };
    [[nodiscard]] static bool weather_eligible(const EditorModelDraw& draw,
                                               const EditorModelSubmesh& mesh) noexcept;
    void push_spom(VkCommandBuffer command, const EditorModelDraw& draw) const;
    bool record_tressfx_fibers(VkCommandBuffer command, GraphicsPipeline& pipeline,
                               const EditorModelDraw& draw, VkExtent2D extent, float distance_sq);
    void rebuild_editor_model_draw_orders();
    [[nodiscard]] bool use_fast_outdoor_lighting() const noexcept;
    [[nodiscard]] GraphicsPipeline* model_geometry_pipeline(
        GraphicsPipeline* ordinary, const EditorModelDraw& draw) const;
    void define_wireframe_pipeline(const VkGraphicsPipelineCreateInfo& source, GraphicsPipeline& ordinary,
                                   VkShaderModule fragment, VkShaderModule edge_vertex, bool model);

    struct EditorTextureAsset {
        glm::vec3 average_linear{1};
        TextureAlphaDistribution alpha_distribution{};
        std::string relative_path{};
        GpuTexture texture{};
        CookedTextureSemantic semantic =
            CookedTextureSemantic::unspecified;
        CookedTextureColorSpace color_space =
            CookedTextureColorSpace::unspecified;
        VkDeviceSize gpu_bytes = 0U;
        bool impostor = false;
    };
#endif

    void create_lighting_resources();
    void create_lighting_descriptor_layout();
    void create_lighting_pipelines();
    void destroy_lighting() noexcept;
    void create_spot_shadows();
    void create_spot_depth_pipeline();
    bool has_shadow_spots_ = false;
    void record_spot_shadow(VkCommandBuffer command, FrameContext& frame, unsigned timestamp);
    std::unique_ptr<SpotShadowPipeline> spot_shadow_;
    void prepare_lighting(FrameContext &frame, const glm::mat4 &view, VkExtent2D extent,
                          SpotShadowSelector spot_selector);
    void record_voxel_geometry(VkCommandBuffer command, FrameContext &frame, bool on_bg_compute = false);
    void record_voxel_light(VkCommandBuffer command, FrameContext &frame, bool on_bg_compute = false);
    [[nodiscard]] bool bg_gi_supported() const noexcept {
        return gi_provisioned_ && context_ && context_->compute_queue() != VK_NULL_HANDLE &&
               bg_gi_.cmd != VK_NULL_HANDLE;
    }
    [[nodiscard]] bool bg_gi_enabled() const noexcept {
        return bg_gi_supported() && lighting_settings_.background_gi;
    }
    void sync_bg_gi_mode();
    [[nodiscard]] bool bg_cloud_supported() const noexcept {
        return context_ && context_->compute_queue() != VK_NULL_HANDLE &&
               bg_cloud_.cmd != VK_NULL_HANDLE;
    }
    [[nodiscard]] bool bg_cloud_enabled() const noexcept {
        return bg_cloud_supported() && lighting_settings_.background_clouds;
    }
    [[nodiscard]] bool bg_snow_supported() const noexcept;
    [[nodiscard]] bool bg_snow_enabled() const noexcept {
        return bg_snow_supported() && lighting_settings_.background_snow;
    }
    void poll_bg_cloud(bool wait);
    void wait_bg_cloud_idle();
    void sync_bg_cloud_mode();
    void sync_bg_snow_mode();
    void sync_frame_cloud_descriptors(FrameContext& frame, std::size_t frame_index);
    void dispatch_bg_cloud_if_ready(const LightingUniforms& target_u, glm::vec2 target_tile_origin);
    void poll_bg_gi(bool wait);
    void wait_bg_gi_idle();
    void sync_frame_gi_probe_descriptor(FrameContext& frame);
    void dispatch_bg_gi_if_ready(const FrameContext& frame);
    void start_voxel_job(unsigned cascade);
    void prepare_voxel_batch(FrameContext &frame);
    void prepare_voxel_cascades(FrameContext &frame, glm::vec3 camera, double dt);
    [[nodiscard]] static std::uint32_t gi_coarse_indices(const CookedModelAsset &model,
                                                         const CookedModelSubmesh &part) noexcept {
        // Reuse the cooked canopy and trunk silhouettes when the voxel footprint grows.
        const auto count = part.lod_count.back();
        return model.vegetation && count <= part.index_count / 4 ? count : 0U;
    }
    void snapshot_voxel_scene();
    [[nodiscard]] std::uint32_t append_gi_triangles(std::span<const GiTriangle> triangles);
    void ensure_gi_triangle_capacity(std::uint64_t required);
    [[nodiscard]] std::size_t gi_model_upload_bytes(const PreparedModel &model);
    void create_frame_contexts();
    void prepare_scene_packet(const glm::mat4 &view_projection, glm::vec3 camera,
                              VkExtent2D extent);
    void create_gpu_visibility();
    void create_static_batches();
    void build_static_batches();
    void prepare_static_batches(VkCommandBuffer command, GpuVisibilityFrame& frame);
    void compact_static_draws(VkCommandBuffer command, GpuVisibilityFrame& frame);
    void create_cluster_pipelines();
    void build_cluster_scene();
    void upload_cluster_scene(GpuVisibilityFrame& frame);
    void select_clusters(VkCommandBuffer command, GpuVisibilityFrame& frame, unsigned pass);
    void draw_meshlets(VkCommandBuffer command, const GpuVisibilityFrame& frame, const EditorModelDraw& draw,
                       std::size_t draw_index, bool single_lod, std::size_t lod_band);
    [[nodiscard]] bool draw_clusters(VkCommandBuffer command, const GpuVisibilityFrame& frame,
                                     std::size_t draw, unsigned pass) const;
    void destroy_gpu_visibility() noexcept;
    void build_gpu_visibility_scene(std::uint32_t plane_count, std::uint32_t plane_first,
                                    std::int32_t plane_vertex, std::uint32_t cube_count);
    void prepare_gpu_scene_packet(const glm::mat4 &vp, glm::vec3 camera, VkExtent2D extent, bool weather_changed);
    void record_gpu_visibility(VkCommandBuffer command, FrameContext &frame);
    void record_shadow_visibility(VkCommandBuffer command, FrameContext &frame,
                                  std::uint32_t update_mask, std::uint32_t cascades,
                                  std::uint32_t tile_resolution);
    void prepare_shadow_capacity(FrameContext& frame);
    [[nodiscard]] bool shadow_gpu_visibility_active() const noexcept;
    void create_hiz_targets();
    void destroy_hiz_targets() noexcept;
    void update_hiz_descriptors();
    [[nodiscard]] bool should_use_hiz_occlusion() const noexcept;
    void record_hiz_pyramid(VkCommandBuffer command, FrameContext &frame,
                            AntiAliasingFrameResources &aa_resources, VkExtent2D source_extent);
    void read_gpu_visibility(FrameContext &frame);
    void upload_gpu_scene_records(VkCommandBuffer command, FrameContext &frame);
    void destroy_frame_contexts() noexcept;
    void create_present_semaphores();
    void destroy_present_semaphores() noexcept;
    void create_pipeline();
    void destroy_pipeline() noexcept;
    void create_pipeline_cache();
    void save_pipeline_cache() const noexcept;
    [[nodiscard]] bool validate_pipeline_cache_data(
        std::span<const std::byte> data) const noexcept;
    void create_scene_resources();
    void prepare_instance_buffer(std::uint32_t count);
    void destroy_scene_resources() noexcept;
    void create_sky_texture();
    void create_shadow_map();
    void apply_shadow_resolution();
    void create_anti_aliasing_resources();
    void create_anti_aliasing_targets();
    void invalidate_temporal_history() noexcept;
    void detect_msaa_support();
    void prepare_msaa_targets_for_frame(std::size_t frame_index);
    void destroy_anti_aliasing_resources() noexcept;
    void destroy_anti_aliasing_targets() noexcept;
    void create_display_mapping_resources();
    void destroy_display_mapping_resources() noexcept;
    void record_bloom_upsample(VkCommandBuffer command, VkExtent2D extent);
    void record_depth_effect(VkCommandBuffer command_buffer, AntiAliasingFrameResources& resources,
        VkExtent2D extent, GraphicsPipeline* pipeline, std::span<const std::byte> constants, bool sample_color,
        std::uint32_t vertices = 3, std::uint32_t instances = 1, bool keep_color_attachment = false,
        std::uint32_t first_instance = 0);
    void record_auto_exposure(
        VkCommandBuffer command_buffer,
        FrameContext& frame,
        VkExtent2D source_extent,
        VkDescriptorSet descriptor_set);
    void read_exposure_state(FrameContext& frame);
    void render_static_shadow_map();
    void record_shadow_map(VkCommandBuffer command_buffer, FrameContext &frame);
    [[nodiscard]] std::uint32_t shadow_update_mask() const noexcept;
    void create_descriptors();
    void create_anti_aliasing_descriptors();
    void destroy_anti_aliasing_descriptors() noexcept;
    void create_subsurface_targets();
    void destroy_subsurface_targets() noexcept;
    void create_subsurface_descriptors();
    void destroy_subsurface_descriptors() noexcept;
    void provision_subsurface_resources();
    void record_subsurface(
        VkCommandBuffer command_buffer,
        FrameContext& frame,
        AntiAliasingFrameResources& resources,
        VkExtent2D extent,
        bool keep_color_attachment = false);
    void read_gpu_timestamps(FrameContext& frame, FrameTimings& timings) const;
    void read_local_light_statistics(FrameContext& frame);
    void complete_screenshot(FrameContext& frame);
    [[nodiscard]] bool prepare_screenshot_buffer();
    void upload_to_device_buffer(GpuBuffer &destination, std::span<const std::byte> bytes,
                                 VkDeviceSize destination_offset = 0);
    void upload_to_device_texture(
        GpuTexture& destination,
        std::span<const std::byte> pixels,
        std::uint32_t bytes_per_pixel,
        std::string_view debug_name,
        std::span<const std::size_t> precomputed_mip_offsets = {});
    void update_frame_uniform(
        FrameContext& frame,
        const glm::mat4& view_matrix, SpotShadowSelector spot_selector);
    void record_commands(
        VkCommandBuffer command_buffer,
        std::uint32_t image_index
#if NANE_EDITOR_ENABLED
        ,
        ImDrawData* editor_draw_data
#endif
    );
    void record_frame_output(
        VkCommandBuffer command_buffer,
        std::uint32_t image_index
#if NANE_EDITOR_ENABLED
        ,
        ImDrawData* editor_draw_data
#endif
    );
    void record_clustered_lights(VkCommandBuffer command_buffer, FrameContext& frame);
    void rebuild_swapchain();
    void recreate_swapchain(VkPresentModeKHR preferred_mode);
    [[nodiscard]] ShaderModule load_shader(const std::filesystem::path& path) const;
#if NANE_EDITOR_ENABLED
    void create_editor_viewport(VkExtent2D extent);
    void destroy_editor_viewport() noexcept;
    void create_game_ui_resources();
    void destroy_game_ui_resources() noexcept;
    void create_editor_material_resources();
    [[nodiscard]] std::optional<std::uint32_t>
    find_or_load_editor_texture(const PreparedTexture &prepared, std::string &error);
    [[nodiscard]] std::optional<VkDescriptorSet>
        create_editor_material_descriptor(
        const GpuTexture& base_color,
        const GpuTexture& normal,
        const GpuTexture& metallic_roughness,
        const GpuTexture& displacement,
        const GpuTexture& emissive,
        const glm::vec4& emissive_factor,
        const GrassWindUniform& grass_wind,
        std::string& error, std::array<glm::vec4, 2> impostor = {}, std::uint8_t layer = 0);
    [[nodiscard]] std::optional<std::uint32_t>
        find_or_load_editor_model(
            const std::filesystem::path& asset_root,
            std::string_view relative_path,
            std::string& error);
    void preload_editor_models_batch(
        const std::filesystem::path& root,
        std::span<const std::string> missing_paths,
        std::unordered_map<std::string, std::string>& out_errors);
    void record_editor_scene_upload(
        VkCommandBuffer command_buffer,
        FrameContext& frame);
    [[nodiscard]] std::vector<std::string> resident_editor_texture_paths() const;
    [[nodiscard]] std::optional<std::uint32_t> upload_editor_model_sync(const PreparedModel& prepared,
        std::string& error);
    [[nodiscard]] std::optional<std::uint32_t> publish_editor_model(const PreparedModel &prepared,
                                                                    std::string &error);
    [[nodiscard]] std::optional<std::uint32_t> find_editor_model_asset_index(
        std::string_view relative_path) const noexcept;
    [[nodiscard]] std::optional<std::uint32_t> find_editor_texture_asset_index(
        std::string_view relative_path) const noexcept;
    void create_skinning_resources();
    void prepare_skinning_resources_for_frame(FrameContext& frame);
    void destroy_skinning_resources() noexcept;
    void record_model_skinning(
        VkCommandBuffer command_buffer,
        FrameContext& frame);
    [[nodiscard]] bool update_skinning_asset_descriptor(
        EditorModelAsset& asset) noexcept;
    [[nodiscard]] std::optional<std::size_t> find_skinned_slot_index(
        SceneNodeId node_id) const noexcept;
    void assign_skinned_slot_index(SceneNodeId node_id, std::size_t slot_index);
    void rebuild_skinned_slot_lookup() noexcept;
    void compact_skinned_node_slots() noexcept;
    void invalidate_skinned_draws() noexcept;
    void sync_gpu_visibility_skinned_draws() noexcept;
#endif
    [[nodiscard]] VkExtent2D scene_output_extent() const noexcept;

    struct alignas(16) GiJob {
        TransformRows transform{};
        glm::vec4 color{1};
        glm::uvec4 range{}; // first triangle, count, batch prefix, reserved
    };
    static_assert(sizeof(GiJob) == 80);
    glm::vec4 gi_last_cloud_layer_{}, gi_last_cloud_wind_{}, gi_last_cloud_variation_{};
    WeatherSystem weather_{};
    const NaneVegetationV1* vegetation_{}; // observer, detached before project unload
    Thunderstorm thunderstorm_{};
    GpuTexture cloud_noise_{};
    std::array<GpuTexture, 3> snow_maps_{};
    std::array<GpuTexture, 2> cloud_density_caches_{}, cloud_shadow_caches_{};
    GpuTexture spot_fallback_texture_{};
    struct BgCloudState {
        DeviceObject<VkCommandPool> pool{};
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        DeviceObject<VkFence> fence{};
        GpuBuffer lighting_ubo{};
        std::array<VkDescriptorSet, 2> descriptor_sets{};
        std::array<VkImageLayout, 2> density_layouts{
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
        std::array<VkImageLayout, 2> shadow_layouts{
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
        std::uint32_t published_density_slot = 0U;
        std::uint32_t published_shadow_slot = 0U;
        glm::vec2 published_tile_origin{};
        float published_cache_width = 0.F;
        float published_cache_y = 0.F;
        bool in_flight = false;
        bool pending_density = false;
        bool pending_shadow = false;
        std::uint32_t pending_density_slot = 0U;
        std::uint32_t pending_shadow_slot = 0U;
        glm::vec2 pending_tile_origin{};
        float pending_cache_width = 0.F;
        float pending_cache_y = 0.F;
        std::array<glm::vec4, 3> pending_cloud_shape{};
        glm::vec4 pending_shadow_layer{};
        glm::vec4 pending_shadow_sun{};
        std::uint64_t init_wait_frame = 0U;
        bool mode_bound = false;
    } bg_cloud_{};
    DeviceObject<VkPipeline> cloud_density_bake_{}, cloud_shadow_bake_{};
    bool cloud_cache_layout_ready_ = false;
    glm::vec2 cloud_tile_origin_{};
    std::array<glm::vec4, 3> baked_cloud_shape_{};
    glm::vec4 gi_last_cloud_gradient_{};
    float gi_last_gradient_blend_ = 0;
    glm::vec4 baked_shadow_layer_{}, baked_shadow_sun_{};
    bool cloud_shadow_valid_ = false;
    bool directional_shadows_occluded_by_clouds_ = false;
    void record_cloud_cache(VkCommandBuffer command, FrameContext& frame);
    GraphicsPipeline* cloud_pipeline_{};
    GraphicsPipeline* cloud_trace_pipeline_{};
    GraphicsPipeline* cloud_resolve_pipeline_{};
    GraphicsPipeline* rain_pipeline_{};
    GraphicsPipeline* snow_pipeline_{};
    GraphicsPipeline* indirect_snow_pipeline_{};
    DeviceObject<VkPipeline> snow_cull_{};
    void record_snow_cull(VkCommandBuffer command, const AntiAliasingFrameResources& resources,
                          std::uint32_t candidates) const;
    bool rain_sheltered_ = false;
    float shelter_refresh_ = 0;
    glm::vec3 shelter_origin_{};
    std::uint64_t shelter_scene_ = 0;
    LightingSettings lighting_settings_{};
    SolarOrbit solar_orbit_{};
    ToneMapper tone_mapper_ = ToneMapper::reinhard;
    ExposureSettings exposure_settings_{};
    float vertical_fov_degrees_ = camera_vertical_fov;
    float camera_exposure_offset_ev_ = 0.0F;
    CameraFocusState camera_focus_state_{};
    ExposureGpuReadback exposure_readback_{};
    FogSettings fog_settings_{};
    WeatherPresentation displayed_weather_{};
    ColorGrading color_grading_ = ColorGrading::off;
    ColorGradingLutSize color_grading_lut_size_ = ColorGradingLutSize::size_32;
    SubsurfaceMode subsurface_mode_ = SubsurfaceMode::off;
    MotionBlurSettings motion_blur_settings_{};
    bool profile_hair_ = false;
    bool enable_tressfx_ = true;
    bool enable_tressfx_detail_ = true;
    HairRenderSettings hair_render_settings_{};
    HairDrawStats hair_draw_stats_{};
    bool fixed_tressfx_step_ = false;
    DepthPrepass depth_prepass_ = DepthPrepass::automatic;
    bool vegetation_aa_enabled_ = false;
    bool mesh_drawing_enabled_ = true;
    std::uint32_t mesh_draws_ = 0, mesh_terrain_draws_ = 0;
    MeshShaderMode mesh_shader_mode_ = MeshShaderMode::off;
    bool use_tasks_ = false;
    unsigned static_batches_ = 0, static_groups_ = 0, hiz_dispatches_ = 0;
    [[nodiscard]] VkShaderStageFlags mesh_stages() const noexcept {
        if (mesh_shader_mode_ == MeshShaderMode::off) return 0;
        return VK_SHADER_STAGE_MESH_BIT_EXT | (use_tasks_ ? VkShaderStageFlags{VK_SHADER_STAGE_TASK_BIT_EXT} : 0U);
    }
    [[nodiscard]] VkPipelineStageFlags2 hiz_readers() const noexcept {
        return VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | (use_tasks_ ? VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT : 0ULL);
    }
    [[nodiscard]] VkPipelineStageFlags2 model_shader_stages() const noexcept {
        return VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | (use_tasks_ ? VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT : 0ULL) |
               (mesh_shader_mode_ != MeshShaderMode::off ? VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT : 0ULL);
    }
    [[nodiscard]] VkPipelineStageFlags2 instance_shader_stages() const noexcept {
        return model_shader_stages() | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    }
    bool has_local_aa_draws_ = false;
    std::uint32_t foliage_card_instances_ = 0;
    glm::vec3 foliage_shadow_camera_{};
    LodFadePattern lod_fade_pattern_ = LodFadePattern::off;
    float lod_fade_seconds_ = 0.25F;
    bool lighting_paused_ = false;
    bool fog_supported_ = false;
    bool lens_supported_ = false;
    bool bloom_enabled_ = false;
    bool post_stencil_supported_ = false;
    bool hiz_supported_ = false;
    bool hiz_msaa_min_resolve_ = false;
    LightingStatistics lighting_statistics_{};
    struct BakedProbeHeader {
        glm::mat4 world_to_local{1}, normal_to_local{1};
        glm::vec4 minimum{}, inverse_extent{};
        glm::uvec4 dimensions{};
    } baked_probe_header_{};
    static_assert(sizeof(BakedProbeHeader) == 176);
    std::array<BakedProbeVolume::Sample, BakedProbeVolume::capacity> baked_probe_samples_{};
    std::uint32_t baked_probe_count_ = 0;
    std::uint64_t baked_probe_scene_ = 0, baked_probe_content_ = 0;
    std::uint64_t baked_probe_samples_revision_ = 1, baked_probe_pose_revision_ = 1;
    LightingUniforms lighting_uniforms_{};
    DeviceObject<VkDescriptorSetLayout> lighting_layout_{};
    DeviceObject<VkDescriptorPool> lighting_pool_{};
    DeviceObject<VkPipelineLayout> lighting_compute_layout_{};
    DeviceObject<VkPipeline> voxel_geometry_pipeline_{}, voxel_light_pipeline_{}, voxel_probe_pipeline_{};
    DeviceObject<VkPipeline> local_light_cluster_pipeline_{};
    DeviceObject<VkImageView> voxel_storage_view_{};
    std::array<DeviceObject<VkImageView>, 2> radiance_mips_{};
    DeviceObject<VkPipeline> voxel_mip_pipeline_{};
    VkDescriptorSet voxel_mip_set_ = VK_NULL_HANDLE;
    DeviceObject<VkImageView> spot_fallback_view_{};
    GraphicsPipeline* tonemap_pipeline_{}, *detail_tonemap_{};
    GraphicsPipeline* fog_pipeline_{};
    GraphicsPipeline* fog_trace_pipeline_{};
    GraphicsPipeline* fog_resolve_pipeline_{};
    GraphicsPipeline* lens_pipeline_{};
    VkPipeline bloom_pyramid_pipeline_{};
    VkPipeline bloom_upsample_pipeline_{};
    VkPipeline focus_tiles_pipeline_{};
    GraphicsPipeline* bloom_resolve_pipeline_{};
    DeviceObject<VkPipeline> exposure_histogram_pipeline_{};
    DeviceObject<VkPipeline> exposure_adapt_pipeline_{};
    GraphicsPipeline* subsurface_horizontal_pipeline_{};
    GraphicsPipeline* subsurface_vertical_pipeline_{};
    unsigned last_exposure_frame_ = max_frames_in_flight;
    GpuTexture grading_lut_32_{};
    GpuTexture grading_lut_64_{};
    bool exposure_reset_pending_ = true;
    bool subsurface_resources_provisioned_ = false;
    bool subsurface_provision_pending_ = false;
    GpuBuffer voxel_geometry_{}, voxel_triangles_{};
    GpuTexture voxel_radiance_{}, voxel_probes_{};
    struct BgGiState {
        DeviceObject<VkCommandPool> pool{};
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        DeviceObject<VkFence> fence{};
        GpuBuffer lighting_ubo{}, local_lights{}, voxel_jobs{}, voxel_dirty{};
        VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
        std::array<GpuTexture, 2> probe_reads{};
        std::array<VkImageLayout, 2> probe_read_layouts{
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
        std::array<std::uint8_t, 2> probe_dirty_cascades{0U, 0U};
        std::uint32_t published_slot = 0U;
        std::array<glm::vec4, gi_cascade_count> published_grids{};
        std::uint32_t published_ready_cascades = 0U;
        bool in_flight = false;
        bool has_pending_publish = false;
        std::uint32_t pending_write_slot = 0U;
        std::uint32_t pending_light_cascade = 0U;
        std::array<glm::vec4, gi_cascade_count> pending_grids{};
        bool pending_geom_done = false;
        bool pending_light_done = false;
        bool work_probe_initialized = false;
        std::uint64_t local_lights_revision = 0U;
        bool local_lights_night = false;
        std::uint64_t cloud_shadow_wait_frame = 0U;
        std::uint64_t probe_init_wait_frame = 0U;
        std::uint64_t packets_submitted = 0U;
        std::uint32_t bound_cloud_shadow_slot = 0U;
        bool mode_bound = false;
        std::vector<GpuPunctualLight> local_lights_scratch{};
    } bg_gi_{};
    std::uint64_t completed_graphics_serial_ = 0U;
    struct VoxelCascade {
        glm::vec4 grid{}; // Published probe origin and cell size. Never points at the staging volume.
        std::uint32_t offset = 0;
        double geometry_elapsed = 0, light_elapsed = 0;
        std::chrono::steady_clock::time_point dirty_since{};
        bool initialized = false, urgent = false, relight = false, urgent_relight = false;
    };
    std::array<VoxelCascade, gi_cascade_count> voxel_cascades_{};
    unsigned voxel_job_cascade_ = 0, voxel_light_cascade_ = 0;
    unsigned voxel_next_geometry_ = 0, voxel_next_light_ = 0;
    VkImageLayout voxel_radiance_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::array<DirtyVoxelBricks, gi_cascade_count> voxel_dirty_{};
    DirtyVoxelBricks voxel_job_region_{};
    VoxelOverlap voxel_job_overlap_{};
    std::array<std::uint32_t, gi_brick_count> voxel_job_mask_{};
    glm::uvec2 voxel_job_bounds_{};
    std::vector<Bounds> voxel_cluster_bounds_{};
    std::vector<GiJob> voxel_jobs_{}, voxel_batch_{};
    struct LocalLightBinding { SceneNodeId id; std::size_t slot; };
    std::vector<LocalLightBinding> local_light_bindings_{};
    std::vector<GpuPunctualLight> local_lights_{};
    std::vector<GpuPunctualLight> local_lights_upload_{};
    std::uint32_t runtime_light_count_ = 0;
    bool gi_local_dirty_ = true;
    bool gi_local_night_ = false;
    std::uint32_t runtime_shadow_count_ = 0;
    float runtime_emission_ = 0.F;
    std::vector<std::byte> surface_data_;
    std::size_t surface_header_size_ = 0;
    std::uint64_t surface_revision_ = 1, surface_tail_revision_ = 1;
    std::uint64_t local_light_revision_ = 1U;
    LocalLightBackend local_light_backend_ = LocalLightBackend::automatic;
    LocalLightStatistics local_light_statistics_{};
    VoxelSceneTracker voxel_scene_{};
    glm::vec4 gi_last_sun_{}, gi_last_sun_color_{};
    glm::vec4 gi_last_sky_zenith_{}, gi_last_sky_horizon_{};
    std::uint32_t voxel_job_index_ = 0, voxel_job_triangle_ = 0, voxel_triangle_count_ = 0;
    std::uint32_t voxel_triangle_capacity_ = 0;
    std::uint32_t voxel_batch_triangles_ = 0;
    std::uint32_t gi_cube_first_ = 0, gi_plane_first_ = 0, gi_terrain_first_ = 0,
                  gi_terrain_count_ = 0;
    std::uint64_t gi_scene_revision_ = 0;
    bool gi_provisioned_ = false, voxel_job_active_ = false, voxel_job_start_ = false;
    bool voxel_light_due_ = false, voxel_job_finishes_ = false;
    bool lighting_shadow_initialized_ = false;
    glm::mat4 lighting_shadow_view_{1};
    double lighting_shadow_hour_ = 0;
    float lighting_shadow_moon_phase_ = -1.0F; // Negative while the atlas follows the sun.
    float lighting_shadow_aspect_ = 0;
    float lighting_shadow_fov_ = camera_vertical_fov;
    std::chrono::steady_clock::time_point voxel_job_since_{};
    VulkanContext* context_ = nullptr;
    SDL_Window* window_ = nullptr;
    Swapchain swapchain_{};
    std::array<FrameContext, max_frames_in_flight> frames_{};
    bool editor_scene_visible_ = true;
    VkRect2D main_scene_rect_{};
    std::uint64_t main_ui_revision_ = 0;
    std::vector<VkSemaphore> present_complete_semaphores_{};
#if NANE_EDITOR_ENABLED
    std::vector<std::uint64_t> presented_ui_revisions_{};
#endif
    std::uint32_t frame_index_ = 0;
    bool resize_requested_ = false;
    bool first_present_pending_ = true;
    VkDescriptorSetLayout descriptor_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout_ = VK_NULL_HANDLE;
    std::vector<std::pair<std::filesystem::path, ShaderModule>> pipeline_shaders_;
    // All GraphicsPipeline* fields observe this table, rebuilt after GPU retirement.
    std::deque<GraphicsPipeline> graphics_pipelines_;
    GraphicsPipeline* pipeline_ = nullptr;
    GraphicsPipeline* scene_pipeline_ = nullptr;
    GraphicsPipeline* terrain_pipeline_ = nullptr;
    GraphicsPipeline* sky_pipeline_ = nullptr;
    GraphicsPipeline* scene_shadow_pipeline_ = nullptr;
    GraphicsPipeline* terrain_shadow_pipeline_ = nullptr;
    GraphicsPipeline* authored_shadow_pipeline_{};
    GraphicsPipeline* model_shadow_pipeline_{};
    GraphicsPipeline* spom_model_shadow_pipeline_{};
    VkImageLayout shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    GraphicsPipeline* aa_pipeline_{};
    GraphicsPipeline* aa_scene_pipeline_{};
#if NANE_EDITOR_ENABLED
    GraphicsPipeline* editor_model_pipeline_ = nullptr;
    GraphicsPipeline* spom_editor_model_pipeline_ = nullptr;
    GraphicsPipeline* aa_editor_model_pipeline_{};
    GraphicsPipeline* aa_spom_editor_model_pipeline_{};
#endif
    GraphicsPipeline* aa_terrain_pipeline_{};
    GraphicsPipeline* aa_sky_pipeline_{};
    bool wireframe_ = false;
    float studio_grid_metres_ = 0.F;
    float studio_contact_radius_ = 0.F;
    std::filesystem::path ocean_shader_directory_{};
    std::filesystem::path surface_shader_directory_{};
    struct WaterPipelines {
        GraphicsPipeline* ocean{};
        GraphicsPipeline* inland{};
    };
    WaterPipelines ocean_pipeline_{}, aa_ocean_pipeline_{};
    // Temporal passes also write motion and depth.
    struct SpatialPipelines {
        GraphicsPipeline* cubes{};
        GraphicsPipeline* scene{};
        GraphicsPipeline* models{};
        GraphicsPipeline* spom_models{};
        GraphicsPipeline* terrain{};
        GraphicsPipeline* sky{};
        WaterPipelines ocean{};
    } smaa_geometry_{};
    // Depth-only variants use the exact corresponding color-pass vertex module.
    SpatialPipelines depth_geometry_{}, depth_temporal_geometry_{};
    GraphicsPipeline* lod_depth_model_{};
    GraphicsPipeline* lod_depth_temporal_model_{};
    GraphicsPipeline* lod_depth_spom_model_{};
    GraphicsPipeline* lod_depth_temporal_spom_model_{};
    SpatialPipelines equal_direct_{}, equal_spatial_{}, equal_temporal_{};
    std::array<SpatialPipelines, 2> msaa_geometry_{};
    std::array<SpatialPipelines, 2> depth_msaa_geometry_{};
    std::array<SpatialPipelines, 2> equal_msaa_{};
    std::array<GraphicsPipeline*, 2> lod_depth_msaa_model_{};
    std::array<GraphicsPipeline*, 2>
        lod_depth_msaa_spom_model_{};
    SpatialPipelines subsurface_spatial_{}, subsurface_temporal_{};
    SpatialPipelines equal_subsurface_spatial_{}, equal_subsurface_temporal_{};
    struct TransparentModelPipelines {
        GraphicsPipeline* models{};
        GraphicsPipeline* spom_models{};
        GraphicsPipeline* fibers{};
    };
#if NANE_EDITOR_ENABLED
    struct TransparentDrawOrderEntry {
        std::uint32_t draw_index = 0U;
        float distance_sq = 0.0F;
    };
    TransparentModelPipelines transparent_wboit_{};
    GraphicsPipeline* wboit_composite_{};
    bool use_wboit_ = false, wboit_last_frame_ = false;
    void begin_wboit(VkCommandBuffer command, VkExtent2D extent);
    TransparentModelPipelines transparent_direct_{};
    TransparentModelPipelines transparent_spatial_{};
    TransparentModelPipelines transparent_temporal_{};
    TransparentModelPipelines transparent_subsurface_spatial_{};
    TransparentModelPipelines transparent_subsurface_temporal_{};
    std::array<TransparentModelPipelines, 2U> transparent_msaa_{};
    std::vector<TransparentDrawOrderEntry> transparent_draw_order_{};
#endif
    VkDescriptorSetLayout anti_aliasing_descriptor_set_layout_ =
        VK_NULL_HANDLE;
    VkPipelineLayout post_process_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout exposure_pipeline_layout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout subsurface_descriptor_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout subsurface_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout hud_pipeline_layout_ = VK_NULL_HANDLE;
    std::array<GraphicsPipeline*, 4> smaa_edge_pipelines_{};
    std::array<GraphicsPipeline*, 4> smaa_blurred_edge_pipelines_{};
    std::array<GraphicsPipeline*, 4> smaa_blend_pipelines_{};
    GraphicsPipeline* smaa_neighborhood_pipeline_{};
    GraphicsPipeline* smaa_blurred_neighborhood_pipeline_{};
    GraphicsPipeline* smaa_neighborhood_history_pipeline_{};
    GraphicsPipeline* smaa_temporal_resolve_pipeline_{};
    GraphicsPipeline* motion_blur_pipeline_{};
    GraphicsPipeline* motion_blur_reconstructed_pipeline_{};
    GraphicsPipeline* motion_blur_hdr_pipeline_{};
    VkPipeline motion_tile_max_pipeline_ = VK_NULL_HANDLE;
    VkPipeline motion_neighbor_max_pipeline_ = VK_NULL_HANDLE;
    GraphicsPipeline* fsr_composite_pipeline_{};
    GraphicsPipeline* hud_pipeline_{};
    VkPipelineLayout compute_pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline compute_pipeline_ = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    std::filesystem::path pipeline_cache_path_;
    VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
    VkDescriptorPool anti_aliasing_descriptor_pool_ = VK_NULL_HANDLE;
    VkDescriptorPool subsurface_descriptor_pool_ = VK_NULL_HANDLE;
    ModelVertexFormat model_vertex_format_actual_ = ModelVertexFormat::float32;
    std::uint32_t model_vertex_stride_ = 0;
    GpuBuffer vertex_buffer_{};
    GpuBuffer index_buffer_{};
    GpuBuffer instance_buffer_{};
    GpuBuffer demo_instance_buffer_{};
    GpuBuffer pbr_sample_vertex_buffer_{};
    GpuBuffer pbr_sample_index_buffer_{};
    RenderFixture fixture_ = RenderFixture::none;
    std::uint32_t pbr_sample_instance_count_ = 10;
    SnowSurface snow_surface_{};
    SnowMesher snow_mesher_{};
    GpuBuffer snow_indices_{};
    GpuBuffer terrain_vertex_buffer_{};
    GpuBuffer terrain_index_buffer_{};
    std::array<std::uint32_t, 3> terrain_lod_first_{}, terrain_lod_count_{};
    std::array<float, 3> terrain_lod_error_{};
    Bounds terrain_bounds_{};
    unsigned terrain_lod_ = 0;
    SkyPanorama sky_panorama_{};
    GpuTexture sky_texture_{};
    GpuTexture shadow_map_{};
    GpuTexture shadow_peer_{};
    VkImageLayout peer_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::array<unsigned, max_frames_in_flight> pending_cascades_{};
    unsigned peer_clean_mask_ = 0;
    [[nodiscard]] const GpuTexture& shadow_for(std::size_t index) const noexcept {
        return index && shadow_peer_ ? shadow_peer_ : shadow_map_;
    }
    [[nodiscard]] VkImageLayout& live_shadow_layout() noexcept {
        return frame_index_ && shadow_peer_ ? peer_shadow_layout_ : shadow_layout_;
    }
    // A fixed grid of six adjacent faces per point emitter. The depth atlas
    // persists between frames. Only tiles with moving casters are refreshed.
    static constexpr unsigned point_shadow_grid = 24;
    static_assert(point_shadow_grid * point_shadow_grid == max_runtime_point_lights * 6);
    GpuTexture point_shadow_map_{};
    VkImageLayout point_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::array<bool, max_runtime_point_lights> point_shadow_valid_{};
    std::array<std::uint64_t, 3> point_shadow_revisions_{};
    std::array<std::uint8_t, max_runtime_point_lights> point_shadow_dynamic_{};
    GraphicsPipeline* point_shadow_pipeline_{};
    GraphicsPipeline* point_cutout_spom_pipeline_{};
    GraphicsPipeline* point_volume_pipeline_{};
    bool spot_impostors_active_ = false;
    void record_point_shadows(VkCommandBuffer command, FrameContext& frame);
    // Same depth format and light-space grid as the live atlas. Only rigid
    // model draws without runtime transforms may contribute to these tiles.
    GpuTexture static_shadow_map_{};
    VkImageLayout static_shadow_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::array<glm::mat4, 4> static_shadow_matrices_{};
    glm::vec3 static_shadow_sun_{};
    glm::vec3 static_shadow_foliage_camera_{};
    FoliageAlphaMode static_shadow_foliage_mode_{FoliageAlphaMode::always};
    float static_shadow_foliage_distance_{100.0F};
    std::uint32_t static_shadow_valid_ = 0;
    std::uint32_t static_shadow_seen_ = 0;
    std::uint32_t static_shadow_clean_live_mask_ = 0;
    bool static_shadow_copy_ = false;
    bool enable_static_shadows_ = true;
    bool stabilize_shadow_cascades_ = true;
    bool moving_shadow_casters_ = false;
    bool enable_skin_ranges_ = true;
    bool enable_spom_visibility_ = true;
    static constexpr auto spom_visibility_format = VK_FORMAT_R32G32B32A32_UINT;
    GraphicsPipeline* spom_visibility_depth_ = nullptr;
    void prepare_spom_visibility(FrameContext& frame);
    void allocate_static_shadows(std::uint32_t resolution);
    GpuTexture smaa_area_texture_{};
    GpuTexture smaa_search_texture_{};
    std::array<AntiAliasingFrameResources, max_frames_in_flight>
        anti_aliasing_frames_{};
    Fsr3Upscaler fsr3_upscaler_{};
    VkFormat shadow_map_format_ = VK_FORMAT_UNDEFINED;
    bool shadow_map_linear_ = false;
    std::uint32_t max_shadow_resolution_ = 0;
    glm::mat4 light_view_projection_{1.0F};
    glm::mat4 previous_unjittered_view_projection_{1.0F};
    Fsr3Jitter current_jitter_{};
    VkExtent2D current_render_extent_{};
    GpuBuffer screenshot_readback_{};
    std::uint32_t instancing_count_ = 1;
    std::uint32_t max_instance_capacity_ = 100'000;
    std::uint32_t gpu_workload_iterations_ = 0;
    std::uint32_t frame_serial_ = 0;
    RunMode mode_ = RunMode::scene;
    AntiAliasingSettings anti_aliasing_{};
    AntiAliasingMethod anti_aliasing_requested_method_ = AntiAliasingMethod::off;
    bool smaa_t2x_history_valid_ = false;
    std::uint32_t smaa_t2x_phase_ = 0U;
    VkSampleCountFlags msaa_supported_sample_counts_ = VK_SAMPLE_COUNT_1_BIT;
    PerformanceMetrics metrics_{};
    bool screenshot_requested_ = false;
    bool screenshot_in_flight_ = false;
    bool temporal_history_valid_ = false;
    float fsr_frame_time_ms_ = 16.6667F;
    std::chrono::steady_clock::time_point last_frame_time_{};
    double ocean_time_seconds_ = 0.0, ocean_phase_seconds_ = 0.0;
    std::array<OceanSpectrum, 2> ocean_spectra_{};
    double surface_time_seconds_ = 0.0;
    double gpu_grass_elapsed_seconds_ = 0.0;
    float gpu_grass_wind_seconds_ = 0.0F;
    float previous_gpu_grass_wind_seconds_ = 0.0F;
    std::uint32_t gpu_grass_instances_ = 0;
    bool has_grass_waves_ = false;
    WindBounds scene_wind_{};
    glm::vec4 previous_wind_forcing_{}, previous_wind_pixel_plane_{};
    std::array<double, 4> shadow_wind_clock_{};
    std::optional<ScreenshotCapture> completed_screenshot_{};
#if NANE_EDITOR_ENABLED
    EditorViewportResources editor_viewport_{};
    void bind_selection_resources() noexcept;
    struct Selection {
        ScenePick active{};
        std::vector<SceneNodeId> others;
        std::vector<SceneHierarchyRow> hierarchy;
        std::vector<std::uint32_t> node_tags, instance_tags;
        std::vector<std::uint32_t> draws;
        std::uint64_t revision = 0, packet = 0;
        bool dirty = true, visible = false, batches_dirty = true, gpu = false, builtins = false;
    } selection_{};
    SpatialPipelines selection_geometry_{}, pick_geometry_{};
    std::optional<ViewportPick> pending_pick_{}, completed_pick_{};
    SceneNodeId terrain_id_{};
    std::uint64_t pick_generation_ = 1;
    std::array<SpatialPipelines, 2> selection_msaa_geometry_{};
    GraphicsPipeline* selection_outline_{};
    VkDescriptorSetLayout editor_material_descriptor_set_layout_ =
        VK_NULL_HANDLE;
    VkDescriptorPool editor_material_descriptor_pool_ =
        VK_NULL_HANDLE;
    std::vector<SceneGpuInstance> editor_scene_instances_{};
    struct SceneInstanceMetadata {
        SceneNodeId id{};
        Bounds local_bounds{};
        bool occluder = false;
        SceneNodeId layer_id{};
        PlacementId placement{};
        ObjectLod lod{};
        [[nodiscard]] SceneNodeId selection_id() const noexcept { return layer_id ? layer_id : id; }
    };
    RuntimeTransforms runtime_transforms_{};
    struct ModelOccluder { std::uint32_t asset, instance; };
    std::vector<ModelOccluder> model_occluders_{};
    struct SkyOccluderRegion { glm::vec3 low{}, high{}; };
    struct SkyOccluderLeaf { std::uint32_t source = 0, key = 0; };
    std::vector<SkyOccluderLeaf> sky_occluder_leaves_{};
    std::vector<SkyOccluderRegion> sky_occluder_tree_{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> sky_occluders_by_node_{};
    glm::vec3 sky_occluder_eye_{};
    bool sky_occluders_dirty_ = true;
    [[nodiscard]] TransformRows occluder_transform(const ModelOccluder& source) const noexcept;
    [[nodiscard]] SkyOccluderRegion sky_occluder_region(const ModelOccluder& source) const noexcept;
    void clear_sky_occluders() noexcept;
    void build_sky_occluders();
    void refit_sky_occluder(SceneNodeId id) noexcept;
    void merge_sky_occluder_children(std::size_t parent) noexcept;
    void update_sky_occluders(glm::vec3 camera) noexcept;
    std::vector<std::uint32_t> skinned_bounds_draws_{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> skinned_source_ranges_{};
    [[nodiscard]] Bounds posed_submesh_bounds(const EditorModelDraw& draw) noexcept;
    [[nodiscard]] ViewFrustum camera_visibility_frustum(const glm::mat4& padded_vp, glm::vec3 eye) const;
    std::vector<SceneInstanceMetadata> scene_metadata_{};
    std::vector<RuntimeGpuInstance> scene_packet_{};
    std::vector<EditorModelDraw> visible_model_draws_{};
    std::vector<std::uint32_t> visible_indices_{}, visibility_scratch_{};
    std::vector<std::uint32_t> coarse_depth_keys_{};
    std::vector<std::uint32_t> coarse_sort_scratch_{};
    std::vector<std::uint8_t> instance_lods_{};
    std::vector<LodFadeState> instance_lod_fades_{};
    bool lod_fades_active_ = false, reset_lod_fades_ = true;
    glm::vec3 lod_camera_position_{};
    glm::vec3 lod_camera_forward_{};
    bool lod_camera_valid_ = false;
    std::vector<std::uint8_t> instance_visibility_{};
    std::vector<Bounds> world_bounds_{};
    BoundsHierarchy world_hierarchy_{};
    bool hierarchy_rebuild_required_ = true;
    bool bounds_hierarchy_active_ = false;
    VisibilitySettings visibility_settings_{};
    VisibilityStatistics visibility_statistics_{};
    std::uint32_t weather_rejected_{};
    WeatherVisibility packet_weather_{};
    glm::mat4 packet_view_projection_{0.0F};
    VkExtent2D packet_extent_{};
    std::uint64_t packet_runtime_revision_ = 0, packet_document_revision_ = 0;
    std::uint64_t packet_revision_ = 1;
    std::uint64_t source_packet_revision_ = 1;
    std::uint32_t visible_ground_count_ = 0, visible_cube_count_ = 0;
    bool shadow_dirty_ = true;
    std::uint32_t shadow_matrix_dirty_mask_ = 0;
    DeviceObject<VkDescriptorSetLayout> visibility_layout_;
    DeviceObject<VkPipelineLayout> visibility_pipeline_layout_;
    DeviceObject<VkDescriptorPool> visibility_pool_;
    DeviceObject<VkPipeline> visibility_pipeline_;
    DeviceObject<VkPipeline> visibility_binned_pipeline_;
    DeviceObject<VkPipeline> visibility_prefix_pipeline_;
    DeviceObject<VkPipeline> mesh_commands_pipeline_;
    DeviceObject<VkPipeline> visibility_scatter_pipeline_;
    GpuBuffer visibility_lod_history_;
    std::uint32_t scene_draw_capacity_ = default_scene_draw_capacity;
    bool cluster_lod_enabled_ = false, cluster_only_scene_ = false;
    bool scene_impostors_fit_ = true;
    std::uint64_t impostor_atlas_bytes_ = 0;
    [[nodiscard]] bool build_editor_scene(const SceneRenderView& view, const std::filesystem::path& asset_root,
                                          std::string& error, bool include_impostors);
    DeviceObject<VkDescriptorSetLayout> cluster_layout_;
    DeviceObject<VkDescriptorPool> cluster_pool_;
    std::array<DeviceObject<VkPipelineLayout>, 2> cluster_pipeline_layouts_;
    std::array<DeviceObject<VkPipeline>, 2> cluster_pipelines_;
    std::vector<ClusterLodNode> cluster_nodes_;
    // First node, first source, output command offset, maximum emitted commands.
    std::vector<glm::uvec4> cluster_groups_;
    // Scene revisions build this immutable draw plan. A batch covers a
    // contiguous run in the sorted opaque list with identical raster state.
    static constexpr unsigned batch_capacity = 256, max_batches = 128;
    struct StaticLookup {
        std::array<glm::uvec4, batch_capacity> entries{};
        std::array<glm::uvec4, max_batches> batches{};
    };
    struct StaticAsset { unsigned index; VkDeviceSize vertices, indices; };
    StaticLookup batch_lookup_{};
    std::vector<StaticAsset> batch_assets_{};
    std::vector<unsigned> draw_batches_{};
    std::vector<unsigned> batch_materials_{};
    VkDeviceSize batch_vertex_bytes_ = 0, batch_index_bytes_ = 0;
    unsigned batch_count_ = 0, batch_entries_ = 0;
    DeviceObject<VkDescriptorSetLayout> batch_layout_{};
    DeviceObject<VkDescriptorPool> batch_pool_{};
    DeviceObject<VkPipelineLayout> batch_compute_layout_{};
    DeviceObject<VkPipeline> batch_compute_{};
    unsigned cluster_lanes_ = 1;
    std::uint32_t cluster_stride_words_ = 0, cluster_group_count_ = 0;
    std::vector<VisibilitySource> visibility_sources_;
    std::vector<VisibilityGroup> visibility_groups_;
    std::vector<VkDrawIndexedIndirectCommand> visibility_commands_;
    std::vector<VkDrawMeshTasksIndirectCommandEXT> mesh_commands_;
    std::vector<std::uint32_t> node_record_heads_, node_record_next_;
    std::array<std::uint32_t, 64> occluder_candidates_{};
    std::uint32_t occluder_candidate_count_ = 0;
    std::vector<VkBufferCopy> record_copies_;
    std::uint64_t gpu_scene_revision_ = 1, gpu_packet_revision_ = 0;
    std::uint64_t gpu_visibility_revision_ = 1;
    bool gpu_visibility_active_ = false, reset_lod_history_ = true;
    bool gpu_visibility_bypassed_ = false;
    DeviceObject<VkDescriptorSetLayout> shadow_visibility_layout_;
    DeviceObject<VkPipelineLayout> shadow_visibility_pipeline_layout_;
    DeviceObject<VkPipeline> shadow_init_pipeline_;
    DeviceObject<VkPipeline> shadow_visibility_pipeline_;
    static constexpr std::size_t max_hiz_mips = 16U;
    // Read the latest completed command stream's pyramid and build into
    // its peer. Stationary frames retain the last producer across both slots.
    GpuTexture hiz_pyramid_{};
    GpuTexture hiz_next_{};
    VkImageLayout hiz_next_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::array<DeviceObject<VkImageView>, max_hiz_mips> hiz_next_views_{};
    std::array<VkDescriptorSet, max_frames_in_flight> hiz_next_first_{};
    std::array<VkDescriptorSet, max_hiz_mips> hiz_next_sets_{};
    std::array<VkImageView, max_frames_in_flight> hiz_bound_{};
    unsigned hiz_batch_ = 1;
    GpuTexture hiz_fallback_{};
    VkImageLayout hiz_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout hiz_fallback_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::array<DeviceObject<VkImageView>, max_hiz_mips> hiz_mip_views_{};
    std::uint32_t hiz_mip_count_ = 0U;
    DeviceObject<VkDescriptorSetLayout> hiz_downsample_layout_;
    DeviceObject<VkPipelineLayout> hiz_downsample_pipeline_layout_;
    DeviceObject<VkDescriptorPool> hiz_downsample_pool_;
    DeviceObject<VkPipeline> hiz_downsample_pipeline_, hiz_front_pipeline_;
    std::array<VkDescriptorSet, max_frames_in_flight> hiz_first_pass_sets_{};
    std::array<VkDescriptorSet, max_hiz_mips> hiz_mip_sets_{};
    bool hiz_valid_ = false;
    bool packet_used_hiz_ = false;
    glm::mat4 hiz_view_projection_{1.0F};
    glm::vec3 hiz_camera_{0.0F};
    VkExtent2D hiz_source_extent_{};
    std::uint64_t hiz_runtime_revision_ = 0U;
    std::uint64_t prev_committed_runtime_revision_ = 0U;
    std::uint64_t hiz_document_revision_ = 0U;
    AssetPreparation asset_preparation_;
    UploadBatch asset_upload_;
    struct AssetRequest {
        std::filesystem::path root;
        std::string path, error;
        bool queued = false, done = false;
    };
    std::vector<AssetRequest> asset_requests_;
    std::optional<std::uint32_t> uploading_model_;
    std::optional<std::size_t> uploading_request_;
    std::size_t asset_requests_pending_ = 0;
    bool async_assets_ = false;
    struct StringHash {
        using is_transparent = void;

        [[nodiscard]] std::size_t operator()(
            const std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
    };
    std::vector<EditorModelAsset> editor_model_assets_{};
    std::unordered_map<std::string, std::uint32_t, StringHash, std::equal_to<>>
        editor_model_asset_lookup_{};
    std::vector<EditorModelDraw> editor_model_draws_{};
    std::vector<std::uint32_t> transparent_model_draw_indices_{};
    struct PointCaster {
        glm::mat4 model;
        Bounds bounds;
        std::uint32_t draw;
        std::uint32_t source;
        bool moving;
        float impostor_scale;
    };
    std::vector<PointCaster> point_casters_{};
    std::vector<std::uint32_t> moving_point_draws_{};
    std::size_t rigid_point_count_ = 0;
    bool point_partition_valid_ = false;
    std::uint64_t caster_revision_ = 0;
    std::vector<std::uint32_t> point_candidates_{};
    std::vector<std::uint32_t> shadow_model_draw_order_{};
    std::vector<std::uint32_t> opaque_model_draw_order_{};
    std::vector<std::uint32_t> spom_opaque_model_draw_order_{};
    std::vector<std::uint32_t> masked_model_draw_order_{};
    std::array<std::vector<std::uint32_t>, 4U> dynamic_shadow_cascade_draws_{};
    std::uint32_t max_skinned_pool_vertices_ = 0U;
    static constexpr std::uint32_t max_skinned_total_bones = 16'384U;
    struct SkinnedNodeSlot {
        SceneNodeId node_id{};
        std::uint32_t asset_index = 0U;
        std::uint32_t vertex_offset = 0U;
        std::uint32_t vertex_count = 0U;
        std::uint32_t bone_offset = 0U;
        std::uint32_t bone_count = 0U;
        std::uint32_t required_vertices = 0U;
        std::uint32_t last_skinned_vertices = 0U;
        std::uint32_t hair_history_vertices = 0U;
        float hair_remainder = 0.F;
        float hair_phase = 0.F;
        bool hair_active = false;
        bool hair_reset = true;
        bool hair_dispatch = false;
        std::optional<Bounds> posed_bounds{};
        bool initialized_prev_pool = false;
        std::uint8_t dirty_pools_remaining = 2U;
        std::uint64_t pose_revision = 1U;
        std::uint64_t bounds_pose_revision = 0U;
    };
    std::vector<SkinnedNodeSlot> skinned_node_slots_{};
    std::vector<std::uint32_t> skinned_slot_by_node_index_{};
    std::vector<glm::mat4> skinned_bone_matrices_{};
    std::uint64_t skin_palette_revision_ = 1U;
    DeviceObject<VkDescriptorSetLayout> skin_asset_set_layout_{};
    DeviceObject<VkDescriptorSetLayout> skin_frame_set_layout_{};
    DeviceObject<VkDescriptorPool> skin_descriptor_pool_{};
    DeviceObject<VkPipelineLayout> skin_pipeline_layout_{};
    DeviceObject<VkPipeline> skin_compute_pipeline_{};
    DeviceObject<VkPipeline> tressfx_pipeline_{};
    DeviceObject<VkPipeline> skin_range_pipeline_{};
    struct SkinRange {
        std::uint32_t group, slot;
        std::array<std::uint32_t, model_lod_count> ends;
    };
    static_assert(sizeof(SkinRange) == 32);
    std::vector<SkinRange> skin_ranges_{};
    std::array<GpuBuffer, 2U> skinned_vertex_pool_{};
    std::uint32_t skinned_pool_vertex_capacity_ = 0U;
    std::uint32_t skinned_pool_vertex_cursor_ = 0U;
    std::uint32_t skinning_pool_parity_ = 0U;
    bool skinning_resources_ready_ = false;
    std::uint64_t skinned_draw_revision_ = 1U;
    std::uint64_t packet_skinned_draw_revision_ = 0U;
    std::uint64_t packet_skin_palette_revision_ = 0U;
    static constexpr std::uint32_t maximum_editor_model_assets = 1'024U;
    static constexpr std::uint32_t maximum_editor_texture_assets = 4'096U;
    static constexpr std::uint32_t maximum_editor_material_descriptors = 4'096U;
    static constexpr VkDeviceSize maximum_editor_model_gpu_bytes =
        2ULL * 1024ULL * 1024ULL * 1024ULL;
    static constexpr VkDeviceSize maximum_single_editor_model_gpu_bytes =
        512ULL * 1024ULL * 1024ULL;
    static constexpr VkDeviceSize maximum_editor_texture_gpu_bytes =
        4ULL * 1024ULL * 1024ULL * 1024ULL;
    static constexpr VkDeviceSize maximum_single_editor_texture_gpu_bytes =
        512ULL * 1024ULL * 1024ULL;
    std::vector<EditorTextureAsset> editor_texture_assets_{};
    std::unordered_map<std::string, std::uint32_t, StringHash, std::equal_to<>>
        editor_texture_asset_lookup_{};
    std::vector<std::uint32_t> editor_model_sort_scratch_{};
    GpuTexture editor_default_base_color_texture_{};
    GpuTexture editor_default_normal_texture_{};
    GpuTexture editor_default_metallic_roughness_texture_{};
    GpuTexture editor_default_displacement_texture_{};
    // Append-only, aligned records. A published material's region is immutable
    // until the descriptor pool is retired at device-idle shutdown.
    GpuBuffer editor_material_emissive_factors_{};
    VkDeviceSize editor_material_emissive_stride_ = 0U;
    VkDeviceSize editor_model_gpu_bytes_ = 0U;
    // Optional topology gets its own quota so streaming it cannot evict ordinary scene geometry.
    static constexpr VkDeviceSize maximum_meshlet_gpu_bytes = 256ULL * 1024ULL * 1024ULL;
    VkDeviceSize meshlet_gpu_bytes_ = 0U;
    VkDeviceSize editor_texture_gpu_bytes_ = 0U;
    VkDeviceSize texture_budget_ = maximum_editor_texture_gpu_bytes;
    bool texture_budget_pressure_ = false;
    std::uint64_t texture_evictions_ = 0, reduced_textures_ = 0;
    std::uint32_t editor_material_descriptor_count_ = 0U;
    std::uint32_t spom_material_count_ = 0U;
    std::uint32_t editor_ground_count_ = 0U;
    std::uint32_t editor_cube_count_ = 0U;
    std::uint32_t authored_scene_object_count_ = 0U;
    std::uint64_t authored_scene_triangle_count_ = 0U;
    std::uint32_t total_model_instances_ = 0U;
    std::uint32_t alpha_masked_model_instances_ = 0U;
    std::uint64_t editor_scene_revision_ = 1U;
    std::uint64_t editor_viewport_generation_ = 0U;
    std::uint64_t swapchain_generation_ = 1U;
    bool editor_terrain_visible_ = false;
    bool editor_sky_visible_ = false;
    bool editor_sun_visible_ = false;
    struct RenderEffect {
        SceneEffect effect;
        glm::mat4 projector_from_world{1.F};
    };
    std::vector<RenderEffect> scene_effects_{};
    ParticleBursts particle_bursts_{};
    [[nodiscard]] bool has_scene_effects() const noexcept { return !scene_effects_.empty() || !particle_bursts_.empty(); }
    double particle_time_seconds_ = 0;
    DeviceObject<VkPipelineLayout> effect_layout_{};
    GraphicsPipeline* particle_pipeline_{};
    GraphicsPipeline* cpu_particle_pipeline_{};
    GraphicsPipeline* decal_pipeline_{};
    static constexpr std::uint32_t max_cpu_particles = 65536;
    std::array<GpuBuffer, max_frames_in_flight> cpu_particle_buffers_{};
    std::vector<glm::vec4> particle_seeds_{}, cpu_particles_{};
    void draw_scene_effects(VkCommandBuffer command, VkDescriptorSet descriptors, VkExtent2D extent);
    [[nodiscard]] bool ocean_reflections_active() const noexcept {
        return authored_scene_enabled_ && editor_ocean_visible_ && editor_ocean_.shore_reflections > 0.0F &&
            ocean_shader_directory_.empty();
    }
    bool scene_diagnostic_hud_ = true;
    bool editor_ocean_visible_ = false;
    std::shared_ptr<const OceanBathymetry> ocean_bathymetry_{};
    float editor_ocean_height_ = 0.0F;
    OceanSettings editor_ocean_{};
    std::array<SceneWaterBody, max_inland_waters> inland_waters_{};
    std::uint32_t inland_water_count_ = 0;
    bool authored_scene_enabled_ = false;
    bool editor_output_enabled_ = false;
    GpuTexture game_ui_atlas_{};
    DeviceObject<VkDescriptorSetLayout> game_ui_set_layout_{};
    DeviceObject<VkDescriptorPool> game_ui_pool_{};
    VkDescriptorSet game_ui_set_ = VK_NULL_HANDLE;
    DeviceObject<VkPipelineLayout> game_ui_pipeline_layout_{};
    GraphicsPipeline* game_ui_direct_pipeline_{};
    GraphicsPipeline* game_ui_post_pipeline_{};
    std::vector<GameUiVertex> game_ui_pending_vertices_{};
    bool game_ui_sdf_enabled_ = true;
#endif
};

} // namespace nane
