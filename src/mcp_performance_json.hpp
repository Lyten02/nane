#pragma once

#include "performance_metrics.hpp"
#include <nlohmann/json.hpp>

namespace nane {

[[nodiscard]] inline nlohmann::json timings_to_json(const FrameTimings& timings) {
    return nlohmann::json{
        {"cpu_frame_ms", timings.cpu_frame_ms},
        {"command_record_ms", timings.command_record_ms},
        {"fence_wait_ms", timings.fence_wait_ms},
        {"acquire_ms", timings.acquire_ms},
        {"queue_submit_ms", timings.queue_submit_ms},
        {"present_ms", timings.present_ms},
        {"gpu_frame_ms", timings.gpu_frame_ms},
        {"gpu_geometry_ms", timings.gpu_geometry_ms},
        {"gpu_hair_color_ms", timings.gpu_hair_color_ms},
        {"gpu_tressfx_ms", timings.gpu_tressfx_ms},
        {"gpu_light_culling_ms", timings.gpu_light_culling_ms},
        {"gpu_workload_ms", timings.gpu_workload_ms},
        {"gpu_shadow_ms", timings.gpu_shadow_ms},
        {"gpu_spot_raster_ms", timings.gpu_spot_raster_ms},
        {"gpu_postprocess_ms", timings.gpu_postprocess_ms},
        {"gpu_display_ms", timings.gpu_display_ms},
        {"gpu_exposure_ms", timings.gpu_exposure_ms},
        {"gpu_subsurface_ms", timings.gpu_subsurface_ms},
        {"gpu_motion_blur_ms", timings.gpu_motion_blur_ms},
        {"gpu_depth_prepass_ms", timings.gpu_depth_prepass_ms},
        {"gpu_voxel_geometry_ms", timings.gpu_voxel_geometry_ms},
        {"gpu_voxel_light_ms", timings.gpu_voxel_light_ms},
        {"gpu_visibility_ms", timings.gpu_visibility_ms},
        {"scene_prepare_ms", timings.scene_prepare_ms},
    };
}

[[nodiscard]] inline nlohmann::json performance_metrics_json(const PerformanceSnapshot& metrics) {
    return nlohmann::json{
        {"frames_rendered", metrics.frames_rendered},
        {"timed_frames", metrics.timed_frames},
        {"samples_in_window", metrics.samples_in_window},
        {"instantaneous_fps", metrics.instantaneous_fps},
        {"one_second_average_fps", metrics.one_second_average_fps},
        {"average_fps", metrics.average_fps},
        {"one_percent_low_fps", metrics.one_percent_low_fps},
        {"latest", timings_to_json(metrics.latest)},
        {"average", timings_to_json(metrics.average)},
    };
}

} // namespace nane
