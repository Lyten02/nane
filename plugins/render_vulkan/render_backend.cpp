#include "render_state.hpp"

namespace nane {

Renderer::Renderer(SkyPanorama panorama) : state_(std::make_unique<State>(std::move(panorama))) {}
Renderer::~Renderer() = default;

SDL_WindowFlags Renderer::window_flags() noexcept { return SDL_WINDOW_VULKAN; }

void Renderer::initialize(SDL_Window* window, bool validation, PresentPreference present, RunMode mode,
                          std::uint32_t instances, std::uint32_t workload, AntiAliasingSettings aa,
                          bool capture, bool editor, bool authored, LightingSettings lighting,
                          RenderFixture fixture, ModelVertexFormat vertices,
                          const std::filesystem::path& ocean_shader_directory, bool cluster_lod, std::uint32_t scene_draw_capacity, MeshShaderMode mesh_shaders,
                          const std::filesystem::path& surface_shader_directory, const std::optional<SolarDay>& solar_day) {
    state_->device.initialize(window, validation, mesh_shaders != MeshShaderMode::off);
    const auto preference = present == PresentPreference::mailbox ? VK_PRESENT_MODE_MAILBOX_KHR :
        present == PresentPreference::fifo ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    state_->renderer.initialize(state_->device, window, preference, mode, instances, workload, aa,
                                capture, editor, authored, lighting, fixture, vertices, ocean_shader_directory, cluster_lod,
                                scene_draw_capacity, mesh_shaders, surface_shader_directory, solar_day);
}

bool Renderer::wait_idle() const noexcept {
    if (!state_->device.device()) return true;
    const auto result = vkDeviceWaitIdle(state_->device.device());
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "Device wait failed: %d\n", result);
        return false;
    }
    return true;
}

void Renderer::shutdown() noexcept {
    state_->renderer.shutdown();
    state_->device.shutdown();
}

RenderDeviceInfo Renderer::device_info() const noexcept {
    const auto& device = state_->device;
    const auto& p = device.properties();
    return {"vulkan", p.deviceName, p.vendorID, p.deviceID, p.driverVersion,
            VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
            device.validation_enabled(), device.timestamp_valid_bits() > 0, device.tessellation_shader_supported(),
            p.limits.maxTessellationGenerationLevel};
}

RenderExtent Renderer::surface_extent() const noexcept {
    const auto extent = state_->renderer.swapchain().extent();
    return {extent.width, extent.height};
}

const char* Renderer::present_mode_name() const noexcept {
    return Swapchain::present_mode_name(state_->renderer.swapchain().present_mode());
}

std::vector<std::string_view> Renderer::available_present_modes() const {
    std::vector<std::string_view> modes;
    for (auto mode : state_->renderer.swapchain().available_present_modes()) {
        modes.emplace_back(Swapchain::present_mode_name(mode));
    }
    return modes;
}

std::uint32_t Renderer::surface_image_count() const noexcept {
    return static_cast<std::uint32_t>(state_->renderer.swapchain().images().size());
}

void Renderer::set_mesh_shader_drawing(bool enabled) noexcept { state_->renderer.set_mesh_shader_drawing(enabled); }

MeshShaderStats Renderer::mesh_shader_stats() const noexcept { return state_->renderer.mesh_shader_stats(); }
unsigned Renderer::snow_grid_triangles() const noexcept { return state_->renderer.snow_grid_triangles(); }

ModelVertexFormat Renderer::model_vertex_format_actual() const noexcept {
    return state_->renderer.model_vertex_format_actual();
}

bool Renderer::draw_frame(
        FrameTimings& timings,
        const glm::mat4& view_matrix,
        ImDrawData* editor_draw_data,
        SpotShadowSelector spot_selector
    ) {
    return state_->renderer.draw_frame(timings, view_matrix, spot_selector, editor_draw_data);
}

void Renderer::record_metrics(const FrameTimings& timings) noexcept {
    state_->renderer.record_metrics(timings);
}

const LightingSettings &Renderer::lighting_settings() const noexcept {
    return state_->renderer.lighting_settings();
}

const SolarOrbit& Renderer::solar_orbit() const noexcept {
    return state_->renderer.solar_orbit();
}

const LightingStatistics &Renderer::lighting_statistics() const noexcept {
    return state_->renderer.lighting_statistics();
}

