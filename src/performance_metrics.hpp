#pragma once
#include "model_lod_limits.hpp"
#include "lighting.hpp"
#include "tone_mapping.hpp"
#include "exposure.hpp"
#include "color_grading.hpp"
#include "subsurface.hpp"
#include "motion_blur.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nane {

inline constexpr double unavailable_timing_ms = -1.0;

struct FrameTimings {
    // Full wall-clock CPU duration of one renderer-loop iteration. FPS metrics
    // are derived from this value.
    double cpu_frame_ms = unavailable_timing_ms;
    double command_record_ms = unavailable_timing_ms;
    double fence_wait_ms = unavailable_timing_ms;
    double acquire_ms = unavailable_timing_ms;
    double queue_submit_ms = unavailable_timing_ms;
    double present_ms = unavailable_timing_ms;

    // GPU values may describe an earlier frame whose fence just completed.
    // Leave them negative while timestamp-query data is not yet available.
    double gpu_frame_ms = unavailable_timing_ms;
    double gpu_geometry_ms = unavailable_timing_ms;
    // Zero marks a disabled local-light culling pass.
    double gpu_light_culling_ms = unavailable_timing_ms;
    double gpu_workload_ms = unavailable_timing_ms;
    double gpu_shadow_ms = unavailable_timing_ms;
    double gpu_spot_raster_ms = unavailable_timing_ms;
    double gpu_postprocess_ms = unavailable_timing_ms;
    // Final display-mapping draw only; excludes SMAA/FSR and exposure.
    double gpu_display_ms = unavailable_timing_ms;
    // Zero marks a disabled histogram/adaptation pass.
    double gpu_exposure_ms = unavailable_timing_ms;
    // Zero marks a disabled subsurface-scattering pass.
    double gpu_subsurface_ms = unavailable_timing_ms;
    // Zero marks a disabled motion-blur pass.
    double gpu_motion_blur_ms = unavailable_timing_ms;
    // Zero marks a disabled prepass; unavailable queries remain negative.
    double gpu_depth_prepass_ms = unavailable_timing_ms;
    double gpu_voxel_geometry_ms = unavailable_timing_ms;
    double gpu_voxel_light_ms = unavailable_timing_ms;
    double gpu_visibility_ms = unavailable_timing_ms;
    double scene_prepare_ms = unavailable_timing_ms;
    double gpu_hair_color_ms = unavailable_timing_ms;
    double gpu_tressfx_ms = unavailable_timing_ms;
};

struct PerformanceSnapshot {
    std::uint64_t frames_rendered = 0;
    std::uint64_t timed_frames = 0;
    std::size_t samples_in_window = 0;

    double instantaneous_fps = 0.0;
    double one_second_average_fps = 0.0;
    double average_fps = 0.0;
    double one_percent_low_fps = 0.0;

    FrameTimings latest{};
    FrameTimings average{};
};

// Single-writer metrics accumulator. record_frame() is O(1), noexcept, and
// performs no allocation. The bounded percentile calculation is deferred to
// snapshot(), which also performs no heap allocation.
class PerformanceMetrics {
public:
    static constexpr std::size_t frame_window_capacity = 2000;

    PerformanceMetrics() noexcept = default;

    void reset() noexcept;
    void record_frame(const FrameTimings& timings) noexcept;

    [[nodiscard]] PerformanceSnapshot snapshot(
        bool include_percentile = true) const noexcept;
    [[nodiscard]] std::uint64_t frames_rendered() const noexcept {
        return frames_rendered_;
    }

private:
  enum class TimingIndex : std::size_t {
      cpu_frame,
      command_record,
      fence_wait,
      acquire,
      queue_submit,
      present,
      gpu_frame,
      gpu_geometry,
      gpu_hair_color,
      gpu_tressfx,
      gpu_light_culling,
      gpu_workload,
      gpu_shadow,
      gpu_spot_raster,
      gpu_postprocess,
      gpu_display,
      gpu_exposure,
      gpu_subsurface,
      gpu_motion_blur,
      gpu_depth_prepass,
      gpu_voxel_geometry,
      gpu_voxel_light,
      gpu_visibility,
      scene_prepare,
      count,
  };

  static constexpr std::size_t timing_count = static_cast<std::size_t>(TimingIndex::count);

  void accumulate(TimingIndex index, double value) noexcept;
  [[nodiscard]] double average(TimingIndex index) const noexcept;

  std::array<double, frame_window_capacity> frame_times_ms_{};
  std::size_t window_size_ = 0;
  std::size_t next_sample_ = 0;

  std::array<double, timing_count> sums_{};
  std::array<std::uint64_t, timing_count> counts_{};
  FrameTimings latest_{};
  std::uint64_t frames_rendered_ = 0;
};

