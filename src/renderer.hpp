#pragma once
#include "scene_draw_capacity.hpp"
#include "project_surface.hpp"
#include "mesh_shader_mode.hpp"

#include "asset_preparation.hpp"
#include "camera_projection.hpp"
#include "cli_options.hpp"
#include "depth_prepass.hpp"
#include "lod_transition.hpp"
#include "exposure.hpp"
#include "fog.hpp"
#include "hair_rendering.hpp"
#include "thunderstorm.hpp"
#include "color_grading.hpp"
#include "subsurface.hpp"
#include "lighting.hpp"
#include "performance_metrics.hpp"
#include "runtime_scene.hpp"
#include "bounds_hierarchy.hpp"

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
#include <memory>
#include <vector>

#include "cooked_model_asset.hpp"
#include "cooked_texture_asset.hpp"
#include "game_overlay.hpp"
#include "scene_document.hpp"
#include "skeletal_animation.hpp"
struct ImDrawData;

namespace nane {

struct ScreenshotCapture {
    std::vector<std::uint8_t> rgba;
    std::string error;
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    [[nodiscard]] explicit operator bool() const noexcept {
        return error.empty() && !rgba.empty();
    }
};

struct SkyPanorama {
    std::filesystem::path image; // optional application-supplied texture
    bool studio_lighting = false;
};

struct RenderExtent {
    std::uint32_t width{}, height{};
};

// A click travels with its frame. The caller owns the document and selection
// epochs. An absent result means cancelled, an empty ScenePick means background.
struct ViewportPick {
    glm::vec2 uv{};
    std::uint64_t document{}, revision{}, selection_epoch{}, token{};
    SceneNodeId restrict_to{};
    bool extend{};
    std::optional<ScenePick> result{};
};

struct RenderDeviceInfo {
    std::string_view backend, name;
    std::uint32_t vendor_id{}, device_id{}, driver_version{};
    std::uint32_t api_major{}, api_minor{}, api_patch{};
    bool validation{}, gpu_timestamps{}, tessellation{};
    std::uint32_t max_tessellation_level{};
};

// The selected provider owns the device, presentation and all in-flight resources.
class RenderGui;
class Renderer final {
public:
    explicit Renderer(SkyPanorama panorama = {});
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    [[nodiscard]] static SDL_WindowFlags window_flags() noexcept;
    void initialize(SDL_Window* window, bool validation, PresentPreference present, RunMode mode,
                    std::uint32_t instances, std::uint32_t workload, AntiAliasingSettings aa,
                    bool capture, bool editor = false, bool authored = false, LightingSettings lighting = {},
                    RenderFixture fixture = RenderFixture::none, ModelVertexFormat vertices = ModelVertexFormat::automatic,
                    const std::filesystem::path& ocean_shader_directory = {}, bool cluster_lod = false,
                    std::uint32_t scene_draw_capacity = default_scene_draw_capacity,
                    MeshShaderMode mesh_shaders = MeshShaderMode::off,
                    const std::filesystem::path& surface_shader_directory = {},
                    const std::optional<SolarDay>& solar_day = {});
    void shutdown() noexcept;
    [[nodiscard]] bool wait_idle() const noexcept;
    [[nodiscard]] RenderDeviceInfo device_info() const noexcept;
    [[nodiscard]] RenderExtent surface_extent() const noexcept;
    [[nodiscard]] const char* present_mode_name() const noexcept;
    [[nodiscard]] std::vector<std::string_view> available_present_modes() const;
    [[nodiscard]] std::uint32_t surface_image_count() const noexcept;