bool Renderer::set_surface_data(SurfaceData map) noexcept {
    return state_->renderer.set_surface_data(map);
}

bool Renderer::set_snow_tile(SnowTile tile) noexcept {
    return state_->renderer.set_snow_tile(tile);
}

bool Renderer::set_runtime_lights(std::span<const RuntimePointLight> lights, float scale) noexcept {
    return state_->renderer.set_runtime_lights(lights, scale);
}

std::uint32_t Renderer::local_light_count() const noexcept {
    return state_->renderer.local_light_count();
}

bool Renderer::set_local_light_backend(LocalLightBackend backend) noexcept {
    return state_->renderer.set_local_light_backend(backend);
}

LocalLightBackend Renderer::local_light_backend() const noexcept {
    return state_->renderer.local_light_backend();
}

LocalLightBackend Renderer::local_light_backend_actual() const noexcept {
    return state_->renderer.local_light_backend_actual();
}

const LocalLightStatistics& Renderer::local_light_statistics() const noexcept {
    return state_->renderer.local_light_statistics();
}

bool Renderer::gi_provisioned() const noexcept {
    return state_->renderer.gi_provisioned();
}

bool Renderer::background_gi_supported() const noexcept {
    return state_->renderer.background_gi_supported();
}

bool Renderer::background_gi_enabled() const noexcept {
    return state_->renderer.background_gi_enabled();
}

bool Renderer::background_clouds_enabled() const noexcept {
    return state_->renderer.background_clouds_enabled();
}

bool Renderer::background_snow_enabled() const noexcept {
    return state_->renderer.background_snow_enabled();
}

std::uint32_t Renderer::gpu_grass_instances() const noexcept {
    return state_->renderer.gpu_grass_instances();
}

float Renderer::gpu_grass_wind_seconds() const noexcept {
    return state_->renderer.gpu_grass_wind_seconds();
}

bool Renderer::set_lighting_settings(LightingSettings settings) noexcept {
    return state_->renderer.set_lighting_settings(settings);
}

ToneMapper Renderer::tone_mapper() const noexcept {
    return state_->renderer.tone_mapper();
}

DepthPrepass Renderer::depth_prepass() const noexcept {
    return state_->renderer.depth_prepass();
}

bool Renderer::wireframe_supported() const noexcept { return state_->renderer.wireframe_supported(); }
bool Renderer::wireframe() const noexcept { return state_->renderer.wireframe(); }
bool Renderer::set_wireframe(bool enabled) noexcept { return state_->renderer.set_wireframe(enabled); }
void Renderer::set_studio_grid(float major_metres, float contact_radius) noexcept {
    state_->renderer.set_studio_grid(major_metres, contact_radius);
}

DepthPrepass Renderer::depth_prepass_actual() const noexcept {
    return state_->renderer.depth_prepass_actual();
}

LodFadePattern Renderer::lod_fade_pattern() const noexcept {
    return state_->renderer.lod_fade_pattern();
}

float Renderer::lod_fade_seconds() const noexcept {
    return state_->renderer.lod_fade_seconds();
}

LodFadePattern Renderer::lod_fade_actual() const noexcept {
    return state_->renderer.lod_fade_actual();
}

bool Renderer::set_lod_fade(LodFadePattern pattern, float seconds) noexcept {
    return state_->renderer.set_lod_fade(pattern, seconds);
}

HairRenderSettings Renderer::hair_render_settings() const noexcept {
    return state_->renderer.hair_render_settings();
}

bool Renderer::set_hair_render_settings(HairRenderSettings settings) noexcept {
    return state_->renderer.set_hair_render_settings(settings);
}

HairDrawStats Renderer::hair_draw_stats() const noexcept {
    return state_->renderer.hair_draw_stats();
}

bool Renderer::set_depth_prepass(
        DepthPrepass mode, bool explicit_override) noexcept {
    return state_->renderer.set_depth_prepass(mode, explicit_override);
}

bool Renderer::set_tone_mapper(ToneMapper mapper) noexcept {
    return state_->renderer.set_tone_mapper(mapper);
}

const ExposureSettings& Renderer::exposure_settings() const noexcept {
    return state_->renderer.exposure_settings();
}

bool Renderer::set_exposure_settings(ExposureSettings settings) noexcept {
    return state_->renderer.set_exposure_settings(settings);
}