// Exact full-run percentile samples; allocation is confined to prepare().
// Overflow invalidates the result instead of silently dropping early hitches.
class BenchmarkFrameSamples final {
public:
    static constexpr std::size_t maximum_samples = 1'000'000;
    void prepare(std::size_t capacity = maximum_samples);
    void record(double frame_ms) noexcept;
    [[nodiscard]] bool complete() const noexcept { return !incomplete_; }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] double one_percent_low_fps();

private:
    std::vector<double> samples_{};
    std::size_t count_ = 0;
    bool incomplete_ = false;
};

enum class BenchmarkPhase : std::uint8_t {
    idle,
    warmup,
    measurement,
    complete,
};

struct BenchmarkTick {
    BenchmarkPhase phase = BenchmarkPhase::idle;
    bool measurement_began = false;
    bool completed = false;
    double phase_elapsed_seconds = 0.0;
    double measurement_elapsed_seconds = 0.0;
};

// The controller owns no renderer state. On measurement_began, reset the
// PerformanceMetrics instance; while phase==measurement, feed it samples; on
// completed, serialize its snapshot.
class BenchmarkController {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit BenchmarkController(
        double warmup_seconds = 5.0,
        double measurement_seconds = 15.0) noexcept;

    void configure(
        double warmup_seconds, double measurement_seconds) noexcept;
    void start(TimePoint now = Clock::now()) noexcept;
    [[nodiscard]] BenchmarkTick tick(TimePoint now = Clock::now()) noexcept;
    [[nodiscard]] BenchmarkTick update(TimePoint now = Clock::now()) noexcept {
        return tick(now);
    }

    [[nodiscard]] BenchmarkPhase phase() const noexcept {
        return phase_;
    }
    [[nodiscard]] bool is_measuring() const noexcept {
        return phase_ == BenchmarkPhase::measurement;
    }
    [[nodiscard]] double warmup_seconds() const noexcept {
        return warmup_seconds_;
    }
    [[nodiscard]] double measurement_seconds() const noexcept {
        return measurement_seconds_;
    }

private:
    double warmup_seconds_ = 5.0;
    double measurement_seconds_ = 15.0;
    TimePoint start_time_{};
    BenchmarkPhase phase_ = BenchmarkPhase::idle;
    bool measurement_begin_pending_ = false;
    bool completion_pending_ = false;
};

