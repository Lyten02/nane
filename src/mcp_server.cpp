#include "mcp_server.hpp"
#if defined(_WIN32) && !defined(NANE_GAME_RUNTIME_ONLY)
#include "plugin_manager.hpp"
#endif
#include "material_spom_json.hpp"
#include "model_lod_limits.hpp"
#include "weather_json.hpp"
#include "water_json.hpp"
#include "vegetation_layer.hpp"

#include "png_encoder.hpp"
#include "scene_component_json.hpp"

#include <nlohmann/json.hpp>
#include <glm/common.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

namespace nane {
namespace {

using Json = nlohmann::json;
using namespace std::chrono_literals;

constexpr std::string_view protocol_version{"2025-11-25"};
constexpr std::size_t maximum_input_message_bytes = 1024U * 1024U;
constexpr auto runtime_tool_names = std::to_array<std::string_view>({
#ifdef NANE_TEAM_UI
    "team.open",
#endif
    "weather.get", "weather.set", "weather.simulate",
    "debug.get_capabilities",
    "debug.get_state",
    "debug.get_metrics",
    "debug.reset_metrics",
    "test.run_self_check",
    "capture.screenshot",
    "render.set_mode",
    "render.set_instances",
    "render.set_gpu_workload",
    "lighting.set",
    "render.set_shadow_resolution",
    "render.set_shadow_cache",
    "render.set_tone_mapper",
    "render.set_exposure",
    "render.set_color_grading",
    "render.set_subsurface",
    "render.set_motion_blur",
    "render.set_anti_aliasing",
    "render.set_vegetation_aa",
    "render.set_mesh_shaders",
    "render.set_depth_prepass",
    "render.set_hair",
    "render.set_lod_fade",
    "render.set_impostors",
    "render.set_spherical_impostors",
    "render.set_foliage_alpha",
    "test.set_roof",
    "render.set_present_mode",
    "window.set_fullscreen",
    "window.set_size",
    "window.set_mouse_capture",
    "input.key",
    "input.mouse_move",
    "input.mouse_button",
    "input.release_all",
    "engine.quit",
});

constexpr auto editor_tool_names = std::to_array<std::string_view>({
#ifdef NANE_TEAM_UI
    "team.open",
#endif
#if defined(_WIN32) && !defined(NANE_GAME_RUNTIME_ONLY)
    "project.plugins",
#endif
    "editor.weather.preview",
    "window.set_fullscreen",
    "debug.get_metrics", "debug.reset_metrics",
    "weather.get", "weather.set", "weather.simulate",
    "render.set_exposure",
    "render.set_color_grading",
    "render.set_subsurface",
    "render.set_motion_blur",
    "render.set_anti_aliasing",
    "render.set_vegetation_aa",
    "render.set_mesh_shaders",
    "render.set_impostors",
    "render.set_spherical_impostors",
    "render.set_foliage_alpha",
    "editor.get_state",
    "editor.renderer.set_geometry_lod",
    "editor.selection.set",
    "editor.scene.list_nodes",
    "editor.scene.get_node",
    "editor.scene.find_by_uuid",
    "editor.scene.create_node",
    "editor.scene.update_node",
    "editor.scene.delete_node",
    "editor.scene.reparent_node",
    "editor.scene.duplicate_node",
    "editor.scene.set_collider",
    "editor.scene.remove_collider",
    "editor.scene.set_rigid_body",
    "editor.scene.remove_rigid_body",
    "editor.scene.set_audio_source",
    "editor.scene.remove_audio_source",
    "editor.scene.set_audio_listener",
    "editor.scene.remove_audio_listener",
    "editor.scene.set_reverb_zone",
    "editor.scene.remove_reverb_zone",
    "editor.audio.set_bus",
    "editor.audio.preview",
    "editor.scene.set_animator",
    "editor.scene.remove_animator",
    "editor.animation.preview",
    "editor.scene.set_gameplay",
    "editor.scene.remove_gameplay",
    "editor.gameplay.save_or_load",
    "editor.scene.set_ui_marker",
    "editor.scene.remove_ui_marker",
    "editor.ui.configure",
    "editor.scene.set_spline",
    "editor.scene.remove_spline",
    "editor.sequencer.control",
    "editor.scene.set_nav_obstacle",
    "editor.scene.remove_nav_obstacle",
    "editor.scene.set_off_mesh_link",
    "editor.scene.remove_off_mesh_link",
    "editor.scene.set_npc_ai",
    "editor.scene.remove_npc_ai",
    "editor.navigation.control",
    "editor.prefab.save",
    "editor.prefab.instantiate",
    "editor.prefab.unpack",
    "editor.camera.focus_selection",
    "editor.scene.save",
    "editor.history.undo",
    "editor.history.redo",
    "editor.assets.list",
    "editor.assets.import",
    "editor.material.get",
    "editor.material.set_tessellation",
    "editor.material.set_spom",
#ifdef NANE_EDITOR_WHITEBOX
    "editor.white_box.place",
#endif
    "editor.landscape.create_flat_ground",
    "editor.landscape.scatter_model",
    "capture.screenshot",
    "engine.quit",
});

enum class LineStatus : std::uint8_t {
    line,
    end_of_stream,
    stopped,
    too_large,
    error,
};

enum class ChunkStatus : std::uint8_t {
    data,
    idle,
    end_of_stream,
    error,
};

class StdinLineReader final {
public:
    [[nodiscard]] LineStatus read_line(
        const std::stop_token stop_token,
        std::string& line) {
        line.clear();
        while (!stop_token.stop_requested()) {
            if (discard_until_newline_) {
                const auto newline = pending_.find('\n');
                if (newline != std::string::npos) {
                    pending_.erase(0, newline + 1U);
                    discard_until_newline_ = false;
                } else {
                    pending_.clear();
                }
            } else {
                const auto newline = pending_.find('\n');
                if (newline != std::string::npos) {
                    if (newline > maximum_input_message_bytes) {
                        pending_.erase(0, newline + 1U);
                        return LineStatus::too_large;
                    }
                    line.assign(pending_.data(), newline);
                    pending_.erase(0, newline + 1U);
                    if (!line.empty() && line.back() == '\r') {
                        line.pop_back();
                    }
                    return LineStatus::line;
                }
                if (pending_.size() > maximum_input_message_bytes) {
                    pending_.clear();
                    discard_until_newline_ = true;
                    return LineStatus::too_large;
                }
            }

            std::array<char, 4096> chunk{};
            std::size_t bytes_read = 0;
            const ChunkStatus status = read_chunk(
                stop_token, chunk, bytes_read);
            if (status == ChunkStatus::idle) {
                continue;
            }
            if (status == ChunkStatus::data) {
                pending_.append(chunk.data(), bytes_read);
                continue;
            }
            if (status == ChunkStatus::end_of_stream) {
                if (!pending_.empty() && !discard_until_newline_) {
                    if (pending_.size() > maximum_input_message_bytes) {
                        pending_.clear();
                        return LineStatus::too_large;
                    }
                    line = std::move(pending_);
                    pending_.clear();
                    if (!line.empty() && line.back() == '\r') {
                        line.pop_back();
                    }
                    return LineStatus::line;
                }
                return LineStatus::end_of_stream;
            }
            return LineStatus::error;
        }
        return LineStatus::stopped;
    }

private:
    [[nodiscard]] static ChunkStatus read_chunk(
        [[maybe_unused]] const std::stop_token stop_token,
        const std::span<char> output,
        std::size_t& bytes_read) noexcept {
        bytes_read = 0;
#if defined(_WIN32)
        const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        if (input == nullptr || input == INVALID_HANDLE_VALUE) {
            return ChunkStatus::error;
        }
        const DWORD type = GetFileType(input);
        if (type == FILE_TYPE_PIPE) {
            DWORD available = 0;
            if (!PeekNamedPipe(
                    input, nullptr, 0, nullptr, &available, nullptr)) {
                return GetLastError() == ERROR_BROKEN_PIPE
                    ? ChunkStatus::end_of_stream
                    : ChunkStatus::error;
            }
            if (available == 0U) {
                std::this_thread::sleep_for(10ms);
                return ChunkStatus::idle;
            }
            DWORD read = 0;
            const DWORD requested = static_cast<DWORD>(
                std::min<std::size_t>(output.size(), available));
            if (!ReadFile(input, output.data(), requested, &read, nullptr)) {
                return GetLastError() == ERROR_BROKEN_PIPE
                    ? ChunkStatus::end_of_stream
                    : ChunkStatus::error;
            }
            bytes_read = read;
            return read == 0U
                ? ChunkStatus::end_of_stream
                : ChunkStatus::data;
        }

        if (type != FILE_TYPE_DISK) {
            return ChunkStatus::error;
        }
        DWORD read = 0;
        if (!ReadFile(
                input,
                output.data(),
                static_cast<DWORD>(output.size()),
                &read,
                nullptr)) {
            return ChunkStatus::error;
        }
        bytes_read = read;
        return read == 0U
            ? ChunkStatus::end_of_stream
            : ChunkStatus::data;
#else
        pollfd descriptor{
            .fd = STDIN_FILENO,
            .events = static_cast<short>(POLLIN | POLLHUP),
            .revents = 0,
        };
        const int poll_result = ::poll(&descriptor, 1, 25);
        if (poll_result == 0) {
            return ChunkStatus::idle;
        }
        if (poll_result < 0) {
            return errno == EINTR
                ? ChunkStatus::idle
                : ChunkStatus::error;
        }
        if ((descriptor.revents & (POLLERR | POLLNVAL)) != 0) {
            return ChunkStatus::error;
        }
        if ((descriptor.revents & (POLLIN | POLLHUP)) == 0) {
            return ChunkStatus::idle;
        }
        const ssize_t read =
            ::read(STDIN_FILENO, output.data(), output.size());
        if (read == 0) {
            return ChunkStatus::end_of_stream;
        }
        if (read < 0) {
            return errno == EINTR || errno == EAGAIN
                ? ChunkStatus::idle
                : ChunkStatus::error;
        }
        bytes_read = static_cast<std::size_t>(read);
        return ChunkStatus::data;
#endif
    }

    std::string pending_;
    bool discard_until_newline_ = false;
};

[[nodiscard]] Json rpc_response(const Json& id, Json result) {
    return Json{
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", std::move(result)},
    };
}

[[nodiscard]] Json rpc_error(
    const Json& id,
    const int code,
    const std::string_view message) {
    return Json{
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error", Json{
            {"code", code},
            {"message", message},
        }},
    };
}

[[nodiscard]] bool write_message(const Json& message) noexcept {
    try {
        std::string serialized = message.dump();
        serialized.push_back('\n');
        const std::size_t written =
            std::fwrite(serialized.data(), 1, serialized.size(), stdout);
        return written == serialized.size() && std::fflush(stdout) == 0;
    } catch (const std::exception& error) {
        std::cerr << "MCP response serialization failed: "
                  << error.what() << '\n';
        return false;
    }
}

[[nodiscard]] Json object_schema(
    Json properties = Json::object(),
    Json required = Json::array()) {
    return Json{
        {"type", "object"},
        {"properties", std::move(properties)},
        {"required", std::move(required)},
        {"additionalProperties", false},
    };
}

[[nodiscard]] Json tool_definition(
    const std::string_view name,
    const std::string_view title,
    const std::string_view description,
    Json input_schema,
    const bool read_only,
    const bool destructive,
    const bool idempotent) {
    return Json{
        {"name", name},
        {"title", title},
        {"description", description},
        {"inputSchema", std::move(input_schema)},
        {"annotations", Json{
            {"readOnlyHint", read_only},
            {"destructiveHint", destructive},
            {"idempotentHint", idempotent},
            {"openWorldHint", false},
        }},
    };
}