ExposureMode Renderer::exposure_mode_actual() const noexcept {
    return state_->renderer.exposure_mode_actual();
}

const ExposureGpuReadback& Renderer::exposure_state() const noexcept {
    return state_->renderer.exposure_state();
}

void Renderer::request_exposure_reset() noexcept {
    state_->renderer.request_exposure_reset();
}

void Renderer::set_vertical_fov_degrees(const float degrees) noexcept {
    state_->renderer.set_vertical_fov_degrees(degrees);
}

float Renderer::vertical_fov_degrees() const noexcept {
    return state_->renderer.vertical_fov_degrees();
}

void Renderer::set_camera_exposure_offset_ev(const float offset_ev) noexcept {
    state_->renderer.set_camera_exposure_offset_ev(offset_ev);
}

float Renderer::camera_exposure_offset_ev() const noexcept {
    return state_->renderer.camera_exposure_offset_ev();
}

void Renderer::set_camera_focus_state(const CameraFocusState& state) noexcept {
    state_->renderer.set_camera_focus_state(state);
}

const CameraFocusState& Renderer::camera_focus_state() const noexcept {
    return state_->renderer.camera_focus_state();
}

void Renderer::notify_camera_cut() noexcept {
    state_->renderer.notify_camera_cut();
}

ColorGrading Renderer::color_grading() const noexcept {
    return state_->renderer.color_grading();
}

ColorGrading Renderer::color_grading_actual() const noexcept {
    return state_->renderer.color_grading_actual();
}

ColorGradingLutSize Renderer::color_grading_lut_size() const noexcept {
    return state_->renderer.color_grading_lut_size();
}

bool Renderer::set_color_grading(
        ColorGrading grading,
        ColorGradingLutSize size) noexcept {
    return state_->renderer.set_color_grading(grading, size);
}

bool Renderer::set_subsurface_mode(SubsurfaceMode mode) noexcept {
    return state_->renderer.set_subsurface_mode(mode);
}

SubsurfaceMode Renderer::subsurface_mode() const noexcept {
    return state_->renderer.subsurface_mode();
}

SubsurfaceMode Renderer::subsurface_mode_actual() const noexcept {
    return state_->renderer.subsurface_mode_actual();
}

bool Renderer::subsurface_resources_provisioned() const noexcept {
    return state_->renderer.subsurface_resources_provisioned();
}

std::uint64_t Renderer::subsurface_resident_bytes() const noexcept {
    return state_->renderer.subsurface_resident_bytes();
}

std::uint32_t Renderer::subsurface_active_material_count() const noexcept {
    return state_->renderer.subsurface_active_material_count();
}

std::uint32_t Renderer::shadow_resolution() const noexcept {
    return state_->renderer.shadow_resolution();
}

std::string_view Renderer::shadow_depth_format() const noexcept {
    return state_->renderer.shadow_depth_format();
}

bool Renderer::shadow_linear_filter() const noexcept {
    return state_->renderer.shadow_linear_filter();
}

bool Renderer::supports_shadow_resolution(std::uint32_t resolution) const noexcept {
    return state_->renderer.supports_shadow_resolution(resolution);
}

void Renderer::set_lighting_paused(bool paused) noexcept {
    state_->renderer.set_lighting_paused(paused);
}

void Renderer::request_resize() noexcept {
    state_->renderer.request_resize();
}

void Renderer::toggle_vsync() {
    state_->renderer.toggle_vsync();
}

void Renderer::set_present_mode(PresentPreference preference) {
    state_->renderer.set_present_mode(preference);
}

void Renderer::set_vsync(bool enabled) {
    state_->renderer.set_vsync(enabled);
}

void Renderer::reset_metrics() noexcept {
    state_->renderer.reset_metrics();
}

void Renderer::print_metrics() const {
    state_->renderer.print_metrics();
}

void Renderer::set_mode(RunMode mode) noexcept {
    state_->renderer.set_mode(mode);
}

void Renderer::set_instance_count(std::uint32_t count) noexcept {
    state_->renderer.set_instance_count(count);
}

void Renderer::set_gpu_workload_iterations(std::uint32_t iterations) noexcept {
    state_->renderer.set_gpu_workload_iterations(iterations);
}