struct BenchmarkResult {
    LightingSettings lighting{};
    LightingStatistics lighting_statistics{};
    std::string shadow_depth_actual = "unavailable";
    std::string depth_prepass_requested = "off";
    std::string depth_prepass_actual = "off";
    std::string model_vertex_format_requested = "auto";
    std::string model_vertex_format_actual = "float";
    std::string mesh_shaders = "off";
    std::uint32_t mesh_shader_draws = 0, mesh_shader_terrain_draws = 0;
    std::uint32_t static_batches = 0, static_groups = 0, hiz_dispatches = 0;
    bool mesh_tasks = false;
    std::uint32_t gpu_grass_instances = 0;
    float gpu_grass_wind_seconds = 0.0F;
    std::string lod_fade_requested = "off";
    std::string lod_fade_actual = "off";
    float lod_fade_seconds_requested = 0.25F;
    float lod_fade_seconds_actual = 0.25F;
    std::string front_to_back_requested = "off";
    std::string front_to_back_actual = "off";
    std::string cpu_culling_requested = "linear";
    std::string cpu_culling_actual = "off";
    std::string render_fixture = "none";
    std::uint32_t motion_fixture_fps = 0U;
    std::string light_swarm_layout = "separated";
    bool shadow_linear_filter = false;
    bool lighting_room = false;
    std::string gpu;
    std::string driver;
    std::string resolution;
    std::string render_resolution;
    std::string present_mode;
    std::string anti_aliasing;
    std::string anti_aliasing_quality;
    std::string anti_aliasing_requested = "off";
    std::string anti_aliasing_actual = "off";
    std::string smaa_mode = "1x";
    std::uint32_t smaa_temporal_samples = 1U;
    std::uint64_t smaa_history_resident_bytes = 0U;
    std::uint64_t smaa_history_incremental_bytes = 0U;
    bool smaa_history_reuses_fsr_output = false;
    std::uint32_t msaa_samples_requested = 1U;
    std::uint32_t msaa_samples_actual = 1U;
    bool msaa_2x_supported = false;
    bool msaa_4x_supported = false;
    std::uint64_t msaa_resident_bytes = 0U;
    ToneMapper tone_mapper = ToneMapper::reinhard;
    ExposureSettings exposure{};
    std::string exposure_mode_actual = "fixed";
    ExposureGpuReadback exposure_state{};
    ColorGrading color_grading = ColorGrading::off;
    ColorGrading color_grading_actual = ColorGrading::off;
    ColorGradingLutSize color_grading_lut_size = ColorGradingLutSize::size_32;
    SubsurfaceMode subsurface = SubsurfaceMode::off;
    SubsurfaceMode subsurface_actual = SubsurfaceMode::off;
    bool subsurface_provisioned = false;
    std::uint32_t subsurface_active_material_count = 0U;
    std::uint64_t subsurface_resident_bytes = 0U;
    MotionBlurSettings motion_blur{};
    std::string motion_blur_actual = "off";
    std::string mode;
    std::string build_type;
    std::uint64_t triangles = 0;
    std::uint32_t instances = 0;
    std::uint32_t gpu_workload_iterations = 0;
    double average_fps = 0.0;
    double one_percent_low_fps = 0.0;
    double average_cpu_frame_ms = 0.0;
    double average_gpu_frame_ms = 0.0;
    double average_fence_wait_ms = 0.0;
    double average_acquire_ms = unavailable_timing_ms;
    double average_command_record_ms = unavailable_timing_ms;
    double average_queue_submit_ms = unavailable_timing_ms;
    double average_present_ms = unavailable_timing_ms;
    double average_gpu_hair_color_ms = unavailable_timing_ms;
    double average_gpu_tressfx_ms = unavailable_timing_ms;
    double average_gpu_geometry_ms = unavailable_timing_ms;
    double average_gpu_light_culling_ms = unavailable_timing_ms;
    double average_gpu_workload_ms = unavailable_timing_ms;
    double average_gpu_shadow_ms = unavailable_timing_ms;
    double average_gpu_spot_raster_ms = unavailable_timing_ms;
    double average_gpu_postprocess_ms = unavailable_timing_ms;
    double average_gpu_display_ms = unavailable_timing_ms;
    double average_gpu_exposure_ms = unavailable_timing_ms;
    double average_gpu_subsurface_ms = unavailable_timing_ms;
    double average_gpu_motion_blur_ms = unavailable_timing_ms;
    double average_gpu_depth_prepass_ms = unavailable_timing_ms;
    double average_gpu_voxel_geometry_ms = unavailable_timing_ms;
    double average_gpu_voxel_light_ms = unavailable_timing_ms;
    double average_gpu_visibility_ms = unavailable_timing_ms;
    std::string visibility_backend = "cpu";
    std::uint32_t clusters = 0, cluster_leaves = 0, model_groups = 0, cluster_groups = 0;
    double average_scene_prepare_ms = unavailable_timing_ms;
    std::string local_light_backend_requested = "auto";
    std::string local_light_backend_actual = "off";
    std::uint32_t local_light_count = 0;
    std::uint32_t local_light_assignments = 0;
    std::uint32_t local_light_maximum_list = 0;
    std::uint32_t local_light_overflow_clusters = 0;
    std::uint32_t local_light_dropped = 0;
    std::uint32_t visible_instances = 0, frustum_rejected = 0, occlusion_rejected = 0;
    std::array<std::uint32_t, model_lod_count> lod_instances{};
    bool frustum_culling = true, occlusion_culling = true, lod = true, dynamic_shadows = true,
         animated = false;
    bool animated_camera = false;
    double camera_z = 12.0;
    double scene_scale = 1.0;
    bool scene_walls = true;
    std::uint32_t scene_count = 0, source_instances = 0, terrain_lod = 0;
    std::string scene_asset;
    double measurement_seconds = 0.0;
    std::uint64_t percentile_samples = 0;
    std::uint64_t frames_rendered = 0;
};

[[nodiscard]] BenchmarkResult make_benchmark_result(
    std::string gpu,
    std::string driver,
    std::string resolution,
    std::string render_resolution,
    std::string present_mode,
    std::string anti_aliasing,
    std::string anti_aliasing_quality,
    std::uint32_t instances,
    std::uint32_t gpu_workload_iterations,
    const PerformanceSnapshot& snapshot);

// Serialization is intentionally outside the render loop and uses no JSON
// dependency. Strings are escaped and non-finite measurements become 0.
[[nodiscard]] std::string benchmark_result_to_json(
    const BenchmarkResult& result);
[[nodiscard]] inline std::string to_json(const BenchmarkResult& result) {
    return benchmark_result_to_json(result);
}

[[nodiscard]] bool write_benchmark_json(
    const std::filesystem::path& path,
    const BenchmarkResult& result,
    std::string* error = nullptr) noexcept;

} // namespace nane