    struct RenderedNodeDiagnostics {
        bool in_runtime_transforms = false;
        bool in_scene_packet = false;
        TransformRows runtime_current{};
        TransformRows runtime_previous{};
        TransformRows packet_current{};
        TransformRows packet_previous{};
        bool has_model_draw = false;
        bool uses_skinned_pool = false;
        std::int32_t draw_vertex_offset = 0;
        bool has_visibility_group = false;
        std::int32_t group_vertex_offset = 0;
        std::uint32_t group_force_lod0 = 0U;
        std::array<std::uint32_t, model_lod_count> group_lod_counts{};
        std::array<std::int32_t, model_lod_count> indirect_vertex_offsets{};
        std::array<std::uint32_t, model_lod_count> indirect_index_counts{};
    };
    void set_mesh_shader_drawing(bool enabled) noexcept;
    [[nodiscard]] MeshShaderStats mesh_shader_stats() const noexcept;
    [[nodiscard]] unsigned snow_grid_triangles() const noexcept;
    [[nodiscard]] ModelVertexFormat model_vertex_format_actual() const noexcept;
    // In editor output mode a null UI packet renders only the scene texture.
    [[nodiscard]] bool draw_frame(
        FrameTimings& timings,
        const glm::mat4& view_matrix,
        ImDrawData* editor_draw_data = nullptr,
        SpotShadowSelector spot_selector = {}
    );
    void record_metrics(const FrameTimings& timings) noexcept;
    [[nodiscard]] const LightingSettings &lighting_settings() const noexcept;
    [[nodiscard]] const SolarOrbit& solar_orbit() const noexcept;
    [[nodiscard]] const LightingStatistics &lighting_statistics() const noexcept;
    [[nodiscard]] bool set_runtime_lights(std::span<const RuntimePointLight> lights, float scale) noexcept;
    [[nodiscard]] bool set_surface_data(SurfaceData map) noexcept;
    [[nodiscard]] bool set_snow_tile(SnowTile tile) noexcept;
    [[nodiscard]] std::uint32_t local_light_count() const noexcept;
    [[nodiscard]] bool set_local_light_backend(LocalLightBackend backend) noexcept;
    [[nodiscard]] LocalLightBackend local_light_backend() const noexcept;
    [[nodiscard]] LocalLightBackend local_light_backend_actual() const noexcept;
    [[nodiscard]] const LocalLightStatistics& local_light_statistics() const noexcept;
    [[nodiscard]] bool gi_provisioned() const noexcept;
    [[nodiscard]] bool background_gi_supported() const noexcept;
    [[nodiscard]] bool background_gi_enabled() const noexcept;
    [[nodiscard]] bool background_clouds_enabled() const noexcept;
    [[nodiscard]] bool background_snow_enabled() const noexcept;
    [[nodiscard]] std::uint32_t gpu_grass_instances() const noexcept;
    [[nodiscard]] float gpu_grass_wind_seconds() const noexcept;
    [[nodiscard]] bool set_lighting_settings(LightingSettings settings) noexcept;
    [[nodiscard]] ToneMapper tone_mapper() const noexcept;
    [[nodiscard]] DepthPrepass depth_prepass() const noexcept;
    [[nodiscard]] bool wireframe_supported() const noexcept;
    [[nodiscard]] bool wireframe() const noexcept;
    [[nodiscard]] bool set_wireframe(bool enabled) noexcept;
    // Editor background only. Zero restores the authored sky. A negative step
    // keeps the neutral studio backdrop without drawing its ruler.
    void set_studio_grid(float major_metres, float contact_radius = 0.F) noexcept;
    [[nodiscard]] DepthPrepass depth_prepass_actual() const noexcept;
    [[nodiscard]] LodFadePattern lod_fade_pattern() const noexcept;
    [[nodiscard]] float lod_fade_seconds() const noexcept;
    [[nodiscard]] LodFadePattern lod_fade_actual() const noexcept;
    [[nodiscard]] bool set_lod_fade(LodFadePattern pattern, float seconds) noexcept;
    [[nodiscard]] HairRenderSettings hair_render_settings() const noexcept;
    [[nodiscard]] bool set_hair_render_settings(HairRenderSettings settings) noexcept;
    [[nodiscard]] HairDrawStats hair_draw_stats() const noexcept;
    [[nodiscard]] bool set_depth_prepass(
        DepthPrepass mode, bool explicit_override = true) noexcept;
    [[nodiscard]] bool set_tone_mapper(ToneMapper mapper) noexcept;
    [[nodiscard]] const ExposureSettings& exposure_settings() const noexcept;
    [[nodiscard]] bool set_exposure_settings(ExposureSettings settings) noexcept;
    [[nodiscard]] ExposureMode exposure_mode_actual() const noexcept;
    [[nodiscard]] const ExposureGpuReadback& exposure_state() const noexcept;
    void request_exposure_reset() noexcept;
    void set_vertical_fov_degrees(const float degrees) noexcept;
    [[nodiscard]] float vertical_fov_degrees() const noexcept;
    void set_camera_exposure_offset_ev(const float offset_ev) noexcept;
    [[nodiscard]] float camera_exposure_offset_ev() const noexcept;
    void set_camera_focus_state(const CameraFocusState& state) noexcept;
    [[nodiscard]] const CameraFocusState& camera_focus_state() const noexcept;
    void notify_camera_cut() noexcept;
    [[nodiscard]] ColorGrading color_grading() const noexcept;
    [[nodiscard]] ColorGrading color_grading_actual() const noexcept;
    [[nodiscard]] ColorGradingLutSize color_grading_lut_size() const noexcept;
    [[nodiscard]] bool set_color_grading(
        ColorGrading grading,
        ColorGradingLutSize size) noexcept;
    [[nodiscard]] bool set_subsurface_mode(SubsurfaceMode mode) noexcept;
    [[nodiscard]] SubsurfaceMode subsurface_mode() const noexcept;
    [[nodiscard]] SubsurfaceMode subsurface_mode_actual() const noexcept;
    [[nodiscard]] bool subsurface_resources_provisioned() const noexcept;
    [[nodiscard]] std::uint64_t subsurface_resident_bytes() const noexcept;
    [[nodiscard]] std::uint32_t subsurface_active_material_count() const noexcept;
    [[nodiscard]] std::uint32_t shadow_resolution() const noexcept;
    [[nodiscard]] std::string_view shadow_depth_format() const noexcept;
    [[nodiscard]] bool shadow_linear_filter() const noexcept;
    [[nodiscard]] bool supports_shadow_resolution(std::uint32_t resolution) const noexcept;
    void set_lighting_paused(bool paused) noexcept;
    void request_resize() noexcept;
    void toggle_vsync();
    void set_present_mode(PresentPreference preference);
    void set_vsync(bool enabled);
    void reset_metrics() noexcept;
    void print_metrics() const;
    void set_mode(RunMode mode) noexcept;
    void set_instance_count(std::uint32_t count) noexcept;
    void set_gpu_workload_iterations(std::uint32_t iterations) noexcept;
    void adjust_load(int direction) noexcept;
    void cycle_anti_aliasing();
    [[nodiscard]] bool set_anti_aliasing(AntiAliasingMethod method) noexcept;
    [[nodiscard]] bool set_smaa_mode(SmaaMode mode) noexcept;
    void set_vegetation_aa(bool enabled) noexcept;
    [[nodiscard]] bool vegetation_aa_enabled() const noexcept;
    [[nodiscard]] bool vegetation_aa_active() const noexcept;
    [[nodiscard]] bool set_motion_blur_settings(
        MotionBlurSettings settings) noexcept;
    [[nodiscard]] bool set_fog_settings(const FogSettings& settings) noexcept;
    [[nodiscard]] const FogSettings& fog_settings() const noexcept;
    [[nodiscard]] bool bloom_enabled() const noexcept;
    [[nodiscard]] bool set_bloom_enabled(bool enabled) noexcept;
    void bind_project_services(NaneServices services) noexcept;
    void reset_weather(const WeatherSettings& weather) noexcept;
    void set_weather_paused(bool paused) noexcept;
    Thunderstorm& thunderstorm() noexcept;
    const Thunderstorm& thunderstorm() const noexcept;
    const StormSettings& current_storm() const noexcept;
    void set_ocean_surface(const OceanSettings& ocean) noexcept;
    [[nodiscard]] WaterSoundMix water_sound(glm::vec3 listener) const noexcept;
    const WeatherSystem& weather() const noexcept;
    bool snow_active() const noexcept;
    bool rain_active() const noexcept;
    bool rain_sheltered() const noexcept;
    void update_baked_probe_volume(const SceneDocument& scene);
    void update_rain_shelters(const SceneDocument& scene, glm::vec3 camera);
    void set_weather(const WeatherSettings& weather) noexcept;
    [[nodiscard]] const CloudSettings& current_clouds() const noexcept;
    [[nodiscard]] bool clouds_active() const noexcept;
    [[nodiscard]] bool fog_supported() const noexcept;
    [[nodiscard]] bool fog_active() const noexcept;
    [[nodiscard]] MotionBlurSettings motion_blur_settings() const noexcept;
    [[nodiscard]] MotionBlurMode motion_blur_mode_actual() const noexcept;
    void adjust_anti_aliasing_quality(int direction) noexcept;
    [[nodiscard]] bool request_screenshot() noexcept;
    [[nodiscard]] std::optional<ScreenshotCapture>
        take_completed_screenshot() noexcept;
    [[nodiscard]] PerformanceSnapshot metrics_snapshot(
        bool include_percentile = true) const noexcept;
    [[nodiscard]] RunMode mode() const noexcept;
    [[nodiscard]] std::uint32_t instance_count() const noexcept;
    [[nodiscard]] std::uint64_t triangle_count() const noexcept;
    [[nodiscard]] std::uint32_t gpu_workload_iterations() const noexcept;
    [[nodiscard]] AntiAliasingSettings anti_aliasing() const noexcept;
    [[nodiscard]] AntiAliasingMethod anti_aliasing_requested_method() const noexcept;
    [[nodiscard]] bool supports_msaa(AntiAliasingMethod method) const noexcept;
    [[nodiscard]] std::uint32_t anti_aliasing_sample_count_actual() const noexcept;
    [[nodiscard]] std::uint64_t msaa_resident_bytes() const noexcept;
    [[nodiscard]] std::uint64_t smaa_history_resident_bytes() const noexcept;
    [[nodiscard]] bool smaa_history_valid() const noexcept;
    [[nodiscard]] std::uint32_t smaa_temporal_phase() const noexcept;
    [[nodiscard]] RenderExtent msaa_target_extent() const noexcept;
    [[nodiscard]] std::string_view msaa_depth_format_name() const noexcept;
    [[nodiscard]] RenderExtent render_extent() const noexcept;
    [[nodiscard]] RenderExtent output_extent() const noexcept;
    void set_game_overlay_vertices(std::span<const GameUiVertex> vertices);
    void set_game_ui_font_atlas(const GameUiFontAtlas& atlas);
    [[nodiscard]] bool fsr3_available() const noexcept;
    [[nodiscard]] std::string_view fsr3_version() const noexcept;
    [[nodiscard]] std::string_view anti_aliasing_quality_name() const noexcept;
    [[nodiscard]] std::uint32_t max_instance_capacity() const noexcept;
    [[nodiscard]] static constexpr std::uint32_t max_gpu_workload_iterations() noexcept { return 4096U; }
    [[nodiscard]] bool screenshot_supported() const noexcept;
    [[nodiscard]] bool screenshot_pending() const noexcept;
    [[nodiscard]] bool initialized() const noexcept;
    [[nodiscard]] bool prepare_editor_model(
        const std::filesystem::path& asset_root,
        std::string_view relative_path,
        SceneTransform& recommended_transform,
        std::string& error);
    void enable_async_assets();
    void set_texture_budget(std::uint32_t mib);
    bool weighted_transparency_active() const noexcept;
    std::uint64_t texture_budget() const noexcept;
    std::uint64_t texture_evictions() const noexcept;
    std::uint64_t reduced_textures() const noexcept;
    void set_weighted_transparency(bool enabled) noexcept;
    [[nodiscard]] bool poll_assets();
    [[nodiscard]] bool assets_pending() const noexcept;
    [[nodiscard]] std::size_t upload_high_water() const noexcept;
    [[nodiscard]] bool tessellation_supported() const noexcept;
    [[nodiscard]] std::uint32_t tessellated_material_count() const noexcept;
    [[nodiscard]] bool spom_supported() const noexcept;
    [[nodiscard]] std::uint32_t spom_material_count() const noexcept;
    [[nodiscard]] bool update_editor_scene(
        const SceneRenderView& view,
        const std::filesystem::path& asset_root,
        std::string& error);
    [[nodiscard]] bool set_runtime_transform(SceneNodeId id, TransformRows transform) noexcept;
    [[nodiscard]] bool emit_particle_burst(const ParticleLayer& layer, const glm::mat4& world) noexcept;
    void clear_particle_bursts() noexcept;
    [[nodiscard]] std::optional<float> snow_height(glm::vec2 xz) const noexcept;
    bool press_snow(glm::vec3 sole, glm::vec2 forward, float pressure) noexcept;
    void clear_snow_tracks() noexcept;
    void set_visibility_settings(VisibilitySettings settings) noexcept;
    [[nodiscard]] const VisibilitySettings &visibility_settings() const noexcept;
    [[nodiscard]] bool gpu_visibility_active() const noexcept;
    [[nodiscard]] bool gpu_visibility_available() const noexcept;
    [[nodiscard]] bool cluster_lod_supported() const noexcept;
    [[nodiscard]] bool cluster_lod_enabled() const noexcept;
    [[nodiscard]] bool set_cluster_lod(bool enabled);
    [[nodiscard]] const char *visibility_backend() const noexcept;
    [[nodiscard]] const char *cpu_culling_path() const noexcept;
    [[nodiscard]] bool coarse_depth_order_active() const noexcept;
    [[nodiscard]] unsigned terrain_lod() const noexcept;
    [[nodiscard]] const VisibilityStatistics &visibility_statistics() const noexcept;
    // Subset of occlusion_rejected hidden by atmospheric fog or blowing snow.
    [[nodiscard]] std::uint32_t weather_rejected() const noexcept;
    [[nodiscard]] bool apply_editor_material(
        std::string_view material_relative_path,
        PbrMaterial material,
        MaterialTessellation tessellation,
        std::optional<std::uint32_t> coverage = std::nullopt) noexcept;
    void invalidate_editor_scene() noexcept;
    void reset_editor_asset_cache();
    [[nodiscard]] bool replace_editor_preview_model(const PreparedModel& prepared, std::string& error);
    [[nodiscard]] bool prepare_editor_viewport(RenderExtent extent);
    [[nodiscard]] RenderExtent editor_viewport_extent() const noexcept;
    [[nodiscard]] std::uint64_t editor_viewport_generation() const noexcept;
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
    [[nodiscard]] std::uint32_t skinning_active_node_count() const noexcept;
    [[nodiscard]] std::size_t resident_editor_model_count() const noexcept;
    [[nodiscard]] std::size_t resident_editor_texture_count() const noexcept;
    [[nodiscard]] std::uint64_t editor_model_gpu_bytes() const noexcept;
    [[nodiscard]] std::uint64_t editor_texture_gpu_bytes() const noexcept;
    struct ModelLodDraw {
        SceneNodeId node;
        std::string_view material;
        std::uint32_t level;
        std::uint32_t triangles;
    };
    using SkinnedLodDraw = ModelLodDraw;
    [[nodiscard]] std::vector<ModelLodDraw> visible_model_lods(bool skinned_only) const;
    [[nodiscard]] std::vector<SkinnedLodDraw> visible_skinned_lods() const { return visible_model_lods(true); }
    [[nodiscard]] RenderedNodeDiagnostics inspect_rendered_node(SceneNodeId id) const noexcept;
    [[nodiscard]] std::uint64_t runtime_transform_revision() const noexcept;
    [[nodiscard]] std::uint64_t skinned_draw_revision() const noexcept;
    [[nodiscard]] std::uint64_t gpu_scene_revision() const noexcept;
    void snap_runtime_transforms() noexcept;
    [[nodiscard]] bool editor_scene_needs_sync() const noexcept;
    [[nodiscard]] std::uint64_t swapchain_generation() const noexcept;

private:
    friend class RenderGui;
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace nane