void Renderer::adjust_load(int direction) noexcept {
    state_->renderer.adjust_load(direction);
}

void Renderer::cycle_anti_aliasing() {
    state_->renderer.cycle_anti_aliasing();
}

void Renderer::set_vegetation_aa(bool enabled) noexcept {
    state_->renderer.set_vegetation_aa(enabled);
}

bool Renderer::vegetation_aa_enabled() const noexcept {
    return state_->renderer.vegetation_aa_enabled();
}

bool Renderer::vegetation_aa_active() const noexcept {
    return state_->renderer.vegetation_aa_active();
}

bool Renderer::set_anti_aliasing(AntiAliasingMethod method) noexcept {
    return state_->renderer.set_anti_aliasing(method);
}

bool Renderer::set_smaa_mode(SmaaMode mode) noexcept {
    return state_->renderer.set_smaa_mode(mode);
}

bool Renderer::set_motion_blur_settings(
        MotionBlurSettings settings) noexcept {
    return state_->renderer.set_motion_blur_settings(settings);
}

bool Renderer::set_fog_settings(const FogSettings& settings) noexcept {
    return state_->renderer.set_fog_settings(settings);
}

const FogSettings& Renderer::fog_settings() const noexcept {
    return state_->renderer.fog_settings();
}

bool Renderer::bloom_enabled() const noexcept {
    return state_->renderer.bloom_enabled();
}

bool Renderer::set_bloom_enabled(bool enabled) noexcept {
    return state_->renderer.set_bloom_enabled(enabled);
}

void Renderer::reset_weather(const WeatherSettings& weather) noexcept {
    state_->renderer.reset_weather(weather);
}

void Renderer::set_weather_paused(bool paused) noexcept {
    state_->renderer.set_weather_paused(paused);
}

Thunderstorm& Renderer::thunderstorm() noexcept {
    return state_->renderer.thunderstorm();
}

const Thunderstorm& Renderer::thunderstorm() const noexcept {
    return state_->renderer.thunderstorm();
}

const StormSettings& Renderer::current_storm() const noexcept {
    return state_->renderer.current_storm();
}

void Renderer::set_ocean_surface(const OceanSettings& ocean) noexcept {
    state_->renderer.set_ocean_surface(ocean);
}

WaterSoundMix Renderer::water_sound(glm::vec3 listener) const noexcept {
    return state_->renderer.water_sound(listener);
}

void Renderer::bind_project_services(NaneServices services) noexcept {
    state_->renderer.bind_project_services(services);
}

const WeatherSystem& Renderer::weather() const noexcept {
    return state_->renderer.weather();
}

bool Renderer::snow_active() const noexcept { return state_->renderer.snow_active(); }

bool Renderer::rain_active() const noexcept {
    return state_->renderer.rain_active();
}

bool Renderer::rain_sheltered() const noexcept {
    return state_->renderer.rain_sheltered();
}

void Renderer::update_baked_probe_volume(const SceneDocument& scene) {
    state_->renderer.update_baked_probe_volume(scene);
}
void Renderer::update_rain_shelters(const SceneDocument& scene, glm::vec3 camera) {
    state_->renderer.update_rain_shelters(scene, camera);
}

void Renderer::set_weather(const WeatherSettings& weather) noexcept {
    state_->renderer.set_weather(weather);
}

const CloudSettings& Renderer::current_clouds() const noexcept {
    return state_->renderer.current_clouds();
}

bool Renderer::clouds_active() const noexcept {
    return state_->renderer.clouds_active();
}

bool Renderer::fog_supported() const noexcept {
    return state_->renderer.fog_supported();
}

bool Renderer::fog_active() const noexcept {
    return state_->renderer.fog_active();
}

MotionBlurSettings Renderer::motion_blur_settings() const noexcept {
    return state_->renderer.motion_blur_settings();
}

MotionBlurMode Renderer::motion_blur_mode_actual() const noexcept {
    return state_->renderer.motion_blur_mode_actual();
}

void Renderer::adjust_anti_aliasing_quality(int direction) noexcept {
    state_->renderer.adjust_anti_aliasing_quality(direction);
}

bool Renderer::request_screenshot() noexcept {
    return state_->renderer.request_screenshot();
}

std::optional<ScreenshotCapture>
        Renderer::take_completed_screenshot() noexcept {
    return state_->renderer.take_completed_screenshot();
}