void append_weather_tools(Json& tools) {
    tools.push_back(tool_definition("weather.get", "Read weather",
        "Read target and current weather including the moon, daylight clock and rendering state.", object_schema(), true, false, true));
    tools.push_back(tool_definition("weather.simulate", "Start or stop thunderstorm",
        "Override storm playback for this session without editing the scene.",
        object_schema(Json{{"enabled", {{"type","boolean"}}}}, Json::array({"enabled"})), false, false, true));
    Json storm{{"enabled", {{"type","boolean"}}}};
    for (const auto& f : storm_fields)
        storm[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    Json fields{{"enabled", {{"type","boolean"}}}};
    Json cover{{"enabled", {{"type","boolean"}}}, {"automatic", {{"type","boolean"}}}};
    for (const auto& f : snow_cover_fields)
        cover[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    Json snow{{"enabled", {{"type","boolean"}}}};
    for (const auto& f : snow_fields)
        snow[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    snow["fall_speed_percent"] = {{"type","integer"}, {"minimum",0}, {"maximum",max_snow_fall_speed_percent},
                                   {"default",100}, {"description",snow_speed_hint}};
    for (const auto& f : snow_flake_fields)
        snow[f.key] = {{"type","integer"}, {"minimum",f.minimum}, {"maximum",f.maximum},
                       {"default",100}, {"description",f.description}};
    Json rain{{"enabled", {{"type","boolean"}}}};
    for (const auto& f : rain_fields)
        rain[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    for (const auto& f : cloud_fields)
        fields[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    const Json color{{"type","array"},{"minItems",3},{"maxItems",3},
        {"items",{{"type","number"},{"minimum",0},{"maximum",1}}}};
    Json ocean{{"color", color}};
    Json moon{{"enabled", {{"type","boolean"}}}, {"color", color}};
    for (const auto& f : moon_fields)
        moon[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    moon["phase"]["description"] = "Fixed lunar phase relative to the moving Sun. 0 or 1 new, 0.25 first quarter, 0.5 full, 0.75 last quarter. Position follows the daylight clock.";
    for (const auto& f : water_fields)
        ocean[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    ocean["auto_wave_variation"] = {{"type","boolean"}};
    for (const auto& f : ocean_fields)
        ocean[f.key] = {{"type","number"}, {"minimum",f.minimum}, {"maximum",f.maximum}};
    tools.push_back(tool_definition("weather.set", "Change weather",
        "Change moon, clouds, rain, snowfall, settled snow (depth in metres, accumulation per game hour), blizzard strength, ocean, sea state (0 calm, 1 storm) or the daylight clock. Transition duration is in seconds, altitude in metres, "
        "wind speed in m/s and heading in degrees from +X toward +Z. Omitted fields keep their values.",
        object_schema(Json{{"clouds", object_schema(std::move(fields))}, {"storm", object_schema(std::move(storm))},
            {"snow_cover", {{"type","object"}, {"properties",std::move(cover)},
                            {"additionalProperties",{{"type","number"}}}}},
            {"rain", object_schema(std::move(rain))}, {"snow", object_schema(std::move(snow))},
            {"ocean", object_schema(std::move(ocean))}, {"moon", object_schema(std::move(moon))},
            {"starlight", {{"type","boolean"},{"description","Light surfaces and fog with stars while keeping the star field visible."}}},
            {"starlight_percent", {{"type","integer"},{"minimum",0},{"maximum",100},{"description","Stellar fill on surfaces and fog."}}},
            {"star_brightness_percent", {{"type","integer"},{"minimum",0},{"maximum",100},{"description","Visible star brightness."}}},
            {"milky_way_percent", {{"type","integer"},{"minimum",0},{"maximum",100},{"description","Visible Milky Way brightness."}}},
            {"sea_state", {{"type","number"},{"minimum",0},{"maximum",1}}},
            {"transition_seconds", {{"type","number"},{"minimum",0},{"maximum",86400}}},
            {"hour", {{"type","number"},{"minimum",0},{"exclusiveMaximum",24}}},
            {"cycle", {{"type","boolean"}}},
            {"day_seconds", {{"type","number"},{"minimum",1},{"maximum",864000}}}}), false, false, true));
}

[[nodiscard]] Json foliage_alpha_tool() {
    return tool_definition(
        "render.set_foliage_alpha", "Set leaf alpha mask",
        "Control leaf card coverage in camera and shadow passes. Distance is measured from the camera in meters.",
        object_schema(Json{{"mode", {{"type", "string"}, {"enum", {"always", "distance", "off"}}}},
                           {"distance_m", {{"type", "number"}, {"minimum", min_foliage_alpha_distance_m},
                                           {"maximum", max_foliage_alpha_distance_m}}}}, Json::array({"mode"})),
        false, false, true);
}

[[nodiscard]] Json impostors_tool() {
    return tool_definition("render.set_impostors", "Set impostor type and diagnostics",
        "Select a baked representation and configure its projected switch diameter or temporary diagnostic view.",
        object_schema(Json{{"type", {{"type","string"},{"enum",impostor_names}}},
                           {"debug", {{"type","string"},{"enum",impostor_debug_names}}},
                           {"quality", {{"type","string"},{"enum",impostor_quality_names}}},
                           {"diameter_pixels", {{"type","number"},{"minimum",min_impostor_diameter_pixels},
                                                {"maximum",max_impostor_diameter_pixels}}}}, Json::array()),
        false,false,true);
}

[[nodiscard]] Json spherical_impostors_tool() {
    return tool_definition(
        "render.set_spherical_impostors", "Switch spherical impostors",
        "Set distant tree impostors and optionally their projected switch diameter in pixels.",
        object_schema(Json{{"enabled", {{"type", "boolean"}}},
                           {"diameter_pixels", {{"type", "number"}, {"minimum", min_impostor_diameter_pixels},
                                                {"maximum", max_impostor_diameter_pixels}}}}, Json::array({"enabled"})),
        false, false, true);
}

[[nodiscard]] Json vegetation_aa_tool() {
    return tool_definition(
        "render.set_vegetation_aa", "Set vegetation AA",
        "Toggle the display filter for models marked Detail AA. In Edit mode this updates the scene setting.",
        object_schema(Json{{"enabled", {{"type", "boolean"}}}}, Json::array({"enabled"})), false, false, true);
}

void append_performance_tools(Json& tools) {
#ifdef NANE_TEAM_UI
    tools.push_back(tool_definition("team.open","Open Team",
        "Editor: board, notes, annotate selection, canvas, or record by UID. Dev: open, pick at normalized "
        "viewport_x and viewport_y, or close to resume. Text on a new note or canvas saves it in the project.",
        object_schema(Json{{"action",{{"type","string"}}},{"text",{{"type","string"}}},
            {"uid",{{"type","string"}}},{"viewport_x",{{"type","number"}}},{"viewport_y",{{"type","number"}}}},
            Json::array({"action"})),false,false,false));
#endif
    tools.push_back(tool_definition(
        "debug.get_metrics",
        "Get performance metrics",
        "Return the current FPS, 1% low, CPU-stage, and GPU timestamp metrics.",
        object_schema(),
        true,
        false,
        true));
    tools.push_back(tool_definition(
        "debug.reset_metrics",
        "Reset performance metrics",
        "Reset the bounded live performance accumulator.",
        object_schema(),
        false,
        false,
        true));
}

[[nodiscard]] Json make_runtime_tools() {
    const Json action_schema{
        {"type", "string"},
        {"enum", Json::array({"down", "up", "press"})},
    };
    const Json enabled_schema{{"type", "boolean"}};
    Json tools = Json::array();
    append_weather_tools(tools);
    append_performance_tools(tools);
    tools.push_back(vegetation_aa_tool());
    tools.push_back(impostors_tool());
    tools.push_back(spherical_impostors_tool());
    tools.push_back(foliage_alpha_tool());
    tools.push_back(tool_definition("render.set_mesh_shaders", "Toggle mesh shaders",
        "Switch a provisioned vegetation/terrain mesh path on or off for this session.",
        object_schema(Json{{"enabled", {{"type","boolean"}}}}, Json::array({"enabled"})), false, false, true));

    tools.push_back(tool_definition(
        "debug.get_capabilities",
        "Get renderer capabilities",
        "Return GPU, Vulkan, present-mode, capture, and runtime limits.",
        object_schema(),
        true,
        false,
        true));
    tools.push_back(tool_definition(
        "debug.get_state",
        "Get live engine state",
        "Return renderer, window, camera, and control-plane state. Optionally include CPU model draw triangles and LODs per instance, for all models or just skinned actors.",
        object_schema({{"skinned_lods", {{"type", "boolean"}}}, {"model_draws", {{"type", "boolean"}}}}),
        true,
        false,
        true));
    tools.push_back(tool_definition(
        "test.run_self_check",
        "Run runtime self-check",
        "Check initialized Vulkan, swapchain, dimensions, and renderer invariants.",
        object_schema(),
        true,
        false,
        true));
    tools.push_back(tool_definition(
        "capture.screenshot",
        "Capture the rendered frame",
        "Capture the next completed swapchain image and return it as PNG image content.",
        object_schema(),
        true,
        false,
        false));
    tools.push_back(tool_definition(
        "render.set_mode",
        "Set render mode",
        "Select scene, instancing, or gpu-saturation mode.",
        object_schema(
            Json{{"mode", Json{
                {"type", "string"},
                {"enum", Json::array({
                    "scene", "instancing", "gpu-saturation"})},
            }}},
            Json::array({"mode"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "render.set_instances",
        "Set instance count",
        "Set the instancing workload count within the detected GPU limit.",
        object_schema(
            Json{{"count", Json{
                {"type", "integer"},
                {"minimum", 1},
                {"maximum", std::numeric_limits<std::uint32_t>::max()},
            }}},
            Json::array({"count"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "lighting.set", "Set daylight and GI",
        "Set hour, cycle and GI; GI resources must have been provisioned at startup.",
        object_schema(
            Json{{"hour", Json{{"type", "number"}, {"minimum", 0}, {"exclusiveMaximum", 24}}},
                 {"cycle", Json{{"type", "boolean"}}},
                 {"gi", Json{{"type", "boolean"}}},
                 {"background_gi", Json{{"type", "boolean"}}},
                 {"background_clouds", Json{{"type", "boolean"}}},
                 {"background_snow", Json{{"type", "boolean"}}},
                 {"gi_distance", Json{{"type", "number"}, {"minimum", 0}, {"maximum", gi_max_distance}}},
                 {"gi_strength", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 4}}}},
            Json::array({"hour", "cycle", "gi"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_tone_mapper", "Set tone mapper",
        "Select SDR display mapping after reconstruction; applies on the next frame.",
        object_schema(Json{{"mapper", Json{{"type", "string"},
            {"enum", Json::array({"reinhard", "gt7"})}}}}, Json::array({"mapper"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_exposure", "Set scene exposure",
        "Atomically set fixed or histogram exposure, metering, percentile rejection, EV limits and adaptation constants.",
        object_schema(Json{
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"fixed", "auto"})}}},
            {"metering", Json{{"type", "string"}, {"enum", Json::array({"uniform", "center"})}}},
            {"compensation_ev", Json{{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
            {"minimum_ev", Json{{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
            {"maximum_ev", Json{{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
            {"low_percentile", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
            {"high_percentile", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
            {"brighten_seconds", Json{{"type", "number"}, {"minimum", 0.01}, {"maximum", 60}}},
            {"darken_seconds", Json{{"type", "number"}, {"minimum", 0.01}, {"maximum", 60}}}},
            Json::array({"mode", "metering", "compensation_ev", "minimum_ev", "maximum_ev",
                         "low_percentile", "high_percentile", "brighten_seconds", "darken_seconds"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_color_grading", "Set color grading",
        "Select the built-in identity/reference 3D LUT interpolation and 32 or 64 edge size.",
        object_schema(Json{
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"off", "trilinear", "tetrahedral"})}}},
            {"size", Json{{"type", "integer"}, {"enum", Json::array({32, 64})}}}},
            Json::array({"mode", "size"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_subsurface", "Set subsurface scattering",
        "Enable or disable the lazily provisioned full-resolution masked separable SSS passes.",
        object_schema(Json{{"mode", Json{{"type", "string"},
            {"enum", Json::array({"off", "full"})}}}}, Json::array({"mode"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_motion_blur", "Set motion blur",
        "Atomically set optional depth-aware TileMax/NeighborMax motion blur. "
        "Active blur supports AA off, SMAA 1x, and FSR native-aa.",
        object_schema(Json{
            {"mode", Json{{"type", "string"},
                {"enum", Json::array({"off", "camera", "objects", "all"})}}},
            {"quality", Json{{"type", "string"},
                {"enum", Json::array({"low", "high"})}}},
            {"shutter", Json{{"type", "string"},
                {"enum", Json::array({"centered", "trailing"})}}},
            {"angle_degrees", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 360}}},
            {"maximum_radius_pixels", Json{{"type", "number"}, {"minimum", 1}, {"maximum", 64}}},
            {"camera_fade_start", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10000}}},
            {"camera_fade_end", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10000}}}},
            Json::array({"mode", "quality", "shutter", "angle_degrees",
                         "maximum_radius_pixels", "camera_fade_start", "camera_fade_end"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_anti_aliasing", "Set anti-aliasing",
        "Select one exclusive AA method. For SMAA, smaa_mode optionally selects spatial 1x or strict two-frame T2x.",
        object_schema(Json{{"method", Json{{"type", "string"},
            {"enum", Json::array({"off", "smaa", "fsr3", "msaa2x", "msaa4x"})}}},
            {"smaa_mode", Json{{"type", "string"},
            {"enum", Json::array({"1x", "t2x"})}}}},
            Json::array({"method"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_depth_prepass", "Set depth prepass",
        "Select auto for scene-based selection, off, terrain and primitive batches (partial), "
        "or all opaque batches (full). Applies on the next frame.",
        object_schema(Json{{"mode", Json{{"type", "string"},
            {"enum", Json::array({"auto", "off", "partial", "full"})}}}}, Json::array({"mode"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_hair", "Set in-game hair quality",
        "Switch between baked mesh, TressFX motion and motion with close-up fibers. "
        "Optional fiber_fraction scales the authored count in full mode. Omitted means 1. "
        "The view override applies next frame and does not edit the character asset.",
        object_schema(Json{
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"mesh", "motion", "full"})}}},
            {"fiber_fraction", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}}},
            Json::array({"mode"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_lod_fade", "Set model LOD fade",
        "Select ordered Bayer transitions for authored model LODs. Omitted seconds preserves "
        "the current duration. Terrain LOD remains discrete; shadow casters retain full detail.",
        object_schema(Json{
            {"pattern", Json{{"type", "string"}, {"enum", Json::array({"off", "bayer4", "bayer8"})}}},
            {"seconds", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 2.0}}}},
            Json::array({"pattern"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_shadow_cache", "Set shadow cache",
        "Select full-atlas or independent cascade refresh. Switching requests a complete refresh.",
        object_schema(Json{{"mode", Json{{"type", "string"},
            {"enum", Json::array({"full", "cascade"})}}}}, Json::array({"mode"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_shadow_resolution", "Set shadow resolution",
        "Set full shadow atlas edge; dynamic lighting uses four half-size cascades. "
        "Applied at the next rendered frame; unsupported GPU sizes are rejected.",
        object_schema(Json{{"resolution", Json{{"type", "integer"},
            {"enum", shadow_resolutions}}}}, Json::array({"resolution"})),
        false, false, true));
    tools.push_back(tool_definition(
        "test.set_roof", "Set test-room roof",
        "Create or destroy the roof in --lighting-room; unavailable in ordinary scenes.",
        object_schema(Json{{"enabled", Json{{"type", "boolean"}}}}, Json::array({"enabled"})),
        false, true, true));
    tools.push_back(tool_definition(
        "render.set_gpu_workload",
        "Set GPU workload",
        "Set compute workload iterations from 0 through 4096.",
        object_schema(
            Json{{"iterations", Json{
                {"type", "integer"},
                {"minimum", 0},
                {"maximum", 4096},
            }}},
            Json::array({"iterations"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "render.set_present_mode",
        "Set present mode",
        "Request auto, immediate, mailbox, or fifo with the renderer fallback policy.",
        object_schema(
            Json{{"mode", Json{
                {"type", "string"},
                {"enum", Json::array({
                    "auto", "immediate", "mailbox", "fifo"})},
            }}},
            Json::array({"mode"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "window.set_fullscreen",
        "Set fullscreen",
        "Enter or leave native fullscreen mode.",
        object_schema(
            Json{{"enabled", enabled_schema}},
            Json::array({"enabled"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "window.set_size",
        "Set window size",
        "Resize the window in logical pixels.",
        object_schema(
            Json{
                {"width", Json{
                    {"type", "integer"},
                    {"minimum", 1},
                    {"maximum", 16'384},
                }},
                {"height", Json{
                    {"type", "integer"},
                    {"minimum", 1},
                    {"maximum", 16'384},
                }},
            },
            Json::array({"width", "height"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "window.set_mouse_capture",
        "Set mouse capture",
        "Enable or disable relative mouse capture for physical input.",
        object_schema(
            Json{{"enabled", enabled_schema}},
            Json::array({"enabled"})),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "input.key",
        "Emulate an engine key",
        "Inject a deterministic engine-local key down, up, or press action.",
        object_schema(
            Json{
                {"key", Json{
                    {"type", "string"},
                    {"enum", Json::array({
                        "w", "a", "s", "d", "shift", "space", "e",
                        "ctrl", "q", "escape", "v", "f", "r", "p",
                        "1", "2", "3", "f4", "f6", "f7", "f8", "up", "down",
                    })},
                }},
                {"action", action_schema},
            },
            Json::array({"key", "action"})),
        false,
        false,
        false));
    tools.push_back(tool_definition(
        "input.mouse_move",
        "Emulate relative mouse movement",
        "Inject relative mouse deltas directly into the fly-camera input path.",
        object_schema(
            Json{
                {"delta_x", Json{{"type", "number"}}},
                {"delta_y", Json{{"type", "number"}}},
            },
            Json::array({"delta_x", "delta_y"})),
        false,
        false,
        false));
    tools.push_back(tool_definition(
        "input.mouse_button",
        "Emulate a mouse button",
        "Inject the left mouse button; pressing it captures the window mouse.",
        object_schema(
            Json{
                {"button", Json{
                    {"type", "string"},
                    {"enum", Json::array({"left"})},
                }},
                {"action", action_schema},
            },
            Json::array({"button", "action"})),
        false,
        false,
        false));
    tools.push_back(tool_definition(
        "input.release_all",
        "Release virtual input",
        "Release every held MCP key and discard queued virtual mouse deltas.",
        object_schema(),
        false,
        false,
        true));
    tools.push_back(tool_definition(
        "engine.quit",
        "Quit the engine",
        "Gracefully stop rendering after this tool response is delivered.",
        object_schema(),
        false,
        true,
        true));
    return tools;
}

[[nodiscard]] Json make_editor_tools() {
    const Json handle_schema = object_schema(
        Json{
            {"index", Json{{"type", "integer"}, {"minimum", 0}}},
            {"generation", Json{{"type", "integer"}, {"minimum", 1}}},
        },
        Json::array({"index", "generation"}));
    const Json optional_parent_schema{
        {"anyOf", Json::array({handle_schema, Json{{"type", "null"}}})},
    };
    const Json vec3_schema{
        {"type", "array"},
        {"items", Json{{"type", "number"}}},
        {"minItems", 3},
        {"maxItems", 3},
    };
    const Json color_schema{
        {"type", "array"},
        {"items", Json{
            {"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
        {"minItems", 4},
        {"maxItems", 4},
    };
    const Json light_color_schema{
        {"type", "array"},
        {"items", Json{
            {"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
        {"minItems", 3},
        {"maxItems", 3},
    };
    const Json kind_schema{
        {"type", "string"},
        {"enum", Json::array({
            "folder", "cube", "ground", "terrain", "camera",
            "directional_light", "point_light", "spot_light", "environment", "model", "ocean", "lake", "river", "stream",
        })},
    };
    Json tools = Json::array();
    append_weather_tools(tools);
    append_performance_tools(tools);
    tools.push_back(vegetation_aa_tool());
    tools.push_back(impostors_tool());
    tools.push_back(spherical_impostors_tool());
    tools.push_back(foliage_alpha_tool());
    tools.push_back(tool_definition("render.set_mesh_shaders", "Toggle mesh shaders",
        "Switch a provisioned vegetation/terrain mesh path on or off for this session.",
        object_schema(Json{{"enabled", {{"type","boolean"}}}}, Json::array({"enabled"})), false, false, true));
#if defined(_WIN32) && !defined(NANE_GAME_RUNTIME_ONLY)
    auto plugin_tool = plugins::tool_schema();
    plugin_tool["inputSchema"]["properties"]["action"]["enum"].push_back("open");
    tools.push_back(std::move(plugin_tool));
#endif
    tools.push_back(tool_definition("window.set_fullscreen", "Set fullscreen Scene View",
        "Enter or leave fullscreen Scene View as with F11. Check fullscreen in editor.get_state after the window changes.",
        object_schema(Json{{"enabled", {{"type","boolean"}}}}, Json::array({"enabled"})), false, false, true));
    tools.push_back(tool_definition("editor.weather.preview", "Preview scene weather",
        "Toggle cloud motion, rain and storms in Edit mode. Paused clouds stay visible and resume from the same wind position.",
        object_schema(Json{{"enabled", {{"type","boolean"}}}}, Json::array({"enabled"})), false, false, true));
    tools.push_back(tool_definition(
        "render.set_exposure", "Set scene exposure",
        "Atomically set fixed or histogram exposure, metering, percentile rejection, EV limits and adaptation constants.",
        object_schema(Json{
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"fixed", "auto"})}}},
            {"metering", Json{{"type", "string"}, {"enum", Json::array({"uniform", "center"})}}},
            {"compensation_ev", Json{{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
            {"minimum_ev", Json{{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
            {"maximum_ev", Json{{"type", "number"}, {"minimum", -24}, {"maximum", 24}}},
            {"low_percentile", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
            {"high_percentile", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
            {"brighten_seconds", Json{{"type", "number"}, {"minimum", 0.01}, {"maximum", 60}}},
            {"darken_seconds", Json{{"type", "number"}, {"minimum", 0.01}, {"maximum", 60}}}},
            Json::array({"mode", "metering", "compensation_ev", "minimum_ev", "maximum_ev",
                         "low_percentile", "high_percentile", "brighten_seconds", "darken_seconds"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_color_grading", "Set color grading",
        "Select the built-in identity/reference 3D LUT interpolation and 32 or 64 edge size.",
        object_schema(Json{
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"off", "trilinear", "tetrahedral"})}}},
            {"size", Json{{"type", "integer"}, {"enum", Json::array({32, 64})}}}},
            Json::array({"mode", "size"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_subsurface", "Set subsurface scattering",
        "Enable or disable the lazily provisioned full-resolution masked separable SSS passes.",
        object_schema(Json{{"mode", Json{{"type", "string"},
            {"enum", Json::array({"off", "full"})}}}}, Json::array({"mode"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_motion_blur", "Set motion blur",
        "Atomically set optional depth-aware TileMax/NeighborMax motion blur. "
        "Active blur supports AA off, SMAA 1x, and FSR native-aa.",
        object_schema(Json{
            {"mode", Json{{"type", "string"},
                {"enum", Json::array({"off", "camera", "objects", "all"})}}},
            {"quality", Json{{"type", "string"},
                {"enum", Json::array({"low", "high"})}}},
            {"shutter", Json{{"type", "string"},
                {"enum", Json::array({"centered", "trailing"})}}},
            {"angle_degrees", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 360}}},
            {"maximum_radius_pixels", Json{{"type", "number"}, {"minimum", 1}, {"maximum", 64}}},
            {"camera_fade_start", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10000}}},
            {"camera_fade_end", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 10000}}}},
            Json::array({"mode", "quality", "shutter", "angle_degrees",
                         "maximum_radius_pixels", "camera_fade_start", "camera_fade_end"})),
        false, false, true));
    tools.push_back(tool_definition(
        "render.set_anti_aliasing", "Set anti-aliasing",
        "Select one exclusive AA method. For SMAA, smaa_mode optionally selects spatial 1x or strict two-frame T2x.",
        object_schema(Json{{"method", Json{{"type", "string"},
            {"enum", Json::array({"off", "smaa", "fsr3", "msaa2x", "msaa4x"})}}},
            {"smaa_mode", Json{{"type", "string"},
            {"enum", Json::array({"1x", "t2x"})}}}},
            Json::array({"method"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.renderer.set_geometry_lod", "Switch geometry LOD",
        "Switch the live editor scene between mesh LODs and cluster LOD.",
        object_schema(Json{{"mode", Json{{"type", "string"}, {"enum", Json::array({"mesh", "cluster"})}}}},
                      Json::array({"mode"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.get_state", "Get editor state",
        "Return the live authoring state, revisions, history, asset root, and import status.",
        object_schema(), true, false, true));
    tools.push_back(tool_definition(
        "editor.selection.set", "Set editor selection",
        "Select by id or normalized viewport_x and viewport_y (top left is 0,0). Use extend to toggle membership. "
        "A null id clears selection. A ray with an id picks a scatter placement.",
        object_schema(Json{{"id", optional_parent_schema}, {"extend", Json{{"type", "boolean"}}},
                           {"viewport_x", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
                           {"viewport_y", Json{{"type", "number"}, {"minimum", 0}, {"maximum", 1}}},
                           {"ray_origin", vec3_schema}, {"ray_direction", vec3_schema}}),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.list_nodes", "List scene nodes",
        "Return a stable preorder page of authored nodes and generational handles.",
        object_schema(Json{
            {"offset", Json{{"type", "integer"}, {"minimum", 0}}},
            {"limit", Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}}},
        }), true, false, true));
    tools.push_back(tool_definition(
        "editor.scene.get_node", "Get scene node",
        "Return all authored properties for one generational node handle.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        true, false, true));
    tools.push_back(tool_definition(
        "editor.scene.find_by_uuid", "Find scene node by UUID",
        "Resolve a persistent RFC 9562 UUID string to the live generational node handle and properties.",
        object_schema(Json{
            {"uuid", Json{{"type", "string"}, {"minLength", 36}, {"maxLength", 36}}},
        }, Json::array({"uuid"})), true, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_collider", "Set scene node collider",
        "Attach or replace a ColliderComponent (auto_bounds, box, sphere, capsule, convex_hull, or triangle_mesh; solid or trigger) on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"is_trigger", Json{{"type", "boolean"}}},
            {"shape", Json{{"type", "string"},
                {"enum", Json::array({"auto_bounds", "box", "sphere", "capsule", "convex_hull", "triangle_mesh"})}}},
            {"center_offset", vec3_schema},
            {"half_extents", vec3_schema},
            {"radius", Json{{"type", "number"},
                {"minimum", minimum_collider_dimension},
                {"maximum", maximum_collider_dimension}}},
            {"half_height", Json{{"type", "number"},
                {"minimum", 0.0},
                {"maximum", maximum_collider_dimension}}},
            {"collision_layer", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", UINT32_MAX}}},
            {"collision_mask", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", UINT32_MAX}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_collider", "Remove scene node collider",
        "Detach the authored ColliderComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_rigid_body", "Set scene node rigid body",
        "Attach or replace a RigidBodyComponent (dynamic or kinematic) on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"motion_type", Json{{"type", "string"},
                {"enum", Json::array({"dynamic", "kinematic"})}}},
            {"mass", Json{{"type", "number"},
                {"minimum", minimum_rigid_body_mass},
                {"maximum", maximum_rigid_body_mass}}},
            {"gravity_scale", Json{{"type", "number"},
                {"minimum", -maximum_rigid_body_gravity_scale},
                {"maximum", maximum_rigid_body_gravity_scale}}},
            {"linear_damping", Json{{"type", "number"},
                {"minimum", 0.0},
                {"maximum", maximum_rigid_body_damping}}},
            {"angular_damping", Json{{"type", "number"},
                {"minimum", 0.0},
                {"maximum", maximum_rigid_body_damping}}},
            {"lock_rotation", Json{{"type", "boolean"}}},
            {"friction", Json{{"type", "number"},
                {"minimum", 0.0},
                {"maximum", maximum_rigid_body_friction}}},
            {"restitution", Json{{"type", "number"},
                {"minimum", 0.0},
                {"maximum", 1.0}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_rigid_body", "Remove scene node rigid body",
        "Detach the authored RigidBodyComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_audio_source", "Set scene node audio source",
        "Attach or replace an AudioSourceComponent (2D/3D spatial emitter, bus routing, attenuation, cones, Doppler, occlusion, or Sound Cue reference) on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"asset_path", Json{{"type", "string"}, {"maxLength", max_audio_asset_path_bytes}}},
            {"bus", Json{{"type", "string"}, {"enum", Json::array({"master", "music", "sfx", "voice", "ui"})}}},
            {"attenuation", Json{{"type", "string"}, {"enum", Json::array({"inverse_clamped", "linear", "exponential"})}}},
            {"enabled", Json{{"type", "boolean"}}},
            {"spatial", Json{{"type", "boolean"}}},
            {"loop", Json{{"type", "boolean"}}},
            {"play_on_start", Json{{"type", "boolean"}}},
            {"streaming", Json{{"type", "boolean"}}},
            {"occlusion", Json{{"type", "boolean"}}},
            {"volume", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", maximum_audio_volume}}},
            {"pitch", Json{{"type", "number"}, {"minimum", minimum_audio_pitch}, {"maximum", maximum_audio_pitch}}},
            {"pitch_variance", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"volume_variance", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"min_distance", Json{{"type", "number"}, {"minimum", minimum_audio_distance}, {"maximum", 10'000.0}}},
            {"max_distance", Json{{"type", "number"}, {"minimum", minimum_audio_distance}, {"maximum", maximum_audio_distance}}},
            {"rolloff", Json{{"type", "number"}, {"minimum", minimum_audio_rolloff}, {"maximum", maximum_audio_rolloff}}},
            {"doppler_factor", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", maximum_audio_doppler_scale}}},
            {"inner_cone_degrees", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 360.0}}},
            {"outer_cone_degrees", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 360.0}}},
            {"outer_cone_gain", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_audio_source", "Remove scene node audio source",
        "Detach the authored AudioSourceComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_audio_listener", "Set scene node audio listener",
        "Attach or replace an AudioListenerComponent on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"volume_scale", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", maximum_audio_volume}}},
            {"doppler_scale", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", maximum_audio_doppler_scale}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_audio_listener", "Remove scene node audio listener",
        "Detach the authored AudioListenerComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_reverb_zone", "Set scene node reverb zone",
        "Attach or replace an AudioReverbZoneComponent spherical acoustic zone on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"inner_radius", Json{{"type", "number"}, {"minimum", minimum_audio_distance}, {"maximum", maximum_audio_distance}}},
            {"outer_radius", Json{{"type", "number"}, {"minimum", minimum_audio_distance}, {"maximum", maximum_audio_distance}}},
            {"wet_level", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"decay_seconds", Json{{"type", "number"}, {"minimum", minimum_reverb_decay_seconds}, {"maximum", maximum_reverb_decay_seconds}}},
            {"damping", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_reverb_zone", "Remove scene node reverb zone",
        "Detach the authored AudioReverbZoneComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.audio.set_bus", "Configure audio mixer bus",
        "Set volume and/or mute state on one of the 5 audio buses (master, music, sfx, voice, ui).",
        object_schema(Json{
            {"bus", Json{{"type", "string"}, {"enum", Json::array({"master", "music", "sfx", "voice", "ui"})}}},
            {"volume", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", maximum_audio_volume}}},
            {"muted", Json{{"type", "boolean"}}},
        }, Json::array({"bus"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.audio.preview", "Preview or stop audio asset",
        "Preview a sandboxed audio asset or Sound Cue on the UI bus, or stop active preview playback.",
        object_schema(Json{
            {"path", Json{{"type", "string"}, {"maxLength", max_audio_asset_path_bytes}}},
            {"stop", Json{{"type", "boolean"}}},
            {"volume", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", maximum_audio_volume}}},
        }), false, false, false));
    tools.push_back(tool_definition(
        "editor.prefab.save", "Save scene subtree as prefab",
        "Atomically save a scene node and its descendants to a sandboxed .naneprefab.json asset.",
        object_schema(Json{
            {"id", handle_schema},
            {"path", Json{{"type", "string"},
                {"maxLength", max_prefab_path_bytes}}},
            {"zero_root_translation", Json{{"type", "boolean"}}},
            {"attach_instance", Json{{"type", "boolean"}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.prefab.instantiate", "Instantiate prefab into scene",
        "Transactionally instantiate a .naneprefab.json asset with fresh node UUIDs and optional node overrides.",
        object_schema(Json{
            {"path", Json{{"type", "string"},
                {"minLength", 1},
                {"maxLength", max_prefab_path_bytes}}},
            {"parent", optional_parent_schema},
            {"root_name", Json{{"type", "string"},
                {"minLength", 1},
                {"maxLength", max_scene_node_name_bytes}}},
            {"translation", vec3_schema},
            {"rotation_degrees", vec3_schema},
            {"scale", vec3_schema},
            {"overrides", Json{{"type", "array"}, {"maxItems", 16}}},
        }, Json::array({"path"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.prefab.unpack", "Unpack prefab instance",
        "Detach PrefabInstanceComponent links from the enclosing prefab instance while preserving nested prefabs.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.create_node", "Create scene node",
        "Create a node with optional parent, transform, visibility, model asset path, and cube/ground material factors.",
        object_schema(
            Json{
                {"name", Json{{"type", "string"}, {"minLength", 1},
                               {"maxLength", max_scene_node_name_bytes}}},
                {"kind", kind_schema},
                {"parent", optional_parent_schema},
                {"asset_path", Json{{"type", "string"},
                                      {"maxLength", max_scene_asset_path_bytes}}},
                {"visible", Json{{"type", "boolean"}}},
                {"translation", vec3_schema},
                {"rotation_degrees", vec3_schema},
                {"scale", vec3_schema},
                {"base_color", color_schema},
                {"metallic", Json{{"type", "number"}, {"minimum", 0.0},
                                     {"maximum", 1.0}}},
                {"roughness", Json{{"type", "number"},
                                      {"minimum", minimum_pbr_roughness},
                                      {"maximum", 1.0}}},
                {"ambient_occlusion", Json{{"type", "number"},
                                              {"minimum", 0.0},
                                              {"maximum", 1.0}}},
                {"ior", Json{{"type", "number"}, {"minimum", 1.0},
                                {"maximum", std::numeric_limits<float>::max()}}},
                {"model", Json{{"type", "string"},
                                  {"enum", Json::array({"standard", "unlit", "subsurface", "prototype_grid"})}}},
                {"subsurface_profile", Json{{"type", "string"},
                    {"enum", Json::array({"none", "narrow", "medium", "wide", "foliage"})}}},
                {"subsurface_strength", Json{{"type", "number"},
                    {"minimum", 0.0}, {"maximum", 1.0}}},
                {"light_color", light_color_schema},
                {"affect_gi", Json{{"type","boolean"}}},
                {"cast_shadows", Json{{"type","boolean"}}},
                {"intensity_candela", Json{{"type", "number"}, {"minimum", 0.0},
                                              {"maximum", 1'000'000.0}}},
                {"light_range", Json{{"type", "number"}, {"minimum", 0.05},
                                        {"maximum", 1'000.0}}},
                {"inner_cone_degrees", Json{{"type", "number"}, {"minimum", 0.0},
                                               {"maximum", 90.0}}},
                {"outer_cone_degrees", Json{{"type", "number"}, {"minimum", 0.0},
                                               {"maximum", 90.0}}},
            },
            Json::array({"name", "kind"})),
        false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.update_node", "Update scene node",
        "Patch authored node identity, visibility, transform, model asset reference, or cube/ground material factors.",
        object_schema(Json{
            {"id", handle_schema},
            {"name", Json{{"type", "string"}, {"minLength", 1},
                           {"maxLength", max_scene_node_name_bytes}}},
            {"asset_path", Json{{"type", "string"},
                                  {"maxLength", max_scene_asset_path_bytes}}},
            {"visible", Json{{"type", "boolean"}}},
            {"translation", vec3_schema},
            {"rotation_degrees", vec3_schema},
            {"scale", vec3_schema},
            {"base_color", color_schema},
            {"metallic", Json{{"type", "number"}, {"minimum", 0.0},
                                 {"maximum", 1.0}}},
            {"roughness", Json{{"type", "number"},
                                  {"minimum", minimum_pbr_roughness},
                                  {"maximum", 1.0}}},
            {"ambient_occlusion", Json{{"type", "number"},
                                          {"minimum", 0.0},
                                          {"maximum", 1.0}}},
            {"ior", Json{{"type", "number"}, {"minimum", 1.0},
                            {"maximum", std::numeric_limits<float>::max()}}},
            {"model", Json{{"type", "string"},
                              {"enum", Json::array({"standard", "unlit", "subsurface", "prototype_grid"})}}},
            {"subsurface_profile", Json{{"type", "string"},
                {"enum", Json::array({"none", "narrow", "medium", "wide", "foliage"})}}},
            {"subsurface_strength", Json{{"type", "number"},
                {"minimum", 0.0}, {"maximum", 1.0}}},
            {"light_color", light_color_schema},
            {"affect_gi", Json{{"type","boolean"}}},
            {"cast_shadows", Json{{"type","boolean"}}},
            {"intensity_candela", Json{{"type", "number"}, {"minimum", 0.0},
                                          {"maximum", 1'000'000.0}}},
            {"light_range", Json{{"type", "number"}, {"minimum", 0.05},
                                    {"maximum", 1'000.0}}},
            {"inner_cone_degrees", Json{{"type", "number"}, {"minimum", 0.0},
                                           {"maximum", 90.0}}},
            {"outer_cone_degrees", Json{{"type", "number"}, {"minimum", 0.0},
                                           {"maximum", 90.0}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.delete_node", "Delete scene subtree",
        "Delete one node and all descendants. The operation can be undone in editor history.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, true, true));
    tools.push_back(tool_definition(
        "editor.scene.reparent_node", "Reparent scene node",
        "Move a node below another node or to the scene root; hierarchy cycles are rejected.",
        object_schema(
            Json{{"id", handle_schema}, {"parent", optional_parent_schema}},
            Json::array({"id", "parent"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.duplicate_node", "Duplicate scene subtree",
        "Duplicate one node and every descendant under the same parent as one undoable editor operation.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, false));
    tools.push_back(tool_definition(
        "editor.camera.focus_selection", "Focus selected node",
        "Move the editor camera to frame the current selection without modifying the authored scene.",
        object_schema(), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.save", "Save authored scene",
        "Atomically save the canonical editor/game scene JSON.",
        object_schema(), false, false, true));
    tools.push_back(tool_definition(
        "editor.history.undo", "Undo scene edit",
        "Undo the latest bounded editor scene transaction.",
        object_schema(), false, false, false));
    tools.push_back(tool_definition(
        "editor.history.redo", "Redo scene edit",
        "Redo the latest undone editor scene transaction.",
        object_schema(), false, false, false));
    tools.push_back(tool_definition(
        "editor.assets.list", "List assets",
        "List one sandboxed directory below the project asset root.",
        object_schema(Json{
            {"directory", Json{{"type", "string"},
                               {"maxLength", max_scene_asset_path_bytes}}},
            {"offset", Json{{"type", "integer"}, {"minimum", 0}}},
            {"limit", Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}}},
        }),
        true, false, true));
    tools.push_back(tool_definition(
        "editor.assets.import", "Import source asset",
        "Queue a transactional background import into a directory below the asset root.",
        object_schema(
            Json{
                {"source_path", Json{{"type", "string"}, {"minLength", 1},
                                      {"maxLength", max_scene_asset_path_bytes}}},
                {"destination_directory", Json{{"type", "string"},
                                                {"maxLength", McpCommand::secondary_text_capacity - 1U}}},
            },
            Json::array({"source_path"})),
        false, false, false));
    tools.push_back(tool_definition(
        "editor.material.get", "Get material",
        "Read one sandboxed material asset, including its PBR references and SPOM settings.",
        object_schema(
            Json{{"path", Json{{"type", "string"}, {"minLength", 1},
                                 {"maxLength", max_scene_asset_path_bytes}}}},
            Json::array({"path"})),
        true, false, true));
    tools.push_back(tool_definition(
        "editor.material.set_tessellation", "Set material tessellation",
        "Configure SPOM using the legacy tessellation material fields.",
        object_schema(
            Json{
                {"path", Json{{"type", "string"}, {"minLength", 1},
                                {"maxLength", max_scene_asset_path_bytes}}},
                {"enabled", Json{{"type", "boolean"}}},
                {"displacement_scale", Json{{"type", "number"}, {"minimum", 0.0},
                                               {"maximum", 10'000.0}}},
                {"displacement_center", Json{{"type", "number"}, {"minimum", 0.0},
                                                {"maximum", 1.0}}},
                {"target_edge_pixels", Json{{"type", "number"}, {"minimum", 1.0},
                                               {"maximum", 1024.0}}},
                {"maximum_factor", Json{{"type", "number"}, {"minimum", 1.0},
                                           {"maximum", 64.0}}},
                {"up_facing_only", Json{{"type", "boolean"}}},
                {"normal_threshold", Json{{"type", "number"}, {"minimum", -1.0},
                                             {"maximum", 1.0}}},
                {"uv_edge_fade", Json{{"type", "number"}, {"minimum", 0.0},
                                         {"maximum", 0.5}}},
            },
            Json::array({"path", "enabled", "displacement_scale",
                         "displacement_center", "target_edge_pixels",
                         "maximum_factor", "up_facing_only", "normal_threshold",
                         "uv_edge_fade"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.material.set_spom", "Set material SPOM",
        "Set silhouette parallax occlusion mapping for one material. Omitted settings use SPOM defaults.",
        object_schema(
            Json{
                {"path", Json{{"type", "string"}, {"minLength", 1},
                                {"maxLength", max_scene_asset_path_bytes}}},
                {"enabled", Json{{"type", "boolean"}}},
                {"displacement_scale", Json{{"type", "number"}, {"minimum", 0.0},
                                               {"maximum", 10'000.0}}},
                {"displacement_center", Json{{"type", "number"}, {"minimum", 0.0},
                                                {"maximum", 1.0}}},
                {"max_steps", Json{{"type", "integer"}, {"minimum", 4}, {"maximum", 64}}},
                {"up_facing_only", Json{{"type", "boolean"}}},
                {"normal_threshold", Json{{"type", "number"}, {"minimum", -1.0},
                                             {"maximum", 1.0}}},
                {"uv_edge_fade", Json{{"type", "number"}, {"minimum", 0.0},
                                         {"maximum", 0.5}}},
            },
            Json::array({"path", "enabled"})),
        false, false, true));
#ifdef NANE_EDITOR_WHITEBOX
    tools.push_back(tool_definition(
        "editor.white_box.place", "Place a White Box piece",
        "Place a grid-textured prototype at the exact world-space centre of its base. "
        "Size is width, height and depth in metres. Ramps and stairs rise toward -Z at zero rotation. "
        "Returns the selected root. One history undo removes the whole piece.",
        object_schema(Json{
            {"shape", Json{{"type", "string"}, {"enum", Json::array({"block", "floor", "wall", "ramp", "stairs"})}}},
            {"base", vec3_schema},
            {"size", Json{{"type", "array"}, {"minItems", 3}, {"maxItems", 3},
                          {"items", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 512}}}}},
            {"tint", light_color_schema},
            {"rotation_degrees", Json{{"type", "integer"}, {"enum", Json::array({0, 90, 180, 270})}}},
            {"steps", Json{{"type", "integer"}, {"minimum", 2}, {"maximum", 32}}}},
            Json::array({"shape", "base"})), false, false, false));
#endif
    tools.push_back(tool_definition(
        "editor.landscape.create_flat_ground", "Create flat terrain",
        "Create an explicitly sized flat authored ground plane.",
        object_schema(
            Json{
                {"name", Json{{"type", "string"}, {"minLength", 1},
                               {"maxLength", max_scene_node_name_bytes}}},
                {"parent", optional_parent_schema},
                {"center", vec3_schema},
                {"width", Json{{"type", "number"}, {"exclusiveMinimum", 0}}},
                {"depth", Json{{"type", "number"}, {"exclusiveMinimum", 0}}},
            },
            Json::array({"width", "depth"})),
        false, false, false));
    tools.push_back(tool_definition(
        "editor.landscape.scatter_model", "Scatter model instances",
        "Scatter a model on a local XZ area. Procedural mode creates one layer with an optional PNG density mask.",
        object_schema(
            Json{
                {"asset_path", Json{{"type", "string"}, {"minLength", 1},
                                     {"maxLength", max_scene_asset_path_bytes}}},
                {"procedural", Json{{"type", "boolean"}}},
                {"tile_pitch", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 100},
                    {"description", "Tile spacing in metres. In procedural mode the area determines the count."}}},
                {"mask_path", Json{{"type", "string"}, {"description", "PNG under project assets. Requires procedural mode."}}},
                {"name_prefix", Json{{"type", "string"}, {"minLength", 1},
                                     {"maxLength", max_scene_node_name_bytes - 11U}}},
                {"parent", optional_parent_schema},
                {"center", vec3_schema},
                {"width", Json{{"type", "number"}, {"exclusiveMinimum", 0}}},
                {"depth", Json{{"type", "number"}, {"exclusiveMinimum", 0}}},
                {"minimum_scale", Json{{"type", "number"}, {"exclusiveMinimum", 0}}},
                {"maximum_scale", Json{{"type", "number"}, {"exclusiveMinimum", 0}}},
                {"count", Json{{"type", "integer"}, {"minimum", 1}, {"maximum", max_vegetation_candidates}}},
                {"seed", Json{{"type", "integer"}, {"minimum", 0},
                               {"maximum", std::numeric_limits<std::uint32_t>::max()}}},
            },
            Json::array({"asset_path", "seed", "width", "depth"})),
        false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.set_animator", "Set scene node animator",
        "Attach or replace an AnimatorComponent for skeletal animation, blend spaces, state machines, layer masks, root motion, and IK.",
        object_schema(Json{
            {"id", handle_schema},
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"single_clip", "blend_space_1d", "blend_space_2d", "state_machine", "motion_matching"})}}},
            {"clip_name", Json{{"type", "string"}, {"maxLength", max_animator_clip_name_bytes}}},
            {"secondary_clip_name", Json{{"type", "string"}, {"maxLength", max_animator_clip_name_bytes}}},
            {"upper_body_root_bone", Json{{"type", "string"}, {"maxLength", max_animator_bone_name_bytes}}},
            {"upper_body_weight", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"upper_body_additive", Json{{"type", "boolean"}}},
            {"playback_speed", Json{{"type", "number"}, {"minimum", -10.0}, {"maximum", 10.0}}},
            {"start_time_seconds", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 100000.0}}},
            {"looping", Json{{"type", "boolean"}}},
            {"playing", Json{{"type", "boolean"}}},
            {"root_motion_enabled", Json{{"type", "boolean"}}},
            {"foot_ik_enabled", Json{{"type", "boolean"}}},
            {"foot_ik_weight", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"look_at_ik_enabled", Json{{"type", "boolean"}}},
            {"look_at_ik_weight", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"look_at_target_world", vec3_schema},
            {"param_x", Json{{"type", "number"}, {"minimum", -1000.0}, {"maximum", 1000.0}}},
            {"param_y", Json{{"type", "number"}, {"minimum", -1000.0}, {"maximum", 1000.0}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_animator", "Remove scene node animator",
        "Detach the authored AnimatorComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.animation.preview", "Control Edit-mode animation preview",
        "Play, pause, scrub, or stop Edit-mode skeletal animation preview and blend parameters on a node.",
        object_schema(Json{
            {"id", handle_schema},
            {"clip_name", Json{{"type", "string"}, {"maxLength", max_animator_clip_name_bytes}}},
            {"playing", Json{{"type", "boolean"}}},
            {"stop", Json{{"type", "boolean"}}},
            {"time_seconds", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 100000.0}}},
            {"param_x", Json{{"type", "number"}, {"minimum", -1000.0}, {"maximum", 1000.0}}},
            {"param_y", Json{{"type", "number"}, {"minimum", -1000.0}, {"maximum", 1000.0}}},
        }, Json::array({"id"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.set_gameplay", "Set scene node gameplay component",
        "Attach or replace a GameplayComponent behavior, health, patrol waypoints, trigger cue, and target link on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"persist_save_state", Json{{"type", "boolean"}}},
            {"behavior", Json{{"type", "string"}, {"maxLength", max_gameplay_behavior_bytes}}},
            {"tag", Json{{"type", "string"}, {"maxLength", max_gameplay_tag_bytes}}},
            {"on_trigger_sound_cue", Json{{"type", "string"}, {"maxLength", max_gameplay_sound_cue_bytes}}},
            {"health", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1000000.0}}},
            {"max_health", Json{{"type", "number"}, {"minimum", 1.0}, {"maximum", 1000000.0}}},
            {"move_speed", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1000.0}}},
            {"interaction_radius", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 1000.0}}},
            {"patrol_point_a", vec3_schema},
            {"patrol_point_b", vec3_schema},
            {"target_node_uuid", Json{{"anyOf", Json::array({Json{{"type", "string"}}, Json{{"type", "null"}}})}}},
            {"custom_param_0", Json{{"type", "number"}, {"minimum", -100000.0}, {"maximum", 100000.0}}},
            {"custom_param_1", Json{{"type", "number"}, {"minimum", -100000.0}, {"maximum", 100000.0}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_gameplay", "Remove scene node gameplay component",
        "Detach the authored GameplayComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.gameplay.save_or_load", "Control Play mode and game state Save/Load",
        "Start or stop Play mode, or atomically save/load a sandboxed .nanesave.json snapshot during Play.",
        object_schema(Json{
            {"action", Json{{"type", "string"}, {"enum", Json::array({"save", "load", "start_play", "stop_play"})}}},
            {"path", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 255}}},
        }, Json::array({"action"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.set_ui_marker", "Attach or configure UiMarkerComponent on a scene node",
        "Set world-space HUD indicator marker properties (objective/waypoint/interact/speaker/hazard/info) on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"kind", Json{{"type", "string"}, {"enum", Json::array({"objective", "waypoint", "interact", "speaker", "hazard", "info"})}}},
            {"enabled", Json{{"type", "boolean"}}},
            {"clamp_to_screen", Json{{"type", "boolean"}}},
            {"show_distance", Json{{"type", "boolean"}}},
            {"show_health_bar", Json{{"type", "boolean"}}},
            {"world_offset", vec3_schema},
            {"max_distance", Json{{"type", "number"}, {"minimum", 1.0}, {"maximum", 10000.0}}},
            {"fade_start_distance", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 10000.0}}},
            {"color_rgba8", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 4294967295}}},
            {"label", Json{{"type", "string"}, {"maxLength", 127}}},
            {"subtitle_text", Json{{"type", "string"}, {"maxLength", 127}}},
            {"dialogue_id", Json{{"type", "string"}, {"maxLength", 63}}},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_ui_marker", "Remove scene node UiMarkerComponent",
        "Detach the authored UiMarkerComponent from a scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.ui.configure", "Configure runtime game UI and localization",
        "Update GameUiConfig scaling/HUD flags, switch locale, reload localization/dialogue files, or trigger Play-mode UI screens/subtitles/toasts/dialogues.",
        object_schema(Json{
            {"start_in_main_menu", Json{{"type", "boolean"}}},
            {"auto_pause_enabled", Json{{"type", "boolean"}}},
            {"show_default_hud", Json{{"type", "boolean"}}},
            {"show_crosshair", Json{{"type", "boolean"}}},
            {"show_fps", Json{{"type", "boolean"}}},
            {"show_subtitles", Json{{"type", "boolean"}}},
            {"show_world_markers", Json{{"type", "boolean"}}},
            {"auto_trigger_marker_dialogue", Json{{"type", "boolean"}}},
            {"scale_mode", Json{{"type", "string"}, {"enum", Json::array({"fit", "match_height", "match_width", "pixel_constant"})}}},
            {"user_scale", Json{{"type", "number"}, {"minimum", 0.5}, {"maximum", 2.5}}},
            {"safe_area_fraction", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 0.15}}},
            {"locale", Json{{"type", "string"}, {"minLength", 2}, {"maxLength", 15}}},
            {"reload_assets", Json{{"type", "boolean"}}},
            {"screen", Json{{"type", "string"}, {"enum", Json::array({"in_game", "main_menu", "pause_menu", "settings", "dialogue"})}}},
            {"subtitle_speaker", Json{{"type", "string"}, {"maxLength", 63}}},
            {"subtitle_text", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", max_scene_asset_path_bytes}}},
            {"toast_text", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 1023}}},
            {"dialogue_id", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 63}}},
            {"duration_seconds", Json{{"type", "number"}, {"minimum", 0.2}, {"maximum", 60.0}}},
        }), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.set_spline", "Attach or update SplineComponent on a scene node",
        "Attach or replace a 3D spline path component (linear, catmull_rom, cubic_hermite) on a scene node.",
        object_schema(Json{
            {"id", handle_schema},
            {"basis", Json{{"type", "string"}, {"enum", Json::array({"linear", "catmull_rom", "cubic_hermite"})}}},
            {"closed_loop", Json{{"type", "boolean"}}},
            {"tension", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"points", Json{
                {"type", "array"},
                {"minItems", 2},
                {"maxItems", max_spline_control_points},
                {"items", Json{
                    {"type", "object"},
                    {"properties", Json{
                        {"position", vec3_schema},
                        {"tangent_in", vec3_schema},
                        {"tangent_out", vec3_schema},
                        {"roll_degrees", Json{{"type", "number"}, {"minimum", -180.0}, {"maximum", 180.0}}},
                        {"speed_scale", Json{{"type", "number"}, {"minimum", 0.01}, {"maximum", 20.0}}},
                    }},
                    {"additionalProperties", false},
                }},
            }},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.remove_spline", "Remove SplineComponent from a scene node",
        "Detach any 3D spline component attached to the specified scene node.",
        object_schema(Json{
            {"id", handle_schema},
        }, Json::array({"id"})), false, false, true));
    tools.push_back(tool_definition(
        "editor.sequencer.control", "Control Cutscene Sequencer editor state and Edit-mode preview",
        "Create, open, save .naneseq.json cutscenes or control non-destructive Edit-mode timeline preview playback/scrubbing.",
        object_schema(Json{
            {"action", Json{{"type", "string"}, {"enum", Json::array({"new", "open", "save", "play_preview", "pause_preview", "stop_preview", "scrub"})}}},
            {"path", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", max_scene_asset_path_bytes}}},
            {"id", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 95}}},
            {"title", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 127}}},
            {"duration_seconds", Json{{"type", "number"}, {"minimum", 0.25}, {"maximum", 3600.0}}},
            {"frame_rate", Json{{"type", "number"}, {"minimum", 1.0}, {"maximum", 240.0}}},
            {"looping", Json{{"type", "boolean"}}},
            {"time_seconds", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 3600.0}}},
            {"lock_camera", Json{{"type", "boolean"}}},
        }, Json::array({"action"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.set_nav_obstacle",
        "Attach or update NavObstacleComponent on a scene node",
        "Configure a dynamic navigation obstacle (box or cylinder) with optional hard blocking or traversal cost penalty.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"block_navigation", Json{{"type", "boolean"}}},
            {"shape", Json{{"type", "string"}, {"enum", Json::array({"box", "cylinder"})}}},
            {"center_offset", vec3_schema},
            {"half_extents", vec3_schema},
            {"radius", Json{{"type", "number"}, {"minimum", minimum_collider_dimension}, {"maximum", maximum_collider_dimension}}},
            {"height", Json{{"type", "number"}, {"minimum", minimum_collider_dimension}, {"maximum", maximum_collider_dimension}}},
            {"margin", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 10.0}}},
            {"cost_penalty", Json{{"type", "number"}, {"minimum", 1.0}, {"maximum", 100.0}}},
        }, Json::array({"id"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.remove_nav_obstacle",
        "Remove NavObstacleComponent from a scene node",
        "Detach NavObstacleComponent from the specified scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_off_mesh_link",
        "Attach or update OffMeshLinkComponent on a scene node",
        "Configure a jump/drop/climb/teleport Off-Mesh traversal link bridging disconnected NavMesh polygons.",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"bidirectional", Json{{"type", "boolean"}}},
            {"traversal_kind", Json{{"type", "string"}, {"enum", Json::array({"jump", "drop", "climb", "teleport"})}}},
            {"start_offset", vec3_schema},
            {"end_offset", vec3_schema},
            {"target_node_uuid", Json{{"type", "string"}, {"maxLength", 64}}},
            {"radius", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 20.0}}},
            {"cost_multiplier", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 100.0}}},
            {"jump_height", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 25.0}}},
            {"traversal_speed", Json{{"type", "number"}, {"minimum", 0.25}, {"maximum", 50.0}}},
        }, Json::array({"id"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.remove_off_mesh_link",
        "Remove OffMeshLinkComponent from a scene node",
        "Detach OffMeshLinkComponent from the specified scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.scene.set_npc_ai",
        "Attach or update NpcAiComponent on a scene node",
        "Configure an NPC autonomous AI agent (FSM or Behavior Tree, patrol spline/points, vision/hearing perception, combat stats, animation clips).",
        object_schema(Json{
            {"id", handle_schema},
            {"enabled", Json{{"type", "boolean"}}},
            {"mode", Json{{"type", "string"}, {"enum", Json::array({"fsm", "behavior_tree"})}}},
            {"behavior_tree_path", Json{{"type", "string"}, {"maxLength", 255}}},
            {"target_node_uuid", Json{{"type", "string"}, {"maxLength", 64}}},
            {"patrol_spline_uuid", Json{{"type", "string"}, {"maxLength", 64}}},
            {"patrol_enabled", Json{{"type", "boolean"}}},
            {"can_traverse_off_mesh_links", Json{{"type", "boolean"}}},
            {"patrol_point_a", vec3_schema},
            {"patrol_point_b", vec3_schema},
            {"walk_speed", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 40.0}}},
            {"run_speed", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 60.0}}},
            {"agent_radius", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 5.0}}},
            {"agent_height", Json{{"type", "number"}, {"minimum", 0.3}, {"maximum", 10.0}}},
            {"stopping_distance", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 25.0}}},
            {"attack_range", Json{{"type", "number"}, {"minimum", 0.2}, {"maximum", 50.0}}},
            {"attack_damage", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 10000.0}}},
            {"attack_cooldown", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 60.0}}},
            {"sight_range", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 500.0}}},
            {"sight_fov_degrees", Json{{"type", "number"}, {"minimum", 5.0}, {"maximum", 360.0}}},
            {"eye_height", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 8.0}}},
            {"lose_sight_seconds", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 120.0}}},
            {"hearing_range", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 500.0}}},
            {"hearing_threshold", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 10.0}}},
            {"flee_health_fraction", Json{{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
            {"idle_clip", Json{{"type", "string"}, {"maxLength", 63}}},
            {"walk_clip", Json{{"type", "string"}, {"maxLength", 63}}},
            {"run_clip", Json{{"type", "string"}, {"maxLength", 63}}},
            {"jump_clip", Json{{"type", "string"}, {"maxLength", 63}}},
            {"attack_clip", Json{{"type", "string"}, {"maxLength", 63}}},
        }, Json::array({"id"})), false, false, false));
    tools.push_back(tool_definition(
        "editor.scene.remove_npc_ai",
        "Remove NpcAiComponent from a scene node",
        "Detach NpcAiComponent from the specified scene node.",
        object_schema(Json{{"id", handle_schema}}, Json::array({"id"})),
        false, false, true));
    tools.push_back(tool_definition(
        "editor.navigation.control",
        "Bake, save, load, clear NavMesh, test pathfinding, create default Behavior Tree, or emit Play-mode AI noise",
        "Control Navigation & AI tools in Edit mode and emit AI perception noise in Play mode.",
        object_schema(Json{
            {"action", Json{{"type", "string"}, {"enum", Json::array({"bake", "clear", "save", "load", "test_path", "create_default_bt", "emit_noise"})}}},
            {"path", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", max_scene_asset_path_bytes}}},
            {"id", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 95}}},
            {"title", Json{{"type", "string"}, {"minLength", 1}, {"maxLength", 127}}},
            {"cell_size", Json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 4.0}}},
            {"agent_radius", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 5.0}}},
            {"agent_height", Json{{"type", "number"}, {"minimum", 0.2}, {"maximum", 10.0}}},
            {"max_slope_degrees", Json{{"type", "number"}, {"minimum", 1.0}, {"maximum", 85.0}}},
            {"max_step_height", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 4.0}}},
            {"include_terrain", Json{{"type", "boolean"}}},
            {"use_custom_bounds", Json{{"type", "boolean"}}},
            {"custom_bounds_min", vec3_schema},
            {"custom_bounds_max", vec3_schema},
            {"max_grid_cells_per_axis", Json{{"type", "integer"}, {"minimum", 8}, {"maximum", 1024}}},
            {"start", vec3_schema},
            {"goal", vec3_schema},
            {"loudness", Json{{"type", "number"}, {"minimum", 0.05}, {"maximum", 20.0}}},
            {"max_radius", Json{{"type", "number"}, {"minimum", 0.5}, {"maximum", 500.0}}},
        }, Json::array({"action"})), false, false, false));
    tools.push_back(tool_definition(
        "capture.screenshot", "Capture editor window",
        "Capture the next completed editor swapchain image as PNG image content.",
        object_schema(), true, false, false));
    tools.push_back(tool_definition(
        "engine.quit", "Quit the editor",
        "Gracefully stop the editor after this tool response is delivered.",
        object_schema(), false, true, true));
    return tools;
}

[[nodiscard]] Json make_tools(const McpServerProfile profile) {
    return profile == McpServerProfile::editor
        ? make_editor_tools()
        : make_runtime_tools();
}

[[nodiscard]] bool is_known_tool(
    const McpServerProfile profile,
    const std::string_view name) noexcept {
    if (profile == McpServerProfile::editor) {
        return std::find(
                   editor_tool_names.begin(), editor_tool_names.end(), name) !=
            editor_tool_names.end();
    }
    return std::find(
               runtime_tool_names.begin(), runtime_tool_names.end(), name) !=
        runtime_tool_names.end();
}

[[nodiscard]] std::optional<std::uint32_t> get_u32(
    const Json& arguments,
    const std::string_view name,
    const std::uint32_t minimum,
    const std::uint32_t maximum) {
    const auto iterator = arguments.find(name);
    if (iterator == arguments.end() ||
        (!iterator->is_number_unsigned() &&
         !iterator->is_number_integer())) {
        return std::nullopt;
    }
    const std::int64_t signed_value = iterator->is_number_unsigned()
        ? (iterator->get<std::uint64_t>() >
                   static_cast<std::uint64_t>(
                       std::numeric_limits<std::int64_t>::max())
               ? -1
               : static_cast<std::int64_t>(
                     iterator->get<std::uint64_t>()))
        : iterator->get<std::int64_t>();
    if (signed_value < static_cast<std::int64_t>(minimum) ||
        signed_value > static_cast<std::int64_t>(maximum)) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(signed_value);
}

[[nodiscard]] std::optional<bool> get_bool(
    const Json& arguments,
    const std::string_view name) {
    const auto iterator = arguments.find(name);
    if (iterator == arguments.end() || !iterator->is_boolean()) {
        return std::nullopt;
    }
    return iterator->get<bool>();
}

[[nodiscard]] std::optional<std::string_view> get_string(
    const Json& arguments,
    const std::string_view name) {
    const auto iterator = arguments.find(name);
    if (iterator == arguments.end() || !iterator->is_string()) {
        return std::nullopt;
    }
    return iterator->get_ref<const std::string&>();
}

[[nodiscard]] std::optional<McpInputAction> parse_input_action(
    const std::string_view text) noexcept {
    if (text == "down") {
        return McpInputAction::down;
    }
    if (text == "up") {
        return McpInputAction::up;
    }
    if (text == "press") {
        return McpInputAction::press;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<McpInputKey> parse_input_key(
    const std::string_view text) noexcept {
    using Key = McpInputKey;
    if (text == "w") return Key::w;
    if (text == "a") return Key::a;
    if (text == "s") return Key::s;
    if (text == "d") return Key::d;
    if (text == "shift") return Key::shift;
    if (text == "space") return Key::space;
    if (text == "e") return Key::e;
    if (text == "ctrl") return Key::control;
    if (text == "q") return Key::q;
    if (text == "escape") return Key::escape;
    if (text == "v") return Key::v;
    if (text == "f") return Key::f;
    if (text == "r") return Key::r;
    if (text == "p") return Key::p;
    if (text == "1") return Key::digit_1;
    if (text == "2") return Key::digit_2;
    if (text == "3") return Key::digit_3;
    if (text == "f4") return Key::f4;
    if (text == "f6") return Key::f6;
    if (text == "f7") return Key::f7;
    if (text == "f8") return Key::f8;
    if (text == "up") return Key::arrow_up;
    if (text == "down") return Key::arrow_down;
    return std::nullopt;
}

[[nodiscard]] std::optional<AntiAliasingMethod> parse_anti_aliasing_method(
    const std::string_view value) noexcept {
    if (value == "off") return AntiAliasingMethod::off;
    if (value == "smaa") return AntiAliasingMethod::smaa;
    if (value == "fsr3") return AntiAliasingMethod::fsr3;
    if (value == "msaa2x") return AntiAliasingMethod::msaa2x;
    if (value == "msaa4x") return AntiAliasingMethod::msaa4x;
    return std::nullopt;
}

[[nodiscard]] std::optional<SmaaMode> parse_smaa_mode(
    const std::string_view value) noexcept {
    if (value == "1x") return SmaaMode::x1;
    if (value == "t2x") return SmaaMode::t2x;
    return std::nullopt;
}

[[nodiscard]] bool copy_command_text(
    const std::string_view source,
    const std::span<char> destination,
    std::string& error,
    const std::string_view field_name) {
    if (source.size() >= destination.size() ||
        source.find('\0') != std::string_view::npos) {
        error = std::string(field_name) + " exceeds the bounded UTF-8 payload";
        return false;
    }
    std::memcpy(destination.data(), source.data(), source.size());
    destination[source.size()] = '\0';
    return true;
}

[[nodiscard]] bool only_keys(
    const Json& arguments,
    const std::initializer_list<std::string_view> allowed) {
    for (const auto& [key, value] : arguments.items()) {
        static_cast<void>(value);
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool parse_node_handle(
    const Json& value,
    SceneNodeId& output) {
    if (!value.is_object() || value.size() != 2U) {
        return false;
    }
    const auto index = get_u32(
        value, "index", 0U, std::numeric_limits<std::uint32_t>::max());
    const auto generation = get_u32(
        value, "generation", 1U, std::numeric_limits<std::uint32_t>::max());
    if (!index || !generation) {
        return false;
    }
    output = SceneNodeId{.index = *index, .generation = *generation};
    return true;
}

[[nodiscard]] bool parse_optional_parent(
    const Json& arguments,
    McpCommand& command,
    const bool required,
    std::string& error) {
    const auto iterator = arguments.find("parent");
    if (iterator == arguments.end()) {
        if (required) {
            error = "parent must be a node handle or null";
            return false;
        }
        return true;
    }
    command.parent_supplied = true;
    if (iterator->is_null()) {
        command.parent_id = {};
        return true;
    }
    if (!parse_node_handle(*iterator, command.parent_id)) {
        error = "parent must contain uint32 index and nonzero generation";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_vec3(
    const Json& arguments,
    const std::string_view name,
    glm::vec3& output) {
    const auto iterator = arguments.find(name);
    if (iterator == arguments.end() || !iterator->is_array() ||
        iterator->size() != 3U) {
        return false;
    }
    glm::vec3 parsed{};
    for (std::size_t index = 0U; index < 3U; ++index) {
        if (!(*iterator)[index].is_number()) {
            return false;
        }
        const double value = (*iterator)[index].get<double>();
        if (!std::isfinite(value) ||
            std::abs(value) > static_cast<double>(std::numeric_limits<float>::max())) {
            return false;
        }
        parsed[static_cast<glm::length_t>(index)] = static_cast<float>(value);
    }
    output = parsed;
    return true;
}

[[nodiscard]] bool parse_color(
    const Json& arguments,
    const std::string_view name,
    glm::vec4& output) {
    const auto iterator = arguments.find(name);
    if (iterator == arguments.end() || !iterator->is_array() ||
        iterator->size() != 4U) {
        return false;
    }
    glm::vec4 parsed{};
    for (std::size_t index = 0U; index < 4U; ++index) {
        if (!(*iterator)[index].is_number()) {
            return false;
        }
        const double value = (*iterator)[index].get<double>();
        if (!std::isfinite(value) || value < 0.0 || value > 1.0) {
            return false;
        }
        parsed[static_cast<glm::length_t>(index)] = static_cast<float>(value);
    }
    output = parsed;
    return true;
}

[[nodiscard]] std::optional<float> get_finite_float(
    const Json& arguments,
    const std::string_view name,
    const float minimum,
    const float maximum) {
    const auto iterator = arguments.find(name);
    if (iterator == arguments.end() || !iterator->is_number()) {
        return std::nullopt;
    }
    const double value = iterator->get<double>();
    if (!std::isfinite(value) || value < minimum || value > maximum) {
        return std::nullopt;
    }
    return static_cast<float>(value);
}

[[nodiscard]] bool parse_motion_blur_arguments(
    const Json& arguments,
    McpCommand& command,
    std::string& error) {
    if (arguments.size() != 7U ||
        !arguments.contains("mode") || !arguments["mode"].is_string() ||
        !arguments.contains("quality") || !arguments["quality"].is_string() ||
        !arguments.contains("shutter") || !arguments["shutter"].is_string()) {
        error = "all motion blur fields are required";
        return false;
    }
    const auto mode = parse_motion_blur_mode(
        arguments["mode"].get<std::string_view>());
    const auto quality = parse_motion_blur_quality(
        arguments["quality"].get<std::string_view>());
    const auto shutter = parse_motion_blur_shutter(
        arguments["shutter"].get<std::string_view>());
    const auto angle = get_finite_float(
        arguments, "angle_degrees", 0.0F, 360.0F);
    const auto radius = get_finite_float(
        arguments, "maximum_radius_pixels", 1.0F, 64.0F);
    const auto fade_start = get_finite_float(
        arguments, "camera_fade_start", 0.0F, 10'000.0F);
    const auto fade_end = get_finite_float(
        arguments, "camera_fade_end", 0.0F, 10'000.0F);
    if (!mode || !quality || !shutter || !angle || !radius ||
        !fade_start || !fade_end) {
        error = "motion blur fields contain an unknown token or invalid range";
        return false;
    }
    const MotionBlurSettings settings{
        .mode = *mode,
        .quality = *quality,
        .shutter = *shutter,
        .shutter_angle_degrees = *angle,
        .maximum_radius_pixels = *radius,
        .camera_fade_start = *fade_start,
        .camera_fade_end = *fade_end,
    };
    if (!valid_motion_blur_settings(settings)) {
        error = "camera fade must be disabled with two zeros or use start below end";
        return false;
    }
    command.type = McpCommandType::render_set_motion_blur;
    command.motion_blur = settings;
    return true;
}

[[nodiscard]] std::optional<SceneNodeKind> parse_node_kind(
    const std::string_view value) noexcept {
    if (value == "folder") return SceneNodeKind::folder;
    if (value == "cube") return SceneNodeKind::cube;
    if (value == "ground") return SceneNodeKind::ground;
    if (value == "terrain") return SceneNodeKind::terrain;
    if (value == "camera") return SceneNodeKind::camera;
    if (value == "directional_light") return SceneNodeKind::directional_light;
    if (value == "point_light") return SceneNodeKind::point_light;
    if (value == "spot_light") return SceneNodeKind::spot_light;
    if (value == "environment") return SceneNodeKind::environment;
    if (value == "ocean") return SceneNodeKind::ocean;
    if (value == "lake") return SceneNodeKind::lake;
    if (value == "river") return SceneNodeKind::river;
    if (value == "stream") return SceneNodeKind::stream;
    if (value == "model") return SceneNodeKind::model;
    return std::nullopt;
}

[[nodiscard]] bool parse_optional_material_fields(
    const Json& arguments,
    McpCommand& command,
    std::string& error) {
    if (arguments.contains("base_color")) {
        if (!parse_color(
                arguments, "base_color", command.material.base_color)) {
            error = "base_color must contain four finite values from 0 through 1";
            return false;
        }
        command.edit_mask |= McpCommand::edit_base_color;
    }
    const auto parse_factor = [&](const std::string_view key,
                                  float& output,
                                  const float minimum,
                                  const float maximum,
                                  const std::uint32_t mask) {
        if (!arguments.contains(key)) {
            return true;
        }
        const auto value = get_finite_float(
            arguments, key, minimum, maximum);
        if (!value) {
            error = std::string(key) + " must be finite and within its PBR range";
            return false;
        }
        output = *value;
        command.edit_mask |= mask;
        return true;
    };
    if (!parse_factor(
               "metallic", command.material.metallic, 0.0F, 1.0F,
               McpCommand::edit_metallic) ||
        !parse_factor(
               "roughness", command.material.roughness,
               minimum_pbr_roughness, 1.0F, McpCommand::edit_roughness) ||
        !parse_factor(
               "ambient_occlusion", command.material.ambient_occlusion, 0.0F, 1.0F,
               McpCommand::edit_ambient_occlusion) ||
        !parse_factor(
               "ior", command.material.ior, 1.0F,
               std::numeric_limits<float>::max(), McpCommand::edit_ior) ||
        !parse_factor(
               "subsurface_strength", command.material.subsurface_strength, 0.0F, 1.0F,
               McpCommand::edit_subsurface_strength)) {
        return false;
    }
    if (arguments.contains("model")) {
        const auto token = get_string(arguments, "model");
        const auto model = token ? parse_material_model(*token) : std::nullopt;
        if (!model || *model == MaterialModel::gpu_grass) {
            error = "model must be standard, unlit, subsurface or prototype_grid";
            return false;
        }
        command.material.model = *model;
        command.edit_mask |= McpCommand::edit_material_model;
    }
    if (arguments.contains("subsurface_profile")) {
        const auto token = get_string(arguments, "subsurface_profile");
        const auto profile = token ? parse_subsurface_profile(*token) : std::nullopt;
        if (!profile) {
            error = "subsurface_profile must be none, narrow, medium, wide, foliage or skin";
            return false;
        }
        command.material.subsurface_profile = *profile;
        command.edit_mask |= McpCommand::edit_subsurface_profile;
    }
    return true;
}

[[nodiscard]] bool parse_optional_light_fields(
    const Json& arguments,
    McpCommand& command,
    std::string& error) {
    const auto flag = [&](const char* name, bool& target, std::uint32_t bit) {
        if (!arguments.contains(name)) return true;
        if (!arguments[name].is_boolean()) {
            error = std::string(name) + " must be boolean";
            return false;
        }
        target = arguments[name].get<bool>();
        command.edit_mask |= bit;
        return true;
    };
    if (!flag("affect_gi",command.light.voxel_gi,McpCommand::edit_light_gi) ||
        !flag("cast_shadows",command.light.cast_shadows,McpCommand::edit_spot_shadow)) return false;
    if (arguments.contains("light_color")) {
        glm::vec3 color{};
        if (!parse_vec3(arguments, "light_color", color) ||
            glm::any(glm::lessThan(color, glm::vec3(0.0F))) ||
            glm::any(glm::greaterThan(color, glm::vec3(1.0F)))) {
            error = "light_color must contain three finite values from 0 through 1";
            return false;
        }
        command.light.color = color;
        command.edit_mask |= McpCommand::edit_light_color;
    }
    const auto parse_factor = [&](const std::string_view key,
                                  float& output,
                                  const float minimum,
                                  const float maximum,
                                  const std::uint32_t mask) {
        if (!arguments.contains(key)) return true;
        const auto value = get_finite_float(arguments, key, minimum, maximum);
        if (!value) {
            error = std::string(key) + " must be finite and within its light range";
            return false;
        }
        output = *value;
        command.edit_mask |= mask;
        return true;
    };
    return parse_factor("intensity_candela", command.light.intensity_candela,
                        0.0F, 1'000'000.0F, McpCommand::edit_light_intensity) &&
        parse_factor("light_range", command.light.range, 0.05F, 1'000.0F,
                     McpCommand::edit_light_range) &&
        parse_factor("inner_cone_degrees", command.light.inner_cone_degrees,
                     0.0F, 90.0F, McpCommand::edit_spot_inner) &&
        parse_factor("outer_cone_degrees", command.light.outer_cone_degrees,
                     0.0F, 90.0F, McpCommand::edit_spot_outer);
}

[[nodiscard]] bool parse_collider_fields(
    const Json& object,
    const bool allow_id,
    ColliderComponent& collider,
    std::string& error) {
    if (!object.is_object()) {
        error = "collider must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "enabled", "is_trigger", "shape", "center_offset",
              "half_extents", "radius", "half_height",
              "collision_layer", "collision_mask"})
        : only_keys(object, {
              "enabled", "is_trigger", "shape", "center_offset",
              "half_extents", "radius", "half_height",
              "collision_layer", "collision_mask"});
    if (!keys_ok) {
        error = "collider contains unknown fields";
        return false;
    }
    if (object.contains("enabled")) {
        const auto v = get_bool(object, "enabled");
        if (!v) {
            error = "enabled must be a boolean";
            return false;
        }
        collider.enabled = *v;
    }
    if (object.contains("is_trigger")) {
        const auto v = get_bool(object, "is_trigger");
        if (!v) {
            error = "is_trigger must be a boolean";
            return false;
        }
        collider.is_trigger = *v;
    }
    if (object.contains("shape")) {
        const auto s = get_string(object, "shape");
        const auto parsed_shape = s ? parse_collider_shape(*s) : std::nullopt;
        if (!parsed_shape) {
            error = "shape must be auto_bounds, box, sphere, capsule, convex_hull, or triangle_mesh";
            return false;
        }
        collider.shape = *parsed_shape;
    }
    if (object.contains("center_offset") &&
        !parse_vec3(object, "center_offset", collider.center_offset)) {
        error = "center_offset must contain three finite numbers";
        return false;
    }
    if (object.contains("half_extents") &&
        !parse_vec3(object, "half_extents", collider.half_extents)) {
        error = "half_extents must contain three finite numbers";
        return false;
    }
    if (object.contains("radius")) {
        const auto r = get_finite_float(
            object, "radius",
            minimum_collider_dimension, maximum_collider_dimension);
        if (!r) {
            error = "radius is outside the valid collider range";
            return false;
        }
        collider.radius = *r;
    }
    if (object.contains("half_height")) {
        const auto hh = get_finite_float(
            object, "half_height", 0.0F, maximum_collider_dimension);
        if (!hh) {
            error = "half_height is outside the valid collider range";
            return false;
        }
        collider.half_height = *hh;
    }
    if (object.contains("collision_layer")) {
        const auto layer = get_u32(
            object, "collision_layer", 0U, UINT32_MAX);
        if (!layer) {
            error = "collision_layer must be a uint32";
            return false;
        }
        collider.collision_layer = *layer;
    }
    if (object.contains("collision_mask")) {
        const auto mask = get_u32(
            object, "collision_mask", 0U, UINT32_MAX);
        if (!mask) {
            error = "collision_mask must be a uint32";
            return false;
        }
        collider.collision_mask = *mask;
    }
    if (!valid_collider_component(collider)) {
        error = "collider dimensions or offsets are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_rigid_body_fields(
    const Json& object,
    const bool allow_id,
    RigidBodyComponent& body,
    std::string& error) {
    if (!object.is_object()) {
        error = "rigid_body must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "enabled", "motion_type", "mass", "gravity_scale",
              "linear_damping", "angular_damping", "lock_rotation",
              "friction", "restitution"})
        : only_keys(object, {
              "enabled", "motion_type", "mass", "gravity_scale",
              "linear_damping", "angular_damping", "lock_rotation",
              "friction", "restitution"});
    if (!keys_ok) {
        error = "rigid_body contains unknown fields";
        return false;
    }
    if (object.contains("enabled")) {
        const auto v = get_bool(object, "enabled");
        if (!v) {
            error = "enabled must be a boolean";
            return false;
        }
        body.enabled = *v;
    }
    if (object.contains("motion_type")) {
        const auto m = get_string(object, "motion_type");
        const auto parsed = m ? parse_rigid_body_motion_type(*m) : std::nullopt;
        if (!parsed) {
            error = "motion_type must be dynamic or kinematic";
            return false;
        }
        body.motion_type = *parsed;
    }
    if (object.contains("mass")) {
        const auto v = get_finite_float(
            object, "mass", minimum_rigid_body_mass, maximum_rigid_body_mass);
        if (!v) {
            error = "mass is outside the valid rigid_body range";
            return false;
        }
        body.mass = *v;
    }
    if (object.contains("gravity_scale")) {
        const auto v = get_finite_float(
            object, "gravity_scale",
            -maximum_rigid_body_gravity_scale, maximum_rigid_body_gravity_scale);
        if (!v) {
            error = "gravity_scale is outside the valid rigid_body range";
            return false;
        }
        body.gravity_scale = *v;
    }
    if (object.contains("linear_damping")) {
        const auto v = get_finite_float(
            object, "linear_damping", 0.0F, maximum_rigid_body_damping);
        if (!v) {
            error = "linear_damping is outside the valid rigid_body range";
            return false;
        }
        body.linear_damping = *v;
    }
    if (object.contains("angular_damping")) {
        const auto v = get_finite_float(
            object, "angular_damping", 0.0F, maximum_rigid_body_damping);
        if (!v) {
            error = "angular_damping is outside the valid rigid_body range";
            return false;
        }
        body.angular_damping = *v;
    }
    if (object.contains("lock_rotation")) {
        const auto v = get_bool(object, "lock_rotation");
        if (!v) {
            error = "lock_rotation must be a boolean";
            return false;
        }
        body.lock_rotation = *v;
    }
    if (object.contains("friction")) {
        const auto v = get_finite_float(
            object, "friction", 0.0F, maximum_rigid_body_friction);
        if (!v) {
            error = "friction is outside the valid rigid_body range";
            return false;
        }
        body.friction = *v;
    }
    if (object.contains("restitution")) {
        const auto v = get_finite_float(object, "restitution", 0.0F, 1.0F);
        if (!v) {
            error = "restitution must be between 0 and 1";
            return false;
        }
        body.restitution = *v;
    }
    if (!valid_rigid_body_component(body)) {
        error = "rigid_body fields are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_audio_source_fields(
    const Json& object,
    const bool allow_id,
    AudioSourceComponent& source,
    std::string& error) {
    if (!object.is_object()) {
        error = "audio_source must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "asset_path", "bus", "attenuation", "enabled", "spatial",
              "loop", "play_on_start", "streaming", "occlusion", "volume",
              "pitch", "pitch_variance", "volume_variance", "min_distance",
              "max_distance", "rolloff", "doppler_factor", "inner_cone_degrees",
              "outer_cone_degrees", "outer_cone_gain"})
        : only_keys(object, {
              "asset_path", "bus", "attenuation", "enabled", "spatial",
              "loop", "play_on_start", "streaming", "occlusion", "volume",
              "pitch", "pitch_variance", "volume_variance", "min_distance",
              "max_distance", "rolloff", "doppler_factor", "inner_cone_degrees",
              "outer_cone_degrees", "outer_cone_gain"});
    if (!keys_ok) {
        error = "audio_source contains unknown fields";
        return false;
    }
    if (object.contains("asset_path")) {
        const auto p = get_string(object, "asset_path");
        if (!p || !source.set_path(*p)) {
            error = "asset_path must be empty or a valid relative audio/cue asset path";
            return false;
        }
    }
    if (object.contains("bus")) {
        const auto b = get_string(object, "bus");
        const auto parsed = b ? parse_audio_bus_id(*b) : std::nullopt;
        if (!parsed) {
            error = "bus must be master, music, sfx, voice, or ui";
            return false;
        }
        source.bus = *parsed;
    }
    if (object.contains("attenuation")) {
        const auto a = get_string(object, "attenuation");
        const auto parsed = a ? parse_audio_attenuation_model(*a) : std::nullopt;
        if (!parsed) {
            error = "attenuation must be inverse_clamped, linear, or exponential";
            return false;
        }
        source.attenuation = *parsed;
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_bool(object, key);
        if (!v) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_flag("enabled", source.enabled) ||
        !parse_flag("spatial", source.spatial) ||
        !parse_flag("loop", source.loop) ||
        !parse_flag("play_on_start", source.play_on_start) ||
        !parse_flag("streaming", source.streaming) ||
        !parse_flag("occlusion", source.occlusion)) {
        return false;
    }
    const auto parse_float_field = [&](const std::string_view key,
                                       float& out,
                                       const float lo,
                                       const float hi) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside the valid audio_source range";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_float_field("volume", source.volume, 0.0F, maximum_audio_volume) ||
        !parse_float_field("pitch", source.pitch, minimum_audio_pitch, maximum_audio_pitch) ||
        !parse_float_field("pitch_variance", source.pitch_variance, 0.0F, 1.0F) ||
        !parse_float_field("volume_variance", source.volume_variance, 0.0F, 1.0F) ||
        !parse_float_field("min_distance", source.min_distance, minimum_audio_distance, 10'000.0F) ||
        !parse_float_field("max_distance", source.max_distance, minimum_audio_distance, maximum_audio_distance) ||
        !parse_float_field("rolloff", source.rolloff, minimum_audio_rolloff, maximum_audio_rolloff) ||
        !parse_float_field("doppler_factor", source.doppler_factor, 0.0F, maximum_audio_doppler_scale) ||
        !parse_float_field("inner_cone_degrees", source.inner_cone_degrees, 0.0F, 360.0F) ||
        !parse_float_field("outer_cone_degrees", source.outer_cone_degrees, 0.0F, 360.0F) ||
        !parse_float_field("outer_cone_gain", source.outer_cone_gain, 0.0F, 1.0F)) {
        return false;
    }
    if (!valid_audio_source_component(source)) {
        error = "audio_source distances or cone angles violate ordering invariants";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_audio_listener_fields(
    const Json& object,
    const bool allow_id,
    AudioListenerComponent& listener,
    std::string& error) {
    if (!object.is_object()) {
        error = "audio_listener must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {"id", "enabled", "volume_scale", "doppler_scale"})
        : only_keys(object, {"enabled", "volume_scale", "doppler_scale"});
    if (!keys_ok) {
        error = "audio_listener contains unknown fields";
        return false;
    }
    if (object.contains("enabled")) {
        const auto v = get_bool(object, "enabled");
        if (!v) {
            error = "enabled must be a boolean";
            return false;
        }
        listener.enabled = *v;
    }
    if (object.contains("volume_scale")) {
        const auto v = get_finite_float(
            object, "volume_scale", 0.0F, maximum_audio_volume);
        if (!v) {
            error = "volume_scale is outside the valid audio_listener range";
            return false;
        }
        listener.volume_scale = *v;
    }
    if (object.contains("doppler_scale")) {
        const auto v = get_finite_float(
            object, "doppler_scale", 0.0F, maximum_audio_doppler_scale);
        if (!v) {
            error = "doppler_scale is outside the valid audio_listener range";
            return false;
        }
        listener.doppler_scale = *v;
    }
    if (!valid_audio_listener_component(listener)) {
        error = "audio_listener fields are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_reverb_zone_fields(
    const Json& object,
    const bool allow_id,
    AudioReverbZoneComponent& zone,
    std::string& error) {
    if (!object.is_object()) {
        error = "reverb_zone must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "enabled", "inner_radius", "outer_radius",
              "wet_level", "decay_seconds", "damping"})
        : only_keys(object, {
              "enabled", "inner_radius", "outer_radius",
              "wet_level", "decay_seconds", "damping"});
    if (!keys_ok) {
        error = "reverb_zone contains unknown fields";
        return false;
    }
    if (object.contains("enabled")) {
        const auto v = get_bool(object, "enabled");
        if (!v) {
            error = "enabled must be a boolean";
            return false;
        }
        zone.enabled = *v;
    }
    const auto parse_float_field = [&](const std::string_view key,
                                       float& out,
                                       const float lo,
                                       const float hi) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside the valid reverb_zone range";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_float_field("inner_radius", zone.inner_radius, 0.1F, 10'000.0F) ||
        !parse_float_field("outer_radius", zone.outer_radius, 0.1F, maximum_audio_distance) ||
        !parse_float_field("wet_level", zone.wet_level, 0.0F, 1.0F) ||
        !parse_float_field("decay_seconds", zone.decay_seconds, minimum_reverb_decay_seconds, maximum_reverb_decay_seconds) ||
        !parse_float_field("damping", zone.damping, 0.0F, 1.0F)) {
        return false;
    }
    if (!valid_audio_reverb_zone_component(zone)) {
        error = "reverb_zone outer_radius must be >= inner_radius";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_nav_obstacle_fields(
    const Json& object,
    const bool allow_id,
    NavObstacleComponent& obs,
    std::string& error) {
    if (!object.is_object()) {
        error = "nav_obstacle must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "enabled", "block_navigation", "shape", "center_offset",
              "half_extents", "radius", "height", "margin", "cost_penalty"})
        : only_keys(object, {
              "enabled", "block_navigation", "shape", "center_offset",
              "half_extents", "radius", "height", "margin", "cost_penalty"});
    if (!keys_ok) {
        error = "nav_obstacle contains unknown fields";
        return false;
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_bool(object, key);
        if (!v) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *v;
        return true;
    };
    const auto parse_num = [&](const std::string_view key,
                               const float lo,
                               const float hi,
                               float& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside valid nav_obstacle range";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_flag("enabled", obs.enabled) ||
        !parse_flag("block_navigation", obs.block_navigation) ||
        !parse_num("radius", minimum_collider_dimension, maximum_collider_dimension, obs.radius) ||
        !parse_num("height", minimum_collider_dimension, maximum_collider_dimension, obs.height) ||
        !parse_num("margin", 0.0F, 10.0F, obs.margin) ||
        !parse_num("cost_penalty", 1.0F, 100.0F, obs.cost_penalty)) {
        return false;
    }
    if (object.contains("shape")) {
        const auto s = get_string(object, "shape");
        const auto parsed = s ? parse_nav_obstacle_shape(*s) : std::nullopt;
        if (!parsed) {
            error = "shape must be box or cylinder";
            return false;
        }
        obs.shape = *parsed;
    }
    if (object.contains("center_offset") &&
        !parse_vec3(object, "center_offset", obs.center_offset)) {
        error = "center_offset must contain three finite numbers";
        return false;
    }
    if (object.contains("half_extents") &&
        !parse_vec3(object, "half_extents", obs.half_extents)) {
        error = "half_extents must contain three finite numbers";
        return false;
    }
    if (!valid_nav_obstacle_component(obs)) {
        error = "nav_obstacle dimensions or offsets are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_off_mesh_link_fields(
    const Json& object,
    const bool allow_id,
    OffMeshLinkComponent& link,
    std::string& error) {
    if (!object.is_object()) {
        error = "off_mesh_link must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "enabled", "bidirectional", "traversal_kind",
              "start_offset", "end_offset", "target_node_uuid",
              "radius", "cost_multiplier", "jump_height", "traversal_speed"})
        : only_keys(object, {
              "enabled", "bidirectional", "traversal_kind",
              "start_offset", "end_offset", "target_node_uuid",
              "radius", "cost_multiplier", "jump_height", "traversal_speed"});
    if (!keys_ok) {
        error = "off_mesh_link contains unknown fields";
        return false;
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_bool(object, key);
        if (!v) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *v;
        return true;
    };
    const auto parse_num = [&](const std::string_view key,
                               const float lo,
                               const float hi,
                               float& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside valid off_mesh_link range";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_flag("enabled", link.enabled) ||
        !parse_flag("bidirectional", link.bidirectional) ||
        !parse_num("radius", 0.1F, 20.0F, link.radius) ||
        !parse_num("cost_multiplier", 0.1F, 100.0F, link.cost_multiplier) ||
        !parse_num("jump_height", 0.0F, 25.0F, link.jump_height) ||
        !parse_num("traversal_speed", 0.25F, 50.0F, link.traversal_speed)) {
        return false;
    }
    if (object.contains("traversal_kind")) {
        const auto s = get_string(object, "traversal_kind");
        const auto parsed =
            s ? parse_off_mesh_traversal_kind(*s) : std::nullopt;
        if (!parsed) {
            error = "traversal_kind must be jump, drop, climb, or teleport";
            return false;
        }
        link.traversal_kind = *parsed;
    }
    if (object.contains("start_offset") &&
        !parse_vec3(object, "start_offset", link.start_offset)) {
        error = "start_offset must contain three finite numbers";
        return false;
    }
    if (object.contains("end_offset") &&
        !parse_vec3(object, "end_offset", link.end_offset)) {
        error = "end_offset must contain three finite numbers";
        return false;
    }
    if (object.contains("target_node_uuid")) {
        const Json& u = object["target_node_uuid"];
        if (u.is_null()) {
            link.target_node_uuid = {};
        } else if (u.is_string()) {
            const std::string_view s = u.get<std::string_view>();
            if (s.empty()) {
                link.target_node_uuid = {};
            } else {
                const auto parsed = parse_scene_uuid(s);
                if (!parsed) {
                    error = "target_node_uuid must be a canonical non-zero UUID, empty string, or null";
                    return false;
                }
                link.target_node_uuid = *parsed;
            }
        } else {
            error = "target_node_uuid must be a UUID string or null";
            return false;
        }
    }
    if (!valid_off_mesh_link_component(link)) {
        error = "off_mesh_link fields are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_npc_ai_fields(
    const Json& object,
    const bool allow_id,
    NpcAiComponent& npc,
    std::string& error) {
    if (!object.is_object()) {
        error = "npc_ai must be a JSON object";
        return false;
    }
    const bool keys_ok = allow_id
        ? only_keys(object, {
              "id", "enabled", "mode", "behavior_tree_path",
              "target_node_uuid", "patrol_spline_uuid", "patrol_enabled",
              "can_traverse_off_mesh_links", "patrol_point_a", "patrol_point_b",
              "walk_speed", "run_speed", "agent_radius", "agent_height",
              "stopping_distance", "attack_range", "attack_damage",
              "attack_cooldown", "sight_range", "sight_fov_degrees",
              "eye_height", "lose_sight_seconds", "hearing_range",
              "hearing_threshold", "flee_health_fraction", "idle_clip",
              "walk_clip", "run_clip", "jump_clip", "attack_clip"})
        : only_keys(object, {
              "enabled", "mode", "behavior_tree_path",
              "target_node_uuid", "patrol_spline_uuid", "patrol_enabled",
              "can_traverse_off_mesh_links", "patrol_point_a", "patrol_point_b",
              "walk_speed", "run_speed", "agent_radius", "agent_height",
              "stopping_distance", "attack_range", "attack_damage",
              "attack_cooldown", "sight_range", "sight_fov_degrees",
              "eye_height", "lose_sight_seconds", "hearing_range",
              "hearing_threshold", "flee_health_fraction", "idle_clip",
              "walk_clip", "run_clip", "jump_clip", "attack_clip"});
    if (!keys_ok) {
        error = "npc_ai contains unknown fields";
        return false;
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_bool(object, key);
        if (!v) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *v;
        return true;
    };
    const auto parse_num = [&](const std::string_view key,
                               const float lo,
                               const float hi,
                               float& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside valid npc_ai range";
            return false;
        }
        out = *v;
        return true;
    };
    const auto parse_uuid_field = [&](const std::string_view key,
                                      SceneUuid& out) {
        if (!object.contains(key)) {
            return true;
        }
        const Json& u = object[key];
        if (u.is_null()) {
            out = {};
            return true;
        }
        if (u.is_string()) {
            const std::string_view s = u.get<std::string_view>();
            if (s.empty()) {
                out = {};
                return true;
            }
            const auto parsed = parse_scene_uuid(s);
            if (!parsed) {
                error = std::string(key) +
                    " must be a canonical non-zero UUID, empty string, or null";
                return false;
            }
            out = *parsed;
            return true;
        }
        error = std::string(key) + " must be a UUID string or null";
        return false;
    };
    if (!parse_flag("enabled", npc.enabled) ||
        !parse_flag("patrol_enabled", npc.patrol_enabled) ||
        !parse_flag("can_traverse_off_mesh_links", npc.can_traverse_off_mesh_links) ||
        !parse_num("walk_speed", 0.1F, 40.0F, npc.walk_speed) ||
        !parse_num("run_speed", 0.1F, 60.0F, npc.run_speed) ||
        !parse_num("agent_radius", 0.1F, 5.0F, npc.agent_radius) ||
        !parse_num("agent_height", 0.3F, 10.0F, npc.agent_height) ||
        !parse_num("stopping_distance", 0.1F, 25.0F, npc.stopping_distance) ||
        !parse_num("attack_range", 0.2F, 50.0F, npc.attack_range) ||
        !parse_num("attack_damage", 0.0F, 10'000.0F, npc.attack_damage) ||
        !parse_num("attack_cooldown", 0.05F, 60.0F, npc.attack_cooldown) ||
        !parse_num("sight_range", 0.0F, 500.0F, npc.sight_range) ||
        !parse_num("sight_fov_degrees", 5.0F, 360.0F, npc.sight_fov_degrees) ||
        !parse_num("eye_height", 0.1F, 8.0F, npc.eye_height) ||
        !parse_num("lose_sight_seconds", 0.1F, 120.0F, npc.lose_sight_seconds) ||
        !parse_num("hearing_range", 0.0F, 500.0F, npc.hearing_range) ||
        !parse_num("hearing_threshold", 0.0F, 10.0F, npc.hearing_threshold) ||
        !parse_num("flee_health_fraction", 0.0F, 1.0F, npc.flee_health_fraction) ||
        !parse_uuid_field("target_node_uuid", npc.target_node_uuid) ||
        !parse_uuid_field("patrol_spline_uuid", npc.patrol_spline_uuid)) {
        return false;
    }
    if (!object.contains("run_speed") && npc.run_speed < npc.walk_speed) {
        npc.run_speed = npc.walk_speed;
    }
    if (object.contains("mode")) {
        const auto s = get_string(object, "mode");
        const auto parsed =
            s ? parse_npc_ai_control_mode(*s) : std::nullopt;
        if (!parsed) {
            error = "mode must be fsm or behavior_tree";
            return false;
        }
        npc.mode = *parsed;
    }
    if (object.contains("behavior_tree_path")) {
        const auto s = get_string(object, "behavior_tree_path");
        if (!s || !npc.set_behavior_tree_path(*s)) {
            error = "behavior_tree_path must be empty or a valid relative '.nanebt.json' path";
            return false;
        }
    }
    if (object.contains("patrol_point_a") &&
        !parse_vec3(object, "patrol_point_a", npc.patrol_point_a)) {
        error = "patrol_point_a must contain three finite numbers";
        return false;
    }
    if (object.contains("patrol_point_b") &&
        !parse_vec3(object, "patrol_point_b", npc.patrol_point_b)) {
        error = "patrol_point_b must contain three finite numbers";
        return false;
    }
    if (object.contains("idle_clip")) {
        const auto s = get_string(object, "idle_clip");
        if (!s || !npc.set_idle_clip(*s)) {
            error = "idle_clip exceeds 63 bytes or contains invalid characters";
            return false;
        }
    }
    if (object.contains("walk_clip")) {
        const auto s = get_string(object, "walk_clip");
        if (!s || !npc.set_walk_clip(*s)) {
            error = "walk_clip exceeds 63 bytes or contains invalid characters";
            return false;
        }
    }
    if (object.contains("run_clip")) {
        const auto s = get_string(object, "run_clip");
        if (!s || !npc.set_run_clip(*s)) {
            error = "run_clip exceeds 63 bytes or contains invalid characters";
            return false;
        }
    }
    if (object.contains("jump_clip")) {
        const auto s = get_string(object, "jump_clip");
        if (!s || !npc.set_jump_clip(*s)) {
            error = "jump_clip exceeds 63 bytes or contains invalid characters";
            return false;
        }
    }
    if (object.contains("attack_clip")) {
        const auto s = get_string(object, "attack_clip");
        if (!s || !npc.set_attack_clip(*s)) {
            error = "attack_clip exceeds 63 bytes or contains invalid characters";
            return false;
        }
    }
    if (!valid_npc_ai_component(npc)) {
        error = "npc_ai fields are outside engine bounds (ensure run_speed >= walk_speed)";
        return false;
    }
    return true;
}

[[nodiscard]] bool validate_prefab_overrides(
    const Json& overrides_json,
    std::string& error) {
    if (!overrides_json.is_array() || overrides_json.size() > 16U) {
        error = "overrides must be an array of at most 16 node overrides";
        return false;
    }
    for (const auto& entry : overrides_json) {
        if (!entry.is_object() ||
            !only_keys(entry, {
                "source_node_uuid", "node_index", "name", "visible",
                "translation", "rotation_degrees", "scale",
                "base_color", "metallic", "roughness", "ambient_occlusion",
                "collider", "rigid_body",
                "audio_source", "audio_listener", "reverb_zone",
                "nav_obstacle", "off_mesh_link", "npc_ai"})) {
            error = "each prefab override must be an object with known fields";
            return false;
        }
        const bool has_uuid = entry.contains("source_node_uuid");
        const bool has_index = entry.contains("node_index");
        if (!has_uuid && !has_index) {
            error = "each prefab override requires source_node_uuid or node_index";
            return false;
        }
        if (has_uuid) {
            const auto uuid_str = get_string(entry, "source_node_uuid");
            if (!uuid_str || !parse_scene_uuid(*uuid_str)) {
                error = "override source_node_uuid must be a canonical non-zero UUID";
                return false;
            }
        }
        if (has_index && !get_u32(entry, "node_index", 0U, max_scene_nodes - 1U)) {
            error = "override node_index must be a valid scene node index";
            return false;
        }
        if (entry.contains("name")) {
            const auto n = get_string(entry, "name");
            if (!n || n->empty() || n->size() > max_scene_node_name_bytes) {
                error = "override name must be a non-empty bounded string";
                return false;
            }
        }
        if (entry.contains("visible") && !get_bool(entry, "visible")) {
            error = "override visible must be a boolean";
            return false;
        }
        glm::vec3 vec_tmp{};
        if (entry.contains("translation") &&
            !parse_vec3(entry, "translation", vec_tmp)) {
            error = "override translation must contain three finite numbers";
            return false;
        }
        if (entry.contains("rotation_degrees") &&
            !parse_vec3(entry, "rotation_degrees", vec_tmp)) {
            error = "override rotation_degrees must contain three finite numbers";
            return false;
        }
        if (entry.contains("scale")) {
            if (!parse_vec3(entry, "scale", vec_tmp) ||
                vec_tmp.x < 0.0001F || vec_tmp.y < 0.0001F || vec_tmp.z < 0.0001F) {
                error = "override scale must contain three finite values >= 0.0001";
                return false;
            }
        }
        glm::vec4 color_tmp{};
        if (entry.contains("base_color") &&
            !parse_color(entry, "base_color", color_tmp)) {
            error = "override base_color must contain four values in [0, 1]";
            return false;
        }
        if (entry.contains("metallic") &&
            !get_finite_float(entry, "metallic", 0.0F, 1.0F)) {
            error = "override metallic must be in [0, 1]";
            return false;
        }
        if (entry.contains("roughness") &&
            !get_finite_float(entry, "roughness", minimum_pbr_roughness, 1.0F)) {
            error = "override roughness is outside the PBR range";
            return false;
        }
        if (entry.contains("ambient_occlusion") &&
            !get_finite_float(entry, "ambient_occlusion", 0.0F, 1.0F)) {
            error = "override ambient_occlusion must be in [0, 1]";
            return false;
        }
        if (entry.contains("collider")) {
            ColliderComponent col{};
            if (!parse_collider_fields(entry["collider"], false, col, error)) {
                return false;
            }
        }
        if (entry.contains("rigid_body")) {
            RigidBodyComponent rb{};
            if (!parse_rigid_body_fields(entry["rigid_body"], false, rb, error)) {
                return false;
            }
        }
        if (entry.contains("audio_source")) {
            AudioSourceComponent src{};
            if (!parse_audio_source_fields(entry["audio_source"], false, src, error)) {
                return false;
            }
        }
        if (entry.contains("audio_listener")) {
            AudioListenerComponent listener{};
            if (!parse_audio_listener_fields(
                    entry["audio_listener"], false, listener, error)) {
                return false;
            }
        }
        if (entry.contains("reverb_zone")) {
            AudioReverbZoneComponent zone{};
            if (!parse_reverb_zone_fields(entry["reverb_zone"], false, zone, error)) {
                return false;
            }
        }
        if (entry.contains("nav_obstacle")) {
            NavObstacleComponent obstacle{};
            if (!parse_nav_obstacle_fields(entry["nav_obstacle"], false, obstacle, error)) {
                return false;
            }
        }
        if (entry.contains("off_mesh_link")) {
            OffMeshLinkComponent link{};
            if (!parse_off_mesh_link_fields(entry["off_mesh_link"], false, link, error)) {
                return false;
            }
        }
        if (entry.contains("npc_ai")) {
            NpcAiComponent npc_ai{};
            if (!parse_npc_ai_fields(entry["npc_ai"], false, npc_ai, error)) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool parse_animator_fields(
    const Json& object,
    AnimatorComponent& anim,
    std::string& error) {
    if (!only_keys(object, {
            "id", "mode", "clip_name", "secondary_clip_name",
            "upper_body_root_bone", "upper_body_weight", "upper_body_additive",
            "playback_speed", "start_time_seconds", "looping", "playing",
            "root_motion_enabled", "foot_ik_enabled", "foot_ik_weight",
            "look_at_ik_enabled", "look_at_ik_weight", "look_at_target_world",
            "param_x", "param_y"})) {
        error = "set_animator contains unknown fields";
        return false;
    }
    if (object.contains("mode")) {
        const auto m = get_string(object, "mode");
        AnimatorBlendMode parsed_mode{};
        if (!m || !parse_animator_blend_mode(*m, parsed_mode)) {
            error = "mode must be single_clip, blend_space_1d, blend_space_2d, state_machine, or motion_matching";
            return false;
        }
        anim.mode = parsed_mode;
    }
    if (object.contains("clip_name")) {
        const auto s = get_string(object, "clip_name");
        if (!s || !anim.set_clip_name(*s)) {
            error = "clip_name exceeds limit or contains invalid UTF-8";
            return false;
        }
    }
    if (object.contains("secondary_clip_name")) {
        const auto s = get_string(object, "secondary_clip_name");
        if (!s || !anim.set_secondary_clip_name(*s)) {
            error = "secondary_clip_name exceeds limit or contains invalid UTF-8";
            return false;
        }
    }
    if (object.contains("upper_body_root_bone")) {
        const auto s = get_string(object, "upper_body_root_bone");
        if (!s || !anim.set_upper_body_bone(*s)) {
            error = "upper_body_root_bone exceeds limit or contains invalid UTF-8";
            return false;
        }
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto b = get_bool(object, key);
        if (!b) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *b;
        return true;
    };
    const auto parse_num = [&](const std::string_view key,
                               const float lo,
                               const float hi,
                               float& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside valid animator range";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_flag("upper_body_additive", anim.upper_body_additive) ||
        !parse_flag("looping", anim.looping) ||
        !parse_flag("playing", anim.playing) ||
        !parse_flag("root_motion_enabled", anim.root_motion_enabled) ||
        !parse_flag("foot_ik_enabled", anim.foot_ik_enabled) ||
        !parse_flag("look_at_ik_enabled", anim.look_at_ik_enabled) ||
        !parse_num("upper_body_weight", 0.0F, 1.0F, anim.upper_body_weight) ||
        !parse_num("playback_speed", -10.0F, 10.0F, anim.playback_speed) ||
        !parse_num("start_time_seconds", 0.0F, 100'000.0F, anim.start_time_seconds) ||
        !parse_num("foot_ik_weight", 0.0F, 1.0F, anim.foot_ik_weight) ||
        !parse_num("look_at_ik_weight", 0.0F, 1.0F, anim.look_at_ik_weight) ||
        !parse_num("param_x", -1000.0F, 1000.0F, anim.param_x) ||
        !parse_num("param_y", -1000.0F, 1000.0F, anim.param_y)) {
        return false;
    }
    if (object.contains("look_at_target_world") &&
        !parse_vec3(object, "look_at_target_world", anim.look_at_target_world)) {
        error = "look_at_target_world must be a finite [x, y, z] array";
        return false;
    }
    if (!valid_animator_component(anim)) {
        error = "animator fields are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_gameplay_fields(
    const Json& object,
    GameplayComponent& gp,
    std::string& error) {
    if (!only_keys(object, {
            "id", "enabled", "persist_save_state", "behavior", "tag",
            "on_trigger_sound_cue", "health", "max_health", "move_speed",
            "interaction_radius", "patrol_point_a", "patrol_point_b",
            "target_node_uuid", "custom_param_0", "custom_param_1"})) {
        error = "set_gameplay contains unknown fields";
        return false;
    }
    if (object.contains("behavior")) {
        const auto s = get_string(object, "behavior");
        if (!s || !gp.set_behavior(*s)) {
            error = "behavior exceeds limit or contains invalid UTF-8";
            return false;
        }
    }
    if (object.contains("tag")) {
        const auto s = get_string(object, "tag");
        if (!s || !gp.set_tag(*s)) {
            error = "tag exceeds limit or contains invalid UTF-8";
            return false;
        }
    }
    if (object.contains("on_trigger_sound_cue")) {
        const auto s = get_string(object, "on_trigger_sound_cue");
        if (!s || !gp.set_on_trigger_sound_cue(*s)) {
            error = "on_trigger_sound_cue must be empty or a valid relative audio/cue asset path";
            return false;
        }
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto b = get_bool(object, key);
        if (!b) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *b;
        return true;
    };
    const auto parse_num = [&](const std::string_view key,
                               const float lo,
                               const float hi,
                               float& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto v = get_finite_float(object, key, lo, hi);
        if (!v) {
            error = std::string(key) + " is outside valid gameplay range";
            return false;
        }
        out = *v;
        return true;
    };
    if (!parse_flag("enabled", gp.enabled) ||
        !parse_flag("persist_save_state", gp.persist_save_state) ||
        !parse_num("max_health", 1.0F, 1'000'000.0F, gp.max_health) ||
        !parse_num("health", 0.0F, 1'000'000.0F, gp.health) ||
        !parse_num("move_speed", 0.0F, 1000.0F, gp.move_speed) ||
        !parse_num("interaction_radius", 0.05F, 1000.0F, gp.interaction_radius) ||
        !parse_num("custom_param_0", -100'000.0F, 100'000.0F, gp.custom_param_0) ||
        !parse_num("custom_param_1", -100'000.0F, 100'000.0F, gp.custom_param_1)) {
        return false;
    }
    if (!object.contains("health") && gp.health > gp.max_health) {
        gp.health = gp.max_health;
    }
    if (object.contains("patrol_point_a") &&
        !parse_vec3(object, "patrol_point_a", gp.patrol_point_a)) {
        error = "patrol_point_a must be a finite [x, y, z] array";
        return false;
    }
    if (object.contains("patrol_point_b") &&
        !parse_vec3(object, "patrol_point_b", gp.patrol_point_b)) {
        error = "patrol_point_b must be a finite [x, y, z] array";
        return false;
    }
    if (object.contains("target_node_uuid")) {
        const Json& u = object["target_node_uuid"];
        if (u.is_null()) {
            gp.target_node_uuid = {};
        } else if (u.is_string()) {
            const auto parsed = parse_scene_uuid(u.get<std::string_view>());
            if (!parsed) {
                error = "target_node_uuid must be a canonical non-zero UUID string or null";
                return false;
            }
            gp.target_node_uuid = *parsed;
        } else {
            error = "target_node_uuid must be a UUID string or null";
            return false;
        }
    }
    if (!valid_gameplay_component(gp)) {
        error = "gameplay fields are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_ui_marker_fields(
    const Json& object,
    UiMarkerComponent& um,
    std::string& error) {
    if (!only_keys(object, {
            "id", "kind", "enabled", "clamp_to_screen", "show_distance",
            "show_health_bar", "world_offset", "max_distance",
            "fade_start_distance", "color_rgba8", "label",
            "subtitle_text", "dialogue_id"})) {
        error = "ui_marker payload contains unknown field";
        return false;
    }
    if (object.contains("kind")) {
        const auto k = get_string(object, "kind");
        const auto parsed = k ? parse_ui_marker_kind(*k) : std::nullopt;
        if (!parsed) {
            error = "kind must be objective, waypoint, interact, speaker, hazard, or info";
            return false;
        }
        um.kind = *parsed;
    }
    const auto parse_flag = [&](const std::string_view key, bool& out) {
        if (!object.contains(key)) {
            return true;
        }
        const auto b = get_bool(object, key);
        if (!b) {
            error = std::string(key) + " must be a boolean";
            return false;
        }
        out = *b;
        return true;
    };
    if (!parse_flag("enabled", um.enabled) ||
        !parse_flag("clamp_to_screen", um.clamp_to_screen) ||
        !parse_flag("show_distance", um.show_distance) ||
        !parse_flag("show_health_bar", um.show_health_bar)) {
        return false;
    }
    if (object.contains("world_offset") &&
        !parse_vec3(object, "world_offset", um.world_offset)) {
        error = "world_offset must be a finite [x, y, z] array";
        return false;
    }
    if (object.contains("max_distance")) {
        const auto v = get_finite_float(object, "max_distance", 1.0F, 10'000.0F);
        if (!v) {
            error = "max_distance must be between 1 and 10000";
            return false;
        }
        um.max_distance = *v;
    }
    if (object.contains("fade_start_distance")) {
        const auto v = get_finite_float(object, "fade_start_distance", 0.0F, 10'000.0F);
        if (!v) {
            error = "fade_start_distance must be between 0 and 10000";
            return false;
        }
        um.fade_start_distance = *v;
    }
    if (object.contains("color_rgba8")) {
        const auto c = get_u32(
            object, "color_rgba8", 0U, std::numeric_limits<std::uint32_t>::max());
        if (!c) {
            error = "color_rgba8 must be an unsigned 32-bit RGBA integer";
            return false;
        }
        um.color_rgba8 = *c;
    }
    if (object.contains("label")) {
        const auto s = get_string(object, "label");
        if (!s || !um.set_label(*s)) {
            error = "label must be a valid UTF-8 string within 127 bytes";
            return false;
        }
    }
    if (object.contains("subtitle_text")) {
        const auto s = get_string(object, "subtitle_text");
        if (!s || !um.set_subtitle_text(*s)) {
            error = "subtitle_text must be a valid UTF-8 string within 127 bytes";
            return false;
        }
    }
    if (object.contains("dialogue_id")) {
        const auto s = get_string(object, "dialogue_id");
        if (!s || !um.set_dialogue_id(*s)) {
            error = "dialogue_id must be a valid UTF-8 string within 63 bytes";
            return false;
        }
    }
    if (!valid_ui_marker_component(um)) {
        error = "ui_marker fields are outside engine bounds";
        return false;
    }
    return true;
}

[[nodiscard]] bool command_from_editor_tool(
    const std::string_view name,
    const Json& arguments,
    McpCommand& command,
    std::string& error) {
    const auto require_empty = [&]() {
        if (!arguments.empty()) {
            error = "this tool accepts no arguments";
            return false;
        }
        return true;
    };
    if (name == "render.set_exposure") {
        constexpr std::array<std::string_view, 7> numeric_fields{
            "compensation_ev", "minimum_ev", "maximum_ev", "low_percentile",
            "high_percentile", "brighten_seconds", "darken_seconds"};
        if (arguments.size() != 9U || !arguments.contains("mode") ||
            !arguments["mode"].is_string() || !arguments.contains("metering") ||
            !arguments["metering"].is_string()) {
            error = "all exposure fields are required";
            return false;
        }
        for (const auto field : numeric_fields) {
            if (!arguments.contains(field) || !arguments[field].is_number()) {
                error = "all exposure numeric fields must be finite numbers";
                return false;
            }
        }
        const auto mode = parse_exposure_mode(arguments["mode"].get<std::string_view>());
        const auto metering = parse_exposure_metering(arguments["metering"].get<std::string_view>());
        if (!mode || !metering) {
            error = "mode or metering is invalid";
            return false;
        }
        command.exposure = ExposureSettings{
            .mode = *mode,
            .metering = *metering,
            .compensation_ev = arguments["compensation_ev"].get<float>(),
            .minimum_ev = arguments["minimum_ev"].get<float>(),
            .maximum_ev = arguments["maximum_ev"].get<float>(),
            .low_percentile = arguments["low_percentile"].get<float>(),
            .high_percentile = arguments["high_percentile"].get<float>(),
            .brighten_seconds = arguments["brighten_seconds"].get<float>(),
            .darken_seconds = arguments["darken_seconds"].get<float>(),
        };
        if (!valid_exposure_settings(command.exposure)) {
            error = "exposure values violate finite ranges or ordering";
            return false;
        }
        command.type = McpCommandType::render_set_exposure;
        return true;
    }
    if (name == "render.set_color_grading") {
        if (arguments.size() != 2U || !arguments.contains("mode") ||
            !arguments["mode"].is_string()) {
            error = "mode and size are required";
            return false;
        }
        const auto size_value = get_u32(arguments, "size", 32U, 64U);
        const auto grading = parse_color_grading(arguments["mode"].get<std::string_view>());
        const auto size = size_value
            ? parse_color_grading_lut_size(std::to_string(*size_value))
            : std::nullopt;
        if (!grading || !size) {
            error = "mode must be off, trilinear or tetrahedral and size must be 32 or 64";
            return false;
        }
        command.type = McpCommandType::render_set_color_grading;
        command.color_grading = *grading;
        command.color_grading_lut_size = *size;
        return true;
    }
    if (name == "render.set_subsurface") {
        if (arguments.size() != 1U || !arguments.contains("mode") ||
            !arguments["mode"].is_string()) {
            error = "mode must be off or full";
            return false;
        }
        const auto mode = parse_subsurface_mode(arguments["mode"].get<std::string_view>());
        if (!mode) {
            error = "mode must be off or full";
            return false;
        }
        command.type = McpCommandType::render_set_subsurface;
        command.subsurface = *mode;
        return true;
    }
    if (name == "render.set_motion_blur") {
        return parse_motion_blur_arguments(arguments, command, error);
    }
    if (name == "render.set_anti_aliasing") {
        if (arguments.size() < 1U || arguments.size() > 2U ||
            !arguments.contains("method") || !arguments["method"].is_string() ||
            (arguments.size() == 2U && !arguments.contains("smaa_mode"))) {
            error = "method is required; smaa_mode is optional for SMAA";
            return false;
        }
        const auto method = parse_anti_aliasing_method(
            arguments["method"].get<std::string_view>());
        if (!method) {
            error = "unsupported anti-aliasing method";
            return false;
        }
        command.type = McpCommandType::render_set_anti_aliasing;
        command.value = static_cast<std::uint32_t>(*method);
        if (arguments.contains("smaa_mode")) {
            if (*method != AntiAliasingMethod::smaa ||
                !arguments["smaa_mode"].is_string()) {
                error = "smaa_mode is only valid with method smaa";
                return false;
            }
            const auto mode = parse_smaa_mode(
                arguments["smaa_mode"].get<std::string_view>());
            if (!mode) {
                error = "smaa_mode must be 1x or t2x";
                return false;
            }
            command.smaa_mode = *mode;
            command.smaa_mode_supplied = true;
        }
        return true;
    }
    if (name == "editor.renderer.set_geometry_lod") {
        if (arguments.size() != 1 || !arguments.contains("mode") ||
            (arguments["mode"] != "mesh" && arguments["mode"] != "cluster")) {
            error = "mode must be mesh or cluster";
            return false;
        }
        command.type = McpCommandType::editor_set_geometry_lod;
        command.enabled = arguments["mode"] == "cluster";
        return true;
    }
    if (name == "editor.get_state") {
        command.type = McpCommandType::editor_get_state;
        return require_empty();
    }
    if (name == "editor.camera.focus_selection") {
        command.type = McpCommandType::editor_focus_selection;
        return require_empty();
    }
    if (name == "capture.screenshot") {
        command.type = McpCommandType::capture_screenshot;
        return require_empty();
    }
    if (name == "engine.quit") {
        command.type = McpCommandType::engine_request_quit;
        return require_empty();
    }
    if (name == "editor.scene.save") {
        command.type = McpCommandType::editor_save_scene;
        return require_empty();
    }
    if (name == "editor.history.undo" || name == "editor.history.redo") {
        command.type = name == "editor.history.undo"
            ? McpCommandType::editor_undo
            : McpCommandType::editor_redo;
        return require_empty();
    }
    if (name == "editor.scene.list_nodes") {
        if (!only_keys(arguments, {"offset", "limit"})) {
            error = "only offset and limit are accepted";
            return false;
        }
        command.type = McpCommandType::editor_list_nodes;
        command.value = 0U;
        command.count = 200U;
        if (arguments.contains("offset")) {
            const auto offset = get_u32(
                arguments, "offset", 0U,
                std::numeric_limits<std::uint32_t>::max());
            if (!offset) {
                error = "offset must be a uint32";
                return false;
            }
            command.value = *offset;
        }
        if (arguments.contains("limit")) {
            const auto limit = get_u32(arguments, "limit", 1U, 1000U);
            if (!limit) {
                error = "limit must be from 1 through 1000";
                return false;
            }
            command.count = *limit;
        }
        return true;
    }
    if (name == "editor.scene.find_by_uuid") {
        if (arguments.size() != 1U || !arguments.contains("uuid")) {
            error = "uuid must be the only argument";
            return false;
        }
        const auto uuid_str = get_string(arguments, "uuid");
        if (!uuid_str) {
            error = "uuid must be a canonical UUID string";
            return false;
        }
        const auto parsed = parse_scene_uuid(*uuid_str);
        if (!parsed) {
            error = "uuid is malformed or zero";
            return false;
        }
        command.type = McpCommandType::editor_find_by_uuid;
        command.node_uuid = *parsed;
        return true;
    }
    if (name == "editor.scene.remove_collider") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_collider;
        return true;
    }
    if (name == "editor.scene.set_collider") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_collider requires a valid id";
            return false;
        }
        ColliderComponent collider{};
        if (!parse_collider_fields(arguments, true, collider, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_collider;
        command.collider = collider;
        return true;
    }
    if (name == "editor.scene.remove_rigid_body") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_rigid_body;
        return true;
    }
    if (name == "editor.scene.set_rigid_body") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_rigid_body requires a valid id";
            return false;
        }
        RigidBodyComponent body{};
        if (!parse_rigid_body_fields(arguments, true, body, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_rigid_body;
        command.rigid_body = body;
        return true;
    }
    if (name == "editor.scene.remove_audio_source") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_audio_source;
        return true;
    }
    if (name == "editor.scene.set_audio_source") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_audio_source requires a valid id";
            return false;
        }
        AudioSourceComponent source{};
        if (!parse_audio_source_fields(arguments, true, source, error) ||
            !copy_command_text(
                source.path_view(), command.text, error, "asset_path")) {
            return false;
        }
        command.type = McpCommandType::editor_set_audio_source;
        command.audio_source = McpAudioSourcePayload{
            .bus = source.bus,
            .attenuation = source.attenuation,
            .enabled = source.enabled,
            .spatial = source.spatial,
            .loop = source.loop,
            .play_on_start = source.play_on_start,
            .streaming = source.streaming,
            .occlusion = source.occlusion,
            .volume = source.volume,
            .pitch = source.pitch,
            .pitch_variance = source.pitch_variance,
            .volume_variance = source.volume_variance,
            .min_distance = source.min_distance,
            .max_distance = source.max_distance,
            .rolloff = source.rolloff,
            .doppler_factor = source.doppler_factor,
            .inner_cone_degrees = source.inner_cone_degrees,
            .outer_cone_degrees = source.outer_cone_degrees,
            .outer_cone_gain = source.outer_cone_gain,
        };
        return true;
    }
    if (name == "editor.scene.remove_audio_listener") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_audio_listener;
        return true;
    }
    if (name == "editor.scene.set_audio_listener") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_audio_listener requires a valid id";
            return false;
        }
        AudioListenerComponent listener{};
        if (!parse_audio_listener_fields(arguments, true, listener, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_audio_listener;
        command.audio_listener = listener;
        return true;
    }
    if (name == "editor.scene.remove_reverb_zone") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_reverb_zone;
        return true;
    }
    if (name == "editor.scene.set_reverb_zone") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_reverb_zone requires a valid id";
            return false;
        }
        AudioReverbZoneComponent zone{};
        if (!parse_reverb_zone_fields(arguments, true, zone, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_reverb_zone;
        command.reverb_zone = zone;
        return true;
    }
    if (name == "editor.scene.remove_animator") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_animator;
        return true;
    }
    if (name == "editor.scene.set_animator") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_animator requires a valid id";
            return false;
        }
        AnimatorComponent anim{};
        if (!parse_animator_fields(arguments, anim, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_animator;
        command.animator = anim;
        return true;
    }
    if (name == "editor.animation.preview") {
        if (!only_keys(arguments, {
                "id", "clip_name", "playing", "stop",
                "time_seconds", "param_x", "param_y"}) ||
            !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "animation.preview requires id and valid preview fields";
            return false;
        }
        command.preview_stop = false;
        if (arguments.contains("stop")) {
            const auto s = get_bool(arguments, "stop");
            if (!s) {
                error = "stop must be a boolean";
                return false;
            }
            command.preview_stop = *s;
        }
        command.enabled = true;
        if (arguments.contains("playing")) {
            const auto p = get_bool(arguments, "playing");
            if (!p) {
                error = "playing must be a boolean";
                return false;
            }
            command.enabled = *p;
        }
        if (arguments.contains("clip_name")) {
            const auto clip = get_string(arguments, "clip_name");
            if (!clip ||
                !copy_command_text(*clip, command.text, error, "clip_name")) {
                if (error.empty()) {
                    error = "clip_name must be a valid string";
                }
                return false;
            }
        }
        if (arguments.contains("time_seconds")) {
            const auto t = get_finite_float(
                arguments, "time_seconds", 0.0F, 100'000.0F);
            if (!t) {
                error = "time_seconds must be between 0 and 100000";
                return false;
            }
            command.preview_time_seconds = *t;
        }
        if (arguments.contains("param_x") || arguments.contains("param_y")) {
            const auto px = arguments.contains("param_x")
                ? get_finite_float(arguments, "param_x", -1000.0F, 1000.0F)
                : std::optional<float>(0.0F);
            const auto py = arguments.contains("param_y")
                ? get_finite_float(arguments, "param_y", -1000.0F, 1000.0F)
                : std::optional<float>(0.0F);
            if (!px || !py) {
                error = "param_x and param_y must be between -1000 and 1000";
                return false;
            }
            command.animator.param_x = *px;
            command.animator.param_y = *py;
            command.preview_params_supplied = true;
        }
        command.type = McpCommandType::editor_animation_preview;
        return true;
    }
    if (name == "editor.scene.remove_gameplay") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_gameplay;
        return true;
    }
    if (name == "editor.scene.set_gameplay") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_gameplay requires a valid id";
            return false;
        }
        GameplayComponent gp{};
        if (!parse_gameplay_fields(arguments, gp, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_gameplay;
        command.gameplay = gp;
        return true;
    }
    if (name == "editor.gameplay.save_or_load") {
        if (!only_keys(arguments, {"action", "path"}) ||
            !arguments.contains("action")) {
            error = "gameplay.save_or_load requires action and optional path";
            return false;
        }
        const auto act = get_string(arguments, "action");
        if (!act) {
            error = "action must be save, load, start_play, or stop_play";
            return false;
        }
        if (*act == "save") {
            command.gameplay_io_action = 0U;
        } else if (*act == "load") {
            command.gameplay_io_action = 1U;
        } else if (*act == "start_play") {
            command.gameplay_io_action = 2U;
        } else if (*act == "stop_play") {
            command.gameplay_io_action = 3U;
        } else {
            error = "action must be save, load, start_play, or stop_play";
            return false;
        }
        constexpr std::string_view default_path =
            "saves/quicksave.nanesave.json";
        std::string_view rel_path = default_path;
        if (arguments.contains("path")) {
            const auto p = get_string(arguments, "path");
            if (!p || p->empty()) {
                error = "path must be a non-empty relative .nanesave.json path";
                return false;
            }
            rel_path = *p;
        }
        if (!copy_command_text(rel_path, command.text, error, "path")) {
            return false;
        }
        command.type = McpCommandType::editor_gameplay_save_or_load;
        return true;
    }
    if (name == "editor.scene.remove_ui_marker") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_ui_marker;
        return true;
    }
    if (name == "editor.scene.set_ui_marker") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_ui_marker requires a valid id";
            return false;
        }
        UiMarkerComponent um{};
        if (!parse_ui_marker_fields(arguments, um, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_ui_marker;
        command.ui_marker = um;
        return true;
    }
    if (name == "editor.ui.configure") {
        if (!only_keys(arguments, {
                "start_in_main_menu", "auto_pause_enabled", "show_default_hud",
                "show_crosshair", "show_fps", "show_subtitles",
                "show_world_markers", "auto_trigger_marker_dialogue",
                "scale_mode", "user_scale", "safe_area_fraction", "locale",
                "reload_assets", "screen", "subtitle_speaker",
                "subtitle_text", "toast_text", "dialogue_id",
                "duration_seconds"})) {
            error = "ui.configure payload contains unknown field";
            return false;
        }
        McpUiConfigPayload cfg{};
        const auto opt_bool = [&](const std::string_view key,
                                  const std::uint32_t flag,
                                  bool& target) -> bool {
            if (!arguments.contains(key)) {
                return true;
            }
            const auto b = get_bool(arguments, key);
            if (!b) {
                error = std::string(key) + " must be a boolean";
                return false;
            }
            target = *b;
            cfg.mask |= flag;
            return true;
        };
        if (!opt_bool("start_in_main_menu", McpUiConfigPayload::flag_start_in_main_menu, cfg.start_in_main_menu) ||
            !opt_bool("auto_pause_enabled", McpUiConfigPayload::flag_auto_pause_enabled, cfg.auto_pause_enabled) ||
            !opt_bool("show_default_hud", McpUiConfigPayload::flag_show_default_hud, cfg.show_default_hud) ||
            !opt_bool("show_crosshair", McpUiConfigPayload::flag_show_crosshair, cfg.show_crosshair) ||
            !opt_bool("show_fps", McpUiConfigPayload::flag_show_fps, cfg.show_fps) ||
            !opt_bool("show_subtitles", McpUiConfigPayload::flag_show_subtitles, cfg.show_subtitles) ||
            !opt_bool("show_world_markers", McpUiConfigPayload::flag_show_world_markers, cfg.show_world_markers) ||
            !opt_bool("auto_trigger_marker_dialogue", McpUiConfigPayload::flag_auto_trigger_marker_dialogue, cfg.auto_trigger_marker_dialogue) ||
            !opt_bool("reload_assets", McpUiConfigPayload::flag_reload_assets, cfg.reload_assets)) {
            return false;
        }
        if (arguments.contains("scale_mode")) {
            const auto sm = get_string(arguments, "scale_mode");
            if (!sm) {
                error = "scale_mode must be fit, match_height, match_width, or pixel_constant";
                return false;
            }
            if (*sm == "fit") cfg.scale_mode = 0U;
            else if (*sm == "match_height") cfg.scale_mode = 1U;
            else if (*sm == "match_width") cfg.scale_mode = 2U;
            else if (*sm == "pixel_constant") cfg.scale_mode = 3U;
            else {
                error = "scale_mode must be fit, match_height, match_width, or pixel_constant";
                return false;
            }
            cfg.mask |= McpUiConfigPayload::flag_scale_mode;
        }
        if (arguments.contains("user_scale")) {
            const auto v = get_finite_float(arguments, "user_scale", 0.5F, 2.5F);
            if (!v) {
                error = "user_scale must be between 0.5 and 2.5";
                return false;
            }
            cfg.user_scale = *v;
            cfg.mask |= McpUiConfigPayload::flag_user_scale;
        }
        if (arguments.contains("safe_area_fraction")) {
            const auto v = get_finite_float(arguments, "safe_area_fraction", 0.0F, 0.15F);
            if (!v) {
                error = "safe_area_fraction must be between 0 and 0.15";
                return false;
            }
            cfg.safe_area_fraction = *v;
            cfg.mask |= McpUiConfigPayload::flag_safe_area_fraction;
        }
        if (arguments.contains("duration_seconds")) {
            const auto v = get_finite_float(arguments, "duration_seconds", 0.2F, 60.0F);
            if (!v) {
                error = "duration_seconds must be between 0.2 and 60";
                return false;
            }
            cfg.duration_seconds = *v;
        }
        if (arguments.contains("locale")) {
            const auto s = get_string(arguments, "locale");
            if (!s || s->size() < 2U ||
                !copy_command_text(*s, cfg.locale, error, "locale")) {
                if (error.empty()) {
                    error = "locale must be a valid 2..15 char language code";
                }
                return false;
            }
            cfg.mask |= McpUiConfigPayload::flag_locale;
        }
        if (arguments.contains("screen")) {
            const auto sc = get_string(arguments, "screen");
            if (!sc) {
                error = "screen must be in_game, main_menu, pause_menu, settings, or dialogue";
                return false;
            }
            if (*sc == "in_game") cfg.screen = 0U;
            else if (*sc == "main_menu") cfg.screen = 1U;
            else if (*sc == "pause_menu") cfg.screen = 2U;
            else if (*sc == "settings") cfg.screen = 3U;
            else if (*sc == "dialogue") cfg.screen = 4U;
            else {
                error = "screen must be in_game, main_menu, pause_menu, settings, or dialogue";
                return false;
            }
            cfg.mask |= McpUiConfigPayload::flag_screen;
        }
        if (arguments.contains("subtitle_speaker")) {
            const auto s = get_string(arguments, "subtitle_speaker");
            if (!s || !copy_command_text(*s, cfg.speaker, error, "subtitle_speaker")) {
                if (error.empty()) {
                    error = "subtitle_speaker must be a string within 63 bytes";
                }
                return false;
            }
        }
        if (arguments.contains("subtitle_text")) {
            const auto s = get_string(arguments, "subtitle_text");
            if (!s || s->empty() ||
                !copy_command_text(*s, command.text, error, "subtitle_text")) {
                if (error.empty()) {
                    error = "subtitle_text must be a non-empty bounded string";
                }
                return false;
            }
            cfg.mask |= McpUiConfigPayload::flag_subtitle;
        }
        if (arguments.contains("toast_text")) {
            const auto s = get_string(arguments, "toast_text");
            if (!s || s->empty() ||
                !copy_command_text(*s, command.secondary_text, error, "toast_text")) {
                if (error.empty()) {
                    error = "toast_text must be a non-empty bounded string";
                }
                return false;
            }
            cfg.mask |= McpUiConfigPayload::flag_toast;
        }
        if (arguments.contains("dialogue_id")) {
            const auto s = get_string(arguments, "dialogue_id");
            if (!s || s->empty() ||
                !copy_command_text(*s, cfg.dialogue_id, error, "dialogue_id")) {
                if (error.empty()) {
                    error = "dialogue_id must be a non-empty bounded string";
                }
                return false;
            }
            cfg.mask |= McpUiConfigPayload::flag_dialogue;
        }
        command.type = McpCommandType::editor_configure_ui;
        command.ui_config = cfg;
        return true;
    }
    if (name == "editor.scene.set_spline") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_spline requires a valid id";
            return false;
        }
        Json spline_json = arguments;
        spline_json.erase("id");
        SplineComponent sp{};
        if (!nane::component_json::parse_spline_json(spline_json, sp)) {
            error = "invalid spline component fields or points";
            return false;
        }
        command.type = McpCommandType::editor_set_spline;
        command.spline = sp;
        return true;
    }
    if (name == "editor.scene.remove_spline") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_spline;
        return true;
    }
    if (name == "editor.sequencer.control") {
        if (!only_keys(arguments, {
                "action", "path", "id", "title", "duration_seconds",
                "frame_rate", "looping", "time_seconds", "lock_camera"}) ||
            !arguments.contains("action") ||
            !arguments["action"].is_string()) {
            error = "sequencer.control requires action and valid optional fields";
            return false;
        }
        const std::string action_str = arguments["action"].get<std::string>();
        McpSequencerControlPayload payload{};
        if (action_str == "new") {
            payload.action = McpSequencerAction::new_sequence;
        } else if (action_str == "open") {
            payload.action = McpSequencerAction::open_sequence;
            if (!arguments.contains("path")) {
                error = "sequencer.control action 'open' requires path";
                return false;
            }
        } else if (action_str == "save") {
            payload.action = McpSequencerAction::save_sequence;
        } else if (action_str == "play_preview") {
            payload.action = McpSequencerAction::play_preview;
        } else if (action_str == "pause_preview") {
            payload.action = McpSequencerAction::pause_preview;
        } else if (action_str == "stop_preview") {
            payload.action = McpSequencerAction::stop_preview;
        } else if (action_str == "scrub") {
            payload.action = McpSequencerAction::scrub_preview;
            if (!arguments.contains("time_seconds")) {
                error = "sequencer.control action 'scrub' requires time_seconds";
                return false;
            }
        } else {
            error = "unknown sequencer.control action";
            return false;
        }
        if (arguments.contains("path")) {
            const auto p = get_string(arguments, "path");
            if (!p || p->empty() ||
                !copy_command_text(*p, command.text, error, "path")) {
                if (error.empty()) {
                    error = "path must be a non-empty string";
                }
                return false;
            }
        }
        if (arguments.contains("id")) {
            const auto sid = get_string(arguments, "id");
            if (!sid || sid->empty() ||
                !copy_command_text(*sid, payload.id, error, "id")) {
                if (error.empty()) {
                    error = "id must be a non-empty string up to 95 chars";
                }
                return false;
            }
        }
        if (arguments.contains("title")) {
            const auto stitle = get_string(arguments, "title");
            if (!stitle || stitle->empty() ||
                !copy_command_text(*stitle, payload.title, error, "title")) {
                if (error.empty()) {
                    error = "title must be a non-empty string up to 127 chars";
                }
                return false;
            }
        }
        if (arguments.contains("duration_seconds")) {
            const auto d = get_finite_float(
                arguments, "duration_seconds", 0.25F, 3600.0F);
            if (!d) {
                error = "duration_seconds must be within [0.25, 3600.0]";
                return false;
            }
            payload.duration_seconds = *d;
        }
        if (arguments.contains("frame_rate")) {
            const auto fps = get_finite_float(
                arguments, "frame_rate", 1.0F, 240.0F);
            if (!fps) {
                error = "frame_rate must be within [1.0, 240.0]";
                return false;
            }
            payload.frame_rate = *fps;
        }
        if (arguments.contains("looping")) {
            const auto b = get_bool(arguments, "looping");
            if (!b) {
                error = "looping must be a boolean";
                return false;
            }
            payload.looping = *b;
        }
        if (arguments.contains("time_seconds")) {
            const auto ts = get_finite_float(
                arguments, "time_seconds", 0.0F, 3600.0F);
            if (!ts) {
                error = "time_seconds must be within [0.0, 3600.0]";
                return false;
            }
            payload.scrub_time_seconds = *ts;
            payload.has_scrub_time = true;
        }
        if (arguments.contains("lock_camera")) {
            const auto b = get_bool(arguments, "lock_camera");
            if (!b) {
                error = "lock_camera must be a boolean";
                return false;
            }
            payload.lock_camera = *b;
            payload.has_lock_camera = true;
        }
        command.type = McpCommandType::editor_sequencer_control;
        command.sequencer = payload;
        return true;
    }
    if (name == "editor.scene.remove_nav_obstacle") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_nav_obstacle;
        return true;
    }
    if (name == "editor.scene.set_nav_obstacle") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_nav_obstacle requires a valid id";
            return false;
        }
        NavObstacleComponent obs{};
        if (!parse_nav_obstacle_fields(arguments, true, obs, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_nav_obstacle;
        command.nav_obstacle = obs;
        return true;
    }
    if (name == "editor.scene.remove_off_mesh_link") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_off_mesh_link;
        return true;
    }
    if (name == "editor.scene.set_off_mesh_link") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_off_mesh_link requires a valid id";
            return false;
        }
        OffMeshLinkComponent link{};
        if (!parse_off_mesh_link_fields(arguments, true, link, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_off_mesh_link;
        command.off_mesh_link = link;
        return true;
    }
    if (name == "editor.scene.remove_npc_ai") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_remove_npc_ai;
        return true;
    }
    if (name == "editor.scene.set_npc_ai") {
        if (!arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "set_npc_ai requires a valid id";
            return false;
        }
        NpcAiComponent npc{};
        if (!parse_npc_ai_fields(arguments, true, npc, error)) {
            return false;
        }
        command.type = McpCommandType::editor_set_npc_ai;
        command.npc_ai = npc;
        return true;
    }
    if (name == "editor.navigation.control") {
        if (!only_keys(arguments, {
                "action", "path", "cell_size", "agent_radius", "agent_height",
                "max_slope_degrees", "max_step_height", "include_terrain",
                "use_custom_bounds", "custom_bounds_min", "custom_bounds_max",
                "max_grid_cells_per_axis", "start", "goal",
                "id", "title", "loudness", "max_radius"})) {
            error = "navigation.control contains unknown fields";
            return false;
        }
        const auto action_str = get_string(arguments, "action");
        if (!action_str) {
            error = "navigation.control requires string action";
            return false;
        }
        McpNavigationControlPayload payload{};
        if (*action_str == "bake") {
            payload.action = McpNavigationAction::bake;
            if (arguments.contains("cell_size")) {
                const auto v = get_finite_float(arguments, "cell_size", 0.1F, 4.0F);
                if (!v) {
                    error = "cell_size must be within [0.1, 4.0]";
                    return false;
                }
                payload.bake_settings.cell_size = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_cell_size;
            }
            if (arguments.contains("agent_radius")) {
                const auto v = get_finite_float(arguments, "agent_radius", 0.05F, 5.0F);
                if (!v) {
                    error = "agent_radius must be within [0.05, 5.0]";
                    return false;
                }
                payload.bake_settings.agent_radius = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_agent_radius;
            }
            if (arguments.contains("agent_height")) {
                const auto v = get_finite_float(arguments, "agent_height", 0.2F, 10.0F);
                if (!v) {
                    error = "agent_height must be within [0.2, 10.0]";
                    return false;
                }
                payload.bake_settings.agent_height = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_agent_height;
            }
            if (arguments.contains("max_slope_degrees")) {
                const auto v = get_finite_float(arguments, "max_slope_degrees", 1.0F, 85.0F);
                if (!v) {
                    error = "max_slope_degrees must be within [1.0, 85.0]";
                    return false;
                }
                payload.bake_settings.max_slope_degrees = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_max_slope;
            }
            if (arguments.contains("max_step_height")) {
                const auto v = get_finite_float(arguments, "max_step_height", 0.05F, 4.0F);
                if (!v) {
                    error = "max_step_height must be within [0.05, 4.0]";
                    return false;
                }
                payload.bake_settings.max_step_height = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_max_step;
            }
            if (arguments.contains("include_terrain")) {
                const auto b = get_bool(arguments, "include_terrain");
                if (!b) {
                    error = "include_terrain must be a boolean";
                    return false;
                }
                payload.bake_settings.include_terrain = *b;
                payload.flags |= McpNavigationControlPayload::flag_include_terrain_supplied;
                if (*b) {
                    payload.flags |= McpNavigationControlPayload::flag_include_terrain;
                }
            }
            if (arguments.contains("use_custom_bounds")) {
                const auto b = get_bool(arguments, "use_custom_bounds");
                if (!b) {
                    error = "use_custom_bounds must be a boolean";
                    return false;
                }
                payload.bake_settings.use_custom_bounds = *b;
                payload.flags |= McpNavigationControlPayload::flag_use_custom_bounds_supplied;
                if (*b) {
                    payload.flags |= McpNavigationControlPayload::flag_use_custom_bounds;
                }
            }
            if (arguments.contains("custom_bounds_min")) {
                if (!parse_vec3(arguments, "custom_bounds_min", payload.bake_settings.custom_bounds_min)) {
                    error = "custom_bounds_min must contain three finite numbers";
                    return false;
                }
                payload.flags |= McpNavigationControlPayload::flag_has_custom_bounds_min;
            }
            if (arguments.contains("custom_bounds_max")) {
                if (!parse_vec3(arguments, "custom_bounds_max", payload.bake_settings.custom_bounds_max)) {
                    error = "custom_bounds_max must contain three finite numbers";
                    return false;
                }
                payload.flags |= McpNavigationControlPayload::flag_has_custom_bounds_max;
            }
            if ((payload.flags & McpNavigationControlPayload::flag_has_custom_bounds_min) != 0U &&
                (payload.flags & McpNavigationControlPayload::flag_has_custom_bounds_max) != 0U) {
                const glm::vec3& bmin = payload.bake_settings.custom_bounds_min;
                const glm::vec3& bmax = payload.bake_settings.custom_bounds_max;
                if (bmax.x <= bmin.x || bmax.z <= bmin.z || bmax.y < bmin.y) {
                    error = "custom_bounds_max must exceed custom_bounds_min on X/Z and be >= on Y";
                    return false;
                }
            }
            if (arguments.contains("max_grid_cells_per_axis")) {
                const auto g = get_u32(
                    arguments, "max_grid_cells_per_axis", 8U, 1024U);
                if (!g) {
                    error = "max_grid_cells_per_axis must be an integer within [8, 1024]";
                    return false;
                }
                payload.bake_settings.max_grid_cells_per_axis = *g;
                payload.flags |= McpNavigationControlPayload::flag_has_max_grid_cells;
            }
        } else if (*action_str == "clear") {
            payload.action = McpNavigationAction::clear;
        } else if (*action_str == "save") {
            payload.action = McpNavigationAction::save;
            if (arguments.contains("path")) {
                const auto p = get_string(arguments, "path");
                if (!p || p->empty()) {
                    error = "path must be a non-empty relative .nanenav.json path";
                    return false;
                }
                if (!copy_command_text(*p, command.text, error, "path")) {
                    return false;
                }
            }
        } else if (*action_str == "load") {
            payload.action = McpNavigationAction::load;
            const auto p = get_string(arguments, "path");
            if (!p || p->empty()) {
                error = "load requires non-empty path";
                return false;
            }
            if (!copy_command_text(*p, command.text, error, "path")) {
                return false;
            }
        } else if (*action_str == "test_path") {
            payload.action = McpNavigationAction::test_path;
            if (!arguments.contains("start") ||
                !parse_vec3(arguments, "start", payload.start_pos)) {
                error = "test_path requires finite start [x, y, z]";
                return false;
            }
            if (!arguments.contains("goal") ||
                !parse_vec3(arguments, "goal", payload.goal_pos)) {
                error = "test_path requires finite goal [x, y, z]";
                return false;
            }
            payload.flags |= McpNavigationControlPayload::flag_has_start |
                             McpNavigationControlPayload::flag_has_goal;
        } else if (*action_str == "create_default_bt") {
            payload.action = McpNavigationAction::create_default_bt;
            if (arguments.contains("path")) {
                const auto p = get_string(arguments, "path");
                if (!p || p->empty()) {
                    error = "path must be a non-empty relative .nanebt.json path";
                    return false;
                }
                if (!copy_command_text(*p, command.text, error, "path")) {
                    return false;
                }
            }
            std::string_view bt_id = "default_tactical";
            std::string_view bt_title = "Default Tactical NPC";
            if (arguments.contains("id")) {
                const auto id_s = get_string(arguments, "id");
                if (!id_s || id_s->empty() || id_s->size() > 95U ||
                    id_s->find('\n') != std::string_view::npos ||
                    id_s->find('\r') != std::string_view::npos) {
                    error = "id must be a non-empty single-line string (<= 95 chars)";
                    return false;
                }
                bt_id = *id_s;
            }
            if (arguments.contains("title")) {
                const auto title_s = get_string(arguments, "title");
                if (!title_s || title_s->empty() || title_s->size() > 127U ||
                    title_s->find('\n') != std::string_view::npos ||
                    title_s->find('\r') != std::string_view::npos) {
                    error = "title must be a non-empty single-line string (<= 127 chars)";
                    return false;
                }
                bt_title = *title_s;
            }
            const std::string packed = std::string(bt_id) + "\n" + std::string(bt_title);
            if (!copy_command_text(packed, command.secondary_text, error, "id/title")) {
                return false;
            }
        } else if (*action_str == "emit_noise") {
            payload.action = McpNavigationAction::emit_noise;
            if (arguments.contains("start")) {
                if (!parse_vec3(arguments, "start", payload.start_pos)) {
                    error = "start must contain three finite numbers";
                    return false;
                }
                payload.flags |= McpNavigationControlPayload::flag_has_start;
            }
            if (arguments.contains("loudness")) {
                const auto v = get_finite_float(arguments, "loudness", 0.05F, 20.0F);
                if (!v) {
                    error = "loudness must be within [0.05, 20.0]";
                    return false;
                }
                payload.loudness = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_loudness;
            }
            if (arguments.contains("max_radius")) {
                const auto v = get_finite_float(arguments, "max_radius", 0.5F, 500.0F);
                if (!v) {
                    error = "max_radius must be within [0.5, 500.0]";
                    return false;
                }
                payload.max_radius = *v;
                payload.flags |= McpNavigationControlPayload::flag_has_max_radius;
            }
        } else {
            error = "navigation.control action must be bake, clear, save, load, test_path, create_default_bt, or emit_noise";
            return false;
        }
        command.type = McpCommandType::editor_navigation_control;
        command.navigation = payload;
        return true;
    }
    if (name == "editor.audio.set_bus") {
        if (!only_keys(arguments, {"bus", "volume", "muted"}) ||
            !arguments.contains("bus")) {
            error = "audio.set_bus requires bus and optional volume/muted";
            return false;
        }
        const auto bus_str = get_string(arguments, "bus");
        const auto bus = bus_str ? parse_audio_bus_id(*bus_str) : std::nullopt;
        if (!bus) {
            error = "bus must be master, music, sfx, voice, or ui";
            return false;
        }
        command.audio_source.bus = *bus;
        if (arguments.contains("volume")) {
            const auto v = get_finite_float(
                arguments, "volume", 0.0F, maximum_audio_volume);
            if (!v) {
                error = "volume must be between 0 and 4";
                return false;
            }
            command.audio_source.volume = *v;
            command.audio_bus_volume_supplied = true;
        }
        if (arguments.contains("muted")) {
            const auto m = get_bool(arguments, "muted");
            if (!m) {
                error = "muted must be a boolean";
                return false;
            }
            command.enabled = *m;
            command.audio_bus_muted_supplied = true;
        }
        if (!command.audio_bus_volume_supplied && !command.audio_bus_muted_supplied) {
            error = "at least one of volume or muted must be supplied";
            return false;
        }
        command.type = McpCommandType::editor_audio_set_bus;
        return true;
    }
    if (name == "editor.audio.preview") {
        if (!only_keys(arguments, {"path", "stop", "volume"})) {
            error = "audio.preview accepts only path, stop, and volume";
            return false;
        }
        bool stop_preview = false;
        if (arguments.contains("stop")) {
            const auto s = get_bool(arguments, "stop");
            if (!s) {
                error = "stop must be a boolean";
                return false;
            }
            stop_preview = *s;
        }
        command.enabled = stop_preview;
        command.audio_source.volume = 1.0F;
        if (arguments.contains("volume")) {
            const auto v = get_finite_float(
                arguments, "volume", 0.0F, maximum_audio_volume);
            if (!v) {
                error = "volume must be between 0 and 4";
                return false;
            }
            command.audio_source.volume = *v;
        }
        if (!stop_preview) {
            const auto path = get_string(arguments, "path");
            if (!path || path->empty() || !valid_audio_asset_reference(*path) ||
                !copy_command_text(*path, command.text, error, "path")) {
                if (error.empty()) {
                    error = "audio.preview requires a valid relative audio/cue path unless stop=true";
                }
                return false;
            }
        }
        command.type = McpCommandType::editor_audio_preview;
        return true;
    }
    if (name == "editor.prefab.save") {
        if (!only_keys(arguments, {
                "id", "path", "zero_root_translation", "attach_instance"}) ||
            !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "prefab.save requires a valid id and known prefab options";
            return false;
        }
        command.type = McpCommandType::editor_prefab_save;
        command.enabled = true;
        command.prefab_attach_instance = true;
        if (arguments.contains("zero_root_translation")) {
            const auto z = get_bool(arguments, "zero_root_translation");
            if (!z) {
                error = "zero_root_translation must be a boolean";
                return false;
            }
            command.enabled = *z;
        }
        if (arguments.contains("attach_instance")) {
            const auto a = get_bool(arguments, "attach_instance");
            if (!a) {
                error = "attach_instance must be a boolean";
                return false;
            }
            command.prefab_attach_instance = *a;
        }
        if (arguments.contains("path")) {
            const auto path = get_string(arguments, "path");
            if (!path || (!path->empty() && !valid_prefab_asset_path(*path)) ||
                !copy_command_text(*path, command.text, error, "path")) {
                if (error.empty()) {
                    error = "path must be a sandboxed relative .naneprefab.json path";
                }
                return false;
            }
        }
        return true;
    }
    if (name == "editor.prefab.instantiate") {
        if (!only_keys(arguments, {
                "path", "parent", "root_name", "translation",
                "rotation_degrees", "scale", "overrides"}) ||
            !arguments.contains("path")) {
            error = "prefab.instantiate requires path and known instantiate options";
            return false;
        }
        const auto path = get_string(arguments, "path");
        if (!path || !valid_prefab_asset_path(*path) ||
            !copy_command_text(*path, command.text, error, "path") ||
            !parse_optional_parent(arguments, command, false, error)) {
            if (error.empty()) {
                error = "path must be a sandboxed relative .naneprefab.json path";
            }
            return false;
        }
        if (arguments.contains("root_name")) {
            const auto root_name = get_string(arguments, "root_name");
            if (!root_name || root_name->empty() ||
                !copy_command_text(*root_name, command.name, error, "root_name")) {
                if (error.empty()) {
                    error = "root_name must be a non-empty bounded string";
                }
                return false;
            }
            command.edit_mask |= McpCommand::edit_name;
        }
        if (arguments.contains("translation")) {
            if (!parse_vec3(arguments, "translation", command.transform.translation)) {
                error = "translation must contain three finite numbers";
                return false;
            }
            command.edit_mask |= McpCommand::edit_translation;
        }
        if (arguments.contains("rotation_degrees")) {
            if (!parse_vec3(
                    arguments, "rotation_degrees", command.transform.rotation_degrees)) {
                error = "rotation_degrees must contain three finite numbers";
                return false;
            }
            command.edit_mask |= McpCommand::edit_rotation;
        }
        if (arguments.contains("scale")) {
            if (!parse_vec3(arguments, "scale", command.transform.scale) ||
                command.transform.scale.x < 0.0001F ||
                command.transform.scale.y < 0.0001F ||
                command.transform.scale.z < 0.0001F) {
                error = "scale must contain three finite values >= 0.0001";
                return false;
            }
            command.edit_mask |= McpCommand::edit_scale;
        }
        if (arguments.contains("overrides")) {
            if (!validate_prefab_overrides(arguments["overrides"], error)) {
                return false;
            }
            if (!arguments["overrides"].empty() &&
                !copy_command_text(
                    arguments["overrides"].dump(),
                    command.secondary_text,
                    error,
                    "overrides")) {
                return false;
            }
        }
        command.type = McpCommandType::editor_prefab_instantiate;
        return true;
    }
    if (name == "editor.prefab.unpack") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = McpCommandType::editor_prefab_unpack;
        return true;
    }
    if (name == "editor.scene.get_node" ||
        name == "editor.scene.delete_node" ||
        name == "editor.scene.duplicate_node") {
        if (arguments.size() != 1U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must be the only argument and contain index/generation";
            return false;
        }
        command.type = name == "editor.scene.get_node"
            ? McpCommandType::editor_get_node
            : name == "editor.scene.delete_node"
            ? McpCommandType::editor_delete_node
            : McpCommandType::editor_duplicate_node;
        return true;
    }
    if (name == "editor.selection.set") {
        if (arguments.contains("viewport_x") || arguments.contains("viewport_y")) {
            const auto x = get_finite_float(arguments, "viewport_x", 0.F, 1.F);
            const auto y = get_finite_float(arguments, "viewport_y", 0.F, 1.F);
            if (!x || !y || !only_keys(arguments, {"viewport_x", "viewport_y", "extend"}) ||
                (arguments.contains("extend") && !arguments["extend"].is_boolean())) {
                error = "Expected viewport_x and viewport_y in [0,1] and an optional boolean extend";
                return false;
            }
            command.viewport_pick = glm::vec2{*x, *y};
            command.enabled = arguments.value("extend", false);
            command.type = McpCommandType::editor_set_selection;
            return true;
        }
        if (!only_keys(arguments, {"id", "extend", "ray_origin", "ray_direction"}) || !arguments.contains("id") ||
            (arguments.contains("extend") && !arguments["extend"].is_boolean())) {
            error = "Expected id and optionally boolean extend or a picking ray";
            return false;
        }
        if (!arguments["id"].is_null() &&
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "id must contain index/generation or be null";
            return false;
        }
        const bool ray = arguments.contains("ray_origin") || arguments.contains("ray_direction");
        command.enabled = arguments.value("extend", false);
        if (command.enabled && (!command.node_id || ray)) {
            error = "Group selection requires a node without a placement ray";
            return false;
        }
        if (ray && (!command.node_id ||
            !parse_vec3(arguments, "ray_origin", command.pick_origin) ||
            !parse_vec3(arguments, "ray_direction", command.pick_direction) ||
            command.pick_direction == glm::vec3{})) {
            error = "Placement picking requires a node, ray_origin and a nonzero ray_direction";
            return false;
        }
        command.type = McpCommandType::editor_set_selection;
        return true;
    }
    if (name == "editor.scene.reparent_node") {
        if (!only_keys(arguments, {"id", "parent"}) ||
            arguments.size() != 2U || !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id) ||
            !parse_optional_parent(arguments, command, true, error)) {
            if (error.empty()) {
                error = "id and parent are required node handles; parent may be null";
            }
            return false;
        }
        command.type = McpCommandType::editor_reparent_node;
        return true;
    }
    if (name == "editor.scene.create_node") {
        if (!only_keys(arguments, {
                "name", "kind", "parent", "asset_path", "visible",
                "translation", "rotation_degrees", "scale", "base_color",
                "metallic", "roughness", "ambient_occlusion", "ior", "model",
                "subsurface_profile", "subsurface_strength",
                "light_color", "intensity_candela", "light_range", "affect_gi", "cast_shadows",
                "inner_cone_degrees", "outer_cone_degrees"})) {
            error = "create_node contains an unknown argument";
            return false;
        }
        const auto node_name = get_string(arguments, "name");
        const auto kind_text = get_string(arguments, "kind");
        const auto kind = kind_text ? parse_node_kind(*kind_text) : std::nullopt;
        if (!node_name || node_name->empty() || !kind ||
            !copy_command_text(*node_name, command.name, error, "name") ||
            !parse_optional_parent(arguments, command, false, error)) {
            if (error.empty()) {
                error = "name and a supported kind are required";
            }
            return false;
        }
        command.type = McpCommandType::editor_create_node;
        command.node_kind = *kind;
        if (arguments.contains("asset_path")) {
            const auto path = get_string(arguments, "asset_path");
            if (!path || !copy_command_text(*path, command.text, error, "asset_path")) {
                return false;
            }
            command.edit_mask |= McpCommand::edit_asset_path;
        }
        if (arguments.contains("visible")) {
            const auto visible = get_bool(arguments, "visible");
            if (!visible) {
                error = "visible must be a boolean";
                return false;
            }
            command.enabled = *visible;
            command.edit_mask |= McpCommand::edit_visible;
        }
        const auto parse_optional_vec = [&](const std::string_view key,
                                             glm::vec3& output,
                                             const std::uint32_t mask) {
            if (!arguments.contains(key)) return true;
            if (!parse_vec3(arguments, key, output)) {
                error = std::string(key) + " must contain three finite numbers";
                return false;
            }
            command.edit_mask |= mask;
            return true;
        };
        return parse_optional_vec("translation", command.transform.translation,
                                  McpCommand::edit_translation) &&
            parse_optional_vec("rotation_degrees", command.transform.rotation_degrees,
                               McpCommand::edit_rotation) &&
            parse_optional_vec("scale", command.transform.scale,
                               McpCommand::edit_scale) &&
            parse_optional_material_fields(arguments, command, error) &&
            parse_optional_light_fields(arguments, command, error);
    }
    if (name == "editor.scene.update_node") {
        if (!only_keys(arguments, {
                "id", "name", "asset_path", "visible", "translation",
                "rotation_degrees", "scale", "base_color", "metallic",
                "roughness", "ambient_occlusion", "ior", "model",
                "subsurface_profile", "subsurface_strength",
                "light_color", "intensity_candela", "light_range", "affect_gi", "cast_shadows",
                "inner_cone_degrees", "outer_cone_degrees"}) ||
            !arguments.contains("id") ||
            !parse_node_handle(arguments["id"], command.node_id)) {
            error = "update_node requires a valid id and known patch fields";
            return false;
        }
        command.type = McpCommandType::editor_update_node;
        if (arguments.contains("name")) {
            const auto value = get_string(arguments, "name");
            if (!value || value->empty() ||
                !copy_command_text(*value, command.name, error, "name")) {
                return false;
            }
            command.edit_mask |= McpCommand::edit_name;
        }
        if (arguments.contains("asset_path")) {
            const auto value = get_string(arguments, "asset_path");
            if (!value || !copy_command_text(*value, command.text, error, "asset_path")) {
                return false;
            }
            command.edit_mask |= McpCommand::edit_asset_path;
        }
        if (arguments.contains("visible")) {
            const auto value = get_bool(arguments, "visible");
            if (!value) {
                error = "visible must be a boolean";
                return false;
            }
            command.enabled = *value;
            command.edit_mask |= McpCommand::edit_visible;
        }
        const auto parse_optional_vec = [&](const std::string_view key,
                                             glm::vec3& output,
                                             const std::uint32_t mask) {
            if (!arguments.contains(key)) return true;
            if (!parse_vec3(arguments, key, output)) {
                error = std::string(key) + " must contain three finite numbers";
                return false;
            }
            command.edit_mask |= mask;
            return true;
        };
        if (!parse_optional_vec("translation", command.transform.translation,
                                McpCommand::edit_translation) ||
            !parse_optional_vec("rotation_degrees", command.transform.rotation_degrees,
                                McpCommand::edit_rotation) ||
            !parse_optional_vec("scale", command.transform.scale,
                                McpCommand::edit_scale) ||
            !parse_optional_material_fields(arguments, command, error) ||
            !parse_optional_light_fields(arguments, command, error)) {
            return false;
        }
        if (command.edit_mask == 0U) {
            error = "update_node requires at least one patch field";
            return false;
        }
        return true;
    }
    if (name == "editor.assets.list") {
        if (!only_keys(arguments, {"directory", "offset", "limit"})) {
            error = "only directory, offset, and limit are accepted";
            return false;
        }
        command.type = McpCommandType::editor_list_assets;
        command.value = 0U;
        command.count = 200U;
        if (arguments.contains("directory")) {
            const auto directory = get_string(arguments, "directory");
            if (!directory ||
                !copy_command_text(*directory, command.text, error, "directory")) {
                return false;
            }
        }
        if (arguments.contains("offset")) {
            const auto offset = get_u32(
                arguments, "offset", 0U,
                std::numeric_limits<std::uint32_t>::max());
            if (!offset) {
                error = "offset must be a uint32";
                return false;
            }
            command.value = *offset;
        }
        if (arguments.contains("limit")) {
            const auto limit = get_u32(arguments, "limit", 1U, 1000U);
            if (!limit) {
                error = "limit must be from 1 through 1000";
                return false;
            }
            command.count = *limit;
        }
        return true;
    }
    if (name == "editor.assets.import") {
        if (!only_keys(arguments, {"source_path", "destination_directory"})) {
            error = "only source_path and destination_directory are accepted";
            return false;
        }
        const auto source = get_string(arguments, "source_path");
        if (!source || source->empty() ||
            !copy_command_text(*source, command.text, error, "source_path")) {
            return false;
        }
        if (arguments.contains("destination_directory")) {
            const auto destination = get_string(arguments, "destination_directory");
            if (!destination || !copy_command_text(
                    *destination, command.secondary_text, error,
                    "destination_directory")) {
                return false;
            }
        }
        command.type = McpCommandType::editor_import_asset;
        return true;
    }
    if (name == "editor.material.get") {
        if (arguments.size() != 1U || !arguments.contains("path")) {
            error = "path must be the only argument";
            return false;
        }
        const auto path = get_string(arguments, "path");
        if (!path || path->empty() ||
            !copy_command_text(*path, command.text, error, "path")) {
            return false;
        }
        command.type = McpCommandType::editor_get_material;
        return true;
    }
    if (name == "editor.material.set_spom" || name == "editor.material.set_tessellation") {
        const bool legacy = name == "editor.material.set_tessellation";
        const bool valid_keys = legacy
            ? arguments.size() == 9U && only_keys(arguments, {"path", "enabled", "displacement_scale",
                "displacement_center", "target_edge_pixels", "maximum_factor", "up_facing_only", "normal_threshold", "uv_edge_fade"})
            : only_keys(arguments, {"path", "enabled", "displacement_scale", "displacement_center",
                "max_steps", "up_facing_only", "normal_threshold", "uv_edge_fade"});
        const auto path = get_string(arguments, "path");
        const auto settings = read_material_spom(Json{{legacy ? "tessellation" : "spom", arguments}});
        if (!valid_keys || !path || path->empty() || !arguments.contains("enabled") || !settings ||
            !copy_command_text(*path, command.text, error, "path")) {
            if (error.empty()) error = "Invalid material path or SPOM settings.";
            return false;
        }
        command.type = McpCommandType::editor_set_material_tessellation;
        command.tessellation = *settings;
        return true;
    }
#ifdef NANE_EDITOR_WHITEBOX
    if (name == "editor.white_box.place") {
        const auto shape = get_string(arguments, "shape");
        if (!only_keys(arguments, {"shape", "base", "size", "tint", "rotation_degrees", "steps"}) ||
            !shape || !copy_command_text(*shape, command.name, error, "shape") ||
            !parse_vec3(arguments, "base", command.transform.translation)) {
            error = "Expected a shape and a finite world-space base [x, y, z].";
            return false;
        }
        if (arguments.contains("size")) {
            if (!parse_vec3(arguments, "size", command.transform.scale)) {
                error = "size must contain three finite dimensions in metres";
                return false;
            }
            command.edit_mask |= McpCommand::edit_scale;
        }
        if (arguments.contains("tint")) {
            glm::vec3 tint;
            if (!parse_vec3(arguments, "tint", tint)) {
                error = "tint must contain three finite RGB channels";
                return false;
            }
            command.material.base_color = glm::vec4(tint, 1);
            command.edit_mask |= McpCommand::edit_base_color;
        }
        const auto rotation = arguments.contains("rotation_degrees")
            ? get_u32(arguments, "rotation_degrees", 0U, 270U) : std::optional{0U};
        const auto steps = arguments.contains("steps") ? get_u32(arguments, "steps", 2U, 32U) : std::optional{8U};
        if (!rotation || !steps || (arguments.contains("steps") && *shape != "stairs")) {
            error = "Invalid rotation or step count. Only stairs accept steps.";
            return false;
        }
        command.value = *rotation;
        command.count = *steps;
        command.type = McpCommandType::editor_place_white_box;
        return true;
    }
#endif
    if (name == "editor.landscape.create_flat_ground") {
        if (!only_keys(arguments, {"name", "parent", "center", "width", "depth"}) ||
            !parse_optional_parent(arguments, command, false, error)) {
            if (error.empty()) error = "flat-ground arguments are invalid";
            return false;
        }
        const auto width = get_finite_float(arguments, "width", 0.001F, 8192.0F);
        const auto depth = get_finite_float(arguments, "depth", 0.001F, 8192.0F);
        if (!width || !depth) {
            error = "width and depth must be finite positive values up to 8192";
            return false;
        }
        if (arguments.contains("center") &&
            !parse_vec3(arguments, "center", command.transform.translation)) {
            error = "center must contain three finite numbers";
            return false;
        }
        const auto optional_name = get_string(arguments, "name");
        if (arguments.contains("name") && !optional_name) {
            error = "name must be a string";
            return false;
        }
        const std::string_view ground_name = optional_name
            ? *optional_name
            : std::string_view{"Flat Terrain"};
        if (ground_name.empty() ||
            !copy_command_text(ground_name, command.name, error, "name")) {
            return false;
        }
        command.type = McpCommandType::editor_create_flat_ground;
        command.extent_x = *width;
        command.extent_z = *depth;
        return true;
    }
    if (name == "editor.landscape.scatter_model") {
        if (!only_keys(arguments, {
                "asset_path", "name_prefix", "parent", "center", "width",
                "depth", "minimum_scale", "maximum_scale", "count", "seed", "procedural", "mask_path", "tile_pitch"}) ||
            !parse_optional_parent(arguments, command, false, error)) {
            if (error.empty()) error = "scatter arguments are invalid";
            return false;
        }
        const auto asset_path = get_string(arguments, "asset_path");
        if (arguments.contains("procedural")) {
            const auto enabled = get_bool(arguments, "procedural");
            if (!enabled) { error = "procedural must be a boolean"; return false; }
            if (*enabled) command.node_kind = SceneNodeKind::vegetation_layer;
        }
        const bool procedural = command.node_kind == SceneNodeKind::vegetation_layer;
        if (arguments.contains("tile_pitch")) {
            const auto pitch = get_finite_float(arguments, "tile_pitch", 0.05F, 100.0F);
            if (!procedural || !pitch) { error = "tile_pitch requires procedural mode and 0.05 to 100 metres"; return false; }
            command.tile_pitch = *pitch;
        }
        if (arguments.contains("mask_path")) {
            const auto mask = get_string(arguments, "mask_path");
            if (!procedural || !mask || mask->empty() ||
                !copy_command_text(*mask, command.secondary_text, error, "mask_path")) {
                error = "mask_path requires procedural mode and a relative PNG path";
                return false;
            }
        }
        const auto count = command.tile_pitch > 0.0F && !arguments.contains("count")
            ? std::optional{1U} : get_u32(arguments, "count", 1U, procedural ? max_vegetation_candidates : 10'000U);
        const auto seed = get_u32(
            arguments, "seed", 0U, std::numeric_limits<std::uint32_t>::max());
        const auto width = get_finite_float(arguments, "width", 0.001F, 8192.0F);
        const auto depth = get_finite_float(arguments, "depth", 0.001F, 8192.0F);
        if (!asset_path || !count || !seed || !width || !depth ||
            !copy_command_text(*asset_path, command.text, error, "asset_path")) {
            if (error.empty()) error = "asset_path, count, seed, width, and depth are required";
            return false;
        }
        const auto optional_prefix = get_string(arguments, "name_prefix");
        if (arguments.contains("name_prefix") && !optional_prefix) {
            error = "name_prefix must be a string";
            return false;
        }
        const std::string_view prefix = optional_prefix
            ? *optional_prefix
            : std::string_view{"Plant"};
        if (prefix.empty() ||
            !copy_command_text(prefix, command.name, error, "name_prefix")) {
            return false;
        }
        if (arguments.contains("center") &&
            !parse_vec3(arguments, "center", command.transform.translation)) {
            error = "center must contain three finite numbers";
            return false;
        }
        command.minimum_scale = 0.8F;
        command.maximum_scale = 1.2F;
        if (arguments.contains("minimum_scale")) {
            const auto value = get_finite_float(
                arguments, "minimum_scale", 0.001F, 100.0F);
            if (!value) {
                error = "minimum_scale must be positive and at most 100";
                return false;
            }
            command.minimum_scale = *value;
        }
        if (arguments.contains("maximum_scale")) {
            const auto value = get_finite_float(
                arguments, "maximum_scale", 0.001F, 100.0F);
            if (!value) {
                error = "maximum_scale must be positive and at most 100";
                return false;
            }
            command.maximum_scale = *value;
        }
        if (command.minimum_scale > command.maximum_scale) {
            error = "minimum_scale must not exceed maximum_scale";
            return false;
        }
        command.type = McpCommandType::editor_scatter_model;
        command.count = *count;
        command.seed = *seed;
        command.extent_x = *width;
        command.extent_z = *depth;
        return true;
    }

    error = "unknown editor tool";
    return false;
}

[[nodiscard]] bool command_from_tool(
    const McpServerProfile profile,
    const std::string_view name,
    const Json& arguments,
    const std::uint64_t token,
    McpCommand& command,
    std::string& error) {
    command = {};
    command.token = token;

#ifdef NANE_TEAM_UI
    if (name == "team.open") {
        const auto action = get_string(arguments,"action");
        if (!action || !copy_command_text(*action,command.text,error,"action")) {
            error = "Expected a Team action";
            return false;
        }
        const bool editor = profile == McpServerProfile::editor;
        const bool pick = !editor && *action == "pick";
        const bool note = editor && (*action == "annotate" || *action == "canvas");
        if (pick) {
            const auto x = get_finite_float(arguments,"viewport_x",0,1);
            const auto y = get_finite_float(arguments,"viewport_y",0,1);
            if (!x || !y || !only_keys(arguments,{"action","viewport_x","viewport_y","text"})) {
                error = "Use normalized viewport_x and viewport_y";
                return false;
            }
            command.viewport_pick = glm::vec2(*x,*y);
        } else if (editor && *action == "record") {
            const auto id = get_string(arguments,"uid");
            if (!id || !only_keys(arguments,{"action","uid"}) || id->size()!=32 ||
                id->find_first_not_of("0123456789abcdef") != std::string_view::npos) {
                error = "Expected a Team UID";
                return false;
            }
            std::copy(id->begin(),id->end(),command.secondary_text.begin());
        } else if (note ? !only_keys(arguments,{"action","text"}) :
                (arguments.size()!=1 || (editor ? *action!="board" && *action!="notes" :
                                                     *action!="open" && *action!="close"))) {
            error = "Unsupported Team action for this host";
            return false;
        }
        if ((pick || note) && arguments.contains("text")) {
            const auto text = get_string(arguments,"text");
            if (!text || !copy_command_text(*text,command.secondary_text,error,"text")) return false;
        }
        command.type = McpCommandType::team_open;
        return true;
    }
#endif
    if (name == "render.set_foliage_alpha") {
        const auto token_value = get_string(arguments, "mode");
        const auto mode = token_value ? parse_foliage_alpha_mode(*token_value) : std::nullopt;
        if (!mode || !only_keys(arguments, {"mode", "distance_m"})) {
            error = "Expected foliage alpha mode always, distance or off and optional distance_m";
            return false;
        }
        if (arguments.contains("distance_m")) {
            command.foliage_alpha_distance_m = get_finite_float(arguments, "distance_m", min_foliage_alpha_distance_m, max_foliage_alpha_distance_m);
            if (!command.foliage_alpha_distance_m) { error = "distance_m must be between 1 and 5000 meters"; return false; }
        }
        command.type = McpCommandType::render_set_foliage_alpha;
        command.foliage_alpha_mode = *mode;
        return true;
    }
    if (name == "render.set_impostors") {
        if (arguments.empty() || !only_keys(arguments, {"type","debug","diameter_pixels","quality"})) {
            error = "Expected type, debug, quality or diameter_pixels"; return false;
        }
        if (arguments.contains("type")) {
            command.impostor_type = parse_impostor_option<ImpostorType>(get_string(arguments,"type").value_or(""),impostor_names);
            if (!command.impostor_type) { error = "Invalid impostor type"; return false; }
        }
        if (arguments.contains("quality")) {
            command.impostor_quality = parse_impostor_option<ImpostorQuality>(
                get_string(arguments,"quality").value_or(""),impostor_quality_names);
            if (!command.impostor_quality) { error = "Invalid impostor quality"; return false; }
        }
        if (arguments.contains("debug")) {
            command.impostor_debug = parse_impostor_option<ImpostorDebug>(get_string(arguments,"debug").value_or(""),impostor_debug_names);
            if (!command.impostor_debug) { error = "Invalid impostor debug view"; return false; }
        }
        if (arguments.contains("diameter_pixels")) {
            command.impostor_diameter_pixels = get_finite_float(arguments,"diameter_pixels",
                min_impostor_diameter_pixels,max_impostor_diameter_pixels);
            if (!command.impostor_diameter_pixels) { error = "Invalid impostor diameter"; return false; }
        }
        command.type = McpCommandType::render_set_impostors;
        return true;
    }
    if (name == "render.set_spherical_impostors") {
        const auto enabled = get_bool(arguments, "enabled");
        if (!enabled || !only_keys(arguments, {"enabled", "diameter_pixels"})) {
            error = "Expected boolean enabled and optional diameter_pixels";
            return false;
        }
        if (arguments.contains("diameter_pixels")) {
            command.impostor_diameter_pixels = get_finite_float(arguments, "diameter_pixels",
                min_impostor_diameter_pixels, max_impostor_diameter_pixels);
            if (!command.impostor_diameter_pixels) {
                error = "diameter_pixels must be between 8 and 256 pixels";
                return false;
            }
        }
        command.type = McpCommandType::render_set_spherical_impostors;
        command.enabled = *enabled;
        return true;
    }
    if (name == "render.set_vegetation_aa" || name == "render.set_mesh_shaders") {
        const auto enabled = get_bool(arguments, "enabled");
        if (!enabled || arguments.size() != 1U) {
            error = std::string(name) + " requires a boolean enabled";
            return false;
        }
        command.type = name == "render.set_mesh_shaders" ? McpCommandType::render_set_mesh_shaders : McpCommandType::render_set_vegetation_aa;
        command.enabled = *enabled;
        return true;
    }
#if defined(_WIN32) && !defined(NANE_GAME_RUNTIME_ONLY)
    if (profile == McpServerProfile::editor && name == "project.plugins") {
        const auto payload = arguments.dump();
        if (payload.size() >= command.secondary_text.size()) {
            error = "Plugin request exceeds 1023 bytes";
            return false;
        }
        std::copy(payload.begin(), payload.end(), command.secondary_text.begin());
        command.type = McpCommandType::project_plugins;
        return true;
    }
#endif
    if (profile == McpServerProfile::editor && name == "editor.weather.preview") {
        if (arguments.size() != 1 || !arguments.contains("enabled") || !arguments["enabled"].is_boolean()) {
            error = "editor.weather.preview requires a boolean enabled"; return false;
        }
        command.type = McpCommandType::editor_weather_preview;
        command.enabled = arguments["enabled"].get<bool>();
        return true;
    }
    if (name == "weather.simulate") {
        if (arguments.size() != 1 || !arguments.contains("enabled") || !arguments["enabled"].is_boolean()) {
            error = "weather.simulate requires a boolean enabled"; return false;
        }
        command.type = McpCommandType::weather_simulate;
        command.enabled = arguments["enabled"].get<bool>();
        return true;
    }
    if (name == "weather.get") {
        if (!arguments.empty()) { error = "weather.get takes no arguments"; return false; }
        command.type = McpCommandType::weather_get;
        return true;
    }
    if (name == "weather.set") {
        if (arguments.empty()) { error = "Supply at least one weather parameter"; return false; }
        command.type = McpCommandType::weather_set;
        return copy_command_text(arguments.dump(), command.text, error, "weather");
    }
    const auto require_empty = [&]() {
        if (!arguments.empty()) {
            error = "this tool accepts no arguments";
            return false;
        }
        return true;
    };

    if (name == "debug.get_metrics") {
        command.type = McpCommandType::debug_get_metrics;
        return require_empty();
    }
    if (name == "debug.reset_metrics") {
        command.type = McpCommandType::debug_reset_metrics;
        return require_empty();
    }
    if (name == "window.set_fullscreen" ||
        (profile != McpServerProfile::editor && name == "window.set_mouse_capture")) {
        const auto enabled = get_bool(arguments, "enabled");
        if (!enabled || arguments.size() != 1U) {
            error = "enabled must be the only argument and a boolean";
            return false;
        }
        command.type = name == "window.set_fullscreen"
            ? McpCommandType::window_set_fullscreen
            : McpCommandType::window_set_mouse_capture;
        command.enabled = *enabled;
        return true;
    }
    if (profile == McpServerProfile::editor) {
        return command_from_editor_tool(name, arguments, command, error);
    }

    if (name == "debug.get_capabilities") {
        command.type = McpCommandType::debug_get_capabilities;
        return require_empty();
    }
    if (name == "debug.get_state") {
        command.type = McpCommandType::debug_get_state;
        if (!only_keys(arguments, {"skinned_lods", "model_draws"}) ||
            (arguments.contains("skinned_lods") && !arguments["skinned_lods"].is_boolean()) ||
            (arguments.contains("model_draws") && !arguments["model_draws"].is_boolean())) {
            error = "skinned_lods and model_draws must be booleans";
            return false;
        }
        command.enabled = arguments.value("skinned_lods", false);
        command.include_model_draws = arguments.value("model_draws", false);
        return true;
    }

    if (name == "test.run_self_check") {
        command.type = McpCommandType::test_run_self_check;
        return require_empty();
    }
    if (name == "capture.screenshot") {
        command.type = McpCommandType::capture_screenshot;
        return require_empty();
    }
    if (name == "input.release_all") {
        command.type = McpCommandType::input_release_all;
        return require_empty();
    }
    if (name == "engine.quit") {
        command.type = McpCommandType::engine_request_quit;
        return require_empty();
    }

    if (name == "render.set_mode") {
        const auto mode = get_string(arguments, "mode");
        if (!mode || arguments.size() != 1U) {
            error = "mode must be the only argument";
            return false;
        }
        command.type = McpCommandType::render_set_mode;
        if (*mode == "scene") {
            command.mode = RunMode::scene;
        } else if (*mode == "instancing") {
            command.mode = RunMode::instancing;
        } else if (*mode == "gpu-saturation") {
            command.mode = RunMode::gpu_saturation;
        } else {
            error = "unsupported render mode";
            return false;
        }
        return true;
    }
    if (name == "render.set_instances") {
        const auto count = get_u32(
            arguments, "count", 1U,
            std::numeric_limits<std::uint32_t>::max());
        if (!count || arguments.size() != 1U) {
            error = "count must be a positive uint32";
            return false;
        }
        command.type = McpCommandType::render_set_instances;
        command.value = *count;
        return true;
    }
    if (name == "test.set_roof") {
        if (arguments.size() != 1 || !arguments.contains("enabled") ||
            !arguments["enabled"].is_boolean()) {
            error = "enabled must be the only boolean argument";
            return false;
        }
        command.type = McpCommandType::test_set_roof;
        command.enabled = arguments["enabled"].get<bool>();
        return true;
    }
    if (name == "render.set_shadow_resolution") {
        const auto resolution = get_u32(arguments, "resolution", shadow_resolutions.front(),
                                         shadow_resolutions.back());
        if (arguments.size() != 1 || !resolution || !valid_shadow_resolution(*resolution)) {
            error = "resolution must be 1024, 2048, 4096 or 8192";
            return false;
        }
        command.type = McpCommandType::render_set_shadow_resolution;
        command.value = *resolution;
        return true;
    }
    if (name == "render.set_shadow_cache") {
        if (arguments.size() != 1 || !arguments.contains("mode") ||
            !arguments["mode"].is_string() ||
            (arguments["mode"] != "full" && arguments["mode"] != "cascade")) {
            error = "mode must be full or cascade";
            return false;
        }
        command.type = McpCommandType::render_set_shadow_cache;
        command.enabled = arguments["mode"] == "cascade";
        return true;
    }
    if (name == "render.set_depth_prepass") {
        if (arguments.size() != 1 || !arguments.contains("mode") ||
            !arguments["mode"].is_string()) {
            error = "mode must be auto, off, partial or full";
            return false;
        }
        const auto prepass = parse_depth_prepass(arguments["mode"].get<std::string_view>());
        if (!prepass) {
            error = "mode must be auto, off, partial or full";
            return false;
        }
        command.type = McpCommandType::render_set_depth_prepass;
        command.value = static_cast<std::uint32_t>(*prepass);
        return true;
    }
    if (name == "render.set_hair") {
        const bool supplied = arguments.contains("fiber_fraction");
        if (!arguments.contains("mode") || !arguments["mode"].is_string() ||
            arguments.size() != (supplied ? 2U : 1U)) {
            error = "Expected mode and optional fiber_fraction";
            return false;
        }
        const auto mode = parse_hair_mode(arguments["mode"].get<std::string_view>());
        if (!mode) {
            error = "mode must be mesh, motion or full";
            return false;
        }
        if (supplied && (!arguments["fiber_fraction"].is_number() ||
            !(arguments["fiber_fraction"] >= 0 && arguments["fiber_fraction"] <= 1))) {
            error = "fiber_fraction must be a number from 0 to 1";
            return false;
        }
        command.type = McpCommandType::render_set_hair;
        command.hair = {*mode, arguments.value("fiber_fraction", 1.F)};
        return true;
    }
    if (name == "render.set_lod_fade") {
        const bool seconds_supplied = arguments.contains("seconds");
        if (!arguments.contains("pattern") || !arguments["pattern"].is_string() ||
            arguments.size() != (seconds_supplied ? 2U : 1U)) {
            error = "pattern must be off, bayer4 or bayer8; only optional seconds is accepted";
            return false;
        }
        const auto pattern = parse_lod_fade_pattern(arguments["pattern"].get<std::string_view>());
        if (!pattern) {
            error = "pattern must be off, bayer4 or bayer8";
            return false;
        }
        double seconds = 0.25;
        if (seconds_supplied) {
            if (!arguments["seconds"].is_number()) {
                error = "seconds must be a finite number from 0.05 through 2";
                return false;
            }
            seconds = arguments["seconds"].get<double>();
            if (!std::isfinite(seconds) || seconds < 0.05 || seconds > 2.0) {
                error = "seconds must be a finite number from 0.05 through 2";
                return false;
            }
        }
        command.type = McpCommandType::render_set_lod_fade;
        command.value = static_cast<std::uint32_t>(*pattern);
        command.lod_fade_seconds = static_cast<float>(seconds);
        command.lod_fade_seconds_supplied = seconds_supplied;
        return true;
    }
    if (name == "render.set_tone_mapper") {
        if (arguments.size() != 1 || !arguments.contains("mapper") ||
            !arguments["mapper"].is_string()) {
            error = "mapper must be reinhard or gt7";
            return false;
        }
        const auto mapper = parse_tone_mapper(arguments["mapper"].get<std::string_view>());
        if (!mapper) {
            error = "mapper must be reinhard or gt7";
            return false;
        }
        command.type = McpCommandType::render_set_tone_mapper;
        command.value = static_cast<std::uint32_t>(*mapper);
        return true;
    }
    if (name == "render.set_exposure") {
        constexpr std::array<std::string_view, 7> numeric_fields{
            "compensation_ev", "minimum_ev", "maximum_ev", "low_percentile",
            "high_percentile", "brighten_seconds", "darken_seconds"};
        if (arguments.size() != 9U || !arguments.contains("mode") ||
            !arguments["mode"].is_string() || !arguments.contains("metering") ||
            !arguments["metering"].is_string()) {
            error = "all exposure fields are required";
            return false;
        }
        for (const auto field : numeric_fields) {
            if (!arguments.contains(field) || !arguments[field].is_number()) {
                error = "all exposure numeric fields must be finite numbers";
                return false;
            }
        }
        const auto mode = parse_exposure_mode(arguments["mode"].get<std::string_view>());
        const auto metering = parse_exposure_metering(arguments["metering"].get<std::string_view>());
        if (!mode || !metering) {
            error = "mode or metering is invalid";
            return false;
        }
        ExposureSettings settings{};
        settings.mode = *mode;
        settings.metering = *metering;
        settings.compensation_ev = arguments["compensation_ev"].get<float>();
        settings.minimum_ev = arguments["minimum_ev"].get<float>();
        settings.maximum_ev = arguments["maximum_ev"].get<float>();
        settings.low_percentile = arguments["low_percentile"].get<float>();
        settings.high_percentile = arguments["high_percentile"].get<float>();
        settings.brighten_seconds = arguments["brighten_seconds"].get<float>();
        settings.darken_seconds = arguments["darken_seconds"].get<float>();
        if (!valid_exposure_settings(settings)) {
            error = "exposure values violate finite ranges or ordering";
            return false;
        }
        command.type = McpCommandType::render_set_exposure;
        command.exposure = settings;
        return true;
    }
    if (name == "render.set_color_grading") {
        if (arguments.size() != 2U || !arguments.contains("mode") ||
            !arguments["mode"].is_string() || !arguments.contains("size") ||
            !arguments["size"].is_number_unsigned()) {
            error = "mode and size are required";
            return false;
        }
        const auto grading = parse_color_grading(arguments["mode"].get<std::string_view>());
        const auto size = parse_color_grading_lut_size(
            std::to_string(arguments["size"].get<std::uint32_t>()));
        if (!grading || !size) {
            error = "mode must be off, trilinear or tetrahedral and size must be 32 or 64";
            return false;
        }
        command.type = McpCommandType::render_set_color_grading;
        command.color_grading = *grading;
        command.color_grading_lut_size = *size;
        return true;
    }
    if (name == "render.set_subsurface") {
        if (arguments.size() != 1U || !arguments.contains("mode") ||
            !arguments["mode"].is_string()) {
            error = "mode must be off or full";
            return false;
        }
        const auto mode = parse_subsurface_mode(arguments["mode"].get<std::string_view>());
        if (!mode) {
            error = "mode must be off or full";
            return false;
        }
        command.type = McpCommandType::render_set_subsurface;
        command.subsurface = *mode;
        return true;
    }
    if (name == "render.set_motion_blur") {
        return parse_motion_blur_arguments(arguments, command, error);
    }
    if (name == "render.set_anti_aliasing") {
        if (arguments.size() < 1U || arguments.size() > 2U ||
            !arguments.contains("method") || !arguments["method"].is_string() ||
            (arguments.size() == 2U && !arguments.contains("smaa_mode"))) {
            error = "method is required; smaa_mode is optional for SMAA";
            return false;
        }
        const auto method = parse_anti_aliasing_method(
            arguments["method"].get<std::string_view>());
        if (!method) {
            error = "unsupported anti-aliasing method";
            return false;
        }
        command.type = McpCommandType::render_set_anti_aliasing;
        command.value = static_cast<std::uint32_t>(*method);
        if (arguments.contains("smaa_mode")) {
            if (*method != AntiAliasingMethod::smaa ||
                !arguments["smaa_mode"].is_string()) {
                error = "smaa_mode is only valid with method smaa";
                return false;
            }
            const auto mode = parse_smaa_mode(
                arguments["smaa_mode"].get<std::string_view>());
            if (!mode) {
                error = "smaa_mode must be 1x or t2x";
                return false;
            }
            command.smaa_mode = *mode;
            command.smaa_mode_supplied = true;
        }
        return true;
    }
    if (name == "lighting.set") {
        const bool has_bg_gi = arguments.contains("background_gi");
        const bool has_bg_clouds = arguments.contains("background_clouds");
        const bool has_bg_snow = arguments.contains("background_snow");
        const bool has_strength = arguments.contains("gi_strength");
        const bool has_distance = arguments.contains("gi_distance");
        if (arguments.size() != 3U + has_bg_gi + has_bg_clouds + has_bg_snow + has_strength + has_distance ||
            !arguments.contains("hour") ||
            !arguments["hour"].is_number() || !arguments.contains("cycle") ||
            !arguments["cycle"].is_boolean() || !arguments.contains("gi") ||
            !arguments["gi"].is_boolean()) {
            error = "hour, cycle and gi are required";
            return false;
        }
        const double hour = arguments["hour"].get<double>();
        if (!std::isfinite(hour) || hour < 0 || hour >= 24) {
            error = "hour must be in [0,24)";
            return false;
        }
        command.type = McpCommandType::lighting_set;
        command.lighting.hour = hour;
        command.lighting.cycle = arguments["cycle"].get<bool>();
        command.lighting.voxel_gi = arguments["gi"].get<bool>();
        if (has_bg_gi) {
            if (!arguments["background_gi"].is_boolean()) {
                error = "background_gi must be a boolean";
                return false;
            }
            command.background_gi_supplied = true;
            command.lighting.background_gi = arguments["background_gi"].get<bool>();
        }
        if (has_bg_clouds) {
            if (!arguments["background_clouds"].is_boolean()) {
                error = "background_clouds must be a boolean";
                return false;
            }
            command.background_clouds_supplied = true;
            command.lighting.background_clouds = arguments["background_clouds"].get<bool>();
        }
        if (has_bg_snow) {
            if (!arguments["background_snow"].is_boolean()) {
                error = "background_snow must be a boolean";
                return false;
            }
            command.background_snow_supplied = true;
            command.lighting.background_snow = arguments["background_snow"].get<bool>();
        }
        if (has_distance) {
            const auto distance = get_finite_float(arguments, "gi_distance", 0, gi_max_distance);
            if (!distance) {
                error = "gi_distance must be in [0,1536]";
                return false;
            }
            command.gi_distance_supplied = true;
            command.lighting.gi_distance = *distance;
        }
        if (has_strength) {
            const auto strength = get_finite_float(arguments, "gi_strength", 0, 4);
            if (!strength) {
                error = "gi_strength must be in [0,4]";
                return false;
            }
            command.gi_strength_supplied = true;
            command.lighting.gi_strength = *strength;
        }
        return true;
    }
    if (name == "render.set_gpu_workload") {
        const auto iterations =
            get_u32(arguments, "iterations", 0U, 4096U);
        if (!iterations || arguments.size() != 1U) {
            error = "iterations must be between 0 and 4096";
            return false;
        }
        command.type = McpCommandType::render_set_gpu_workload;
        command.value = *iterations;
        return true;
    }
    if (name == "render.set_present_mode") {
        const auto mode = get_string(arguments, "mode");
        if (!mode || arguments.size() != 1U) {
            error = "mode must be the only argument";
            return false;
        }
        command.type = McpCommandType::render_set_present_mode;
        if (*mode == "auto") {
            command.present = PresentPreference::automatic;
        } else if (*mode == "immediate") {
            command.present = PresentPreference::immediate;
        } else if (*mode == "mailbox") {
            command.present = PresentPreference::mailbox;
        } else if (*mode == "fifo") {
            command.present = PresentPreference::fifo;
        } else {
            error = "unsupported present mode";
            return false;
        }
        return true;
    }
    if (name == "window.set_size") {
        const auto width = get_u32(arguments, "width", 1U, 16'384U);
        const auto height = get_u32(arguments, "height", 1U, 16'384U);
        if (!width || !height || arguments.size() != 2U) {
            error = "width and height must be integers from 1 through 16384";
            return false;
        }
        command.type = McpCommandType::window_set_size;
        command.width = *width;
        command.height = *height;
        return true;
    }
    if (name == "input.key") {
        const auto key_text = get_string(arguments, "key");
        const auto action_text = get_string(arguments, "action");
        if (!key_text || !action_text || arguments.size() != 2U) {
            error = "key and action must be the only string arguments";
            return false;
        }
        const auto key = parse_input_key(*key_text);
        const auto action = parse_input_action(*action_text);
        if (!key || !action) {
            error = "unsupported key or input action";
            return false;
        }
        command.type = McpCommandType::input_key;
        command.key = *key;
        command.input_action = *action;
        return true;
    }
    if (name == "input.mouse_move") {
        const auto x = arguments.find("delta_x");
        const auto y = arguments.find("delta_y");
        if (x == arguments.end() || y == arguments.end() ||
            !x->is_number() || !y->is_number() ||
            arguments.size() != 2U) {
            error = "delta_x and delta_y must be the only numeric arguments";
            return false;
        }
        const double delta_x = x->get<double>();
        const double delta_y = y->get<double>();
        constexpr double maximum_delta = 1'000'000.0;
        if (!std::isfinite(delta_x) || !std::isfinite(delta_y) ||
            std::abs(delta_x) > maximum_delta ||
            std::abs(delta_y) > maximum_delta) {
            error = "mouse deltas must be finite and within +/-1000000";
            return false;
        }
        command.type = McpCommandType::input_mouse_move;
        command.mouse_delta_x = static_cast<float>(delta_x);
        command.mouse_delta_y = static_cast<float>(delta_y);
        return true;
    }
    if (name == "input.mouse_button") {
        const auto button = get_string(arguments, "button");
        const auto action_text = get_string(arguments, "action");
        if (!button || !action_text || arguments.size() != 2U ||
            *button != "left") {
            error = "only the left mouse button is supported";
            return false;
        }
        const auto action = parse_input_action(*action_text);
        if (!action) {
            error = "unsupported mouse-button action";
            return false;
        }
        command.type = McpCommandType::input_mouse_button;
        command.mouse_button = McpMouseButton::left;
        command.input_action = *action;
        return true;
    }

    error = "unknown tool";
    return false;
}

[[nodiscard]] std::string base64_encode(
    const std::span<const std::uint8_t> bytes) {
    constexpr std::string_view alphabet{
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
    if (bytes.size() >
        (std::numeric_limits<std::size_t>::max() - 2U) / 3U) {
        return {};
    }
    std::string output;
    output.reserve(((bytes.size() + 2U) / 3U) * 4U);
    std::size_t index = 0;
    while (index + 3U <= bytes.size()) {
        const std::uint32_t value =
            (static_cast<std::uint32_t>(bytes[index]) << 16U) |
            (static_cast<std::uint32_t>(bytes[index + 1U]) << 8U) |
            static_cast<std::uint32_t>(bytes[index + 2U]);
        output.push_back(alphabet[(value >> 18U) & 0x3fU]);
        output.push_back(alphabet[(value >> 12U) & 0x3fU]);
        output.push_back(alphabet[(value >> 6U) & 0x3fU]);
        output.push_back(alphabet[value & 0x3fU]);
        index += 3U;
    }
    const std::size_t remaining = bytes.size() - index;
    if (remaining == 1U) {
        const std::uint32_t value =
            static_cast<std::uint32_t>(bytes[index]) << 16U;
        output.push_back(alphabet[(value >> 18U) & 0x3fU]);
        output.push_back(alphabet[(value >> 12U) & 0x3fU]);
        output.append("==");
    } else if (remaining == 2U) {
        const std::uint32_t value =
            (static_cast<std::uint32_t>(bytes[index]) << 16U) |
            (static_cast<std::uint32_t>(bytes[index + 1U]) << 8U);
        output.push_back(alphabet[(value >> 18U) & 0x3fU]);
        output.push_back(alphabet[(value >> 12U) & 0x3fU]);
        output.push_back(alphabet[(value >> 6U) & 0x3fU]);
        output.push_back('=');
    }
    return output;
}

[[nodiscard]] Json command_result_to_tool_result(
    McpCommandResult result) {
    if (!result.success) {
        return Json{
            {"content", Json::array({Json{
                {"type", "text"},
                {"text", result.message},
            }})},
            {"isError", true},
        };
    }

    Json structured = Json::parse(
        result.structured_json, nullptr, false);
    if (structured.is_discarded() || !structured.is_object()) {
        return Json{
            {"content", Json::array({Json{
                {"type", "text"},
                {"text", "engine returned invalid structured JSON"},
            }})},
            {"isError", true},
        };
    }

    Json content = Json::array();
    if (!result.image.rgba.empty()) {
        PngEncodeResult png = encode_png_rgba(
            result.image.rgba,
            result.image.width,
            result.image.height);
        if (!png) {
            return Json{
                {"content", Json::array({Json{
                    {"type", "text"},
                    {"text", png.error},
                }})},
                {"isError", true},
            };
        }
        structured["width"] = result.image.width;
        structured["height"] = result.image.height;
        structured["mime_type"] = "image/png";
        content.push_back(Json{
            {"type", "text"},
            {"text", structured.dump()},
        });
        content.push_back(Json{
            {"type", "image"},
            {"data", base64_encode(png.bytes)},
            {"mimeType", "image/png"},
        });
    } else {
        if (!result.message.empty() &&
            structured.find("message") == structured.end()) {
            structured["message"] = result.message;
        }
        content.push_back(Json{
            {"type", "text"},
            {"text", structured.dump()},
        });
    }
    return Json{
        {"content", std::move(content)},
        {"structuredContent", std::move(structured)},
        {"isError", false},
    };
}

[[nodiscard]] bool enqueue_shutdown(
    McpControlPlane& control,
    const std::stop_token stop_token) noexcept {
    McpCommand command{};
    command.type = McpCommandType::engine_commit_quit;
    while (!stop_token.stop_requested()) {
        if (control.submit(command)) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

} // namespace

McpServer::~McpServer() {
    stop();
}

void McpServer::start(bool team_enabled) {
    if (thread_.joinable()) {
        return;
    }
    team_enabled_ = team_enabled;
    running_.store(true, std::memory_order_release);
    thread_ = std::jthread(
        [this](const std::stop_token stop_token) {
            run(stop_token);
        });
}

void McpServer::stop() noexcept {
    if (!thread_.joinable()) {
        running_.store(false, std::memory_order_release);
        return;
    }
    thread_.request_stop();
    thread_.join();
    running_.store(false, std::memory_order_release);
}

void McpServer::run(const std::stop_token stop_token) noexcept {
    try {
        StdinLineReader reader;
        std::uint64_t next_token = 1U;
        bool initialize_answered = false;
        bool initialized = false;
        while (!stop_token.stop_requested()) {
            std::string line;
            const LineStatus line_status =
                reader.read_line(stop_token, line);
            if (line_status == LineStatus::stopped) {
                break;
            }
            if (line_status == LineStatus::end_of_stream) {
                (void)enqueue_shutdown(control_.get(), stop_token);
                break;
            }
            if (line_status == LineStatus::too_large) {
                if (!write_message(rpc_error(
                        nullptr,
                        -32700,
                        "MCP message exceeds 1 MiB input limit"))) {
                    break;
                }
                continue;
            }
            if (line_status == LineStatus::error) {
                std::cerr << "MCP stdin transport failed\n";
                (void)enqueue_shutdown(control_.get(), stop_token);
                break;
            }
            if (line.empty()) {
                continue;
            }

            Json request = Json::parse(line, nullptr, false);
            if (request.is_discarded()) {
                if (!write_message(rpc_error(
                        nullptr, -32700, "invalid JSON"))) {
                    break;
                }
                continue;
            }
            if (!request.is_object() ||
                !request.contains("jsonrpc") ||
                !request["jsonrpc"].is_string() ||
                request["jsonrpc"] != "2.0" ||
                !request.contains("method") ||
                !request["method"].is_string()) {
                const Json id = request.is_object() &&
                        request.contains("id")
                    ? request["id"]
                    : Json(nullptr);
                if (!write_message(rpc_error(
                        id, -32600, "invalid JSON-RPC request"))) {
                    break;
                }
                continue;
            }

            const std::string method = request["method"].get<std::string>();
            const bool has_id = request.contains("id");
            const Json id = has_id ? request["id"] : Json(nullptr);
            if (method == "notifications/initialized") {
                initialized = initialize_answered;
                continue;
            }
            if (method == "notifications/cancelled" ||
                method == "notifications/cancelled_task") {
                continue;
            }
            if (!has_id) {
                continue;
            }
            if (method == "initialize") {
                if (initialize_answered) {
                    if (!write_message(rpc_error(
                            id,
                            -32600,
                            "server is already initialized"))) {
                        break;
                    }
                    continue;
                }
                const bool editor_profile =
                    profile_ == McpServerProfile::editor;
                const Json result{
                    {"protocolVersion", protocol_version},
                    {"capabilities", Json{
                        {"tools", Json{{"listChanged", false}}},
                    }},
                    {"serverInfo", Json{
                        {"name", editor_profile
                            ? "nane-editor"
                            : "nane"},
                        {"title", editor_profile
                            ? "nane AI Level Editor"
                            : "nane AI Control Plane"},
                        {"version", "0.3.0"},
                        {"description",
                         editor_profile
                            ? "Live MCP authoring plane for static game levels"
                            : "Low-overhead MCP control plane for the Vulkan renderer"},
                    }},
                    {"instructions",
                     editor_profile
                        ? "Inspect nodes and assets before editing. Use generational "
                          "handles returned by list/get, batch vegetation through "
                          "landscape.scatter_model, save explicitly, and visually "
                          "verify with capture.screenshot."
                        : "Use debug and test tools to inspect state, render/window "
                          "tools for idempotent controls, capture.screenshot for "
                          "visual verification, and input tools for deterministic "
                          "engine-local input injection."},
                };
                if (!write_message(rpc_response(id, result))) {
                    break;
                }
                initialize_answered = true;
                continue;
            }
            if (method == "ping") {
                if (!write_message(rpc_response(id, Json::object()))) {
                    break;
                }
                continue;
            }
            if (!initialized) {
                if (!write_message(rpc_error(
                        id, -32002, "server is not initialized"))) {
                    break;
                }
                continue;
            }
            if (method == "tools/list") {
                auto tools = make_tools(profile_);
                if (!team_enabled_) tools.erase(std::remove_if(tools.begin(),tools.end(),
                    [](const Json& tool) { return tool.at("name") == "team.open"; }), tools.end());
                if (!write_message(rpc_response(
                        id, Json{{"tools", std::move(tools)}}))) {
                    break;
                }
                continue;
            }
            if (method != "tools/call") {
                if (!write_message(rpc_error(
                        id, -32601, "method not found"))) {
                    break;
                }
                continue;
            }

            const auto params_iterator = request.find("params");
            if (params_iterator == request.end() ||
                !params_iterator->is_object()) {
                if (!write_message(rpc_error(
                        id, -32602, "tools/call params must be an object"))) {
                    break;
                }
                continue;
            }
            const Json& params = *params_iterator;
            const auto name_iterator = params.find("name");
            if (name_iterator == params.end() ||
                !name_iterator->is_string()) {
                if (!write_message(rpc_error(
                        id, -32602, "tool name must be a string"))) {
                    break;
                }
                continue;
            }
            Json empty_arguments = Json::object();
            const Json* arguments = &empty_arguments;
            const auto arguments_iterator = params.find("arguments");
            if (arguments_iterator != params.end()) {
                if (!arguments_iterator->is_object()) {
                    if (!write_message(rpc_error(
                            id,
                            -32602,
                            "tool arguments must be an object"))) {
                        break;
                    }
                    continue;
                }
                arguments = &*arguments_iterator;
            }
            const std::string& tool_name =
                name_iterator->get_ref<const std::string&>();
            if ((!team_enabled_ && tool_name == "team.open") || !is_known_tool(profile_, tool_name)) {
                if (!write_message(rpc_error(
                        id, -32602, "unknown tool"))) {
                    break;
                }
                continue;
            }

            McpCommand command{};
            std::string command_error;
            const std::uint64_t token = next_token++;
            if (!command_from_tool(
                    profile_,
                    tool_name,
                    *arguments,
                    token,
                    command,
                    command_error)) {
                const Json tool_error{
                    {"content", Json::array({Json{
                        {"type", "text"},
                        {"text", command_error},
                    }})},
                    {"isError", true},
                };
                if (!write_message(rpc_response(id, tool_error))) {
                    break;
                }
                continue;
            }
            const bool quit_after_response =
                command.type == McpCommandType::engine_request_quit;
            if (!control_.get().submit(command)) {
                const Json busy_error{
                    {"content", Json::array({Json{
                        {"type", "text"},
                        {"text", "MCP command queue is full"},
                    }})},
                    {"isError", true},
                };
                if (!write_message(rpc_response(id, busy_error))) {
                    break;
                }
                continue;
            }

            McpCommandResult command_result{};
            bool received = false;
            while (!stop_token.stop_requested()) {
                if (control_.get().try_next_result(command_result)) {
                    if (command_result.token != token) {
                        std::cerr
                            << "MCP response token ordering invariant failed\n";
                        continue;
                    }
                    received = true;
                    break;
                }
                std::this_thread::sleep_for(1ms);
            }
            if (!received) {
                break;
            }
            if (!write_message(rpc_response(
                    id,
                    command_result_to_tool_result(
                        std::move(command_result))))) {
                break;
            }
            if (quit_after_response) {
                (void)enqueue_shutdown(control_.get(), stop_token);
                break;
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "MCP server exception: " << error.what() << '\n';
        if (!stop_token.stop_requested()) {
            (void)enqueue_shutdown(control_.get(), stop_token);
        }
    }
    running_.store(false, std::memory_order_release);
}

} // namespace nane