PerformanceSnapshot Renderer::metrics_snapshot(
        bool include_percentile) const noexcept {
    return state_->renderer.metrics_snapshot(include_percentile);
}

RunMode Renderer::mode() const noexcept {
    return state_->renderer.mode();
}

std::uint32_t Renderer::instance_count() const noexcept {
    return state_->renderer.instance_count();
}

std::uint64_t Renderer::triangle_count() const noexcept {
    return state_->renderer.triangle_count();
}

std::uint32_t Renderer::gpu_workload_iterations() const noexcept {
    return state_->renderer.gpu_workload_iterations();
}

AntiAliasingSettings Renderer::anti_aliasing() const noexcept {
    return state_->renderer.anti_aliasing();
}

AntiAliasingMethod Renderer::anti_aliasing_requested_method() const noexcept {
    return state_->renderer.anti_aliasing_requested_method();
}

bool Renderer::supports_msaa(AntiAliasingMethod method) const noexcept {
    return state_->renderer.supports_msaa(method);
}

std::uint32_t Renderer::anti_aliasing_sample_count_actual() const noexcept {
    return state_->renderer.anti_aliasing_sample_count_actual();
}

std::uint64_t Renderer::msaa_resident_bytes() const noexcept {
    return state_->renderer.msaa_resident_bytes();
}

std::uint64_t Renderer::smaa_history_resident_bytes() const noexcept {
    return state_->renderer.smaa_history_resident_bytes();
}

bool Renderer::smaa_history_valid() const noexcept {
    return state_->renderer.smaa_history_valid();
}

std::uint32_t Renderer::smaa_temporal_phase() const noexcept {
    return state_->renderer.smaa_temporal_phase();
}

RenderExtent Renderer::msaa_target_extent() const noexcept {
    const auto extent = state_->renderer.msaa_target_extent();
    return {extent.width, extent.height};
}

std::string_view Renderer::msaa_depth_format_name() const noexcept {
    return state_->renderer.msaa_depth_format_name();
}

RenderExtent Renderer::render_extent() const noexcept {
    const auto extent = state_->renderer.render_extent();
    return {extent.width, extent.height};
}

RenderExtent Renderer::output_extent() const noexcept {
    const auto extent = state_->renderer.output_extent();
    return {extent.width, extent.height};
}

void Renderer::set_game_overlay_vertices(std::span<const GameUiVertex> vertices) {
    state_->renderer.set_game_overlay_vertices(vertices);
}

void Renderer::set_game_ui_font_atlas(const GameUiFontAtlas& atlas) {
    state_->renderer.set_game_ui_font_atlas(atlas);
}

bool Renderer::fsr3_available() const noexcept {
    return state_->renderer.fsr3_available();
}

std::string_view Renderer::fsr3_version() const noexcept {
    return state_->renderer.fsr3_version();
}

std::string_view Renderer::anti_aliasing_quality_name() const noexcept {
    return state_->renderer.anti_aliasing_quality_name();
}

std::uint32_t Renderer::max_instance_capacity() const noexcept {
    return state_->renderer.max_instance_capacity();
}

bool Renderer::screenshot_supported() const noexcept {
    return state_->renderer.screenshot_supported();
}

bool Renderer::screenshot_pending() const noexcept {
    return state_->renderer.screenshot_pending();
}

bool Renderer::initialized() const noexcept {
    return state_->renderer.initialized();
}

bool Renderer::prepare_editor_model(
        const std::filesystem::path& asset_root,
        std::string_view relative_path,
        SceneTransform& recommended_transform,
        std::string& error) {
    return state_->renderer.prepare_editor_model(asset_root, relative_path, recommended_transform, error);
}

void Renderer::enable_async_assets() {
    state_->renderer.enable_async_assets();
}

void Renderer::set_texture_budget(std::uint32_t mib) {
    state_->renderer.set_texture_budget(mib);
}

bool Renderer::weighted_transparency_active() const noexcept {
    return state_->renderer.weighted_transparency_active();
}

std::uint64_t Renderer::texture_budget() const noexcept {
    return state_->renderer.texture_budget();
}

std::uint64_t Renderer::texture_evictions() const noexcept {
    return state_->renderer.texture_evictions();
}

std::uint64_t Renderer::reduced_textures() const noexcept {
    return state_->renderer.reduced_textures();
}

void Renderer::set_weighted_transparency(bool enabled) noexcept {
    state_->renderer.set_weighted_transparency(enabled);
}

bool Renderer::poll_assets() {
    return state_->renderer.poll_assets();
}

bool Renderer::assets_pending() const noexcept {
    return state_->renderer.assets_pending();
}

std::size_t Renderer::upload_high_water() const noexcept {
    return state_->renderer.upload_high_water();
}

bool Renderer::tessellation_supported() const noexcept {
    return state_->device.tessellation_shader_supported();
}

std::uint32_t Renderer::tessellated_material_count() const noexcept {
    return 0U;
}

bool Renderer::spom_supported() const noexcept {
    return state_->renderer.spom_supported();
}

std::uint32_t Renderer::spom_material_count() const noexcept {
    return state_->renderer.spom_material_count();
}

bool Renderer::update_editor_scene(
        const SceneRenderView& view,
        const std::filesystem::path& asset_root,
        std::string& error) {
    return state_->renderer.update_editor_scene(view, asset_root, error);
}

bool Renderer::set_runtime_transform(SceneNodeId id, TransformRows transform) noexcept {
    return state_->renderer.set_runtime_transform(id, transform);
}

bool Renderer::emit_particle_burst(const ParticleLayer& layer, const glm::mat4& world) noexcept {
    return state_->renderer.emit_particle_burst(layer, world);
}

std::optional<float> Renderer::snow_height(glm::vec2 xz) const noexcept { return state_->renderer.snow_height(xz); }

bool Renderer::press_snow(glm::vec3 sole, glm::vec2 forward, float pressure) noexcept {
    return state_->renderer.press_snow(sole, forward, pressure);
}

void Renderer::clear_snow_tracks() noexcept { state_->renderer.clear_snow_tracks(); }

void Renderer::clear_particle_bursts() noexcept {
    state_->renderer.clear_particle_bursts();
}

void Renderer::set_visibility_settings(VisibilitySettings settings) noexcept {
    state_->renderer.set_visibility_settings(settings);
}

const VisibilitySettings &Renderer::visibility_settings() const noexcept {
    return state_->renderer.visibility_settings();
}

bool Renderer::gpu_visibility_active() const noexcept {
    return state_->renderer.gpu_visibility_active();
}

bool Renderer::cluster_lod_supported() const noexcept {
    return state_->renderer.cluster_lod_supported();
}

bool Renderer::cluster_lod_enabled() const noexcept {
    return state_->renderer.cluster_lod_enabled();
}

bool Renderer::set_cluster_lod(bool enabled) {
    return state_->renderer.set_cluster_lod(enabled);
}

bool Renderer::gpu_visibility_available() const noexcept {
    return state_->renderer.gpu_visibility_available();
}

const char *Renderer::visibility_backend() const noexcept {
    return state_->renderer.visibility_backend();
}

const char *Renderer::cpu_culling_path() const noexcept {
    return state_->renderer.cpu_culling_path();
}

bool Renderer::coarse_depth_order_active() const noexcept {
    return state_->renderer.coarse_depth_order_active();
}

unsigned Renderer::terrain_lod() const noexcept {
    return state_->renderer.terrain_lod();
}

const VisibilityStatistics &Renderer::visibility_statistics() const noexcept {
    return state_->renderer.visibility_statistics();
}

std::uint32_t Renderer::weather_rejected() const noexcept {
    return state_->renderer.weather_rejected();
}

bool Renderer::apply_editor_material(
        std::string_view material_relative_path,
        PbrMaterial material,
        MaterialTessellation tessellation,
        std::optional<std::uint32_t> coverage) noexcept {
    return state_->renderer.apply_editor_material(material_relative_path, material, tessellation, coverage);
}

void Renderer::invalidate_editor_scene() noexcept {
    state_->renderer.invalidate_editor_scene();
}

void Renderer::reset_editor_asset_cache() {
    state_->renderer.reset_editor_asset_cache();
}

bool Renderer::replace_editor_preview_model(const PreparedModel& prepared, std::string& error) {
    return state_->renderer.replace_editor_preview_model(prepared, error);
}

bool Renderer::prepare_editor_viewport(RenderExtent extent) {
    return state_->renderer.prepare_editor_viewport({extent.width, extent.height});
}

RenderExtent Renderer::editor_viewport_extent() const noexcept {
    const auto extent = state_->renderer.editor_viewport_extent();
    return {extent.width, extent.height};
}

std::uint64_t Renderer::editor_viewport_generation() const noexcept {
    return state_->renderer.editor_viewport_generation();
}

void Renderer::set_editor_selection(const SceneDocument& scene, ScenePick active, std::span<const SceneNodeId> others) {
    state_->renderer.set_editor_selection(scene, active, others);
}
bool Renderer::request_viewport_pick(const ViewportPick& pick) noexcept {
    return state_->renderer.request_viewport_pick(pick);
}

std::optional<ViewportPick> Renderer::take_viewport_pick() noexcept {
    return state_->renderer.take_viewport_pick();
}

ScenePick Renderer::pick_editor_instance(glm::vec3 origin, glm::vec3 direction, SceneNodeId restrict_to) const noexcept {
    return state_->renderer.pick_editor_instance(origin, direction, restrict_to);
}

std::optional<SceneNodeId> Renderer::pick_editor_scene(
        glm::vec3 ray_origin,
        glm::vec3 ray_direction) const noexcept {
    return state_->renderer.pick_editor_scene(ray_origin, ray_direction);
}

std::optional<Bounds> Renderer::editor_node_bounds(
        SceneNodeId id, PlacementId placement) const noexcept {
    return state_->renderer.editor_node_bounds(id, placement);
}

const CookedModelCollision* Renderer::editor_model_collision(
        std::string_view relative_path) const noexcept {
    return state_->renderer.editor_model_collision(relative_path);
}

const CookedSkeletonAsset* Renderer::find_model_skeleton(
        std::string_view relative_path) const noexcept {
    return state_->renderer.find_model_skeleton(relative_path);
}

const std::vector<AnimationClip>* Renderer::find_model_animations(
        std::string_view relative_path) const noexcept {
    return state_->renderer.find_model_animations(relative_path);
}

void Renderer::set_skinned_model_pose(
        SceneNodeId node_id,
        std::string_view asset_relative_path,
        std::span<const glm::mat4> skin_matrices) {
    state_->renderer.set_skinned_model_pose(node_id, asset_relative_path, skin_matrices);
}

void Renderer::remove_skinned_model_pose(SceneNodeId node_id) noexcept {
    state_->renderer.remove_skinned_model_pose(node_id);
}

void Renderer::clear_skinned_model_poses() noexcept {
    state_->renderer.clear_skinned_model_poses();
}

std::uint32_t Renderer::skinning_active_node_count() const noexcept {
    return state_->renderer.skinning_active_node_count();
}

std::size_t Renderer::resident_editor_model_count() const noexcept {
    return state_->renderer.resident_editor_model_count();
}

std::size_t Renderer::resident_editor_texture_count() const noexcept {
    return state_->renderer.resident_editor_texture_count();
}

std::uint64_t Renderer::editor_model_gpu_bytes() const noexcept {
    return state_->renderer.editor_model_gpu_bytes();
}

std::uint64_t Renderer::editor_texture_gpu_bytes() const noexcept {
    return state_->renderer.editor_texture_gpu_bytes();
}

std::vector<Renderer::ModelLodDraw> Renderer::visible_model_lods(bool skinned_only) const {
    return state_->renderer.visible_model_lods(skinned_only);
}

Renderer::RenderedNodeDiagnostics Renderer::inspect_rendered_node(SceneNodeId id) const noexcept {
    return state_->renderer.inspect_rendered_node(id);
}

std::uint64_t Renderer::runtime_transform_revision() const noexcept {
    return state_->renderer.runtime_transform_revision();
}

std::uint64_t Renderer::skinned_draw_revision() const noexcept {
    return state_->renderer.skinned_draw_revision();
}

std::uint64_t Renderer::gpu_scene_revision() const noexcept {
    return state_->renderer.gpu_scene_revision();
}

void Renderer::snap_runtime_transforms() noexcept {
    state_->renderer.snap_runtime_transforms();
}

bool Renderer::editor_scene_needs_sync() const noexcept {
    return state_->renderer.editor_scene_needs_sync();
}

std::uint64_t Renderer::swapchain_generation() const noexcept {
    return state_->renderer.swapchain_generation();
}

} // namespace nane
