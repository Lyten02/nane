#include "provider_project.hpp"
#include "asset_browser.hpp"
#include "ocean_bathymetry.hpp"
#include "crash_log.hpp"
#include "editor_scene_tools.hpp"
#include "vegetation_layer.hpp"
#include "vegetation_preset.hpp"
#include "cli_options.hpp"
#include "coarse_depth_order.hpp"
#include "fly_camera.hpp"
#include "mcp_control.hpp"
#include "performance_metrics.hpp"
#include "png_encoder.hpp"
#include "prefab_io.hpp"
#include "particle_bursts.hpp"
#include "vfx_json.hpp"
#include "render_fixture_scene.hpp"
#include "scene_document.hpp"
#include "scene_history.hpp"
#include "sublevel_streaming.hpp"
#include "job_system.hpp"
#include "scene_io.hpp"
#include "studio_brush_preview.hpp"
#include "studio_preview_worker.hpp"
#include "temporal_coordinates.hpp"
#include "camera_projection.hpp"

#include <algorithm>
#include <ranges>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

namespace {

int failures = 0;

void expect(const bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        ++failures;
    }
}

bool close_to(const double value, const double expected, const double epsilon) {
    return std::abs(value - expected) <= epsilon;
}

} // namespace

int main(int argc, char** argv) {
    const ProviderProject project(argc, argv);
    {
        nane::StudioBrushPreview brush;
        const auto start = nane::StudioBrushPreview::Clock::now();
        for (unsigned i = 0; i < 100; ++i)
            brush.record(glm::vec3(float(i)), start + std::chrono::microseconds(i));
        expect(!brush.due(true, start) && brush.due(false, start) &&
            brush.due(true, start + std::chrono::milliseconds(75)), "release or a bounded delay schedules latest brush edits");
        unsigned count = 0;
        brush.draw_pending([&](glm::vec3 p) { expect(p.x == float(36 + count++), "bounded pick trail order"); });
        expect(count == 64, "pick trail retains the last 64 pending dabs");
        brush.submitted();
        brush.record(glm::vec3(100), start);
        brush.published();
        count = 0;
        brush.draw_pending([&](glm::vec3 p) { ++count; expect(p.x == 100, "newer pick survives older publication"); });
        expect(count == 1 && brush.dirty(), "only displayed dabs retire");
        brush.reset();
        expect(!brush.dirty(), "switching documents clears brush state");
    }
    {
        std::binary_semaphore gate{0};
        struct Request { int revision; std::reference_wrapper<std::binary_semaphore> gate; };
        struct Result { int revision{}; std::string error; };
        nane::StudioPreviewWorker<Request, Result> worker([](const Request& r, Result& result, std::stop_token) {
            r.gate.get().acquire();
            if (r.revision == 3) throw std::runtime_error("preview failed");
            result.revision = r.revision;
        });
        auto finish = [&] {
            gate.release();
            std::optional<Result> result;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (worker.busy() && std::chrono::steady_clock::now() < deadline) {
                result = worker.take();
                if (worker.busy()) std::this_thread::yield();
            }
            expect(!worker.busy(), "worker returned the mailbox to UI ownership");
            return result;
        };
        Request request{1, gate};
        worker.submit(request);
        worker.invalidate();
        expect(!worker.pending() && !worker.take() && !finish(), "document replacement discards in-flight result");
        request.revision = 2;
        worker.submit(request);
        request.revision = 3;
        const auto result = finish();
        expect(result && result->revision == 2, "worker owns an immutable snapshot");
        worker.submit(request);
        const auto failure = finish();
        expect(failure && failure->error == "preview failed", "worker delivers bake errors");
        worker.stop();
    }
    {
        std::array<std::atomic<unsigned>, 97> visits{};
        nane::parallel_for_jobs(visits.size(), [&](std::size_t i) { ++visits[i]; });
        expect(std::ranges::all_of(visits, [](const auto& n) { return n.load() == 1; }),
            "worker jobs execute each index exactly once");
        bool propagated = false;
        try {
            nane::parallel_for_jobs(128, [](std::size_t i) { if (i == 7) throw std::runtime_error("job"); });
        } catch (const std::runtime_error&) { propagated = true; }
        expect(propagated, "worker failure propagates after all callbacks join");
    }
    {
        nane::SceneDocument before;
        auto root = before.create_node("Root", nane::SceneNodeKind::folder);
        auto child = before.create_node("FX", nane::SceneNodeKind::particle_emitter, root);
        auto child_uuid = *before.uuid(child);
        expect(before.set_collider(child, {}), "attach history component");
        auto after = before;
        expect(after.destroy_subtree(child), "remove history subtree");
        auto replacement = after.create_node("Replacement", nane::SceneNodeKind::cube, root);
        after.set_model_impostor("trees/tree.naneasset.json", nane::ImpostorType::spherical);
        after.set_model_impostor("buildings/tower.naneasset.json", nane::ImpostorType::hemi_octahedral);
        after.set_model_impostor("trees/tree.naneasset.json", nane::ImpostorType::off);
        after.set_model_impostor("trees/tree.naneasset.json", std::nullopt);
        after.impostor_quality = nane::ImpostorQuality::performance;
        expect(after.model_impostors.size() == 1 &&
            nane::model_impostor(after.model_impostors, "buildings/tower.naneasset.json") == nane::ImpostorType::hemi_octahedral,
            "per-model changes keep asset defaults separate");
        nane::SceneHistoryDelta undo(before, after);
        auto restored = undo.restore(after);
        expect(restored.model_impostors.empty() && restored.impostor_quality == nane::ImpostorQuality::automatic,
            "undo restores automatic quality and asset defaults");
        expect(restored.find_by_uuid(child_uuid) == child && restored.has_collider(child) &&
            restored.parent(child) == root && !restored.valid(replacement) &&
            restored.content_revision() == before.content_revision(), "undo restores generation, UUID and components");
        auto redone = nane::SceneHistoryDelta(after, restored).restore(restored);
        expect(redone.model_impostors == after.model_impostors && redone.impostor_quality == after.impostor_quality,
            "redo restores per-model choices and quality");
        expect(redone.valid(replacement) && !redone.find_by_uuid(child_uuid) &&
            redone.content_revision() == after.content_revision(), "redo restores reused slot");
    }
    {
        const char* args[]{"nane", "--fog=height", "--fog-density", "0.01",
            "--fog-base-height=-20", "--fog-height-falloff=0.1", "--fog-start=25",
            "--fog-distance=500", "--fog-max-opacity=0.7", "--fog-color-r=2",
            "--fog-color-g=0.3", "--fog-color-b=0.4", "--fog-sun-scattering=1.25",
            "--fog-sun-directionality=79", "--fog-filter-shafts=on", "--aa=msaa4x"};
        const auto parsed = nane::parse_cli_options(static_cast<int>(std::size(args)), args);
        expect(parsed && parsed.options.fog.enabled &&
                   parsed.options.fog.density == 0.01F &&
                   parsed.options.fog.base_height == -20.0F &&
                   parsed.options.fog.height_falloff == 0.1F &&
                   parsed.options.fog.start_distance == 25.0F &&
                   parsed.options.fog.maximum_distance == 500.0F &&
                   parsed.options.fog.maximum_opacity == 0.7F &&
                   parsed.options.fog.sun_scattering == 1.25F &&
                   parsed.options.fog.sun_directionality == 79 && parsed.options.fog.filter_light_shafts &&
                   parsed.options.fog.color == std::array{2.0F, 0.3F, 0.4F},
               "height fog accepts explicit HDR, distance and height parameters with MSAA");
        for (const char* invalid : {"--fog=on", "--fog=", "--fog-density=-1",
                                   "--fog-density=nan", "--fog-density=1.01",
                                   "--fog-height-falloff=-1", "--fog-height-falloff=11",
                                   "--fog-base-height=100001", "--fog-distance=0",
                                   "--fog-start=1000", "--fog-max-opacity=1.1", "--fog-sun-scattering=8.01",
                                   "--fog-sun-directionality=91", "--fog-filter-shafts=auto",
                                   "--fog-color-r=-1", "--fog-color-g=inf", "--fog-color-b=17"}) {
            const char* bad[]{"nane", invalid};
            expect(!nane::parse_cli_options(2, bad), "invalid fog options are rejected");
        }
        const char* missing[]{"nane", "--fog-density"};
        const char* reset[]{"nane", "--fog=height", "--fog=off"};
        const auto disabled = nane::parse_cli_options(3, reset);
        expect(!nane::parse_cli_options(2, missing) && disabled && !disabled.options.fog.enabled,
               "fog requires option values and can be explicitly disabled");
        const char* partial_args[]{"nane", "--fog-density", "0.25"};
        const auto partial = nane::parse_cli_options(3, partial_args);
        nane::FogSettings authored_fog{
            .enabled = true,
            .color = {1.0F, 2.0F, 3.0F},
            .density = 0.01F,
            .height_falloff = 0.2F,
            .base_height = -5.0F,
            .start_distance = 25.0F,
            .maximum_distance = 500.0F,
            .maximum_opacity = 0.7F,
        };
        const auto merged_fog = nane::resolve_scene_fog(partial.options, authored_fog);
        expect(partial && merged_fog.enabled && merged_fog.density == 0.25F &&
                   merged_fog.color == authored_fog.color &&
                   merged_fog.height_falloff == authored_fog.height_falloff &&
                   merged_fog.maximum_distance == authored_fog.maximum_distance,
               "CLI fog overrides only explicit authored fields");
        expect(nane::cli_usage("nane").find("--fog off|height") != std::string::npos,
               "CLI help exposes atmospheric fog");
    }
    {
        for (const float ior : {1.0F, 1.33F, 1.5F, 2.0F, 2.42F, 10.0F, 1.0e20F,
                                std::numeric_limits<float>::max()}) {
            const double ratio = (static_cast<double>(ior) - 1.0) / (static_cast<double>(ior) + 1.0);
            expect(close_to(nane::dielectric_f0(ior), ratio * ratio, 2.0e-7),
                   "dielectric F0 matches the independent double Fresnel reference");
        }
        expect(nane::dielectric_f0(1.5F) == 0.04F && nane::dielectric_f0(1.0F) == 0.0F,
               "default and index-matched F0 preserve exact endpoint values");
        nane::PbrMaterial material;
        material.ior = std::numeric_limits<float>::infinity();
        material.model = static_cast<nane::MaterialModel>(99);
        material.subsurface_profile = static_cast<nane::SubsurfaceProfile>(99);
        material.subsurface_strength = std::numeric_limits<float>::infinity();
        material = nane::sanitize_pbr_material(material);
        expect(material.ior == 1.5F && material.model == nane::MaterialModel::standard &&
                   material.subsurface_profile == nane::SubsurfaceProfile::none &&
                   material.subsurface_strength == 0.0F,
               "invalid material optics sanitize to the established defaults and disable SSS");
        expect(nane::parse_material_model("standard") == nane::MaterialModel::standard &&
                   nane::parse_material_model("unlit") == nane::MaterialModel::unlit &&
                   nane::parse_material_model("subsurface") == nane::MaterialModel::subsurface &&
                   !nane::parse_material_model("Unlit") && !nane::parse_material_model("1"),
               "material model tokens are explicit and unknown models are not silently enabled");
        const char* fixture[]{"nane", "--render-fixture=material-spheres"};
        const auto parsed = nane::parse_cli_options(2, fixture);
        expect(parsed && parsed.options.render_fixture == nane::RenderFixture::material_spheres,
               "material sphere fixture is exposed through the strict renderer CLI");
    }
    {
        const char* packed[]{"nane", "--model-vertices=packed"};
        const char* floats[]{"nane", "--model-vertices", "float"};
        const char* invalid[]{"nane", "--model-vertices", "half"};
        const char* missing_format[]{"nane", "--model-vertices"};
        const auto packed_options = nane::parse_cli_options(2, packed);
        const auto float_options = nane::parse_cli_options(3, floats);
        expect(packed_options && float_options &&
               packed_options.options.model_vertex_format == nane::ModelVertexFormat::packed &&
               float_options.options.model_vertex_format == nane::ModelVertexFormat::float32 &&
               !nane::parse_cli_options(3, invalid) && !nane::parse_cli_options(2, missing_format),
               "model vertex CLI selects explicit formats and rejects missing/unknown values");
        expect(!nane::CliOptions{}.cpu_hierarchy, "linear CPU culling remains the default");
        const char* hierarchy[]{"nane", "--cpu-culling=hierarchy"};
        const char* linear[]{"nane", "--cpu-culling", "linear"};
        const auto selected = nane::parse_cli_options(2, hierarchy);
        const auto baseline = nane::parse_cli_options(3, linear);
        expect(selected && selected.options.cpu_hierarchy && baseline && !baseline.options.cpu_hierarchy,
               "CPU culling selects an explicit hierarchy or linear reference");
        for (const char* token : {"", "auto", "Hierarchy", "hierarchy ", "--aa=off"}) {
            const char* args[]{"nane", "--cpu-culling", token};
            expect(!nane::parse_cli_options(3, args), "CPU culling rejects invalid mode tokens");
        }
        const char* missing[]{"nane", "--cpu-culling"};
        expect(!nane::parse_cli_options(2, missing), "CPU culling requires an argument");
        nane::BenchmarkResult result;
        result.cpu_culling_requested = "hierarchy";
        const auto json = nlohmann::json::parse(nane::benchmark_result_to_json(result));
        expect(json.at("cpu_culling_requested") == "hierarchy" && json.at("cpu_culling_actual") == "off",
               "benchmark records hierarchy request separately from the active culling path");
    }
    {
        expect(!nane::CliOptions{}.coarse_front_to_back,
               "coarse front-to-back sorting is disabled by default");
        for (const char* mode : {"off", "coarse"}) {
            const char* args[]{"nane", "--front-to-back", mode};
            const auto parsed = nane::parse_cli_options(3, args);
            const auto inline_argument = std::string{"--front-to-back="} + mode;
            const char* inline_args[]{"nane", inline_argument.c_str()};
            const auto inline_parsed = nane::parse_cli_options(2, inline_args);
            const bool enabled = std::string_view(mode) == "coarse";
            expect(parsed && inline_parsed && parsed.options.coarse_front_to_back == enabled &&
                       inline_parsed.options.coarse_front_to_back == enabled,
                   "front-to-back mode accepts both strict CLI spellings");
        }
        for (const char* bad : {"", "on", "auto", "Coarse", "coarse ", " coarse", "1"}) {
            const char* args[]{"nane", "--front-to-back", bad};
            const auto inline_argument = std::string{"--front-to-back="} + bad;
            const char* inline_args[]{"nane", inline_argument.c_str()};
            expect(!nane::parse_cli_options(3, args) && !nane::parse_cli_options(2, inline_args),
                   "front-to-back mode rejects unknown tokens and whitespace");
        }
        const char* missing[]{"nane", "--front-to-back"};
        const char* next_option[]{"nane", "--front-to-back", "--aa=off"};
        const char* reset[]{"nane", "--front-to-back=coarse", "--front-to-back=off"};
        const auto disabled = nane::parse_cli_options(3, reset);
        expect(!nane::parse_cli_options(2, missing) && !nane::parse_cli_options(3, next_option) &&
                   disabled && !disabled.options.coarse_front_to_back,
               "front-to-back requires a value and explicit off resets coarse mode");
        expect(nane::cli_usage("nane").find("--front-to-back") != std::string::npos,
               "CLI help documents optional CPU front-to-back sorting");
        nane::BenchmarkResult result;
        expect(result.front_to_back_requested == "off" && result.front_to_back_actual == "off",
               "front-to-back benchmark metadata defaults to off");
        result.front_to_back_requested = "coarse";
        const auto json = nlohmann::json::parse(nane::benchmark_result_to_json(result));
        expect(json.at("front_to_back_requested") == "coarse" &&
                   json.at("front_to_back_actual") == "off",
               "benchmark metadata distinguishes requested sorting from an unavailable path");
    }
    {
        const auto vp = nane::camera_projection(16.0F / 9.0F);
        const nane::Bounds exact{{0, 0, -17}, {1, 1, 1}};
        const nane::Bounds preceding{{0, 0, -16.99F}, {1, 1, 1}};
        expect(nane::coarse_depth_key(exact, vp) == 2 &&
                   nane::coarse_depth_key(preceding, vp) == 1,
               "coarse depth uses nearest AABB distance and eight metre boundaries");
        expect(nane::coarse_depth_key({{0, 0, -.5F}, {1, 1, 1}}, vp) == 0 &&
                   nane::coarse_depth_key({{0, 0, 20}, {1, 1, 1}}, vp) == 0,
               "eye-plane-crossing and behind-camera bounds clamp to the first bucket");
        auto oblique = glm::mat4(1.0F);
        oblique[0][3] = 2; oblique[1][3] = -3;
        oblique[2][3] = -4; oblique[3][3] = 8;
        expect(nane::coarse_depth_key({{10, 10, -20}, {1, 2, 3}}, oblique) == 7,
               "coarse depth projects the AABB support radius through the complete clip-w row");
        auto jittered = vp;
        jittered[2][0] += .001F; jittered[2][1] -= .002F;
        const auto ordinary = glm::perspectiveRH_ZO(glm::radians(65.0F), 16.0F / 9.0F, .1F, 500.0F);
        expect(nane::coarse_depth_key(exact, jittered) == nane::coarse_depth_key(exact, vp) &&
                   nane::coarse_depth_key(exact, ordinary) == nane::coarse_depth_key(exact, vp),
               "coarse ordering is independent of projection jitter and reverse-Z encoding");
        constexpr auto maximum = std::numeric_limits<std::uint32_t>::max();
        const float huge = std::numeric_limits<float>::max();
        expect(nane::coarse_depth_key({{0, 0, -huge}, {0, 0, 0}}, vp) == maximum,
               "huge finite distances saturate before unsigned conversion");
        auto huge_projection = vp;
        huge_projection[2][3] = -huge;
        expect(nane::coarse_depth_key({{0, 0, -huge}, {0, 0, 0}}, huge_projection) == maximum,
               "finite float products do not overflow intermediate depth arithmetic");
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float infinity = std::numeric_limits<float>::infinity();
        auto invalid_projection = vp;
        invalid_projection[3][3] = nan;
        expect(nane::coarse_depth_key({{nan, 0, -17}, {1, 1, 1}}, vp) == maximum &&
                   nane::coarse_depth_key({{0, 0, -17}, {infinity, 1, 1}}, vp) == maximum &&
                   nane::coarse_depth_key({{0, 0, -17}, {-1, 1, 1}}, vp) == maximum &&
                   nane::coarse_depth_key(exact, invalid_projection) == maximum,
               "nonfinite inputs and invalid extents sort last without undefined conversion");
        const nane::Bounds same_bucket{{0, 0, -20}, {1, 1, 1}};
        const auto earlier_source = std::pair{nane::coarse_depth_key(same_bucket, vp), 3U};
        const auto later_source = std::pair{nane::coarse_depth_key(exact, vp), 8U};
        expect(earlier_source < later_source && !(later_source < earlier_source),
               "equal depth buckets retain deterministic source-index order");
    }
    {
        using Pattern = nane::LodFadePattern;
        expect(nane::CliOptions{}.lod_fade == Pattern::off &&
                   nane::CliOptions{}.lod_fade_seconds == 0.25F,
               "model LOD fade defaults to off and a quarter second");
        const std::array patterns{Pattern::off, Pattern::bayer4, Pattern::bayer8};
        const std::array<const char*, 3> tokens{"off", "bayer4", "bayer8"};
        for (std::size_t i = 0; i < patterns.size(); ++i) {
            const char* args[]{"nane", "--lod-fade", tokens[i]};
            const auto parsed = nane::parse_cli_options(3, args);
            const auto inline_argument = std::string{"--lod-fade="} + tokens[i];
            const char* inline_args[]{"nane", inline_argument.c_str()};
            const auto inline_parsed = nane::parse_cli_options(2, inline_args);
            expect(parsed && inline_parsed && parsed.options.lod_fade == patterns[i] &&
                       inline_parsed.options.lod_fade == patterns[i] &&
                       nane::to_token(patterns[i]) == tokens[i] &&
                       nane::parse_lod_fade_pattern(tokens[i]) == patterns[i],
                   "model LOD fade tokens and both CLI spellings parse");
        }
        for (const char* bad : {"", "on", "auto", "blue-noise", "Bayer4", "BAYER8",
                                "bayer4 ", " bayer8", "1"}) {
            const char* args[]{"nane", "--lod-fade", bad};
            const auto inline_argument = std::string{"--lod-fade="} + bad;
            const char* inline_args[]{"nane", inline_argument.c_str()};
            expect(!nane::parse_cli_options(3, args) && !nane::parse_cli_options(2, inline_args) &&
                       !nane::parse_lod_fade_pattern(bad),
                   "model LOD fade rejects unsupported tokens without normalization");
        }
        const std::array<const char*, 4> durations{"0.05", ".25", "0.75", "2"};
        const std::array values{0.05F, 0.25F, 0.75F, 2.0F};
        for (std::size_t i = 0; i < durations.size(); ++i) {
            const char* args[]{"nane", "--lod-fade-seconds", durations[i]};
            const auto parsed = nane::parse_cli_options(3, args);
            const auto inline_argument = std::string{"--lod-fade-seconds="} + durations[i];
            const char* inline_args[]{"nane", inline_argument.c_str()};
            const auto inline_parsed = nane::parse_cli_options(2, inline_args);
            expect(parsed && inline_parsed && parsed.options.lod_fade_seconds == values[i] &&
                       inline_parsed.options.lod_fade_seconds == values[i] &&
                       parsed.options.lod_fade == Pattern::off,
                   "LOD fade duration accepts inclusive bounds and preserves the selected pattern");
        }
        for (const char* bad : {"", "nan", "NaN", "inf", "-inf", "1e100", "0", "-1",
                                "0.0499999999", "2.0000000001", "true", "null", "[1]",
                                "x", "0.5x", " 0.5", "0.5 ", "+0.5"}) {
            const char* args[]{"nane", "--lod-fade-seconds", bad};
            const auto inline_argument = std::string{"--lod-fade-seconds="} + bad;
            const char* inline_args[]{"nane", inline_argument.c_str()};
            expect(!nane::parse_cli_options(3, args) && !nane::parse_cli_options(2, inline_args),
                   "LOD fade duration rejects invalid or out-of-range doubles before float conversion");
        }
        for (const char* option : {"--lod-fade", "--lod-fade-seconds"}) {
            const char* missing[]{"nane", option};
            const char* next_option[]{"nane", option, "--aa=off"};
            expect(!nane::parse_cli_options(2, missing) && !nane::parse_cli_options(3, next_option),
                   "model LOD fade rejects missing arguments");
        }
        const char* reset[]{"nane", "--lod-fade=bayer8", "--lod-fade-seconds=0.75", "--lod-fade=off"};
        const auto disabled = nane::parse_cli_options(4, reset);
        expect(disabled && disabled.options.lod_fade == Pattern::off &&
                   disabled.options.lod_fade_seconds == 0.75F,
               "explicit fade off preserves the configured duration");
        expect(nane::to_token(static_cast<Pattern>(255)) == "unknown",
               "unknown model LOD fade enum has no valid token");
        const auto usage = nane::cli_usage("nane");
        expect(usage.find("--lod-fade PATTERN") != std::string::npos &&
                   usage.find("--lod-fade-seconds SEC") != std::string::npos,
               "CLI help documents both model LOD fade controls");
        nane::BenchmarkResult result;
        expect(result.lod_fade_requested == "off" && result.lod_fade_actual == "off" &&
                   result.lod_fade_seconds_requested == 0.25F &&
                   result.lod_fade_seconds_actual == 0.25F,
               "benchmark model LOD fade defaults are explicit");
        result.lod_fade_requested = "bayer8";
        result.lod_fade_seconds_requested = 0.75F;
        result.lod_fade_seconds_actual = 1.5F;
        const auto json = nlohmann::json::parse(nane::benchmark_result_to_json(result));
        expect(json.at("lod_fade_requested") == "bayer8" && json.at("lod_fade_actual") == "off" &&
                   json.at("lod_fade_seconds_requested") == 0.75 &&
                   json.at("lod_fade_seconds_actual") == 1.5,
               "benchmark keeps requested and actual LOD fade policy and duration independent");
    }
    {
        using Prepass = nane::DepthPrepass;
        expect(nane::CliOptions{}.depth_prepass == Prepass::automatic,
               "depth prepass follows scene content by default");
        expect(!nane::dense_foliage_prepass(10, false) && nane::dense_foliage_prepass(1024, false) &&
                   !nane::dense_foliage_prepass(20000, true),
               "dense masked foliage benefits from depth rejection outside MSAA");
        const std::array modes{Prepass::off, Prepass::partial, Prepass::full, Prepass::automatic};
        const std::array<const char*, 4> tokens{"off", "partial", "full", "auto"};
        for (std::size_t i = 0; i < modes.size(); ++i) {
            const char* args[]{"nane", "--depth-prepass", tokens[i]};
            const auto parsed = nane::parse_cli_options(3, args);
            const auto inline_argument = std::string{"--depth-prepass="} + tokens[i];
            const char* inline_args[]{"nane", inline_argument.c_str()};
            const auto inline_parsed = nane::parse_cli_options(2, inline_args);
            expect(parsed && parsed.options.depth_prepass == modes[i] &&
                       inline_parsed && inline_parsed.options.depth_prepass == modes[i] &&
                       nane::to_token(modes[i]) == tokens[i] &&
                       nane::parse_depth_prepass(tokens[i]) == modes[i],
                   "depth prepass tokens and both CLI spellings parse");
        }
        for (const char* bad : {"", "on", "Auto", "Partial", "FULL", "partial ", " full", "1"}) {
            const char* args[]{"nane", "--depth-prepass", bad};
            const auto inline_argument = std::string{"--depth-prepass="} + bad;
            const char* inline_args[]{"nane", inline_argument.c_str()};
            expect(!nane::parse_cli_options(3, args) &&
                       !nane::parse_cli_options(2, inline_args) && !nane::parse_depth_prepass(bad),
                   "unknown depth prepass tokens are rejected strictly");
        }
        const char* missing[]{"nane", "--depth-prepass"};
        const char* next_option[]{"nane", "--depth-prepass", "--aa=off"};
        expect(!nane::parse_cli_options(2, missing) && !nane::parse_cli_options(3, next_option),
               "missing depth prepass mode is rejected");
        const char* reset[]{"nane", "--depth-prepass=full", "--depth-prepass=off"};
        const auto disabled = nane::parse_cli_options(3, reset);
        expect(disabled && disabled.options.depth_prepass == Prepass::off,
               "explicit off resets a previously selected depth prepass");
        expect(nane::to_token(static_cast<Prepass>(255)) == "unknown",
               "unknown depth prepass enum has no valid token");
        expect(nane::cli_usage("nane").find("--depth-prepass") != std::string::npos,
               "CLI help documents depth prepass selection");
    }
    {
        using Fixture = nane::RenderFixture;
        expect(nane::CliOptions{}.render_fixture == Fixture::none,
               "procedural render fixture is disabled by default");
        expect(nane::to_token(Fixture::none) == "none" &&
                   nane::to_token(Fixture::cascade_cache) == "cascade-cache" &&
                   nane::to_token(Fixture::subsurface_profiles) == "subsurface-profiles" &&
                   nane::to_token(Fixture::light_swarm) == "light-swarm" &&
                   nane::to_token(Fixture::aa_wires) == "aa-wires" &&
                   nane::to_token(Fixture::motion_bars) == "motion-bars" &&
                   nane::parse_render_fixture("none") == Fixture::none &&
                   nane::parse_render_fixture("cascade-cache") == Fixture::cascade_cache &&
                   nane::parse_render_fixture("subsurface-profiles") == Fixture::subsurface_profiles &&
                   nane::parse_render_fixture("light-swarm") == Fixture::light_swarm &&
                   nane::parse_render_fixture("aa-wires") == Fixture::aa_wires &&
                   nane::parse_render_fixture("motion-bars") == Fixture::motion_bars,
                "render fixture tokens are stable");
        for (const auto fixture : {Fixture::overdraw_1, Fixture::overdraw_4, Fixture::overdraw_16}) {
            const auto token = nane::to_token(fixture);
            const char* args[]{"nane", "--render-fixture", token.data()};
            const auto option = nane::parse_cli_options(3, args);
            expect(option && option.options.render_fixture == fixture &&
                       nane::parse_render_fixture(token) == fixture,
                   "controlled overdraw fixture selects an exact layer count");
        }
        const char* selected[]{"nane", "--render-fixture", "cascade-cache"};
        const auto parsed = nane::parse_cli_options(3, selected);
        expect(parsed && parsed.options.render_fixture == Fixture::cascade_cache,
               "cascade fixture CLI selection parses");
        const char* disabled[]{"nane", "--render-fixture=cascade-cache", "--render-fixture=none"};
        const auto reset = nane::parse_cli_options(3, disabled);
        expect(reset && reset.options.render_fixture == Fixture::none,
               "explicit none resets a previously selected fixture");
        const char* missing[]{"nane", "--render-fixture"};
        expect(!nane::parse_cli_options(2, missing), "missing render fixture is rejected");
        for (const char* bad : {"", "cascade_cache", "Cascade-cache", "cascade-cache ",
                                "aa_wires", "AA-wires", "aa-wires ", "auto"}) {
            const char* args[]{"nane", "--render-fixture", bad};
            expect(!nane::parse_cli_options(3, args) && !nane::parse_render_fixture(bad),
                   "unknown render fixture tokens are rejected strictly");
        }
        for (const char* selector : {"--lighting-room", "--scene-count=128"}) {
            const char* first[]{"nane", "--render-fixture=cascade-cache", selector};
            const char* last[]{"nane", selector, "--render-fixture=cascade-cache"};
            const auto fixture_first = nane::parse_cli_options(3, first);
            const auto fixture_last = nane::parse_cli_options(3, last);
            expect(!fixture_first && !fixture_last &&
                       fixture_first.error.find("cannot be combined") != std::string::npos &&
                       fixture_last.error.find("cannot be combined") != std::string::npos,
                   "conflicting fixture scene selectors are rejected in both flag orders");
            const char* none[]{"nane", selector, "--render-fixture=none"};
            expect(static_cast<bool>(nane::parse_cli_options(3, none)),
                   "explicit none permits another scene selector");
        }
        const char* compatible[]{"nane", "--render-fixture=cascade-cache", "--camera-z=12",
                                 "--lighting=dynamic", "--animate-scene"};
        const auto configured = nane::parse_cli_options(5, compatible);
        expect(configured && configured.options.render_fixture == Fixture::cascade_cache &&
                   configured.options.camera_z_explicit && configured.options.lighting.dynamic &&
                   configured.options.animate_scene,
                "render fixture permits camera lighting and caster animation options");
        const char* swarm[]{"nane", "--render-fixture=light-swarm", "--local-light-count=4096",
                            "--light-swarm-layout=overlap"};
        const auto swarm_options = nane::parse_cli_options(4, swarm);
        expect(swarm_options && swarm_options.options.render_fixture == Fixture::light_swarm &&
                   swarm_options.options.local_light_count == nane::maximum_local_lights &&
                   swarm_options.options.light_swarm_layout == nane::LightSwarmLayout::overlap,
               "light swarm accepts bounded count and layout controls");
        for (const char* bad_count : {"4097", "-1", "1.5"}) {
            const char* args[]{"nane", "--render-fixture=light-swarm", "--local-light-count", bad_count};
            expect(!nane::parse_cli_options(4, args), "light swarm rejects invalid counts");
        }
        const char* unrelated[]{"nane", "--local-light-count=16"};
        expect(!nane::parse_cli_options(2, unrelated),
               "light swarm controls cannot be silently ignored by another scene");
        auto swarm_scene = nane::make_light_swarm_fixture(
            12.0F, 256U, nane::LightSwarmLayout::overlap);
        std::vector<nane::SceneGpuInstance> swarm_cubes;
        std::vector<nane::SceneModelInstance> swarm_models;
        std::vector<nane::ScenePunctualLight> swarm_lights;
        const auto swarm_view = swarm_scene.build_render_view(
            swarm_cubes, swarm_models, swarm_lights);
        expect(swarm_view.local_lights.size() == 256U && !swarm_view.local_lights_overflow &&
                   swarm_cubes.size() == 4U && swarm_view.sun_visible && swarm_view.sky_visible,
               "light swarm uses the regular bounded scene/render-view path");

        const char* aa_args[]{"nane", "--render-fixture=aa-wires"};
        const auto aa_options = nane::parse_cli_options(2, aa_args);
        expect(aa_options && aa_options.options.render_fixture == Fixture::aa_wires,
               "AA wire fixture is exposed through the strict renderer CLI");
        expect(nane::cli_usage("nane").find("aa-wires") != std::string::npos,
               "CLI help documents the AA wire quality fixture");
        auto aa_scene = nane::make_aa_wires_fixture(12.0F);
        std::vector<nane::SceneGpuInstance> aa_cubes;
        std::vector<nane::SceneModelInstance> aa_models;
        std::vector<nane::ScenePunctualLight> aa_lights;
        const auto aa_view = aa_scene.build_render_view(aa_cubes, aa_models, aa_lights);
        const bool all_unlit = std::ranges::all_of(
            aa_cubes, [](const nane::SceneGpuInstance& cube) {
                return cube.material.model == nane::MaterialModel::unlit;
            });
        std::vector<nane::SceneNodeRecord> aa_records;
        aa_scene.build_node_records(aa_records);
        const auto named = [&](const std::string_view name) {
            return std::ranges::any_of(aa_records, [&](const nane::SceneNodeRecord& record) {
                return record.value.name == name;
            });
        };
        expect(aa_view.cubes.size() == 17U && aa_scene.size() == 17U &&
                   aa_view.models.empty() && aa_view.local_lights.empty() &&
                   !aa_view.sun_visible && !aa_view.sky_visible && all_unlit &&
                   named("AA dark background") && named("AA red boundary") &&
                   named("AA green boundary") && named("AA far blue panel") &&
                   named("AA near cross horizontal") && named("AA near cross vertical") &&
                   named("AA black interior control") && named("AA grey interior control") &&
                   named("AA white interior control"),
               "AA wire fixture is deterministic, unlit, and contains edge and interior controls");

        const char* motion_args[]{"nane", "--render-fixture=motion-bars",
                                   "--animate-scene", "--motion-blur=all",
                                   "--motion-fixture-fps", "60"};
        const auto motion_options = nane::parse_cli_options(
            static_cast<int>(std::size(motion_args)), motion_args);
        expect(motion_options &&
                   motion_options.options.render_fixture == Fixture::motion_bars &&
                   motion_options.options.animate_scene &&
                   motion_options.options.motion_fixture_fps == 60U &&
                   motion_options.options.motion_blur.mode == nane::MotionBlurMode::all,
               "motion-bar fixture parses a deterministic simulation rate");
        const char* motion_30[]{"nane", "--render-fixture", "motion-bars",
                                "--animate-scene", "--motion-fixture-fps=30"};
        const char* motion_144[]{"nane", "--render-fixture", "motion-bars",
                                 "--animate-scene", "--motion-fixture-fps=144"};
        const char* motion_bad_rate[]{"nane", "--render-fixture", "motion-bars",
                                      "--animate-scene", "--motion-fixture-fps", "120"};
        const char* motion_wrong_fixture[]{"nane", "--render-fixture", "aa-wires",
                                           "--animate-scene", "--motion-fixture-fps", "60"};
        const char* motion_not_animated[]{"nane", "--render-fixture", "motion-bars",
                                          "--motion-fixture-fps", "60"};
        expect(nane::parse_cli_options(static_cast<int>(std::size(motion_30)), motion_30) &&
                   nane::parse_cli_options(static_cast<int>(std::size(motion_144)), motion_144) &&
                   !nane::parse_cli_options(
                       static_cast<int>(std::size(motion_bad_rate)), motion_bad_rate) &&
                   !nane::parse_cli_options(
                       static_cast<int>(std::size(motion_wrong_fixture)), motion_wrong_fixture) &&
                   !nane::parse_cli_options(
                       static_cast<int>(std::size(motion_not_animated)), motion_not_animated) &&
                   nane::CliOptions{}.motion_fixture_fps == 0U &&
                   nane::cli_usage("nane").find("--motion-fixture-fps") != std::string::npos,
               "fixed motion fixture rate is bounded and fixture-local");
        auto motion_scene = nane::make_motion_bars_fixture(12.0F);
        std::vector<nane::SceneGpuInstance> motion_cubes;
        std::vector<nane::SceneModelInstance> motion_models;
        std::vector<nane::ScenePunctualLight> motion_lights;
        const auto motion_view = motion_scene.build_render_view(
            motion_cubes, motion_models, motion_lights);
        const bool motion_unlit = std::ranges::all_of(
            motion_cubes, [](const nane::SceneGpuInstance& cube) {
                return cube.material.model == nane::MaterialModel::unlit;
            });
        expect(motion_view.cubes.size() == 6U &&
                   motion_scene.size() == 6U && motion_unlit &&
                   motion_view.models.empty() && motion_view.local_lights.empty() &&
                   !motion_view.sun_visible && !motion_view.sky_visible,
               "motion fixture has counter-moving bars, depth markers, and no lighting noise");
    }
    {
        using Mode = nane::SubsurfaceMode;
        using Profile = nane::SubsurfaceProfile;
        const char* enabled[]{"nane", "--subsurface=full",
                              "--render-fixture", "subsurface-profiles"};
        const auto parsed = nane::parse_cli_options(4, enabled);
        expect(parsed && parsed.options.subsurface == Mode::full_resolution &&
                   parsed.options.render_fixture == nane::RenderFixture::subsurface_profiles,
               "SSS mode and procedural profile fixture parse together");
        const char* invalid[]{"nane", "--subsurface", "half"};
        expect(!nane::parse_cli_options(3, invalid) &&
                   nane::CliOptions{}.subsurface == Mode::off &&
                   nane::cli_usage("nane").find("--subsurface") != std::string::npos,
               "SSS stays default-off and rejects unsupported modes");
        for (const auto profile : {
                 Profile::narrow, Profile::medium, Profile::wide, Profile::foliage}) {
            for (const float strength : {0.0F, 0.5F, 0.78F, 1.0F}) {
                const float packed = nane::pack_subsurface_control(profile, strength);
                expect(packed <= 2048.0F &&
                           nane::unpack_subsurface_profile(packed) == profile &&
                           close_to(nane::unpack_subsurface_strength(packed),
                                    std::round(strength * 255.0F) / 255.0F, 0.000001),
                       "FP16-safe SSS control round-trips profile and quantized strength");
            }
        }
        const auto narrow = nane::subsurface_profile_parameters(Profile::narrow);
        const auto medium = nane::subsurface_profile_parameters(Profile::medium);
        const auto wide = nane::subsurface_profile_parameters(Profile::wide);
        const auto foliage = nane::subsurface_profile_parameters(Profile::foliage);
        expect(narrow.scatter_distance[0] < medium.scatter_distance[0] &&
                   medium.scatter_distance[0] < wide.scatter_distance[0] &&
                   wide.scatter_distance[0] > wide.scatter_distance[1] &&
                   wide.scatter_distance[1] > wide.scatter_distance[2],
               "reference SSS profiles widen monotonically and scatter red furthest");
        expect(nane::to_token(Profile::foliage) == "foliage" &&
                   nane::parse_subsurface_profile("foliage") == Profile::foliage &&
                   foliage.scatter_distance[1] > foliage.scatter_distance[0] &&
                   foliage.scatter_distance[0] > foliage.scatter_distance[2],
               "foliage SSS profile parses cleanly and scatters chlorophyll green furthest");
        nane::CliOptions msaa_defaults{};
        msaa_defaults.anti_aliasing.method = nane::AntiAliasingMethod::msaa4x;
        expect(nane::resolve_scene_subsurface(nane::CliOptions{}, Mode::full_resolution) ==
                   Mode::full_resolution &&
                   nane::resolve_scene_subsurface(msaa_defaults, Mode::full_resolution) ==
                   Mode::off &&
                   nane::resolve_scene_subsurface(parsed.options, Mode::off) ==
                   Mode::full_resolution,
               "scene subsurface resolves authored mode, CLI override, and MSAA fallback");
    }
    {
        using Mode = nane::MotionBlurMode;
        const char* enabled[]{
            "nane", "--motion-blur", "all",
            "--motion-blur-quality=low",
            "--motion-blur-shutter", "trailing",
            "--motion-blur-angle=270",
            "--motion-blur-radius", "24",
            "--motion-blur-camera-fade-start=25",
            "--motion-blur-camera-fade-end", "100",
            "--aa", "smaa",
        };
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(enabled)), enabled);
        expect(parsed && parsed.options.motion_blur.mode == Mode::all &&
                   parsed.options.motion_blur.quality ==
                       nane::MotionBlurQuality::low &&
                   parsed.options.motion_blur.shutter ==
                       nane::MotionBlurShutter::trailing &&
                   parsed.options.motion_blur.shutter_angle_degrees == 270.0F &&
                   parsed.options.motion_blur.maximum_radius_pixels == 24.0F &&
                   parsed.options.motion_blur.camera_fade_start == 25.0F &&
                   parsed.options.motion_blur.camera_fade_end == 100.0F,
               "motion blur parses bounded quality, shutter and camera controls");
        expect(nane::CliOptions{}.motion_blur.mode == Mode::off &&
                   nane::cli_usage("nane").find("--motion-blur") != std::string::npos,
               "motion blur stays default-off and is documented by CLI usage");

        const char* msaa[]{"nane", "--aa", "msaa4x", "--motion-blur", "all"};
        const char* t2x[]{"nane", "--aa", "smaa", "--smaa-mode", "t2x",
                           "--motion-blur", "camera"};
        const char* scaled_fsr[]{"nane", "--aa", "fsr3", "--fsr-quality", "quality",
                                  "--motion-blur", "objects"};
        const char* native_fsr[]{"nane", "--aa", "fsr3", "--fsr-quality", "native-aa",
                                  "--motion-blur", "objects"};
        const char* bad_radius[]{"nane", "--motion-blur-radius", "65"};
        const char* bad_fade[]{"nane", "--motion-blur-camera-fade-start", "100",
                                "--motion-blur-camera-fade-end", "25"};
        expect(!nane::parse_cli_options(static_cast<int>(std::size(msaa)), msaa) &&
                   !nane::parse_cli_options(static_cast<int>(std::size(t2x)), t2x) &&
                   !nane::parse_cli_options(
                       static_cast<int>(std::size(scaled_fsr)), scaled_fsr) &&
                   nane::parse_cli_options(
                       static_cast<int>(std::size(native_fsr)), native_fsr) &&
                   !nane::parse_cli_options(
                       static_cast<int>(std::size(bad_radius)), bad_radius) &&
                   !nane::parse_cli_options(
                       static_cast<int>(std::size(bad_fade)), bad_fade),
               "motion blur rejects unsupported AA contracts and invalid bounds");
    }
    {
        using Depth = nane::ShadowDepthFormat;
        const std::array formats{Depth::automatic, Depth::d32, Depth::d16};
        const std::array<const char*, 3> tokens{"auto", "d32", "d16"};
        for (std::size_t i = 0; i < formats.size(); ++i) {
            const char* args[]{"nane", "--shadow-depth", tokens[i]};
            const auto parsed = nane::parse_cli_options(3, args);
            expect(parsed && parsed.options.lighting.shadow_depth == formats[i] &&
                       parsed.options.lighting_overrides.shadow_depth &&
                       nane::to_token(formats[i]) == tokens[i] &&
                       nane::parse_shadow_depth_format(tokens[i]) == formats[i],
                   "shadow depth tokens and startup CLI profiles parse");
            auto settings = nane::LightingSettings{};
            settings.shadow_depth = formats[i];
            expect(nane::valid_lighting_settings(settings), "known shadow depth profile is valid");
        }
        for (const char* bad : {"", "D16", "d24", "automatic", "16", "d32 "}) {
            const char* args[]{"nane", "--shadow-depth", bad};
            expect(!nane::parse_cli_options(3, args) && !nane::parse_shadow_depth_format(bad),
                   "unknown shadow depth profile is rejected strictly");
        }
        const char* missing[]{"nane", "--shadow-depth"};
        expect(!nane::parse_cli_options(2, missing), "missing shadow depth profile is rejected");
        auto authored = nane::LightingSettings{};
        authored.shadow_depth = Depth::d16;
        const nane::CliOptions defaults{};
        expect(defaults.lighting.shadow_depth == Depth::automatic &&
                   !defaults.lighting_overrides.shadow_depth &&
                   nane::resolve_scene_lighting(defaults, authored).shadow_depth == Depth::d16,
               "omitted CLI shadow depth preserves the authored startup profile");
        const char* automatic[]{"nane", "--shadow-depth=auto"};
        const auto override_auto = nane::parse_cli_options(2, automatic);
        expect(override_auto &&
                   nane::resolve_scene_lighting(override_auto.options, authored).shadow_depth == Depth::automatic,
               "explicit auto shadow depth overrides an authored d16 profile");
        authored.shadow_depth = static_cast<Depth>(255);
        expect(!nane::valid_lighting_settings(authored), "unknown shadow depth enum is invalid");
    }
    {
        const char* args[]{"nane", "--shadow-cache", "cascade"};
        const auto parsed = nane::parse_cli_options(3, args);
        expect(parsed && parsed.options.lighting.cascade_cache,
               "independent shadow cascade cache CLI");
        auto authored = nane::LightingSettings{};
        authored.cascade_cache = false;
        expect(nane::resolve_scene_lighting(parsed.options, authored).cascade_cache,
               "explicit cascade cache overrides authored settings");
        const char* invalid[]{"nane", "--shadow-cache", "on"};
        expect(!nane::parse_cli_options(3, invalid), "unknown shadow cache policy rejected");
    }
    {
        expect(nane::LightingSettings{}.background_gi &&
                   nane::LightingSettings{}.background_clouds &&
                   nane::LightingSettings{}.background_snow,
               "background compute GI, clouds and snow default on");
        const char* off_args[]{"nane", "--bg-gi", "off", "--bg-clouds", "off", "--bg-snow", "off"};
        const auto parsed_off = nane::parse_cli_options(7, off_args);
        expect(parsed_off && !parsed_off.options.lighting.background_gi &&
                   !parsed_off.options.lighting.background_clouds &&
                   !parsed_off.options.lighting.background_snow,
               "--bg-gi/--bg-clouds/--bg-snow off parse");
        auto authored = nane::LightingSettings{};
        authored.background_gi = authored.background_clouds = authored.background_snow = true;
        const auto resolved_off = nane::resolve_scene_lighting(parsed_off.options, authored);
        expect(!resolved_off.background_gi && !resolved_off.background_clouds &&
                   !resolved_off.background_snow,
               "explicit --bg-* off overrides authored settings");
        const char* on_args[]{"nane", "--bg-gi", "on", "--bg-clouds", "on", "--bg-snow", "on"};
        const auto parsed_on = nane::parse_cli_options(7, on_args);
        authored.background_gi = authored.background_clouds = authored.background_snow = false;
        const auto resolved_on = nane::resolve_scene_lighting(parsed_on.options, authored);
        expect(parsed_on && resolved_on.background_gi && resolved_on.background_clouds &&
                   resolved_on.background_snow,
               "explicit --bg-* on overrides authored settings");
        const char* bad_gi[]{"nane", "--bg-gi", "auto"};
        const char* bad_clouds[]{"nane", "--bg-clouds", "auto"};
        const char* bad_snow[]{"nane", "--bg-snow", "auto"};
        expect(!nane::parse_cli_options(3, bad_gi) && !nane::parse_cli_options(3, bad_clouds) &&
                   !nane::parse_cli_options(3, bad_snow),
               "unknown --bg-* values rejected");
    }
    {
        const char* mapper_args[]{"nane", "--tone-mapper", "gt7"};
        const auto parsed = nane::parse_cli_options(3, mapper_args);
        expect(parsed && parsed.options.tone_mapper == nane::ToneMapper::gt7,
               "GT7 tone mapper CLI parses");
        const char* invalid_args[]{"nane", "--tone-mapper", "GT7"};
        expect(!nane::parse_cli_options(3, invalid_args), "unknown tone mapper rejected");
        const char* missing_args[]{"nane", "--tone-mapper"};
        expect(!nane::parse_cli_options(2, missing_args), "missing tone mapper rejected");
        expect(nane::CliOptions{}.tone_mapper == nane::ToneMapper::reinhard,
               "Reinhard baseline remains default");
        expect(nane::resolve_scene_tone_mapper(nane::CliOptions{}, nane::ToneMapper::gt7) ==
                   nane::ToneMapper::gt7 &&
                   nane::resolve_scene_tone_mapper(parsed.options, nane::ToneMapper::reinhard) ==
                       nane::ToneMapper::gt7,
               "authored tone mapper is used unless CLI explicitly overrides it");
    }
    {
        const char* arguments[]{
            "nane", "--exposure=auto", "--exposure-metering", "center",
            "--exposure-ev", "1.5", "--exposure-min-ev=-8", "--exposure-max-ev", "6",
            "--exposure-low-percent", "0.03", "--exposure-high-percent=.97",
            "--exposure-brighten-seconds", "1.25", "--exposure-darken-seconds=.2",
            "--grading", "tetrahedral", "--grading-lut-size=64",
        };
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(arguments)), arguments);
        expect(parsed && parsed.options.exposure.mode == nane::ExposureMode::automatic &&
                   parsed.options.exposure.metering == nane::ExposureMetering::center &&
                   parsed.options.exposure.compensation_ev == 1.5F &&
                   parsed.options.exposure.minimum_ev == -8.0F &&
                   parsed.options.exposure.maximum_ev == 6.0F &&
                   parsed.options.exposure.low_percentile == 0.03F &&
                   parsed.options.exposure.high_percentile == 0.97F &&
                   parsed.options.exposure.brighten_seconds == 1.25F &&
                   parsed.options.exposure.darken_seconds == 0.2F &&
                   parsed.options.color_grading == nane::ColorGrading::tetrahedral &&
                   parsed.options.color_grading_lut_size == nane::ColorGradingLutSize::size_64,
               "display-mapping CLI parses a complete auto-exposure and LUT configuration");
        const char* invalid_range[]{"nane", "--exposure-low-percent=.98", "--exposure-high-percent=.02"};
        const char* invalid_number[]{"nane", "--exposure-ev", "nan"};
        const char* invalid_grading[]{"nane", "--grading", "tetra"};
        const char* invalid_size[]{"nane", "--grading-lut-size", "16"};
        expect(!nane::parse_cli_options(3, invalid_range) &&
                   !nane::parse_cli_options(3, invalid_number) &&
                   !nane::parse_cli_options(3, invalid_grading) &&
                   !nane::parse_cli_options(3, invalid_size),
               "display-mapping CLI rejects invalid ranges, non-finite values and unknown LUT modes");
        expect(nane::CliOptions{}.exposure.mode == nane::ExposureMode::fixed &&
                   nane::CliOptions{}.color_grading == nane::ColorGrading::off,
               "fixed exposure and disabled grading preserve the baseline defaults");
    }
    {
        const auto reversed = nane::camera_projection(16.0F / 9.0F);
        const auto conventional = glm::perspectiveRH_ZO(
            glm::radians(nane::camera_vertical_fov), 16.0F / 9.0F,
            nane::camera_near, nane::camera_far);
        const auto depth = [](const glm::mat4& matrix, float distance) {
            const auto clip = matrix * glm::vec4(0, 0, -distance, 1);
            return clip.z / clip.w;
        };
        expect(close_to(depth(reversed, nane::camera_near), 1, 1e-6) &&
                   close_to(depth(reversed, nane::camera_far), 0, 1e-7),
               "reverse-Z maps near to one and far to zero");
        float previous = 1.0F;
        for (float distance : {0.2F, 1.0F, 10.0F, 100.0F, 400.0F, 500.0F, 2'000.0F, 4'999.0F}) {
            const float value = depth(reversed, distance);
            expect(value > 0 && value < previous, "reverse-Z is monotonic");
            previous = value;
        }
        const auto quantization_step = [&](const glm::mat4& matrix, float toward) {
            const auto value = depth(matrix, 400.0F);
            const auto adjacent = std::nextafter(value, toward);
            const auto decode = [&](float encoded) {
                return double(matrix[3][2]) / (double(encoded) + double(matrix[2][2]));
            };
            return std::abs(decode(value) - decode(adjacent));
        };
        const double ordinary_step = quantization_step(conventional, 0.0F);
        const double reversed_step = quantization_step(reversed, 1.0F);
        expect(reversed_step < ordinary_step * 0.001,
               "float reverse-Z improves representable distance spacing at 400m");
        std::cout << "D32 depth spacing at 400m: conventional=" << ordinary_step
                  << "m reverse=" << reversed_step << "m\n";
        const auto clip = reversed * glm::vec4(0.7F, 0.2F, -400.0F, 1.0F);
        auto world = glm::inverse(reversed) * (clip / clip.w);
        world /= world.w;
        expect(close_to(world.z, -400.0F, 0.001) && close_to(world.x, 0.7F, 1e-5),
               "reverse-Z inverse projection preserves distant reconstruction");
    }
    {
        nane::BenchmarkFrameSamples samples;
        samples.prepare(10'000U);
        for (std::size_t index = 0; index < 10'000U; ++index) {
            samples.record(index < 100U ? 100.0 : 1.0);
        }
        expect(samples.complete() && samples.size() == 10'000U,
               "full benchmark sample interval retained");
        expect(close_to(samples.one_percent_low_fps(), 10.0, 0.001),
               "early hitches survive past the rolling window");
        samples.record(1.0);
        expect(!samples.complete() && samples.size() == 10'000U &&
                   samples.one_percent_low_fps() == 0.0,
               "sample overflow invalidates instead of truncating percentile");
        samples.prepare(4U);
        samples.record(2.0);
        samples.record(4.0);
        expect(samples.complete() && samples.size() == 2U &&
                   close_to(samples.one_percent_low_fps(), 250.0, 0.001),
               "sample reset and sub-100-frame percentile");
        samples.record(std::numeric_limits<double>::quiet_NaN());
        expect(!samples.complete(), "invalid benchmark sample is rejected");
    }
    {
        constexpr std::uint32_t width = 1920U;
        constexpr std::uint32_t height = 1080U;
        const auto scale = nane::ndc_motion_to_pixel_scale(width, height);
        // A quarter-width and half-height move in pixels corresponds to
        // NDC deltas 0.5 and 1.0, not UV deltas of those sizes.
        expect(close_to(0.5F * scale.x, 480.0, 0.001) &&
                   close_to(1.0F * scale.y, 540.0, 0.001),
               "FSR motion vectors convert from NDC to pixels");
        const nane::TemporalOffset jitter{0.25F, -0.375F};
        auto projection = nane::camera_projection(float(width) / float(height));
        projection[1][1] *= -1.0F;
        const glm::vec4 point{0.7F, 0.2F, -5.0F, 1.0F};
        const glm::vec4 before = projection * point;
        const auto offset = nane::vulkan_projection_jitter(jitter, width, height);
        projection[2][0] += offset.x;
        projection[2][1] += offset.y;
        const glm::vec4 after = projection * point;
        const auto expected_pixels = nane::vulkan_pixel_jitter(jitter);
        expect(close_to((after.x / after.w - before.x / before.w) * scale.x,
                        expected_pixels.x, 0.0001) &&
                   close_to((after.y / after.w - before.y / before.w) * scale.y,
                            expected_pixels.y, 0.0001),
               "FSR jitter matches actual Vulkan viewport pixel displacement");
    }
    {
        {
            const char *lighting_args[]{"nane",   "--lighting",    "dynamic", "--gi",
                                        "voxel", "--time-of-day", "0",       "--day-cycle",
                                        "off",   "--day-length",  "120",     "--gi-triangle-budget",
                                        "1024"};
            const auto parsed =
                nane::parse_cli_options(static_cast<int>(std::size(lighting_args)), lighting_args);
            expect(static_cast<bool>(parsed) && parsed.options.lighting.hour == 0 &&
                       !parsed.options.lighting.cycle &&
                       parsed.options.lighting.triangle_budget == 1024,
                   "dynamic lighting CLI controls parse");
            for (const char *bad :
                 {"24", "-1", "nan", "inf", "9999999999999999999999999999999999999"}) {
                const char *args[]{"nane", "--time-of-day", bad};
                expect(!nane::parse_cli_options(3, args), "invalid day hour rejected");
            }
            for (const char *bad : {"1023", "262145", "1024.5", "nan", "-1"}) {
                const char *args[]{"nane", "--gi-triangle-budget", bad};
                expect(!nane::parse_cli_options(3, args),
                       "invalid geometry budget rejected before cast");
            }
            for (const char *size : {"1024", "2048", "4096", "8192"}) {
                const char *args[]{"nane", "--shadow-resolution", size};
                const auto shadow = nane::parse_cli_options(3, args);
                expect(static_cast<bool>(shadow) &&
                           shadow.options.lighting.shadow_resolution == std::strtoul(size, nullptr, 10),
                       "shadow atlas resolution parses without losing the requested size");
            }
            for (const char *bad : {"0", "512", "1023", "2049", "16384", "2048.5",
                                    "-1", "nan", "4294967296"}) {
                const char *args[]{"nane", "--shadow-resolution", bad};
                expect(!nane::parse_cli_options(3, args), "invalid shadow resolution rejected");
            }
        }
        const char *arguments[]{"nane"};
        const auto parsed =
            nane::parse_cli_options(static_cast<int>(std::size(arguments)), arguments);
        expect(
            static_cast<bool>(parsed) &&
                parsed.options.width == 1920 &&
                parsed.options.height == 1080,
            "default drawable resolution is Full HD");
    }

    {
        nane::PbrMaterial material{
            .base_color = glm::vec4(
                -1.0F,
                0.4F,
                2.0F,
                std::numeric_limits<float>::quiet_NaN()),
            .metallic = 4.0F,
            .roughness = 0.0F,
            .ambient_occlusion = -2.0F,
            .reserved = 7.0F,
        };
        material = nane::sanitize_pbr_material(material);
        expect(
            material.base_color ==
                    glm::vec4(0.0F, 0.4F, 1.0F, 1.0F) &&
                material.metallic == 1.0F &&
                material.roughness ==
                    nane::minimum_pbr_roughness &&
                material.ambient_occlusion == 0.0F &&
                material.reserved == 0.0F,
            "PBR material factors are finite and bounded");
    }

    {
        const char* arguments[]{
            "nane",
            "--benchmark",
            "--width=1920",
            "--height",
            "1080",
            "--instances",
            "10000",
            "--present",
            "immediate",
            "--aa",
            "fsr3",
            "--fsr-quality=balanced",
            "--smaa-quality",
            "ultra",
            "--no-validation",
        };
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(arguments)), arguments);
        expect(static_cast<bool>(parsed), "valid CLI parses");
        expect(parsed.options.benchmark, "benchmark flag");
        expect(parsed.options.width == 1920, "width value");
        expect(parsed.options.height == 1080, "height value");
        expect(parsed.options.instances == 10'000, "instance value");
        expect(
            parsed.options.initial_mode == nane::RunMode::instancing,
            "instances infer instancing mode");
        expect(
            parsed.options.present == nane::PresentPreference::immediate,
            "present preference");
        expect(
            parsed.options.anti_aliasing.method ==
                    nane::AntiAliasingMethod::fsr3 &&
                parsed.options.anti_aliasing.fsr3_quality ==
                    nane::Fsr3Quality::balanced &&
                parsed.options.anti_aliasing.smaa_quality ==
                    nane::SmaaQuality::ultra,
            "anti-aliasing CLI values");
        expect(!parsed.options.validation, "no-validation flag");
    }

    {
        const char* auto_args[]{"nane","--impostor-type","per_model","--impostor-quality","auto"};
        const auto adaptive = nane::parse_cli_options(5, auto_args);
        expect(adaptive && adaptive.options.impostor_type == nane::ImpostorType::per_model &&
            adaptive.options.impostor_quality == nane::ImpostorQuality::automatic,"per-model automatic quality CLI");
        const char* bad_quality[]{"nane","--impostor-quality","extreme"};
        expect(!nane::parse_cli_options(3, bad_quality),"unknown impostor quality rejected");
        const char* card_args[]{"nane","--impostor-type","octahedral","--impostor-debug","weights"};
        const auto card_cli = nane::parse_cli_options(5,card_args);
        expect(card_cli && card_cli.options.impostor_type == nane::ImpostorType::octahedral &&
            card_cli.options.impostor_debug == nane::ImpostorDebug::weights, "card type and debug CLI");
        const char* arguments[]{"nane", "--mcp-stdio", "--no-audio"};
        expect(!nane::parse_cli_options(1, arguments).options.no_audio,
               "normal launches keep hardware audio enabled");
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(arguments)), arguments);
        expect(parsed.options.no_audio, "silent runtime flag");
        expect(
            static_cast<bool>(parsed) && parsed.options.mcp_stdio,
            "MCP stdio flag");
    }

    {
        const char* arguments[]{"nane", "--width", "0"};
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(arguments)), arguments);
        expect(!static_cast<bool>(parsed), "zero width is rejected");
    }

    {
        const char* arguments[]{"nane", "--aa", "txaa"};
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(arguments)), arguments);
        expect(
            !static_cast<bool>(parsed),
            "unknown anti-aliasing method is rejected");
    }

    {
        const char* two_arguments[]{"nane", "--aa", "msaa2x"};
        const char* four_arguments[]{"nane", "--aa=msaa4x"};
        const auto two = nane::parse_cli_options(
            static_cast<int>(std::size(two_arguments)), two_arguments);
        const auto four = nane::parse_cli_options(
            static_cast<int>(std::size(four_arguments)), four_arguments);
        expect(two && four &&
                   two.options.anti_aliasing.method == nane::AntiAliasingMethod::msaa2x &&
                   four.options.anti_aliasing.method == nane::AntiAliasingMethod::msaa4x &&
                   nane::to_token(nane::AntiAliasingMethod::msaa2x) == "msaa2x" &&
                   nane::to_token(nane::AntiAliasingMethod::msaa4x) == "msaa4x" &&
                   nane::anti_aliasing_sample_count(nane::AntiAliasingMethod::off) == 1U &&
                   nane::anti_aliasing_sample_count(nane::AntiAliasingMethod::msaa2x) == 2U &&
                   nane::anti_aliasing_sample_count(nane::AntiAliasingMethod::msaa4x) == 4U,
               "forward MSAA CLI tokens and sample counts are stable");
        for (const char* bad : {"msaa", "2", "8x", "MSAA2X", "msaa2x ", " msaa4x"}) {
            const char* args[]{"nane", "--aa", bad};
            expect(!nane::parse_cli_options(3, args),
                   "unknown MSAA tokens are rejected strictly");
        }
        const char* incompatible[]{
            "nane", "--aa=msaa4x", "--subsurface=full"};
        const auto rejected = nane::parse_cli_options(3, incompatible);
        expect(!rejected && rejected.error.find("MSAA") != std::string::npos,
               "startup rejects MSAA with packed full-resolution SSS");
    }
    {
        const char* t2x_arguments[]{
            "nane", "--aa", "smaa", "--smaa-mode", "t2x"};
        const char* x1_arguments[]{
            "nane", "--aa=smaa", "--smaa-mode=1x"};
        const auto t2x = nane::parse_cli_options(
            static_cast<int>(std::size(t2x_arguments)), t2x_arguments);
        const auto x1 = nane::parse_cli_options(
            static_cast<int>(std::size(x1_arguments)), x1_arguments);
        expect(t2x && x1 &&
                   t2x.options.anti_aliasing.method == nane::AntiAliasingMethod::smaa &&
                   t2x.options.anti_aliasing.smaa_mode == nane::SmaaMode::t2x &&
                   x1.options.anti_aliasing.smaa_mode == nane::SmaaMode::x1 &&
                   nane::to_string(nane::SmaaMode::x1) == "1x" &&
                   nane::to_string(nane::SmaaMode::t2x) == "t2x" &&
                   nane::to_string(t2x.options.anti_aliasing) == "SMAA T2x" &&
                   nane::to_string(x1.options.anti_aliasing) == "SMAA 1x" &&
                   nane::is_temporal_smaa(t2x.options.anti_aliasing) &&
                   !nane::is_temporal_smaa(x1.options.anti_aliasing),
               "SMAA 1x/T2x CLI tokens and temporal classification are stable");
        for (const char* bad : {"2x", "T2X", "t2x ", " t2x", ""}) {
            const char* args[]{"nane", "--smaa-mode", bad};
            expect(!nane::parse_cli_options(3, args),
                   "unknown SMAA mode tokens are rejected strictly");
        }
        const char* missing[]{"nane", "--smaa-mode"};
        expect(!nane::parse_cli_options(2, missing),
               "SMAA mode requires an argument");
        expect(nane::cli_usage("nane").find("--smaa-mode") !=
                   std::string::npos,
               "CLI help documents SMAA temporal mode");
    }

    {
        expect(
            nane::adjust_quality(nane::SmaaQuality::low, -1) ==
                    nane::SmaaQuality::low &&
                nane::adjust_quality(nane::SmaaQuality::high, 1) ==
                    nane::SmaaQuality::ultra,
            "SMAA quality adjustment is bounded");
        expect(
            nane::adjust_quality(
                nane::Fsr3Quality::ultra_performance, 1) ==
                    nane::Fsr3Quality::ultra_performance &&
                close_to(
                    nane::fsr3_scale(nane::Fsr3Quality::performance),
                    2.0,
                    0.0001),
            "FSR 3 quality adjustment and scale");
        expect(
            nane::to_token(nane::AntiAliasingMethod::fsr3) == "fsr3",
            "anti-aliasing method has a stable machine token");
    }

    {
        const char* arguments[]{"nane", "--mode", "minimal"};
        const auto parsed = nane::parse_cli_options(
            static_cast<int>(std::size(arguments)), arguments);
        expect(
            static_cast<bool>(parsed) &&
                parsed.options.initial_mode == nane::RunMode::scene,
            "legacy minimal mode selects the game scene");
    }

    {
        const auto interactive_order = nane::present_preference_order(
            nane::PresentPreference::automatic, false);
        expect(
            interactive_order.size == 3 &&
                interactive_order.values[0] ==
                    nane::PresentPreference::immediate &&
                interactive_order.values[1] ==
                    nane::PresentPreference::mailbox &&
                interactive_order.values[2] ==
                    nane::PresentPreference::fifo,
            "automatic present mode is uncapped");
    }

    {
        nane::PerformanceMetrics metrics;
        nane::FrameTimings timings{};
        timings.cpu_frame_ms = 10.0;
        timings.fence_wait_ms = 1.0;
        timings.gpu_frame_ms = 4.0;
        for (int index = 0; index < 100; ++index) {
            metrics.record_frame(timings);
        }
        const auto snapshot = metrics.snapshot();
        expect(snapshot.frames_rendered == 100, "frame count");
        expect(close_to(snapshot.average_fps, 100.0, 0.001), "average FPS");
        expect(
            close_to(snapshot.one_percent_low_fps, 100.0, 0.001),
            "one-percent-low FPS");
        expect(
            close_to(snapshot.average.gpu_frame_ms, 4.0, 0.001),
            "GPU average");
        expect(
            close_to(snapshot.average.fence_wait_ms, 1.0, 0.001),
            "fence average");
    }

    {
        nane::PerformanceMetrics metrics;
        expect(metrics.snapshot().average.gpu_postprocess_ms == nane::unavailable_timing_ms &&
                   metrics.snapshot().average.gpu_display_ms == nane::unavailable_timing_ms &&
                   metrics.snapshot().average.gpu_exposure_ms == nane::unavailable_timing_ms &&
                   metrics.snapshot().average.gpu_subsurface_ms == nane::unavailable_timing_ms &&
                   metrics.snapshot().average.gpu_light_culling_ms == nane::unavailable_timing_ms,
               "optional GPU timings start unavailable");
        for (const double sample : {nane::unavailable_timing_ms, 0.25,
                                   std::numeric_limits<double>::quiet_NaN(), 0.5,
                                   std::numeric_limits<double>::infinity(), 0.0}) {
            nane::FrameTimings timings{};
            timings.gpu_postprocess_ms = sample;
            timings.gpu_display_ms = sample;
            timings.gpu_exposure_ms = sample;
            timings.gpu_subsurface_ms = sample;
            timings.gpu_light_culling_ms = sample;
            metrics.record_frame(timings);
        }
        const auto snapshot = metrics.snapshot();
        expect(close_to(snapshot.average.gpu_postprocess_ms, 0.25, 0.000001) &&
                   snapshot.latest.gpu_postprocess_ms == 0.0 &&
                   close_to(snapshot.average.gpu_display_ms, 0.25, 0.000001) &&
                   snapshot.latest.gpu_display_ms == 0.0 &&
                   close_to(snapshot.average.gpu_exposure_ms, 0.25, 0.000001) &&
                   snapshot.latest.gpu_exposure_ms == 0.0 &&
                   close_to(snapshot.average.gpu_subsurface_ms, 0.25, 0.000001) &&
                   snapshot.latest.gpu_subsurface_ms == 0.0 &&
                   close_to(snapshot.average.gpu_light_culling_ms, 0.25, 0.000001) &&
                   snapshot.latest.gpu_light_culling_ms == 0.0,
               "optional GPU averages exclude unavailable queries and include a measured zero");
        const auto result = nane::make_benchmark_result(
            "GPU", "driver", "640x360", "640x360", "IMMEDIATE", "off", "off",
            1, 0, snapshot);
        const auto timing_json = nane::benchmark_result_to_json(result);
        expect(close_to(result.average_gpu_postprocess_ms, 0.25, 0.000001) &&
                   close_to(result.average_gpu_display_ms, 0.25, 0.000001) &&
                   close_to(result.average_gpu_exposure_ms, 0.25, 0.000001) &&
                   close_to(result.average_gpu_subsurface_ms, 0.25, 0.000001) &&
                   close_to(result.average_gpu_light_culling_ms, 0.25, 0.000001) &&
                   timing_json.find("\"average_gpu_postprocess_ms\": 0.25") != std::string::npos &&
                   timing_json.find("\"average_gpu_display_ms\": 0.25") != std::string::npos &&
                   timing_json.find("\"average_gpu_exposure_ms\": 0.25") != std::string::npos &&
                   timing_json.find("\"average_gpu_subsurface_ms\": 0.25") != std::string::npos &&
                   timing_json.find("\"average_gpu_light_culling_ms\": 0.25") != std::string::npos,
               "benchmark preserves measured optional GPU averages");
        metrics.reset();
        const auto reset = metrics.snapshot();
        expect(reset.latest.gpu_postprocess_ms == nane::unavailable_timing_ms &&
                   reset.average.gpu_postprocess_ms == nane::unavailable_timing_ms &&
                   reset.latest.gpu_display_ms == nane::unavailable_timing_ms &&
                   reset.average.gpu_display_ms == nane::unavailable_timing_ms &&
                   reset.latest.gpu_exposure_ms == nane::unavailable_timing_ms &&
                   reset.average.gpu_exposure_ms == nane::unavailable_timing_ms &&
                   reset.latest.gpu_subsurface_ms == nane::unavailable_timing_ms &&
                   reset.average.gpu_subsurface_ms == nane::unavailable_timing_ms &&
                   reset.latest.gpu_light_culling_ms == nane::unavailable_timing_ms &&
                   reset.average.gpu_light_culling_ms == nane::unavailable_timing_ms,
               "metrics reset clears latest and average optional GPU timings");
    }

    {
        nane::PerformanceMetrics metrics;
        expect(metrics.snapshot().average.gpu_depth_prepass_ms == nane::unavailable_timing_ms,
               "depth prepass timing starts unavailable");
        for (const double sample : {nane::unavailable_timing_ms, 0.125,
                                   std::numeric_limits<double>::quiet_NaN(), 0.625,
                                   std::numeric_limits<double>::infinity(), 0.0}) {
            nane::FrameTimings timings{};
            timings.gpu_postprocess_ms = 1.0;
            timings.gpu_depth_prepass_ms = sample;
            metrics.record_frame(timings);
        }
        const auto snapshot = metrics.snapshot();
        expect(close_to(snapshot.average.gpu_depth_prepass_ms, 0.25, 0.000001) &&
                   snapshot.latest.gpu_depth_prepass_ms == 0.0 &&
                   snapshot.average.gpu_postprocess_ms == 1.0,
               "prepass average excludes unavailable queries, includes disabled zero and remains independent");
        auto result = nane::make_benchmark_result(
            "GPU", "driver", "640x360", "640x360", "IMMEDIATE", "off", "off",
            1, 0, snapshot);
        expect(close_to(result.average_gpu_depth_prepass_ms, 0.25, 0.000001) &&
                   nane::benchmark_result_to_json(result).find(
                       "\"average_gpu_depth_prepass_ms\": 0.25") != std::string::npos,
               "benchmark preserves the measured prepass average");
        expect(result.depth_prepass_requested == "off" && result.depth_prepass_actual == "off",
               "benchmark depth prepass policy defaults to off");
        result.depth_prepass_requested = "partial";
        result.depth_prepass_actual = "off";
        const auto policy_json = nane::benchmark_result_to_json(result);
        expect(policy_json.find("\"depth_prepass_requested\": \"partial\"") != std::string::npos &&
                   policy_json.find("\"depth_prepass_actual\": \"off\"") != std::string::npos,
               "benchmark serializes requested and actual prepass policies independently");
        metrics.reset();
        const auto reset = metrics.snapshot();
        expect(reset.latest.gpu_depth_prepass_ms == nane::unavailable_timing_ms &&
                   reset.average.gpu_depth_prepass_ms == nane::unavailable_timing_ms,
               "metrics reset clears latest and average prepass timings");
        const auto reset_result = nane::make_benchmark_result(
            "GPU", "driver", "640x360", "640x360", "IMMEDIATE", "off", "off",
            1, 0, reset);
        expect(nane::benchmark_result_to_json(reset_result).find(
                   "\"average_gpu_depth_prepass_ms\": null") != std::string::npos,
               "unavailable prepass timing serializes as null");
        nane::FrameTimings disabled{};
        disabled.gpu_depth_prepass_ms = 0.0;
        metrics.record_frame(disabled);
        const auto disabled_result = nane::make_benchmark_result(
            "GPU", "driver", "640x360", "640x360", "IMMEDIATE", "off", "off",
            1, 0, metrics.snapshot());
        expect(disabled_result.average_gpu_depth_prepass_ms == 0.0 &&
                   nane::benchmark_result_to_json(disabled_result).find(
                       "\"average_gpu_depth_prepass_ms\": 0,") != std::string::npos,
               "disabled prepass timing remains an available zero in benchmark JSON");
    }

    {
        using namespace std::chrono_literals;
        nane::BenchmarkController controller(1.0, 2.0);
        const auto start = nane::BenchmarkController::TimePoint{};
        controller.start(start);
        auto tick = controller.tick(start + 500ms);
        expect(
            tick.phase == nane::BenchmarkPhase::warmup,
            "benchmark warmup phase");
        tick = controller.tick(start + 1s);
        expect(tick.measurement_began, "measurement transition");
        tick = controller.tick(start + 3s);
        expect(tick.completed, "benchmark completion");
    }

    {
        nane::BenchmarkResult result{};
        result.gpu = "GPU \"quoted\"";
        result.render_resolution = "1280x720";
        result.anti_aliasing = "FSR 3.1.4";
        result.anti_aliasing_quality = "quality";
        result.anti_aliasing_requested = "msaa4x";
        result.anti_aliasing_actual = "msaa2x";
        result.smaa_mode = "t2x";
        result.smaa_temporal_samples = 2;
        result.smaa_history_resident_bytes = 33'177'600;
        result.smaa_history_incremental_bytes = 0;
        result.smaa_history_reuses_fsr_output = true;
        result.msaa_samples_requested = 4;
        result.msaa_samples_actual = 2;
        result.msaa_2x_supported = true;
        result.msaa_4x_supported = false;
        result.msaa_resident_bytes = 99'614'720;
        result.render_fixture = "motion-bars";
        result.motion_fixture_fps = 60U;
        result.frames_rendered = 42;
        result.mode = "scene";
        result.measurement_seconds = 15.0;
        result.percentile_samples = 42;
        result.average_gpu_workload_ms = nane::unavailable_timing_ms;
        result.local_light_backend_requested = "clustered";
        result.local_light_backend_actual = "clustered";
        result.local_light_count = 256;
        result.local_light_assignments = 1024;
        result.local_light_maximum_list = 12;
        result.local_light_overflow_clusters = 0;
        result.local_light_dropped = 0;
        result.exposure.compensation_ev = -1.5F;
        result.exposure.minimum_ev = -12.0F;
        result.exposure.maximum_ev = -2.0F;
        const std::string json = nane::benchmark_result_to_json(result);
        expect(
            json.find("GPU \\\"quoted\\\"") != std::string::npos,
            "JSON string escaping");
        expect(
            json.find("\"frames_rendered\": 42") != std::string::npos,
            "JSON integer field");
        expect(
            json.find("\"anti_aliasing\": \"FSR 3.1.4\"") !=
                    std::string::npos &&
                json.find("\"render_resolution\": \"1280x720\"") !=
                    std::string::npos,
            "benchmark records anti-aliasing and render resolution");
        expect(json.find("\"anti_aliasing_requested\": \"msaa4x\"") != std::string::npos &&
                   json.find("\"anti_aliasing_actual\": \"msaa2x\"") != std::string::npos &&
                   json.find("\"smaa_mode\": \"t2x\"") != std::string::npos &&
                   json.find("\"smaa_temporal_samples\": 2") != std::string::npos &&
                   json.find("\"smaa_history_resident_bytes\": 33177600") != std::string::npos &&
                   json.find("\"smaa_history_incremental_bytes\": 0") != std::string::npos &&
                   json.find("\"smaa_history_reuses_fsr_output\": true") != std::string::npos &&
                   json.find("\"msaa_samples_requested\": 4") != std::string::npos &&
                   json.find("\"msaa_samples_actual\": 2") != std::string::npos &&
                   json.find("\"msaa_2x_supported\": true") != std::string::npos &&
                   json.find("\"msaa_4x_supported\": false") != std::string::npos &&
                   json.find("\"msaa_resident_bytes\": 99614720") != std::string::npos &&
                   json.find("\"render_fixture\": \"motion-bars\"") != std::string::npos &&
                   json.find("\"motion_fixture_fps\": 60") != std::string::npos,
               "benchmark serializes AA state and deterministic fixture rate");
        expect(json.find("\"percentile_scope\": \"full_measurement\"") != std::string::npos &&
                   json.find("\"average_gpu_workload_ms\": null") != std::string::npos &&
                   json.find("\"average_gpu_postprocess_ms\": null") != std::string::npos &&
                   json.find("\"average_gpu_display_ms\": null") != std::string::npos &&
                   json.find("\"average_gpu_exposure_ms\": null") != std::string::npos &&
                   json.find("\"average_gpu_subsurface_ms\": null") != std::string::npos &&
                   json.find("\"average_gpu_light_culling_ms\": null") != std::string::npos &&
                   json.find("\"exposure_compensation_ev\": -1.5") != std::string::npos &&
                   json.find("\"exposure_minimum_ev\": -12") != std::string::npos &&
                   json.find("\"exposure_maximum_ev\": -2") != std::string::npos &&
                   json.find("\"local_light_backend_actual\": \"clustered\"") != std::string::npos &&
                   json.find("\"local_light_count\": 256") != std::string::npos &&
                   json.find("\"local_light_assignments\": 1024") != std::string::npos &&
                   json.find("\"local_light_maximum_list\": 12") != std::string::npos &&
                   json.find("\"local_light_overflow_clusters\": 0") != std::string::npos &&
                   json.find("\"local_light_dropped\": 0") != std::string::npos &&
                   json.find("\"mode\": \"scene\"") != std::string::npos,
               "benchmark exposes sample scope, optional timings and local-light diagnostics");
    }

    {
        nane::FlyCamera camera(
            glm::vec3(0.0F),
            -1.57079632679F,
            0.0F);
        const glm::vec3 forward = camera.forward();
        expect(
            close_to(forward.x, 0.0, 0.0001) &&
                close_to(forward.y, 0.0, 0.0001) &&
                close_to(forward.z, -1.0, 0.0001),
            "camera initially faces negative Z");

        nane::FlyCameraInput input{};
        input.forward = true;
        camera.update(input, 0.05F);
        expect(
            close_to(camera.position().z, -0.3, 0.0001),
            "camera forward movement uses configured speed");

        nane::FlyCamera boosted(
            glm::vec3(0.0F),
            -1.57079632679F,
            0.0F);
        input.boost = true;
        boosted.update(input, 0.05F);
        expect(
            close_to(boosted.position().z, -1.2, 0.0001),
            "camera shift boost multiplies movement speed");

        input = {};
        input.up = true;
        camera.update(input, 1.0F, 100.0F);
        expect(close_to(camera.position().y, 30.0, 0.0001),
               "camera speed scales vertical movement after the frame delta clamp");
        input.boost = true;
        camera.update(input, 0.05F, 100.0F);
        expect(close_to(camera.position().y, 150.0, 0.0001),
               "shift boost stacks with the camera speed multiplier");
        input.boost = false;
        camera.update(input, 0.05F, 0.1F);
        expect(close_to(camera.position().y, 150.03, 0.0001),
               "camera speed can be reduced for precision work");
    }

    {
        nane::FlyCamera forward_only(
            glm::vec3(0.0F),
            -1.57079632679F,
            0.0F);
        nane::FlyCamera diagonal(
            glm::vec3(0.0F),
            -1.57079632679F,
            0.0F);
        nane::FlyCameraInput input{};
        input.forward = true;
        forward_only.update(input, 0.05F);
        input.right = true;
        diagonal.update(input, 0.05F);
        expect(
            close_to(
                glm::length(forward_only.position()),
                glm::length(diagonal.position()),
                0.0001),
            "camera diagonal movement is normalized");

        const glm::vec3 before = diagonal.forward();
        input = {};
        input.mouse_delta_x = 100.0F;
        diagonal.update(input, 0.0F);
        expect(
            glm::length(diagonal.forward() - before) > 0.01F,
            "mouse look is independent of frame delta");
    }

    {
        nane::FlyCamera camera(
            glm::vec3(0.0F),
            -1.57079632679F,
            0.0F);
        nane::FlyCameraInput input{};
        input.forward = true;
        input.backward = true;
        input.left = true;
        input.right = true;
        input.up = true;
        input.down = true;
        camera.update(input, 0.05F);
        expect(
            glm::length(camera.position()) < 0.0001F,
            "opposing camera inputs cancel");

        input = {};
        input.forward = true;
        camera.update(input, 1.0F);
        expect(
            close_to(camera.position().z, -0.3, 0.0001),
            "camera delta is clamped after a stall");
        const glm::vec3 position = camera.position();
        camera.update(input, -1.0F);
        camera.update(
            input, std::numeric_limits<float>::quiet_NaN());
        expect(
            glm::length(camera.position() - position) < 0.0001F,
            "invalid camera deltas do not move the camera");

        input = {};
        input.mouse_delta_y = 100'000.0F;
        camera.update(input, 0.0F);
        expect(
            camera.forward().y < -0.99F,
            "camera pitch is clamped below the singularity");
    }

    ([]() {
        nane::McpControlPlane control;
        nane::McpCommand submitted{
            .token = 42,
            .type = nane::McpCommandType::render_set_instances,
            .value = 10'000,
        };
        expect(
            control.submit(submitted),
            "MCP command queue accepts a command");
        nane::McpCommand received{};
        expect(
            control.try_next_command(received) &&
                received.token == 42 &&
                received.value == 10'000,
            "MCP command queue preserves typed payload");
        expect(
            control.complete(nane::McpCommandResult{
                .token = 42,
                .success = true,
                .message = "ok",
                .structured_json = "{\"ok\":true}",
            }),
            "MCP result queue accepts a response");
        nane::McpCommandResult result{};
        expect(
            control.try_next_result(result) &&
                result.token == 42 &&
                result.success &&
                result.structured_json == "{\"ok\":true}",
            "MCP result queue preserves ownership and ordering");
    })();

    ([]() {
        constexpr std::uint64_t command_count = 100'000;
        nane::McpControlPlane control;
        std::atomic<bool> producer_failed{false};
        std::jthread producer([&]() {
            for (std::uint64_t token = 1;
                 token <= command_count;
                 ++token) {
                nane::McpCommand command{
                    .token = token,
                    .type = nane::McpCommandType::debug_get_state,
                };
                while (!control.submit(command)) {
                    std::this_thread::yield();
                }
                nane::McpCommandResult result{};
                while (!control.try_next_result(result)) {
                    std::this_thread::yield();
                }
                if (!result.success || result.token != token) {
                    producer_failed.store(
                        true, std::memory_order_relaxed);
                    return;
                }
            }
        });

        bool ordering_failed = false;
        for (std::uint64_t expected = 1;
             expected <= command_count;
             ++expected) {
            nane::McpCommand command{};
            while (!control.try_next_command(command)) {
                std::this_thread::yield();
            }
            if (command.token != expected) {
                ordering_failed = true;
            }
            nane::McpCommandResult result{
                .token = command.token,
                .success = true,
                .message = "ok",
                .structured_json = "{\"ok\":true}",
            };
            while (!control.complete(std::move(result))) {
                std::this_thread::yield();
            }
        }
        producer.join();
        expect(
            !ordering_failed &&
                !producer_failed.load(std::memory_order_relaxed),
            "MCP SPSC queues preserve ordering under concurrent stress");
    })();

    {
        constexpr std::array<std::uint8_t, 8> pixels{
            255U, 0U, 0U, 255U,
            0U, 255U, 0U, 255U,
        };
        const auto png = nane::encode_png_rgba(pixels, 2, 1);
        expect(static_cast<bool>(png), "PNG encoder accepts RGBA8 pixels");
        constexpr std::array<std::uint8_t, 8> signature{
            0x89U, 0x50U, 0x4eU, 0x47U,
            0x0dU, 0x0aU, 0x1aU, 0x0aU,
        };
        expect(
            png.bytes.size() > 33U &&
                std::equal(
                    signature.begin(),
                    signature.end(),
                    png.bytes.begin()),
            "PNG signature");
        expect(
            png.bytes.size() > 24U &&
                png.bytes[12] == 'I' &&
                png.bytes[13] == 'H' &&
                png.bytes[14] == 'D' &&
                png.bytes[15] == 'R' &&
                png.bytes[19] == 2U &&
                png.bytes[23] == 1U &&
                png.bytes[24] == 8U &&
                png.bytes[25] == 6U,
            "PNG IHDR dimensions and RGBA color type");
        constexpr std::array<std::uint8_t, 4> ihdr_crc{0xf4, 0x22, 0x7f, 0x8a};
        expect(png.bytes.size() >= 33U &&
            std::equal(ihdr_crc.begin(), ihdr_crc.end(), png.bytes.begin() + 29),
            "PNG IHDR uses the standard IEEE CRC-32");
        const auto invalid = nane::encode_png_rgba(pixels, 0, 1);
        expect(
            !static_cast<bool>(invalid),
            "PNG encoder rejects zero dimensions");
    }

    {
        expect(
            nane::valid_scene_asset_path(
                "models/tree/tree.naneasset.json") &&
                nane::valid_scene_asset_path(
                    "import/"
                    "\xD0\xB4\xD0\xB5\xD1\x80\xD0\xB5"
                    "\xD0\xB2\xD0\xBE.naneasset.json"),
            "scene model asset paths accept bounded relative UTF-8 paths");
        std::string embedded_nul = "model.naneasset.json";
        embedded_nul.push_back('\0');
        embedded_nul += "hidden";
        std::string invalid_utf8 = "model/";
        invalid_utf8.append("\xC0\xAF", 2U);
        invalid_utf8 += ".naneasset.json";
        expect(
            !nane::valid_scene_asset_path(
                "../model.naneasset.json") &&
                !nane::valid_scene_asset_path(
                    "/model.naneasset.json") &&
                !nane::valid_scene_asset_path(
                    "C:/model.naneasset.json") &&
                !nane::valid_scene_asset_path(
                    "folder\\model.naneasset.json") &&
                !nane::valid_scene_asset_path(
                    "model.obj") &&
                !nane::valid_scene_asset_path(embedded_nul) &&
                !nane::valid_scene_asset_path(invalid_utf8),
            "scene model asset paths reject escape and malformed values");

        nane::SceneDocument scene;
        const nane::SceneNodeId root = scene.create_node(
            "Root", nane::SceneNodeKind::folder);
        const nane::SceneNodeId child = scene.create_node(
            "Child", nane::SceneNodeKind::folder, root);
        const nane::SceneNodeId cube = scene.create_node(
            "Cube", nane::SceneNodeKind::cube, child);
        expect(
            scene.valid(root) && scene.valid(child) &&
                scene.valid(cube) && scene.size() == 3U,
            "scene creates stable hierarchical nodes");
        expect(
            !scene.reparent(root, cube),
            "scene rejects a hierarchy cycle");
        expect(
            !scene.create_node(
                std::string(
                    nane::max_scene_node_name_bytes + 1U,
                    'x'),
                nane::SceneNodeKind::folder),
            "scene rejects an unbounded node name");
        const std::uint64_t render_revision =
            scene.content_revision();
        const std::uint64_t hierarchy_revision =
            scene.structure_revision();
        expect(
            scene.rename_node(cube, "Renamed cube") &&
                scene.content_revision() == render_revision &&
                scene.structure_revision() ==
                    hierarchy_revision + 1U,
            "scene rename invalidates hierarchy without GPU content");

        std::vector<nane::SceneHierarchyRow> rows;
        rows.reserve(16U);
        scene.build_hierarchy_rows(rows);
        expect(
            rows.size() == 3U &&
                rows[0].depth == 0U &&
                rows[1].depth == 1U &&
                rows[2].depth == 2U,
            "scene hierarchy cache is iterative preorder");

        expect(
            scene.destroy_subtree(child) &&
                !scene.valid(child) &&
                !scene.valid(cube) &&
                scene.valid(root) &&
                scene.size() == 1U,
            "scene subtree deletion invalidates stale handles");
        const nane::SceneNodeId reused = scene.create_node(
            "Reused", nane::SceneNodeKind::cube, root);
        expect(
            reused.index == child.index &&
                reused.generation != child.generation &&
                !scene.valid(child),
            "scene slot reuse increments generation");
    }

    {
        nane::SceneDocument scene;
        const nane::SceneNodeId root = scene.create_node(
            "Root", nane::SceneNodeKind::folder);
        static_cast<void>(scene.create_node(
            "Terrain", nane::SceneNodeKind::terrain, root));
        static_cast<void>(scene.create_node(
            "Sky", nane::SceneNodeKind::environment, root));
        static_cast<void>(scene.create_node(
            "Sun", nane::SceneNodeKind::directional_light, root));
        const auto ocean_parent = scene.create_node(
            "Sea level", nane::SceneNodeKind::folder, root);
        const auto ocean = scene.create_node(
            "Ocean", nane::SceneNodeKind::ocean, ocean_parent);
        scene.node(ocean_parent)->get().transform.translation.y = -1.0F;
        scene.node(ocean_parent)->get().transform.scale.y = 2.0F;
        scene.node(ocean)->get().transform.translation.y = -1.0F;
        scene.node(ocean)->get().ocean.wave_height = 2.0F;
        scene.node(ocean)->get().ocean.wave_direction_degrees = 135.0F;
        static_cast<void>(scene.create_node(
            "Cube", nane::SceneNodeKind::cube, root));
        const nane::SceneNodeId model = scene.create_node(
            "Model", nane::SceneNodeKind::model, root);
        const nane::SceneNodeId point = scene.create_node(
            "Point", nane::SceneNodeKind::point_light, root);
        const nane::SceneNodeId spot = scene.create_node(
            "Spot", nane::SceneNodeKind::spot_light, root);
        if (auto model_node = scene.node(model)) {
            model_node->get().asset_path =
                "models/tree/tree.naneasset.json";
            model_node->get().transform.translation =
                glm::vec3(2.0F, 3.0F, -4.0F);
            scene.mark_content_changed();
        }
        if (auto point_node = scene.node(point)) {
            point_node->get().transform.translation = glm::vec3(1.0F, 2.0F, -3.0F);
            point_node->get().light.intensity_candela = 250.0F;
            scene.mark_content_changed();
        }
        std::vector<nane::SceneGpuInstance> instances;
        std::vector<nane::SceneModelInstance> models;
        std::vector<nane::ScenePunctualLight> lights;
        const nane::SceneRenderView visible =
            scene.build_render_view(instances, models, lights);
        expect(
            visible.cubes.size() == 1U &&
                visible.models.size() == 1U &&
                visible.models[0].asset_path ==
                    "models/tree/tree.naneasset.json" &&
                visible.models[0].model_row_0.w == 2.0F &&
                visible.models[0].model_row_1.w == 3.0F &&
                visible.models[0].model_row_2.w == -4.0F &&
                visible.local_lights.size() == 2U &&
                visible.local_lights[0].id == point &&
                visible.local_lights[1].id == spot &&
                visible.local_lights[0].gpu.position_range ==
                    glm::vec4(1.0F, 2.0F, -3.0F, 10.0F) &&
                visible.local_lights[0].gpu.color_intensity.w == 250.0F &&
                visible.terrain_visible &&
                visible.sky_visible &&
                visible.sun_visible && visible.ocean_visible &&
                visible.ocean_height == -3.0F &&
                visible.ocean == scene.node(ocean)->get().ocean,
            "scene render view exposes visible component flags");
        scene.node(ocean)->get().ocean.wave_speed = 0.0F;
        scene.mark_content_changed();
        expect(scene.build_render_view(instances, models, lights).ocean.wave_speed == 0.0F,
               "ocean settings update independently of cached transforms");
        scene.node(ocean)->get().ocean.wave_length = 0.0F;
        expect(!scene.build_render_view(instances, models, lights).ocean_visible,
               "invalid ocean settings never reach the renderer");
        scene.node(ocean)->get().ocean = {};
        if (auto root_node = scene.node(root)) {
            root_node->get().visible = false;
            scene.mark_content_changed();
        }
        const nane::SceneRenderView hidden =
            scene.build_render_view(instances, models, lights);
        expect(
            hidden.cubes.empty() &&
                hidden.models.empty() &&
                hidden.local_lights.empty() &&
                !hidden.terrain_visible &&
                !hidden.sky_visible &&
                !hidden.sun_visible && !hidden.ocean_visible,
            "hidden parent suppresses renderable descendants");
        const auto lake = scene.create_node("Lake", nane::SceneNodeKind::lake);
        const auto river = scene.create_node("River", nane::SceneNodeKind::river);
        const auto stream = scene.create_node("Stream", nane::SceneNodeKind::stream);
        scene.node(river)->get().transform.rotation_degrees.x = 8.0F;
        const auto water = scene.build_render_view(instances, models, lights);
        expect(!water.ocean_visible && water.inland_waters.size() == 3 &&
               water.inland_waters[0].origin_flow.w == 0 && water.inland_waters[1].along_bend.y < 0 &&
               water.inland_waters[2].origin_flow.w > 0 &&
               scene.node(lake)->get().ocean.width > scene.node(stream)->get().ocean.width,
               "finite lake, downhill river and flowing stream coexist without an ocean");
        scene.node(stream)->get().visible = false;
        expect(scene.build_render_view(instances, models, lights).inland_waters.size() == 2,
               "hidden water bodies leave the render and sound snapshot");
    }

    {
        nane::SceneDocument scene;
        const nane::SceneNodeId parent = scene.create_node(
            "Scaled parent", nane::SceneNodeKind::folder);
        const nane::SceneNodeId cube = scene.create_node(
            "Rotated child", nane::SceneNodeKind::cube, parent);
        auto parent_node = scene.node(parent);
        auto cube_node = scene.node(cube);
        expect(
            parent_node.has_value() && cube_node.has_value(),
            "scene transform test nodes exist");
        if (parent_node && cube_node) {
            parent_node->get().transform.translation =
                glm::vec3(3.0F, -2.0F, 5.0F);
            parent_node->get().transform.rotation_degrees =
                glm::vec3(12.0F, 31.0F, -7.0F);
            parent_node->get().transform.scale =
                glm::vec3(2.0F, 3.0F, 0.5F);
            cube_node->get().transform.translation =
                glm::vec3(-4.0F, 1.0F, 2.0F);
            cube_node->get().transform.rotation_degrees =
                glm::vec3(27.0F, -19.0F, 43.0F);
            cube_node->get().transform.scale =
                glm::vec3(0.75F, 1.25F, 1.5F);
            scene.mark_content_changed();
        }

        std::vector<nane::SceneGpuInstance> instances;
        std::vector<nane::SceneModelInstance> models;
        std::vector<nane::ScenePunctualLight> lights;
        instances.reserve(1U);
        const nane::SceneRenderView snapshot =
            scene.build_render_view(instances, models, lights);
        expect(
            snapshot.cubes.size() == 1U,
            "scene transform emits one cube");
        if (snapshot.cubes.size() == 1U &&
            parent_node && cube_node) {
            const auto local = [](const nane::SceneTransform& value) {
                return glm::translate(
                           glm::mat4(1.0F),
                           value.translation) *
                       glm::mat4_cast(glm::quat(glm::radians(
                           value.rotation_degrees))) *
                       glm::scale(
                           glm::mat4(1.0F), value.scale);
            };
            const glm::mat4 expected =
                local(parent_node->get().transform) *
                local(cube_node->get().transform);
            const nane::SceneGpuInstance& packed =
                snapshot.cubes.front();
            const std::array rows{
                packed.model_row_0,
                packed.model_row_1,
                packed.model_row_2,
                glm::vec4(0.0F, 0.0F, 0.0F, 1.0F),
            };
            bool matches = true;
            for (glm::length_t column = 0;
                 column < 4;
                 ++column) {
                for (glm::length_t row = 0;
                     row < 4;
                     ++row) {
                    matches =
                        matches &&
                        close_to(
                            rows[static_cast<std::size_t>(row)]
                                [column],
                            expected[column][row],
                            0.0001);
                }
            }
            expect(
                matches,
                "hierarchical affine transform preserves shear");
            const auto authored_world =
                nane::scene_world_matrix(scene, cube);
            expect(
                authored_world.has_value(),
                "editor gizmo resolves selected world transform");
            if (authored_world) {
                const auto recovered =
                    nane::scene_local_transform_from_world(
                        scene, cube, *authored_world);
                bool round_trip = recovered.has_value();
                if (recovered) {
                    const glm::mat4 recovered_world =
                        nane::scene_transform_matrix(
                            parent_node->get().transform) *
                        nane::scene_transform_matrix(*recovered);
                    for (glm::length_t column = 0;
                         column < 4 && round_trip;
                         ++column) {
                        for (glm::length_t row = 0;
                             row < 4;
                             ++row) {
                            round_trip = close_to(
                                recovered_world[column][row],
                                (*authored_world)[column][row],
                                0.001);
                        }
                    }
                }
                expect(
                    round_trip,
                    "gizmo world-to-local conversion preserves hierarchical TRS");
            }
        }
    }

    {
        nane::SceneDocument scene;
        const auto root = scene.create_node(
            "Group", nane::SceneNodeKind::folder);
        const auto child = scene.create_node(
            "Cube", nane::SceneNodeKind::cube, root);
        const auto grandchild = scene.create_node(
            "Model", nane::SceneNodeKind::model, child);
        scene.node(root)->get().transform.translation =
            {4.0F, 1.0F, -2.0F};
        scene.node(child)->get().material.metallic = 0.65F;
        scene.node(grandchild)->get().asset_path =
            "models/tree/tree.naneasset.json";
        scene.mark_content_changed();
        std::uint32_t duplicated_nodes = 0U;
        std::string error;
        const auto duplicate = nane::duplicate_scene_subtree(
            scene, root, duplicated_nodes, error);
        std::vector<nane::SceneNodeRecord> records;
        scene.build_node_records(records);
        expect(
            duplicate && error.empty() && duplicated_nodes == 3U &&
                scene.size() == 6U &&
                scene.parent(duplicate) == nane::SceneNodeId{} &&
                scene.node(duplicate)->get().name == "Group Copy" &&
                scene.node(duplicate)->get().transform ==
                    scene.node(root)->get().transform &&
                records.back().value.asset_path ==
                    "models/tree/tree.naneasset.json",
            "editor duplicate copies a complete authored subtree");
    }

    {
        nane::SceneDocument scene;
        const auto root = scene.create_node("Collapsed root", nane::SceneNodeKind::folder);
        const auto child = scene.create_node("Collapsed child", nane::SceneNodeKind::folder, root);
        const auto leaf = scene.create_node("Hidden leaf", nane::SceneNodeKind::cube, child);
        const auto sibling = scene.create_node("Sibling", nane::SceneNodeKind::cube, root);
        const auto other_root = scene.create_node("Other root", nane::SceneNodeKind::folder);
        scene.set_expanded(root, false);
        scene.set_expanded(child, false);
        scene.node(leaf)->get().visible = false;
        const auto structure_revision = scene.structure_revision();
        const auto content_revision = scene.content_revision();
        std::vector<nane::SceneHierarchyRow> rows;
        scene.build_hierarchy_rows(rows);
        expect(rows.size() == 2 && rows[0].id == root && rows[1].id == other_root,
               "UI traversal still hides descendants of collapsed groups");
        scene.build_hierarchy_rows(rows, {}, nane::SceneHierarchyScope::all);
        const std::array expected_ids{root, child, leaf, sibling, other_root};
        const std::array expected_depths{0U, 1U, 2U, 1U, 0U};
        bool complete = rows.size() == scene.size() && rows.size() == expected_ids.size();
        for (std::size_t i = 0; complete && i < rows.size(); ++i)
            complete = rows[i].id == expected_ids[i] && rows[i].depth == expected_depths[i];
        expect(complete, "MCP traversal includes collapsed and invisible descendants in preorder");
        expect(rows.size() >= 3 && rows[0].has_children && rows[1].has_children && !rows[2].has_children,
               "full traversal retains hierarchy metadata for paginated node responses");
        scene.set_expanded(root, true);
        scene.set_expanded(child, true);
        std::vector<nane::SceneHierarchyRow> expanded;
        scene.build_hierarchy_rows(expanded, {}, nane::SceneHierarchyScope::all);
        bool stable = expanded.size() == rows.size();
        for (std::size_t i = 0; stable && i < rows.size(); ++i)
            stable = expanded[i].id == rows[i].id && expanded[i].depth == rows[i].depth;
        expect(stable, "expanding the UI does not shift MCP pagination offsets or total");
        scene.set_expanded(root, false);
        scene.set_expanded(child, false);
        const auto collapsed_revision = scene.structure_revision();
        scene.build_hierarchy_rows(rows, {}, nane::SceneHierarchyScope::all);
        scene.build_hierarchy_rows(expanded);
        expect(expanded.size() == 2 && scene.structure_revision() == collapsed_revision &&
                   scene.content_revision() == content_revision &&
                   collapsed_revision == structure_revision + 4,
               "full enumeration is read-only and does not expand editor groups");
    }

    {
        nane::SceneDocument scene;
        nane::SceneNodeId parent = scene.create_node(
            "Root", nane::SceneNodeKind::folder);
        constexpr std::uint32_t depth = 10'000U;
        for (std::uint32_t index = 1U; index < depth; ++index) {
            parent = scene.create_node(
                "Node", nane::SceneNodeKind::folder, parent);
        }
        std::vector<nane::SceneHierarchyRow> rows;
        rows.reserve(depth);
        scene.build_hierarchy_rows(rows);
        expect(
            rows.size() == depth &&
                rows.back().depth == depth - 1U,
            "deep hierarchy traversal does not recurse");
    }

    {
        nane::SceneDocument scene;
        const nane::SceneNodeId root = scene.create_node(
            "Root", nane::SceneNodeKind::folder);
        for (std::uint32_t index = 1U;
             index < nane::max_scene_nodes;
             ++index) {
            const nane::SceneNodeId node = scene.create_node(
                "Node", nane::SceneNodeKind::folder, root);
            if (!node) {
                break;
            }
        }
        expect(
            scene.size() == nane::max_scene_nodes &&
                !scene.create_node(
                    "Overflow",
                    nane::SceneNodeKind::folder),
            "scene node capacity is strictly bounded");
        expect(
            scene.destroy_subtree(root) &&
                scene.size() == 0U,
            "maximum-size subtree destruction is iterative");
    }

    {
        nane::SceneDocument scene;
        const nane::SceneNodeId root = scene.create_node(
            "Landscape", nane::SceneNodeKind::folder);
        std::string error;
        const nane::SceneNodeId ground = nane::create_flat_ground(
            scene,
            nane::FlatGroundOptions{
                .name = "Playable Ground",
                .parent = root,
                .center_x = 4.0F,
                .height = -2.0F,
                .center_z = -6.0F,
                .width = 80.0F,
                .depth = 40.0F,
            },
            error);
        const auto ground_node = scene.node(ground);
        expect(
            ground && error.empty() && ground_node &&
                ground_node->get().kind == nane::SceneNodeKind::ground &&
                close_to(ground_node->get().transform.translation.y, -2.0, 0.0001) &&
                close_to(ground_node->get().transform.scale.x, 40.0, 0.0001) &&
                close_to(ground_node->get().transform.scale.z, 20.0, 0.0001),
            "flat terrain tool creates an explicitly sized ground plane");

        nane::ModelScatterOptions scatter{
            .asset_path = "plants/fern/fern.naneasset.json",
            .name_prefix = "Fern",
            .parent = root,
            .base_transform = nane::SceneTransform{
                .translation = glm::vec3(0.25F, 0.5F, -0.25F),
                .rotation_degrees = glm::vec3(0.0F, 15.0F, 0.0F),
                .scale = glm::vec3(0.5F),
            },
            .center_x = 3.0F,
            .height = -2.0F,
            .center_z = -4.0F,
            .width = 20.0F,
            .depth = 12.0F,
            .minimum_scale = 0.75F,
            .maximum_scale = 1.25F,
            .count = 32U,
            .seed = 42U,
        };
        std::vector<nane::SceneNodeId> first;
        expect(
            nane::scatter_model_instances(scene, scatter, first, error) &&
                error.empty() && first.size() == scatter.count,
            "model scatter creates the requested bounded batch");
        std::vector<nane::SceneTransform> first_transforms;
        first_transforms.reserve(first.size());
        for (const nane::SceneNodeId id : first) {
            const auto node = scene.node(id);
            if (node) {
                first_transforms.push_back(node->get().transform);
            }
        }

        nane::SceneDocument repeat;
        const nane::SceneNodeId repeat_root = repeat.create_node(
            "Landscape", nane::SceneNodeKind::folder);
        scatter.parent = repeat_root;
        std::vector<nane::SceneNodeId> second;
        expect(
            nane::scatter_model_instances(repeat, scatter, second, error) &&
                second.size() == first_transforms.size(),
            "scatter can be reproduced in a fresh scene");
        bool deterministic = second.size() == first_transforms.size();
        for (std::size_t index = 0U;
             deterministic && index < second.size(); ++index) {
            const auto node = repeat.node(second[index]);
            deterministic = node &&
                node->get().transform == first_transforms[index] &&
                node->get().asset_path == scatter.asset_path;
        }
        expect(
            deterministic,
            "scatter seed produces stable transforms independent of the STL RNG");

        const std::uint32_t size_before_invalid = repeat.size();
        scatter.minimum_scale = 2.0F;
        scatter.maximum_scale = 1.0F;
        expect(
            !nane::scatter_model_instances(repeat, scatter, second, error) &&
                repeat.size() == size_before_invalid && second.empty(),
            "invalid scatter is rejected without a partial scene mutation");
    }

    {
        std::error_code filesystem_error;
        const std::filesystem::path temporary_root =
            std::filesystem::temp_directory_path(filesystem_error) /
            ("nane_asset_browser_" +
             std::to_string(
                 std::chrono::steady_clock::now()
                     .time_since_epoch()
                     .count()));
        expect(
            !filesystem_error &&
                std::filesystem::create_directories(
                    temporary_root / "folder",
                    filesystem_error) &&
                !filesystem_error,
            "asset browser test directory is created");
        {
            std::ofstream image(
                temporary_root / "image.PNG",
                std::ios::binary);
            image.put('x');
        }
        {
            std::ofstream shader(
                temporary_root / "shader.vert",
                std::ios::binary);
            shader.put('x');
        }
        {
            std::ofstream nested(
                temporary_root / "folder" / "nested.glb",
                std::ios::binary);
            nested.put('x');
        }

        nane::AssetBrowser browser;
        std::string error;
        expect(
            browser.initialize(temporary_root, error) &&
                error.empty() &&
                browser.entries().size() == 3U &&
                browser.entries().front().kind ==
                    nane::AssetEntryKind::directory &&
                !browser.truncated(),
            "asset browser enumerates a bounded sorted project root");
        expect(
            !browser.navigate_to("..", error) &&
                browser.current_directory().empty() &&
                browser.entries().size() == 3U,
            "asset browser rejects root escape without changing state");
        expect(
            browser.navigate_to("folder", error) &&
                browser.current_directory() ==
                    std::filesystem::path("folder") &&
                browser.entries().size() == 1U &&
                browser.entries().front().kind ==
                    nane::AssetEntryKind::model,
            "asset browser navigates into project assets");
        const std::size_t stable_entry_count =
            browser.entries().size();
        expect(
            !browser.navigate_to("missing", error) &&
                browser.current_directory() ==
                    std::filesystem::path("folder") &&
                browser.entries().size() == stable_entry_count,
            "failed asset navigation is transactional");
        expect(
            browser.navigate_up(error) &&
                browser.current_directory().empty(),
            "asset browser navigates to its root");

        nane::SceneDocument startup_scene;
        const auto missing_startup = temporary_root / "local-game" / "scene.json";
        expect(nane::load_startup_scene(missing_startup, startup_scene, error) &&
                   error.empty() && startup_scene.size() > 0U &&
                   !std::filesystem::exists(missing_startup),
               "missing local game starts a technical scene without writing game files");
        expect(!nane::load_scene_file(missing_startup, startup_scene, error),
               "explicit Open still rejects a missing scene");

        nane::SceneDocument source_scene;
        const nane::SceneNodeId scene_root =
            source_scene.create_node(
                "Root", nane::SceneNodeKind::folder);
        const nane::SceneNodeId scene_cube =
            source_scene.create_node(
                "Cube", nane::SceneNodeKind::cube, scene_root);
        const nane::SceneNodeId scene_model =
            source_scene.create_node(
                "Imported tree",
                nane::SceneNodeKind::model,
                scene_root);
        const nane::SceneNodeId scene_point =
            source_scene.create_node(
                "Warm point", nane::SceneNodeKind::point_light, scene_root);
        const nane::SceneNodeId scene_spot =
            source_scene.create_node(
                "Cool spot", nane::SceneNodeKind::spot_light, scene_root);
        const auto scene_ocean = source_scene.create_node(
            "Ocean", nane::SceneNodeKind::ocean, scene_root);
        source_scene.node(scene_ocean)->get().transform.translation.y = -2.0F;
        auto bed = std::make_shared<nane::OceanBathymetry>();
        bed->origin_xz = {-90, -60};
        bed->size_xz = {180, 120};
        bed->datum_y = -2.F;
        bed->samples_cm.front() = -32768;
        bed->samples_cm.back() = 32767;
        source_scene.ocean_bathymetry = bed;
        const nane::OceanSettings authored_ocean{
            .color = {0.02F, 0.3F, 0.4F},
            .wave_height = 2.5F,
            .wave_speed = 0.0F,
            .wave_length = 40.0F,
            .wave_direction_degrees = 270.0F,
            .depth = 8.0F,
            .transparency = 0.75F,
            .shore_reflections = 0.85F,
            .foam = 0.71F,
            .sound_volume = 0.63F,
            .sound_wash = 0.2F,
            .sound_breakers = 1.7F,
            .wave_variation = 0.42F,
            .auto_wave_variation = false,
        };
        source_scene.node(scene_ocean)->get().ocean = authored_ocean;
        if (auto cube = source_scene.node(scene_cube)) {
            cube->get().transform.translation =
                glm::vec3(3.0F, 2.0F, -7.0F);
            cube->get().transform.rotation_degrees =
                glm::vec3(10.0F, 20.0F, 30.0F);
            cube->get().transform.scale =
                glm::vec3(2.0F, 0.5F, 4.0F);
            cube->get().material = nane::PbrMaterial{
                .base_color =
                    glm::vec4(0.2F, 0.4F, 0.8F, 1.0F),
                .metallic = 0.75F,
                .roughness = 0.24F,
                .ambient_occlusion = 0.9F,
                .ior = 2.42F,
                .model = nane::MaterialModel::unlit,
            };
            source_scene.mark_content_changed();
        }
        if (auto model = source_scene.node(scene_model)) {
            model->get().asset_path =
                "props/test_mesh/"
                "test_mesh.naneasset.json";
            model->get().transform.translation =
                glm::vec3(-2.0F, 0.0F, -5.0F);
            source_scene.mark_content_changed();
        }
        if (auto point = source_scene.node(scene_point)) {
            point->get().light = nane::PunctualLight{
                .color = {1.0F, 0.4F, 0.1F},
                .intensity_candela = 320.0F,
                .range = 14.0F,
                .voxel_gi = false,
            };
            point->get().transform.translation = {2.0F, 4.0F, -6.0F};
            source_scene.mark_content_changed();
        }
        if (auto spot = source_scene.node(scene_spot)) {
            spot->get().light = nane::PunctualLight{
                .color = {0.1F, 0.4F, 1.0F},
                .intensity_candela = 640.0F,
                .range = 22.0F,
                .inner_cone_degrees = 12.0F,
                .outer_cone_degrees = 27.0F,
                .cast_shadows = true, .voxel_gi = false,
            };
            source_scene.mark_content_changed();
        }
        source_scene.tone_mapper = nane::ToneMapper::gt7;
        source_scene.exposure = nane::ExposureSettings{.compensation_ev = 4.830075F};
        source_scene.snow_surface = {true, {3,0,-7}, {12,8}, 0.25F};
        source_scene.snow_cover = {.automatic=false, .depth=.17F, .amount=.32F, .limit=.63F, .accumulation=.9F};
        source_scene.weather = {.clouds = {.enabled = true, .coverage = 0.73F, .density = 1.25F,
            .base_height = 370, .thickness = 180, .wind_direction = 283, .wind_speed = 18,
            .shadow_strength = 0.8F, .variation_chance = 0.1F, .variation_amount = 0.65F,
            .gradient_strength = 1, .gradient_heading = 80, .gradient_offset = -300, .gradient_width = 450,
            .gradient_blend = 0.35F}, .transition_seconds = 6,
            .storm = {.rain_buildup = 0.75F, .enabled = true, .interval_seconds = 11.0F,
                      .flash_strength = 0.4F, .thunder_volume = 0.6F, .thunder_duration = 7.0F},
            .rain = {.enabled = true, .intensity = .43F, .fall_speed = 12, .splashes = .3F, .volume = .8F},
            .moon = {.enabled = true, .phase = .71F, .diameter_degrees = 6, .intensity = 3.2F,
                     .color = {.7F, .4F, .25F}}, .starlight = false, .stars = {52, 14, 0}};
        source_scene.lighting.emplace();
        source_scene.lighting->sun_tint = {1.1F, 0.8F, 0.5F};
        source_scene.lighting->sky_tint = {0.95F, 1.0F, 0.75F};
        source_scene.diagnostic_hud = false;
        source_scene.fog = nane::FogSettings{
            .enabled = true,
            .sun_directionality = 78,
            .filter_light_shafts = true,
            .color = {1.5F, 0.4F, 0.2F},
            .density = 0.015F,
            .height_falloff = 0.12F,
            .base_height = -4.0F,
            .start_distance = 18.0F,
            .maximum_distance = 640.0F,
            .maximum_opacity = 0.82F,
            .sun_scattering = 2.35F,
        };
        const std::filesystem::path scene_file =
            temporary_root / "roundtrip.scene.json";
        expect(
            nane::save_scene_file(
                source_scene, scene_file, error),
            "scene JSON saves through a temporary file");
        nane::SceneDocument loaded_scene;
        expect(
            nane::load_scene_file(
                scene_file, loaded_scene, error) &&
                loaded_scene.size() == source_scene.size(),
            "scene JSON loads transactionally");
        std::vector<nane::SceneNodeRecord> source_records;
        std::vector<nane::SceneNodeRecord> loaded_records;
        source_scene.build_node_records(source_records);
        loaded_scene.build_node_records(loaded_records);
        expect(
            loaded_records.size() == 6U &&
                loaded_records[5].value.kind == nane::SceneNodeKind::ocean &&
                loaded_records[5].value.transform.translation.y == -2.0F &&
                loaded_records[5].value.ocean == authored_ocean &&
                source_records.size() == loaded_records.size() &&
                loaded_records[1].parent_record_index == 0U &&
                loaded_records[1].value.name == "Cube" &&
                loaded_records[2].value.kind ==
                    nane::SceneNodeKind::model &&
                loaded_records[2].value.asset_path ==
                    "props/test_mesh/"
                    "test_mesh.naneasset.json" &&
                close_to(
                    loaded_records[1].value.transform.scale.z,
                    4.0,
                    0.0001) &&
                close_to(
                    loaded_records[1].value.material.metallic,
                    0.75,
                    0.0001) &&
                close_to(
                    loaded_records[1].value.material.roughness,
                    0.24,
                    0.0001) &&
                close_to(
                    loaded_records[1]
                        .value.material.ambient_occlusion,
                    0.9,
                    0.0001) &&
                loaded_records[1].value.material.ior == 2.42F &&
                loaded_records[1].value.material.model == nane::MaterialModel::unlit &&
                loaded_records[3].value.kind == nane::SceneNodeKind::point_light &&
                loaded_records[3].value.light.intensity_candela == 320.0F &&
                loaded_records[3].value.light.range == 14.0F &&
                loaded_records[4].value.kind == nane::SceneNodeKind::spot_light &&
                loaded_records[4].value.light.inner_cone_degrees == 12.0F &&
                loaded_records[4].value.light.outer_cone_degrees == 27.0F &&
                !loaded_records[3].value.light.voxel_gi && !loaded_records[4].value.light.voxel_gi &&
                loaded_records[4].value.light.cast_shadows && !loaded_records[3].value.light.cast_shadows &&
                loaded_scene.tone_mapper == nane::ToneMapper::gt7 &&
                loaded_scene.exposure == source_scene.exposure &&
                loaded_scene.weather == source_scene.weather && loaded_scene.snow_surface == source_scene.snow_surface &&
                loaded_scene.snow_cover == source_scene.snow_cover &&
                loaded_scene.lighting && loaded_scene.lighting->sun_tint == source_scene.lighting->sun_tint &&
                loaded_scene.lighting->sky_tint == source_scene.lighting->sky_tint &&
                loaded_scene.fog && loaded_scene.fog->enabled &&
                loaded_scene.fog->color == std::array{1.5F, 0.4F, 0.2F} &&
                loaded_scene.fog->density == 0.015F &&
                loaded_scene.fog->maximum_distance == 640.0F &&
                loaded_scene.fog->sun_directionality == 78 && loaded_scene.fog->filter_light_shafts &&
                loaded_scene.fog->sun_scattering == 2.35F && !loaded_scene.diagnostic_hud,
            "scene JSON preserves hierarchy, materials, lights and rendering settings");

        nlohmann::json valid_material_scene;
        { std::ifstream input(scene_file); input >> valid_material_scene; }
        const auto invalid_material_file = temporary_root / "invalid-material.scene.json";
        expect(loaded_scene.ocean_bathymetry && loaded_scene.ocean_bathymetry->samples_cm == bed->samples_cm &&
                   loaded_scene.ocean_bathymetry->origin_xz == bed->origin_xz &&
                   loaded_scene.ocean_bathymetry->size_xz == bed->size_xz &&
                   loaded_scene.ocean_bathymetry->datum_y == bed->datum_y,
               "coastal bathymetry retains its world bounds and signed elevations");
        auto invalid_bed = valid_material_scene;
        for (auto value : {nlohmann::json(32768), nlohmann::json(-32769), nlohmann::json(0.5),
                           nlohmann::json(std::numeric_limits<std::uint64_t>::max())}) {
            invalid_bed["ocean_bathymetry"]["samples_cm"][0] = value;
            { std::ofstream output(invalid_material_file); output << invalid_bed; }
            expect(!nane::load_scene_file(invalid_material_file, loaded_scene, error) &&
                       loaded_scene.ocean_bathymetry->samples_cm.front() == -32768,
                   "invalid bed sample leaves the previous scene intact");
        }
        for (const auto& invalid : {
                 nlohmann::json{{"wave_height", -0.1}},
                 nlohmann::json{{"wave_height", 11.0}},
                 nlohmann::json{{"wave_speed", -1.0}},
                 nlohmann::json{{"wave_length", 0.0}},
                 nlohmann::json{{"wave_length", 201.0}},
                 nlohmann::json{{"wave_direction_degrees", 361.0}},
                 nlohmann::json{{"wave_variation", 1.01}},
                 nlohmann::json{{"auto_wave_variation", 1}},
                 nlohmann::json{{"depth", -1.0}},
                 nlohmann::json{{"depth", 1e100}},
                 nlohmann::json{{"transparency", 1.1}},
                 nlohmann::json{{"foam", 1.1}},
                 nlohmann::json{{"sound_volume", -0.01}},
                 nlohmann::json{{"shore_reflections", -0.1}},
                 nlohmann::json{{"shore_reflections", 1.1}},
                 nlohmann::json{{"transparency", true}},
                 nlohmann::json{{"color", {1.0, -0.1, 0.0}}},
                 nlohmann::json{{"color", {1.0, 0.5}}}}) {
            auto invalid_scene = valid_material_scene;
            invalid_scene["nodes"][5]["ocean"].update(invalid);
            { std::ofstream output(invalid_material_file); output << invalid_scene; }
            const auto revision = loaded_scene.content_revision();
            expect(!nane::load_scene_file(invalid_material_file, loaded_scene, error) &&
                       loaded_scene.content_revision() == revision,
                   "invalid ocean JSON is rejected without replacing the current scene");
        }
        {
            auto local = valid_material_scene;
            local["nodes"][5]["kind"] = "stream";
            local["lod_error_pixels"] = 4.75;
            local["spherical_impostors"] = true;
            local["impostor_diameter_pixels"] = 120.F;
            local["vegetation_aa"] = true;
            local["foliage_alpha"] = {{"mode", "distance"}, {"distance_m", 135.F}};
            local["nodes"][5].erase("ocean");
            local["nodes"][5]["water"] = {{"sound_volume",0.23}, {"bend",-0.8}, {"flow_speed",2.1}};
            { std::ofstream output(invalid_material_file); output << local; }
            nane::SceneDocument stream_scene;
            std::vector<nane::SceneNodeRecord> water_records;
            expect(nane::load_scene_file(invalid_material_file,stream_scene,error) &&
                   nane::save_scene_file(stream_scene,invalid_material_file,error) &&
                   nane::load_scene_file(invalid_material_file,stream_scene,error), "stream scene round-trips");
            expect(stream_scene.spherical_impostors && stream_scene.impostor_diameter_pixels == 120.F,
                   "saved spherical impostors and switch diameter round-trip");
            expect(stream_scene.foliage_alpha == nane::FoliageAlphaSettings{nane::FoliageAlphaMode::distance, 135.F},
                   "saved leaf alpha mode and distance round-trip");
            expect(stream_scene.vegetation_aa, "saved vegetation AA round-trips");
            expect(stream_scene.lod_error_pixels == 4.75F, "saved polygon reduction round-trips");
            stream_scene.build_node_records(water_records);
            expect(water_records.size() == 6 && water_records[5].value.ocean.sound_volume == 0.23F &&
                   water_records[5].value.ocean.bend == -0.8F &&
                   water_records[5].value.ocean.width == nane::water_preset(nane::WaterKind::stream).width,
                   "flow shape, sound and omitted stream defaults persist");
            local["impostor_type"] = "hemi_octahedral";
            { std::ofstream output(invalid_material_file); output << local; }
            expect(nane::load_scene_file(invalid_material_file,stream_scene,error) &&
                   nane::save_scene_file(stream_scene,invalid_material_file,error) &&
                   nane::load_scene_file(invalid_material_file,stream_scene,error) &&
                   !stream_scene.spherical_impostors && stream_scene.impostor_type==nane::ImpostorType::hemi_octahedral,
                   "explicit type overrides legacy bool and round-trips");
            local["impostor_type"] = "per_model";
            local["model_impostors"] = {{"models/car.naneasset.json","hemi_octahedral"},
                {"models/tree.naneasset.json","spherical"},{"models/box.naneasset.json","off"}};
            local["impostor_quality"] = "balanced";
            { std::ofstream output(invalid_material_file); output << local; }
            expect(nane::load_scene_file(invalid_material_file,stream_scene,error) &&
                   nane::save_scene_file(stream_scene,invalid_material_file,error) &&
                   nane::load_scene_file(invalid_material_file,stream_scene,error) &&
                   stream_scene.impostor_type==nane::ImpostorType::per_model &&
                   stream_scene.impostor_quality==nane::ImpostorQuality::balanced &&
                   stream_scene.model_impostors.size()==3 &&
                   nane::model_impostor(stream_scene.model_impostors, "models/tree.naneasset.json")==nane::ImpostorType::spherical &&
                   nane::model_impostor(stream_scene.model_impostors, "models/box.naneasset.json")==nane::ImpostorType::off,
                   "per-model choices and card quality round-trip");
            for (const char* invalid : {"../escape.naneasset.json", "models/tree.naneasset.json"}) {
                auto bad = local;
                bad["model_impostors"][invalid] = invalid[0]=='.' ? "off" : "per_model";
                { std::ofstream output(invalid_material_file); output << bad; }
                expect(!nane::load_scene_file(invalid_material_file,stream_scene,error) &&
                    stream_scene.model_impostors.size()==3, "invalid model impostor overrides rejected transactionally");
            }
            auto legacy = valid_material_scene;
            legacy["nodes"][5].erase("ocean");
            { std::ofstream output(invalid_material_file); output << legacy; }
            nane::SceneDocument legacy_scene;
            expect(nane::load_scene_file(invalid_material_file, legacy_scene, error),
                   "legacy ocean without settings still loads");
            expect(legacy_scene.impostor_diameter_pixels == 48.F, "legacy scenes use the original impostor switch diameter");
            expect(legacy_scene.foliage_alpha == nane::FoliageAlphaSettings{}, "legacy scenes use the authored leaf alpha mask");
            for (const nlohmann::json& invalid : {nlohmann::json{{"mode", "typo"}}, nlohmann::json{{"mode", "distance"}, {"distance_m", 0}}}) {
                auto bad = legacy;
                bad["foliage_alpha"] = invalid;
                { std::ofstream output(invalid_material_file); output << bad; }
                expect(!nane::load_scene_file(invalid_material_file, legacy_scene, error) &&
                       legacy_scene.foliage_alpha == nane::FoliageAlphaSettings{}, "invalid foliage alpha settings are rejected transactionally");
            }
            for (const auto& invalid : {nlohmann::json(7), nlohmann::json(257), nlohmann::json("48")}) {
                auto bad = legacy;
                bad["impostor_diameter_pixels"] = invalid;
                { std::ofstream output(invalid_material_file); output << bad; }
                expect(!nane::load_scene_file(invalid_material_file, legacy_scene, error) &&
                       legacy_scene.impostor_diameter_pixels == 48.F, "invalid impostor diameter is rejected transactionally");
            }
            std::vector<nane::SceneNodeRecord> legacy_records;
            legacy_scene.build_node_records(legacy_records);
            expect(legacy_records.size() == 6 && legacy_records[5].value.ocean == nane::OceanSettings{},
                   "legacy ocean receives safe defaults");
            legacy["nodes"][1]["ocean"] = nlohmann::json::object();
            { std::ofstream output(invalid_material_file); output << legacy; }
            expect(!nane::load_scene_file(invalid_material_file, legacy_scene, error),
                   "ocean payload cannot be attached to a cube");
            auto invalid_save = source_scene;
            invalid_save.node(scene_ocean)->get().ocean.depth = std::numeric_limits<float>::quiet_NaN();
            expect(!nane::save_scene_file(invalid_save, scene_file, error),
                   "non-finite ocean settings are rejected before replacing the saved scene");
        }
        for (const auto& invalid : {nlohmann::json{{"ior", 0}}, nlohmann::json{{"ior", .99}},
                nlohmann::json{{"ior", 1e100}}, nlohmann::json{{"ior", true}},
                nlohmann::json{{"ior", "1.5"}}, nlohmann::json{{"model", "sss"}},
                nlohmann::json{{"model", 1}}, nlohmann::json{{"model", nullptr}}}) {
            auto invalid_scene = valid_material_scene;
            invalid_scene["nodes"][1]["pbr"].update(invalid);
            { std::ofstream output(invalid_material_file); output << invalid_scene; }
            const auto revision = loaded_scene.content_revision();
            expect(!nane::load_scene_file(invalid_material_file, loaded_scene, error) &&
                       loaded_scene.content_revision() == revision,
                   "invalid material JSON is rejected transactionally");
        }
        for (const auto& invalid : {
                 nlohmann::json{{"range", 0.0}},
                 nlohmann::json{{"intensity_candela", -1.0}},
                 nlohmann::json{{"color", nlohmann::json::array({1.0, 0.5})}}}) {
            auto invalid_scene = valid_material_scene;
            invalid_scene["nodes"][3]["light"].update(invalid);
            { std::ofstream output(invalid_material_file); output << invalid_scene; }
            const auto revision = loaded_scene.content_revision();
            expect(!nane::load_scene_file(invalid_material_file, loaded_scene, error) &&
                       loaded_scene.content_revision() == revision,
                   "invalid point-light JSON is rejected transactionally");
        }
        {
            auto invalid_scene = valid_material_scene;
            invalid_scene["nodes"][4]["light"]["inner_cone_degrees"] = 30.0;
            invalid_scene["nodes"][4]["light"]["outer_cone_degrees"] = 20.0;
            { std::ofstream output(invalid_material_file); output << invalid_scene; }
            const auto revision = loaded_scene.content_revision();
            expect(!nane::load_scene_file(invalid_material_file, loaded_scene, error) &&
                       loaded_scene.content_revision() == revision,
                   "inverted spot cone is rejected transactionally");
        }

        // A placeholder camera in a version-1 document must not change its old view.
        const auto camera_parent = source_scene.create_node("Camera rig", nane::SceneNodeKind::folder);
        const auto camera_id = source_scene.create_node("Start", nane::SceneNodeKind::camera, camera_parent);
        source_scene.node(camera_parent)->get().transform = {
            .translation = {10, 2, 3}, .rotation_degrees = {0, 90, 0}, .scale = {2, 2, 2}};
        source_scene.node(camera_id)->get().transform = {
            .translation = {0, 1, -3}, .rotation_degrees = {-12, 0, 0}};
        expect(!source_scene.startup_camera_pose() &&
                   nane::scene_startup_camera(source_scene).position() == glm::vec3(0, 4, 12),
               "legacy placeholder camera keeps original startup pose");
        source_scene.startup_camera = camera_id;
        const auto authored_camera = nane::scene_startup_camera(source_scene);
        expect(glm::length(authored_camera.position() - glm::vec3(4, 4, 3)) < .0001F &&
                   close_to(authored_camera.forward().x, -std::cos(glm::radians(12.0F)), .0001) &&
                   close_to(authored_camera.forward().y, -std::sin(glm::radians(12.0F)), .0001),
               "startup camera inherits rig translation scale and Euler orientation");
        expect(nane::scene_startup_camera(source_scene, 12.0).position() == glm::vec3(0, 4, 12),
               "explicit default CLI Z still overrides authored pose");
        source_scene.lighting = nane::LightingSettings{
            .background_gi = false, .background_clouds = false, .background_snow = false,
            .cycle = false, .cascade_cache = true, .hour = 17.2,
            .shadow_depth = nane::ShadowDepthFormat::d16, .sky_intensity = 3.0F, .gi_distance = 135.5F};
        nane::BakedProbeVolume probes;
        probes.enabled = false;
        probes.anchor = *source_scene.uuid(camera_parent);
        probes.maximum = {2, 3, 4};
        probes.dimensions = {2, 2, 2};
        probes.samples.resize(8);
        probes.samples[7][3] = -0.125F;
        source_scene.baked_probe_volume = probes;
        const auto startup_file = temporary_root / "startup.scene.json";
        expect(nane::save_scene_file(source_scene, startup_file, error) &&
                   nane::load_scene_file(startup_file, loaded_scene, error),
               "authored startup settings round trip");
        expect(loaded_scene.baked_probe_volume && !loaded_scene.baked_probe_volume->enabled &&
               loaded_scene.baked_probe_volume->anchor == probes.anchor &&
               loaded_scene.baked_probe_volume->samples == probes.samples, "baked directional probes round trip");
        probes.dimensions[0] = UINT32_MAX;
        expect(!probes.valid(), "oversize probe dimensions rejected before multiplication");
        probes.dimensions[0] = 2;
        probes.samples.pop_back();
        expect(!probes.valid(), "incomplete probe grid rejected");
        expect(loaded_scene.lighting && !loaded_scene.lighting->cycle &&
                   !loaded_scene.lighting->background_gi &&
                   !loaded_scene.lighting->background_clouds &&
                   !loaded_scene.lighting->background_snow &&
                   loaded_scene.lighting->gi_distance == 135.5F &&
                   close_to(loaded_scene.lighting->sky_intensity, 3.0, .0001) &&
                   loaded_scene.lighting->cascade_cache &&
                   loaded_scene.lighting->shadow_depth == nane::ShadowDepthFormat::d16 &&
                   close_to(loaded_scene.lighting->hour, 17.2, .0001) &&
                   glm::length(nane::scene_startup_camera(loaded_scene).position() -
                               authored_camera.position()) < .0001F,
               "round trip preserves camera node reference and fixed evening");
        for (const auto depth : {nane::ShadowDepthFormat::automatic, nane::ShadowDepthFormat::d32,
                                 nane::ShadowDepthFormat::d16}) {
            source_scene.lighting->shadow_depth = depth;
            expect(nane::save_scene_file(source_scene, startup_file, error) &&
                       nane::load_scene_file(startup_file, loaded_scene, error) &&
                       loaded_scene.lighting && loaded_scene.lighting->shadow_depth == depth,
                   "each shadow depth profile survives scene JSON round trip");
        }
        source_scene.lighting->shadow_depth = static_cast<nane::ShadowDepthFormat>(255);
        expect(!nane::save_scene_file(source_scene, startup_file, error),
               "scene writer rejects an invalid shadow depth enum");
        source_scene.lighting->shadow_depth = nane::ShadowDepthFormat::d16;
        source_scene.tone_mapper = static_cast<nane::ToneMapper>(255);
        expect(!nane::save_scene_file(source_scene, startup_file, error),
               "scene writer rejects an invalid tone mapper enum");
        source_scene.tone_mapper = nane::ToneMapper::gt7;
        const auto valid_fog = *source_scene.fog;
        source_scene.fog->density = std::numeric_limits<float>::quiet_NaN();
        expect(!nane::save_scene_file(source_scene, startup_file, error),
               "scene writer rejects invalid fog settings");
        source_scene.fog = valid_fog;
        expect(source_scene.reparent(scene_cube, camera_parent) &&
                   nane::save_scene_file(source_scene, startup_file, error) &&
                   nane::load_scene_file(startup_file, loaded_scene, error) &&
                   glm::length(nane::scene_startup_camera(loaded_scene).position() -
                               authored_camera.position()) < .0001F,
               "save remaps selected camera to serialized traversal index");
        const char *override_args[]{"test", "--time-of-day=14", "--gi", "off", "--camera-z=12"};
        const auto overrides = nane::parse_cli_options(5, override_args);
        const auto merged = nane::resolve_scene_lighting(overrides.options, source_scene.lighting);
        expect(overrides && overrides.options.camera_z_explicit && merged.hour == 14 &&
                   !merged.cycle && !merged.voxel_gi,
               "CLI overrides individual authored fields even at their default values");
        const char *range_args[]{"test", "--gi-distance=0"};
        const auto range_options = nane::parse_cli_options(2, range_args);
        expect(merged.gi_distance == 135.5F && range_options &&
                   nane::resolve_scene_lighting(range_options.options, source_scene.lighting).gi_distance == 0,
               "explicit automatic GI distance overrides only the authored range");
        const char *bad_range_args[]{"test", "--gi-distance=1537"};
        expect(!nane::parse_cli_options(2, bad_range_args), "reject excessive CLI GI distance");
        const char *legacy_args[]{"test", "--lighting=legacy"};
        const auto legacy_options = nane::parse_cli_options(2, legacy_args);
        const auto legacy_lighting = nane::resolve_scene_lighting(legacy_options.options, source_scene.lighting);
        expect(!legacy_lighting.dynamic && !legacy_lighting.voxel_gi && !legacy_lighting.cycle,
               "CLI legacy lighting disables dependent GI and clock");
        nlohmann::json startup_json;
        { std::ifstream input(startup_file); input >> startup_json; }
        expect(startup_json["lighting"]["shadow_depth"] == "d16",
               "scene JSON writes a stable string shadow depth profile");
        expect(startup_json["tone_mapper"] == "gt7" &&
                   startup_json["fog"]["enabled"] == true &&
                   startup_json["fog"]["color"].is_array() &&
                   startup_json["fog"]["color"].size() == 3U &&
                   close_to(startup_json["fog"]["color"][0].get<double>(), 1.5, 0.0001) &&
                   close_to(startup_json["fog"]["color"][1].get<double>(), 0.4, 0.0001) &&
                   close_to(startup_json["fog"]["color"][2].get<double>(), 0.2, 0.0001),
               "scene JSON writes stable tone-mapping and fog settings");
        const auto original_json = startup_json;
        const auto write_startup = [&] {
            std::ofstream output(startup_file);
            output << startup_json.dump();
        };
        for (const auto &bad : std::array<nlohmann::json, 4>{-1, 0, 999999, "camera"}) {
            startup_json = original_json;
            startup_json["startup_camera"] = bad;
            write_startup();
            const auto previous_size = loaded_scene.size();
            expect(!nane::load_scene_file(startup_file, loaded_scene, error) &&
                       loaded_scene.size() == previous_size && loaded_scene.lighting->hour == 17.2,
                   "invalid startup camera rejects transaction without changing document");
        }
        expect(!original_json["lighting"].contains("ray_tracing"), "saved scenes omit retired settings");
        for (const auto* legacy_mode : {"off", "shadows", "gi", "full"}) {
            startup_json = original_json;
            startup_json["lighting"]["ray_tracing"] = legacy_mode;
            write_startup();
            expect(nane::load_scene_file(startup_file, loaded_scene, error) &&
                       loaded_scene.lighting && loaded_scene.lighting->shadow_depth == nane::ShadowDepthFormat::d16 &&
                       loaded_scene.lighting->voxel_gi == source_scene.lighting->voxel_gi,
                   "legacy lighting loads with authored shadow and GI settings");
        }
        startup_json = original_json;
        startup_json["lighting"].erase("gi_distance");
        write_startup();
        expect(nane::load_scene_file(startup_file, loaded_scene, error) &&
                   loaded_scene.lighting && loaded_scene.lighting->gi_distance == 0,
               "scenes without a range use automatic GI cascades");
        for (const auto &bad : std::array<nlohmann::json, 17>{
                 nlohmann::json{{"gi_distance", -1}}, nlohmann::json{{"gi_distance", 1537}},
                 nlohmann::json{{"hour", 24}}, nlohmann::json{{"cycle", "off"}},
                 nlohmann::json{{"triangle_budget", 2048.5}},
                 nlohmann::json{{"shadow_resolution", 3072}},
                 nlohmann::json{{"cascade_cache", "on"}},
                 nlohmann::json{{"shadow_depth", "d24"}},
                 nlohmann::json{{"shadow_depth", "D16"}},
                 nlohmann::json{{"shadow_depth", ""}},
                 nlohmann::json{{"shadow_depth", 16}},
                 nlohmann::json{{"shadow_depth", true}},
                 nlohmann::json{{"shadow_depth", nullptr}},
                 nlohmann::json{{"shadow_depth", nlohmann::json::array({"d16"})}},
                 nlohmann::json{{"shadow_depth", nlohmann::json{{"format", "d16"}}}},
                 nlohmann::json{{"dynamic", false}, {"voxel_gi", true}},
                 nlohmann::json{{"gi_extent", 1e100}}}) {
            startup_json = original_json;
            startup_json["lighting"] = bad;
            write_startup();
            expect(!nane::load_scene_file(startup_file, loaded_scene, error) &&
                       loaded_scene.lighting &&
                       loaded_scene.lighting->shadow_depth == nane::ShadowDepthFormat::d16,
                   "invalid lighting types ranges and combinations are rejected");
        }
        for (const auto& bad : std::array<nlohmann::json, 4>{
                 nlohmann::json{"GT7"}, nlohmann::json{""}, nlohmann::json{2},
                 nlohmann::json{nullptr}}) {
            startup_json = original_json;
            startup_json["tone_mapper"] = bad;
            write_startup();
            expect(!nane::load_scene_file(startup_file, loaded_scene, error) &&
                       loaded_scene.tone_mapper == nane::ToneMapper::gt7,
                   "invalid tone mapper rejects scene transactionally");
        }
        for (const auto& bad : std::array<nlohmann::json, 5>{
                 nlohmann::json{{"enabled", "yes"}},
                 nlohmann::json{{"density", -1.0}},
                 nlohmann::json{{"color", {1.0, 2.0}}},
                 nlohmann::json{{"color", {1.0, 2.0, 17.0}}},
                 nlohmann::json{{"start_distance", 500.0}, {"maximum_distance", 100.0}}}) {
            startup_json = original_json;
            startup_json["fog"] = bad;
            write_startup();
            expect(!nane::load_scene_file(startup_file, loaded_scene, error) &&
                       loaded_scene.fog && loaded_scene.fog->density == 0.015F,
                   "invalid fog settings reject scene transactionally");
        }
        startup_json = original_json;
        startup_json["lighting"] = {{"hour", 17.2}, {"cycle", false}};
        write_startup();
        expect(nane::load_scene_file(startup_file, loaded_scene, error) &&
                   loaded_scene.lighting->dynamic && loaded_scene.lighting->voxel_gi &&
                   loaded_scene.lighting->background_gi &&
                   loaded_scene.lighting->background_clouds &&
                   loaded_scene.lighting->background_snow &&
                   loaded_scene.lighting->shadow_resolution == 2048 &&
                   loaded_scene.lighting->shadow_depth == nane::ShadowDepthFormat::automatic &&
                   !loaded_scene.lighting->cascade_cache,
               "partial lighting gets current safe defaults");
        expect(source_scene.destroy_subtree(camera_parent), "delete authored camera rig");
        expect(nane::save_scene_file(source_scene, startup_file, error) &&
                   nane::load_scene_file(startup_file, loaded_scene, error) &&
                   !loaded_scene.startup_camera,
               "deleted camera selection is omitted rather than binding a reused slot");

        nane::SceneDocument invalid_model_scene;
        static_cast<void>(invalid_model_scene.create_node(
            "Missing asset",
            nane::SceneNodeKind::model));
        expect(
            !nane::save_scene_file(
                invalid_model_scene,
                temporary_root / "invalid-model.scene.json",
                error),
            "scene save rejects a model without an asset path");

        const std::filesystem::path legacy_scene_file =
            temporary_root / "legacy.scene.json";
        {
            std::ofstream legacy(legacy_scene_file);
            legacy
                << "{\"format\":\"nane_scene\","
                   "\"version\":1,\"nodes\":[{"
                   "\"name\":\"Legacy\",\"kind\":\"cube\","
                   "\"parent\":null,\"visible\":true,"
                   "\"expanded\":true,\"transform\":{"
                   "\"translation\":[0,0,0],"
                   "\"rotation_degrees\":[0,0,0],"
                   "\"scale\":[1,1,1]},"
                   "\"color\":[0.2,0.4,0.8,1]}]}";
        }
        nane::SceneDocument legacy_scene;
        expect(
            nane::load_scene_file(
                legacy_scene_file, legacy_scene, error),
            "legacy scene JSON without PBR data remains supported");
        std::vector<nane::SceneNodeRecord> legacy_records;
        legacy_scene.build_node_records(legacy_records);
        expect(
            legacy_records.size() == 1U &&
                legacy_scene.weather == nane::WeatherSettings{} && !legacy_scene.snow_surface.enabled &&
                !legacy_scene.vegetation_aa &&
                !legacy_scene.tone_mapper && !legacy_scene.fog &&
                close_to(
                    legacy_records[0].value.material.base_color.b,
                    0.8,
                    0.0001) &&
                close_to(
                    legacy_records[0].value.material.metallic,
                    0.0,
                    0.0001) &&
                close_to(
                    legacy_records[0].value.material.roughness,
                    0.65,
                    0.0001) &&
                close_to(
                    legacy_records[0]
                        .value.material.ambient_occlusion,
                    1.0,
                    0.0001),
            "legacy scene JSON receives safe PBR defaults");

        const std::filesystem::path invalid_scene_file =
            temporary_root / "invalid.scene.json";
        {
            std::ofstream invalid(invalid_scene_file);
            invalid
                << "{\"format\":\"nane_scene\","
                   "\"version\":1,\"nodes\":[{"
                   "\"name\":\"Invalid\",\"kind\":\"cube\","
                   "\"parent\":1,\"visible\":true,"
                   "\"expanded\":true,\"transform\":{"
                   "\"translation\":[0,0,0],"
                   "\"rotation_degrees\":[0,0,0],"
                   "\"scale\":[1,1,1]},"
                   "\"color\":[1,1,1,1]}]}";
        }
        nane::SceneDocument unchanged =
            nane::SceneDocument::make_default();
        const std::uint32_t unchanged_size = unchanged.size();
        expect(!nane::load_startup_scene(invalid_scene_file, unchanged, error) &&
                   !error.empty() && unchanged.size() == unchanged_size,
               "invalid local game is not silently replaced by the technical scene");
        expect(
            !nane::load_scene_file(
                invalid_scene_file, unchanged, error) &&
                unchanged.size() == unchanged_size,
            "invalid scene load leaves the current document unchanged");

        const std::filesystem::path escaping_asset_scene_file =
            temporary_root / "escaping-asset.scene.json";
        {
            std::ofstream invalid(escaping_asset_scene_file);
            invalid
                << "{\"format\":\"nane_scene\","
                   "\"version\":1,\"nodes\":[{"
                   "\"name\":\"Escaping\",\"kind\":\"model\","
                   "\"asset_path\":\"../outside.naneasset.json\","
                   "\"parent\":null,\"visible\":true,"
                   "\"expanded\":true,\"transform\":{"
                   "\"translation\":[0,0,0],"
                   "\"rotation_degrees\":[0,0,0],"
                   "\"scale\":[1,1,1]},"
                   "\"color\":[1,1,1,1]}]}";
        }
        expect(
            !nane::load_scene_file(
                escaping_asset_scene_file, unchanged, error) &&
                unchanged.size() == unchanged_size,
            "scene load rejects an asset-root escape transactionally");

        filesystem_error.clear();
        static_cast<void>(std::filesystem::remove_all(
            temporary_root, filesystem_error));
        expect(
            !filesystem_error,
            "asset browser test directory is removed");
    }

    const auto run_uuid_tests = []() {
        const nane::SceneUuid generated = nane::generate_scene_uuid();
        const std::string text = nane::format_scene_uuid(generated);
        const auto reparsed = nane::parse_scene_uuid(text);
        std::string uppercase = text;
        for (char& ch : uppercase) {
            if (ch >= 'a' && ch <= 'f') {
                ch = static_cast<char>(ch - 'a' + 'A');
            }
        }
        expect(
            static_cast<bool>(generated) &&
                text.size() == nane::scene_uuid_text_length &&
                text[14] == '4' &&
                reparsed == generated &&
                nane::parse_scene_uuid(uppercase) == generated,
            "RFC 9562 v4 UUID formats and parses case-insensitively");
        for (const char* bad_uuid : {
                 "",
                 "00000000-0000-0000-0000-000000000000",
                 "12345678_1234_4234_8234_123456789abc",
                 "12345678-1234-4234-8234-123456789abg",
                 "12345678-1234-4234-8234-123456789ab",
                 "12345678-1234-4234-8234-123456789abcd"}) {
            expect(
                !nane::parse_scene_uuid(bad_uuid),
                "UUID parser rejects zero and malformed strings");
        }

        nane::SceneDocument scene;
        const nane::SceneUuid explicit_uuid =
            nane::deterministic_scene_uuid(0xABCD1234ULL, 1U);
        const auto root = scene.create_node_with_uuid(
            "Root", nane::SceneNodeKind::folder, explicit_uuid);
        expect(
            root && scene.uuid(root) == explicit_uuid &&
                scene.find_by_uuid(explicit_uuid) == root &&
                !scene.create_node_with_uuid(
                    "Duplicate", nane::SceneNodeKind::cube, explicit_uuid) &&
                !scene.create_node_with_uuid(
                    "Zero", nane::SceneNodeKind::cube, nane::SceneUuid{}),
            "SceneDocument enforces non-zero unique persistent UUIDs");

        const auto child = scene.create_node(
            "TriggerZone", nane::SceneNodeKind::folder, root);
        const nane::ColliderComponent authored_collider{
            .center_offset = {0.25F, 1.0F, -0.5F},
            .half_extents = {2.5F, 1.5F, 3.0F},
            .radius = 0.75F,
            .half_height = 1.25F,
            .collision_layer = 2U,
            .collision_mask = 0x0000000FU,
            .shape = nane::ColliderShape::capsule,
            .enabled = true,
            .is_trigger = true,
        };
        expect(
            scene.set_collider(child, authored_collider) &&
                scene.has_collider(child) &&
                scene.collider(child)->get() == authored_collider,
            "ColliderComponent attaches to scene nodes via SparseComponentPool");
        nane::ColliderComponent bad_collider = authored_collider;
        bad_collider.radius = -1.0F;
        expect(
            !scene.set_collider(child, bad_collider) &&
                scene.collider(child)->get() == authored_collider,
            "SceneDocument rejects out-of-range collider components");

        const nane::SceneDocument undo_snapshot = scene;
        std::uint32_t duplicated_count = 0U;
        std::string error;
        const auto dup_root = nane::duplicate_scene_subtree(
            scene, root, duplicated_count, error);
        std::vector<nane::SceneNodeRecord> records;
        scene.build_node_records(records);
        expect(
            dup_root && duplicated_count == 2U && records.size() == 4U &&
                records[2].uuid != records[0].uuid &&
                records[3].uuid != records[1].uuid &&
                records[3].collider == authored_collider,
            "duplicate_scene_subtree mints fresh UUIDs while preserving ColliderComponent");

        expect(
            scene.destroy_subtree(root) &&
                !scene.find_by_uuid(explicit_uuid) &&
                scene.colliders().size() == 1U &&
                undo_snapshot.find_by_uuid(explicit_uuid) == root &&
                undo_snapshot.collider(child)->get() == authored_collider,
            "destroy_subtree cleans UUID index and component pools while value snapshots stay intact");

        for (int cycle = 0; cycle < 256; ++cycle) {
            const auto temp = scene.create_node("Temp", nane::SceneNodeKind::cube);
            const auto temp_uuid = *scene.uuid(temp);
            expect(
                scene.find_by_uuid(temp_uuid) == temp &&
                    scene.destroy_subtree(temp) &&
                    !scene.find_by_uuid(temp_uuid),
                "UUID table tombstone rehashing stays accurate across churn");
        }

        std::error_code fs_err;
        const auto uuid_dir =
            std::filesystem::temp_directory_path(fs_err) /
            ("nane_uuid_io_" +
             std::to_string(
                 std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(uuid_dir, fs_err);
        const auto uuid_scene_path = uuid_dir / "uuid_collider.scene.json";

        nane::SceneDocument io_scene;
        const auto cam_node = io_scene.create_node(
            "StartCam", nane::SceneNodeKind::camera);
        io_scene.node(cam_node)->get().transform.translation = {1.0F, 3.0F, 9.0F};
        io_scene.startup_camera = cam_node;
        const auto trigger_node = io_scene.create_node(
            "Checkpoint", nane::SceneNodeKind::folder);
        expect(
            io_scene.set_collider(trigger_node, authored_collider),
            "attach collider before scene save");
        const auto cam_uuid = *io_scene.uuid(cam_node);
        const auto trigger_uuid = *io_scene.uuid(trigger_node);
        expect(
            nane::save_scene_file(io_scene, uuid_scene_path, error),
            "save scene with UUIDs and collider components");

        nane::SceneDocument loaded_io;
        expect(
            nane::load_scene_file(uuid_scene_path, loaded_io, error),
            "load scene with UUIDs and collider components");
        const auto loaded_cam = loaded_io.find_by_uuid(cam_uuid);
        const auto loaded_trigger = loaded_io.find_by_uuid(trigger_uuid);
        expect(
            loaded_cam && loaded_trigger &&
                loaded_io.startup_camera == loaded_cam &&
                loaded_io.collider(loaded_trigger) &&
                loaded_io.collider(loaded_trigger)->get() == authored_collider,
            "scene_io round-trips persistent UUIDs and ColliderComponent payloads");

        nlohmann::json raw_json;
        {
            std::ifstream in(uuid_scene_path);
            in >> raw_json;
        }
        raw_json["startup_camera"] = nane::format_scene_uuid(cam_uuid);
        {
            std::ofstream out(uuid_scene_path);
            out << raw_json.dump();
        }
        expect(
            nane::load_scene_file(uuid_scene_path, loaded_io, error) &&
                loaded_io.startup_camera == loaded_io.find_by_uuid(cam_uuid),
            "scene_io resolves startup_camera specified by UUID string");

        auto dup_uuid_json = raw_json;
        dup_uuid_json["nodes"][1]["uuid"] = dup_uuid_json["nodes"][0]["uuid"];
        {
            std::ofstream out(uuid_scene_path);
            out << dup_uuid_json.dump();
        }
        const auto rev_before = loaded_io.content_revision();
        expect(
            !nane::load_scene_file(uuid_scene_path, loaded_io, error) &&
                loaded_io.content_revision() == rev_before,
            "scene_io transactionally rejects duplicate node UUIDs");

        auto bad_comp_json = raw_json;
        bad_comp_json["nodes"][1]["components"]["unknown_component"] =
            nlohmann::json::object();
        {
            std::ofstream out(uuid_scene_path);
            out << bad_comp_json.dump();
        }
        expect(
            !nane::load_scene_file(uuid_scene_path, loaded_io, error) &&
                loaded_io.content_revision() == rev_before,
            "scene_io transactionally rejects unknown node components");

        std::filesystem::remove_all(uuid_dir, fs_err);
    };
    run_uuid_tests();

    const auto run_prefab_tests = [&project]() {
        std::error_code fs_err;
        const auto prefab_dir =
            std::filesystem::temp_directory_path(fs_err) /
            ("nane_prefab_io_" +
             std::to_string(
                 std::chrono::steady_clock::now().time_since_epoch().count()));
        const auto asset_root = prefab_dir / "assets";
        std::filesystem::create_directories(asset_root, fs_err);
        std::string error;

        {
            using enum nane::ParticlePreset;
            constexpr auto emitter_kind = nane::SceneNodeKind::particle_emitter;
            nane::VfxSettings legacy;
            expect(nane::read_vfx({{"particles", 96}, {"lifetime", 2}, {"speed", 1.2}, {"radius", 0.08}},
                emitter_kind, legacy) && legacy == nane::VfxSettings{}, "legacy emitters retain their original motion and tint");
            auto layer = nane::particle_preset(lightning);
            auto invalid = nane::encode_vfx(layer.settings, emitter_kind);
            invalid["seed"] = UINT64_MAX;
            expect(!nane::read_vfx(invalid, emitter_kind, legacy), "oversized particle seeds cannot wrap");
            layer.settings.cpu_simulation = true;
            expect(!nane::valid_particle_emitter(layer.settings), "CPU ribbons are rejected");

            nane::SceneDocument effects;
            const auto root = effects.create_node("Storm", nane::SceneNodeKind::folder);
            for (auto preset : {fire, smoke, lightning}) {
                const auto id = effects.create_node("Layer", emitter_kind, root);
                auto& node = effects.node(id)->get();
                const auto preset_layer = nane::particle_preset(preset);
                node.vfx = preset_layer.settings;
                node.vfx.seed = 12345;
                node.vfx.cpu_simulation = preset == smoke;
                node.material.base_color = preset_layer.color;
            }
            std::vector<nane::SceneGpuInstance> cubes;
            std::vector<nane::SceneModelInstance> models;
            std::vector<nane::ScenePunctualLight> lights;
            const auto layers = [&](nane::SceneDocument& d) { return d.build_render_view(cubes, models, lights).effects; };
            const auto same = [](const auto& a, const auto& b) { return a.settings == b.settings && a.color == b.color; };
            const auto original = layers(effects);
            nane::SceneDocument scene_copy, prefab_copy;
            nane::PrefabInstantiateResult copy;
            const auto particle_root = prefab_dir / "particle_assets";
            std::filesystem::create_directories(particle_root, fs_err);
            const auto scene_file = particle_root / "particles.json";
            const std::string prefab = "prefabs/storm.naneprefab.json";
            expect(original.size() == 3 && nane::save_scene_file(effects, scene_file, error) &&
                nane::load_scene_file(scene_file, scene_copy, error) && std::ranges::equal(original, layers(scene_copy), same),
                "scene round trip preserves all particle layers");
            expect(nane::save_prefab_file(effects, root, particle_root, prefab, error) &&
                nane::instantiate_prefab_file(prefab_copy, particle_root, prefab, {}, copy, error) &&
                copy.instantiated_nodes == 4 && std::ranges::equal(original, layers(prefab_copy), same),
                "compound particle prefab retains its layers");

            nane::ParticleBursts bursts;
            const auto bolt = nane::particle_preset(lightning);
            const auto puff = nane::particle_preset(smoke);
            const glm::mat4 world(1.F);
            expect(bursts.emit(bolt, world) && bursts.emit(puff, world), "trigger multiple particle bursts");
            bursts.advance(1.0);
            expect(bursts.active().size() == 2 && bursts.active()[0].age == 0, "new bursts receive a full first frame");
            bursts.advance(bolt.settings.lifetime);
            expect(bursts.active().size() == 1 && bursts.active()[0].layer.settings == puff.settings,
                "expiring one burst preserves other layers");
            for (std::size_t i = 1; i < bursts.capacity; ++i) expect(bursts.emit(bolt, world), "fill particle burst pool");
            expect(!bursts.emit(bolt, world) && bursts.peak() == bursts.capacity, "burst budget rejects overflow");
            bursts.clear();
            expect(bursts.empty() && bursts.peak() == 0 && bursts.emit(puff, world), "clearing releases burst slots");
        }

        const auto* scatter = nane_service<NaneScatterV1>(project.services, "nane.vegetation.scatter");
        if (project.services.find) expect(scatter && scatter->place, "integration pass requires Scatter");
        if (scatter) {
            nane::SceneDocument meadow;
            const auto parent = meadow.create_node("Meadow", nane::SceneNodeKind::folder);
            meadow.node(parent)->get().transform.translation = {10, 3, 20};
            nane::VegetationLayer recipe{.candidates = 4096, .seed = 42, .width = 24, .depth = 20};
            const auto anchor = nane::vegetation_placement(*scatter, recipe, 0);
            expect(anchor && std::abs((*anchor)[3].x - (-9.376727F)) < 0.00001F &&
                   std::abs((*anchor)[3].z - (-9.015719F)) < 0.00001F &&
                   std::abs((*anchor)[1].y - 1.137146F) < 0.00001F,
                   "version one seed 42 retains its authored position and scale");
            {
                auto varied = recipe;
                varied.height_variation = .4F;
                varied.yaw_range_degrees = 200.F;
                varied.maximum_lean_degrees = 12.F;
                const auto restored = nane::decode_vegetation_layer(nane::encode_vegetation_layer(varied));
                expect(restored && restored->maximum_lean_degrees == 12.F && restored->yaw_range_degrees == 200.F &&
                       restored->height_variation == .4F, "vegetation shape and rotation survive scene save");
                bool upright_axis_changed = false, stretched = false;
                for (unsigned i = 0; i < 32; ++i) {
                    const auto old = *nane::vegetation_placement(*scatter, recipe, i);
                    const auto matrix = *nane::vegetation_placement(*scatter, varied, i);
                    const glm::vec3 right{matrix[0]}, up{matrix[1]}, forward{matrix[2]};
                    const float ratio = glm::length(up) / glm::length(right);
                    expect(matrix[3] == old[3] && matrix == *nane::vegetation_placement(*scatter, varied, i) &&
                           std::abs(glm::dot(right, up)) < 1.e-5F && glm::dot(glm::cross(right, up), forward) > 0.F &&
                           ratio >= .5999F && ratio <= 1.4001F && glm::normalize(up).y >= std::cos(glm::radians(12.F))-1.e-5F,
                           "varied trees remain rooted, deterministic and inside their angle and scale limits");
                    upright_axis_changed |= std::abs(up.x) > .01F;
                    stretched |= std::abs(ratio - 1.F) > .1F;
                }
                expect(upright_axis_changed && stretched, "per-tree height and lean vary across the seeded layer");
            }
            {
                nane::VegetationLayer tiled{.width = 3.2F, .depth = 2.4F, .tile_pitch = 1.0F};
                tiled.heightfield = nane::VegetationHeightfield{2, 2, {0, 60, 120, 180}};
                const auto restored = nane::decode_vegetation_layer(nane::encode_vegetation_layer(tiled));
                expect(restored && restored->tile_pitch == 1 && nane::vegetation_placement_count(*restored) == 6,
                    "rectangular tiled layer round-trips with a fitted 3 by 2 grid");
                bool covered = true;
                for (unsigned i = 0; i < 6; ++i) {
                    const auto m = *nane::vegetation_placement(*scatter, tiled, i);
                    const float cell_x = tiled.width / 3, cell_z = tiled.depth / 2;
                    for (float dx : {-0.5F, 0.5F}) for (float dz : {-0.5F, 0.5F}) {
                        const glm::vec4 p = m * glm::vec4(dx, 0, dz, 1);
                        const float gx = (p.x + tiled.width * 0.5F) / cell_x;
                        const float gz = (p.z + tiled.depth * 0.5F) / cell_z;
                        covered &= std::abs(gx - std::round(gx)) < 0.00001F && std::abs(gz - std::round(gz)) < 0.00001F &&
                            std::abs(gx - (static_cast<float>(i % 3) + 0.5F)) < 0.50001F &&
                            std::abs(gz - (static_cast<float>(i / 3) + 0.5F)) < 0.50001F &&
                            std::abs(p.y - (gx / 3 * 0.6F + gz / 2 * 1.2F)) < 0.00001F;
                    }
                }
                expect(covered, "all quarter-turned corners meet on the same terrain plane up to the outer edges");
                tiled.mask = {3, 1, {255, 0, 255}};
                expect(nane::vegetation_placement(*scatter, tiled, 0) && !nane::vegetation_placement(*scatter, tiled, 1) &&
                    nane::vegetation_placement(*scatter, tiled, 2) && !nane::vegetation_placement(*scatter, tiled, 6),
                    "mask removes just the designated tile columns and the fitted rectangle bounds placement");
                tiled.width = tiled.depth = 8192;
                tiled.tile_pitch = 0.05F;
                expect(!nane::valid_vegetation_layer(tiled), "tile grids reject candidate overflow before expansion");
            }
            {
                auto hillside = recipe;
                hillside.heightfield = nane::VegetationHeightfield{2, 2, {-100, 0, 200, 800}};
                auto encoded = nane::encode_vegetation_layer(hillside);
                const auto restored = nane::decode_vegetation_layer(encoded);
                bool lower = false, upper = false, matches = true;
                for (unsigned i = 0; restored && i < 64; ++i) {
                    const auto root = (*nane::vegetation_placement(*scatter, *restored, i))[3];
                    const float u = root.x / hillside.width + 0.5F, v = root.z / hillside.depth + 0.5F;
                    const float height = u + v <= 1 ? -1 + u + 3 * v : 8 * (u + v - 1) + 2 * (1 - u);
                    lower |= u + v <= 1;
                    upper |= u + v > 1;
                    matches &= std::abs(root.y - height) < 0.00001F;
                }
                expect(lower && upper && matches, "terrain layers round-trip and ground both triangles in local space");
                encoded["heightfield"]["samples_cm"][0] = 65536U;
                expect(!nane::decode_vegetation_layer(encoded), "reject out-of-range terrain heights");
                encoded["heightfield"]["samples_cm"] = {0, 0};
                expect(!nane::decode_vegetation_layer(encoded), "reject truncated terrain grids");
            }
            const auto layer_root = asset_root / "vegetation_fixture";
            std::filesystem::create_directories(layer_root, fs_err);
            const auto png_file = layer_root / "density.png";
            const auto png = nane::encode_png_rgba(std::array<std::uint8_t, 8>{0,0,0,255, 255,255,255,255}, 2, 1);
            {
                std::ofstream file(png_file, std::ios::binary);
                file.write(reinterpret_cast<const char*>(png.bytes.data()), static_cast<std::streamsize>(png.bytes.size()));
            }
            expect(nane::import_density_mask(png_file, recipe.mask, error) &&
                   recipe.mask.pixels == std::vector<std::uint8_t>{0, 255}, "import PNG luminance in authored order");
            auto painted = recipe.mask;
            expect(painted.paint(0.001F, 0.999F, 0.01F, 128) && painted.pixels == std::vector<std::uint8_t>{128, 255} &&
                   !painted.paint(0.001F, 0.999F, 0.01F, 128), "small brush paints the indicated imported texel");
            nane::VegetationDensityMask uniform;
            expect(uniform.paint(1, 0, 0.05F, 0) && uniform.width == 64 && uniform.pixels[63] == 0 &&
                   uniform.pixels.back() == 255, "painting a uniform mask allocates an editable grid at the edge");
            const auto layer = nane::create_vegetation_layer(meadow, "Grass", "plants/grass.naneasset.json",
                parent, {}, recipe, error);
            std::vector<nane::SceneGpuInstance> cubes;
            std::vector<nane::SceneModelInstance> models;
            std::vector<nane::ScenePunctualLight> lights;
            const auto build = [&](nane::SceneDocument& scene) { return scene.build_render_view(cubes, models, lights, project.services); };
            const auto first = build(meadow);
            expect(layer && meadow.size() == 2 && models.size() > 1900 && models.size() < 2200 &&
                   !first.vegetation_overflow && std::ranges::all_of(models, [&](const auto& m) {
                       return m.layer_id == layer && !m.id && m.model_row_0.w >= 10 && m.model_row_0.w < 22 &&
                              m.model_row_1.w == 3 && m.model_row_2.w >= 10 && m.model_row_2.w < 30;
                   }), "one masked layer expands on the correct side of its parent without registering plant nodes");
            const auto expected = models;
            const auto same_rows = [](const auto& a, const auto& b) {
                return a.model_row_0 == b.model_row_0 && a.model_row_1 == b.model_row_1 && a.model_row_2 == b.model_row_2;
            };
            const auto scene_file = layer_root / "meadow.json";
            const nane::ObjectLod grass_lod{1.5F, .45F, 3};
            const nane::ObjectLod picked_lod{2.F, 0.F, 1};
            const auto picked = expected.back().placement;
            {
                auto hierarchy = meadow;
                hierarchy.node(parent)->get().lod = grass_lod;
                hierarchy.node(layer)->get().placement_lods =
                    std::make_shared<const std::vector<nane::PlacementLod>>(
                        std::vector<nane::PlacementLod>{{picked, picked_lod}});
                const auto branch = hierarchy.create_node("Nested", nane::SceneNodeKind::folder, parent);
                const auto model = hierarchy.create_node("Same asset", nane::SceneNodeKind::model, branch);
                hierarchy.node(model)->get().asset_path = "plants/grass.naneasset.json";
                build(hierarchy);
                expect(models.size() == expected.size() + 1 && models.front().lod == grass_lod &&
                       models[expected.size() - 1].lod == picked_lod && models.back().lod == grass_lod,
                       "folder policy reaches nested models and scattered placements independently");
                hierarchy.node(branch)->get().lod = picked_lod;
                build(hierarchy);
                expect(models.back().lod == picked_lod && models.front().lod == grass_lod,
                       "nearest override wins without changing another instance of the asset");
                hierarchy.node(model)->get().lod = nane::ObjectLod{};
                hierarchy.mark_content_changed();
                nane::SceneDocument saved;
                expect(nane::save_scene_file(hierarchy,scene_file,error) && nane::load_scene_file(scene_file,saved,error) &&
                       build(saved).models.size() == expected.size()+1 && models.back().lod == nane::ObjectLod{} &&
                       models[expected.size()-1].lod == picked_lod && models.front().lod == grass_lod,
                       "explicit default and sparse placement overrides survive scene IO");
                hierarchy.node(model)->get().lod.reset();
                hierarchy.node(branch)->get().lod.reset();
                build(hierarchy);
                expect(models.back().lod == grass_lod, "clearing child overrides restores inheritance");
                hierarchy.node(layer)->get().lod = nane::ObjectLod{0.F,1.F,6};
                expect(!nane::save_scene_file(hierarchy,scene_file,error), "invalid LOD cannot be saved");
            }
            nane::SceneDocument loaded;
            expect(nane::save_scene_file(meadow, scene_file, error) && nane::load_scene_file(scene_file, loaded, error) &&
                   loaded.size() == 2 && std::ranges::equal(build(loaded).models, expected, same_rows),
                   "scene round trip reconstructs every masked transform exactly");
            nane::PrefabInstantiateResult copy;
            nane::SceneDocument prefab;
            const std::string path = "prefabs/meadow.naneprefab.json";
            expect(nane::save_prefab_file(meadow, parent, layer_root, path, error, {.zero_root_translation = false}) &&
                   nane::instantiate_prefab_file(prefab, layer_root, path, {}, copy, error) &&
                   copy.instantiated_nodes == 2 && std::ranges::equal(build(prefab).models, expected, same_rows),
                   "prefabs retain the layer and its embedded mask");
            {
                nane::SceneDocument grove;
                const auto id = grove.create_node("Grove",nane::SceneNodeKind::vegetation_preset);
                auto src = std::make_shared<nane::PlantingSources>();
                auto tile = std::make_shared<nane::VegetationLayer>();
                tile->tile_pitch = tile->width = tile->depth = 10.F;
                src->patches.push_back({"plants/full.naneasset.json",{},nane::PlantingCover::forest,{},tile,0});
                auto& stand = src->stands.emplace_back();
                stand.density_models = {"plants/quarter.naneasset.json","plants/half.naneasset.json"};
                for (float x : {-3.F,-1.F,1.F,3.F}) {
                    glm::mat4 m{1.F}; m[3].x = x;
                    stand.trees.push_back({"plants/tree.naneasset.json",m});
                }
                stand.root_radius = 3.F;
                nane::VegetationPreset p;
                p.sources = src;
                const auto apply = [&]() {
                    grove.node(id)->get().planting = std::make_shared<const nane::VegetationPreset>(p);
                    grove.mark_content_changed();
                    return build(grove);
                };
                expect(!apply().vegetation_overflow && models.size()==1 && models[0].asset_path==src->patches[0].asset,
                       "full density draws one intact stand owned by the planting preset");
                p.density=.5F;
                expect(!apply().vegetation_overflow && models.size()==1 && models[0].asset_path==stand.density_models[1],
                       "half density keeps distributed trees inside the same stand");
                p.density=1;
                p.clearings.push_back({"Glade",{},{2.F,2.F},35.F,{}});
                expect(!apply().vegetation_overflow && models.size()==2 && models[0].layer_id==id,
                       "a clearing cuts individual roots inside a stand");
                const auto member = models[0].placement;
                grove.node(id)->get().lod = grass_lod;
                grove.node(id)->get().placement_lods = std::make_shared<const std::vector<nane::PlacementLod>>(
                    std::vector<nane::PlacementLod>{{member, picked_lod}});
                expect(nane::save_scene_file(grove,scene_file,error) && nane::load_scene_file(scene_file,loaded,error) &&
                       loaded.size()==1 && build(loaded).models.size()==2 && models[0].lod==picked_lod &&
                       models[1].lod==grass_lod, "separate stand members retain individual and preset LOD in a scene");
                nane::SceneDocument instance;
                expect(nane::save_prefab_file(grove,id,layer_root,path,error) &&
                       nane::instantiate_prefab_file(instance,layer_root,path,{},copy,error) &&
                       build(instance).models.size()==2 && models[0].lod==picked_lod && models[1].lod==grass_lod,
                       "placement overrides survive prefab instantiation");
                p.mask_offset.x = 20;
                expect(!apply().vegetation_overflow && models.size()==1 && models[0].asset_path==src->patches[0].asset,
                       "moving the clearing restores the original whole stand");
                expect(models.front().lod == grass_lod && models.front().placement != member,
                       "an instance override never transfers to a different compacted draw");
                p.density=0;
                expect(!apply().vegetation_overflow && models.empty(), "zero planting density clears every generated tree");
            }
            const auto old = meadow;
            recipe.mask.pixels.front() = 128;
            meadow.node(layer)->get().vegetation = std::make_shared<const nane::VegetationLayer>(recipe);
            build(meadow);
            expect(models.size() > expected.size() + 800 && models.size() < expected.size() + 1200 &&
                   std::ranges::equal(models | std::views::filter([](const auto& m) { return m.model_row_0.w >= 10; }),
                                      expected, same_rows), "painting gray adds stable density only to edited texels");
            auto restored = nane::SceneHistoryDelta(old, meadow).restore(meadow);
            expect(std::ranges::equal(build(restored).models, expected, same_rows), "undo restores the exact layout");
            ++recipe.seed;
            meadow.node(layer)->get().vegetation = std::make_shared<const nane::VegetationLayer>(recipe);
            build(meadow);
            expect(!models.empty() && !expected.empty() && !same_rows(models.front(), expected.front()), "seed changes layout");
            meadow.node(parent)->get().visible = false;
            expect(build(meadow).models.empty(), "hidden layer parent suppresses all instances");
            meadow.node(parent)->get().visible = true;
            recipe.mask.pixels = {0, 0};
            meadow.node(layer)->get().vegetation = std::make_shared<const nane::VegetationLayer>(recipe);
            expect(build(meadow).models.empty(), "black mask excludes every candidate");
            recipe.mask.pixels = {255, 255};
            recipe.candidates = 60'000;
            meadow.node(layer)->get().vegetation = std::make_shared<const nane::VegetationLayer>(recipe);
            const auto extra = nane::create_vegetation_layer(meadow, "Other", "plants/grass.naneasset.json", {}, {}, recipe, error);
            expect(extra && build(meadow).vegetation_overflow && models.size() == nane::max_scene_nodes,
                   "combined layers signal instance overflow before GPU submission");
            recipe.mask.width = 0;
            expect(!nane::create_vegetation_layer(meadow, "Invalid", "plants/grass.naneasset.json", {}, {}, recipe, error) &&
                   meadow.size() == 3, "invalid masks leave the scene intact");
        }

        nane::SceneDocument source_scene;
        const auto crate_root = source_scene.create_node(
            "Crate Rig!", nane::SceneNodeKind::folder);
        source_scene.node(crate_root)->get().transform.translation =
            {12.0F, 4.0F, -7.0F};
        const auto crate_mesh = source_scene.create_node(
            "CrateCube", nane::SceneNodeKind::cube, crate_root);
        source_scene.node(crate_mesh)->get().transform.translation =
            {0.0F, 0.5F, 0.0F};
        source_scene.node(crate_mesh)->get().material.base_color =
            {0.8F, 0.4F, 0.2F, 1.0F};
        const auto crate_lamp = source_scene.create_node(
            "CrateLamp", nane::SceneNodeKind::point_light, crate_root);
        source_scene.node(crate_lamp)->get().light.intensity_candela = 250.0F;

        const nane::ColliderComponent mesh_col{
            .center_offset = {0.0F, 0.0F, 0.0F},
            .half_extents = {0.5F, 0.5F, 0.5F},
            .shape = nane::ColliderShape::convex_hull,
            .enabled = true,
            .is_trigger = false,
        };
        const nane::RigidBodyComponent mesh_rb{
            .mass = 18.5F,
            .linear_damping = 0.25F,
            .angular_damping = 0.5F,
            .restitution = 0.2F,
            .friction = 0.65F,
            .gravity_scale = 1.0F,
            .motion_type = nane::RigidBodyMotionType::dynamic,
            .lock_rotation = false,
            .enabled = true,
        };
        expect(
            source_scene.set_collider(crate_mesh, mesh_col) &&
                source_scene.set_rigid_body(crate_mesh, mesh_rb),
            "attach convex_hull collider and dynamic rigid_body to prefab node");

        const std::string rel_path =
            nane::make_default_prefab_relative_path("Crate Rig!");
        expect(
            rel_path == "prefabs/crate_rig.naneprefab.json" &&
                nane::valid_prefab_asset_path(rel_path) &&
                !nane::valid_prefab_asset_path("../escape.naneprefab.json") &&
                !nane::save_prefab_file(
                    source_scene, crate_root, asset_root,
                    "../escape.naneprefab.json", error),
            "prefab relative paths enforce sandbox and naming rules");

        expect(
            nane::save_prefab_file(
                source_scene, crate_root, asset_root, rel_path, error),
            "save_prefab_file writes hierarchical prefab with components");

        nane::AssetBrowser browser;
        std::string browser_error;
        expect(
            browser.initialize(asset_root, browser_error) &&
                browser.navigate_to("prefabs", browser_error) &&
                browser.entries().size() == 1U &&
                browser.entries()[0].kind == nane::AssetEntryKind::prefab,
            "AssetBrowser classifies .naneprefab.json files as AssetEntryKind::prefab");

        const auto src_mesh_uuid = *source_scene.uuid(crate_mesh);
        nane::SceneDocument target_scene;
        const std::array<nane::PrefabNodeOverride, 2> overrides{{
            nane::PrefabNodeOverride{
                .source_node_uuid = src_mesh_uuid,
                .rigid_body = nane::RigidBodyComponent{
                    .mass = 42.0F,
                    .motion_type = nane::RigidBodyMotionType::kinematic,
                },
            },
            nane::PrefabNodeOverride{
                .node_index = 2U,
                .name = std::string("OverriddenLamp"),
                .visible = false,
            },
        }};
        nane::PrefabInstantiateResult inst_result{};
        expect(
            nane::instantiate_prefab_file(
                target_scene,
                asset_root,
                rel_path,
                nane::PrefabInstantiateOptions{
                    .root_name = std::string("SpawnedCrate"),
                    .root_translation = glm::vec3{3.0F, 1.0F, -2.0F},
                    .overrides = overrides,
                },
                inst_result,
                error) &&
                inst_result.instantiated_nodes == 3U &&
                target_scene.size() == 3U,
            "instantiate_prefab_file spawns all hierarchy nodes with overrides");

        std::vector<nane::SceneNodeRecord> inst_records;
        target_scene.build_node_records(inst_records);
        expect(
            inst_records.size() == 3U &&
                inst_records[0].value.name == "SpawnedCrate" &&
                close_to(inst_records[0].value.transform.translation.x, 3.0, 1e-4) &&
                inst_records[0].uuid != *source_scene.uuid(crate_root) &&
                inst_records[1].uuid != src_mesh_uuid &&
                inst_records[1].collider == mesh_col &&
                inst_records[1].rigid_body &&
                close_to(inst_records[1].rigid_body->mass, 42.0, 1e-4) &&
                inst_records[1].rigid_body->motion_type ==
                    nane::RigidBodyMotionType::kinematic &&
                inst_records[2].value.name == "OverriddenLamp" &&
                !inst_records[2].value.visible &&
                inst_records[0].prefab_instance &&
                inst_records[0].prefab_instance->is_prefab_root &&
                inst_records[1].prefab_instance &&
                !inst_records[1].prefab_instance->is_prefab_root &&
                inst_records[1].prefab_instance->source_node_uuid == src_mesh_uuid,
            "instantiated prefab mints fresh UUIDs, preserves source UUID links, and applies overrides");

        // Nested prefab preservation during unpack_prefab_instance:
        nane::PrefabInstantiateResult nested_result{};
        expect(
            nane::instantiate_prefab_file(
                target_scene,
                asset_root,
                rel_path,
                nane::PrefabInstantiateOptions{
                    .parent = inst_result.root_id,
                    .root_name = std::string("NestedCrate"),
                },
                nested_result,
                error),
            "instantiate nested prefab child");
        expect(
            target_scene.enclosing_prefab_root(nested_result.root_id) ==
                nested_result.root_id &&
                target_scene.unpack_prefab_instance(inst_result.root_id) == 3U &&
                !target_scene.has_prefab_instance(inst_result.root_id) &&
                target_scene.has_prefab_instance(nested_result.root_id) &&
                target_scene.prefab_instances().size() == 3U,
            "unpack_prefab_instance detaches outer prefab while preserving nested prefab roots");

        // Round-trip scene_io with RigidBodyComponent, PrefabInstanceComponent, and triangle_mesh collider:
        const auto tri_node = target_scene.create_node(
            "StaticMesh", nane::SceneNodeKind::cube);
        nane::ColliderComponent tri_col{};
        tri_col.shape = nane::ColliderShape::triangle_mesh;
        expect(target_scene.set_collider(tri_node, tri_col), "set triangle_mesh collider");
        const auto scene_path = prefab_dir / "prefab_rb_roundtrip.scene.json";
        nane::SceneDocument reloaded;
        expect(
            nane::save_scene_file(target_scene, scene_path, error) &&
                nane::load_scene_file(scene_path, reloaded, error) &&
                reloaded.rigid_bodies().size() == target_scene.rigid_bodies().size() &&
                reloaded.prefab_instances().size() ==
                    target_scene.prefab_instances().size(),
            "scene_io round-trips RigidBodyComponent, PrefabInstanceComponent, and triangle_mesh colliders");

        const auto level_root = prefab_dir / "streaming";
        std::filesystem::create_directories(level_root / "scenes");
        nane::SceneDocument cell, host;
        const auto door = cell.create_node("Gate", nane::SceneNodeKind::cube);
        const auto trigger = cell.create_node("Trigger", nane::SceneNodeKind::folder, door);
        nane::GameplayComponent behavior{};
        behavior.target_node_uuid = *cell.uuid(door);
        expect(cell.set_gameplay(trigger, behavior), "attach streamed gameplay target");
        expect(nane::save_scene_file(cell, level_root / "scenes/cell.json", error), "save streamed cell");
        host.sublevels.push_back({"scenes/cell.json", {10, 0, 0}, 4.F});
        expect(nane::save_scene_file(host, level_root / "scenes/main.json", error) &&
            nane::load_scene_file(level_root / "scenes/main.json", host, error) && host.sublevels.size() == 1,
            "round trip sublevel references");
        nane::SublevelStreaming streaming;
        streaming.configure(level_root, host.sublevels);
        auto enter = [&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!streaming.update(host, {10, 0, 0}, error) && error.empty() &&
                   std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::vector<nane::SceneNodeRecord> records;
            host.build_node_records(records);
            expect(error.empty() && records.size() == 3 && records[2].gameplay &&
                records[2].gameplay->target_node_uuid == records[1].uuid, "load sublevel and resolve its internal references");
            return records.size() == 3 ? records[1].uuid : nane::SceneUuid{};
        };
        error.clear();
        const auto streamed_id = enter();
        expect(!streaming.update(host, {14.5F,0,0}, error) && host.size() == 3, "sublevel hysteresis");
        expect(streaming.update(host, {20,0,0}, error) && host.size() == 0, "retire entire streamed subtree");
        expect(enter() == streamed_id && streamed_id, "stable streamed identity after reentry");
        streaming.stop();

        std::filesystem::remove_all(prefab_dir, fs_err);
    };
    run_prefab_tests();

    {
        const char* test_argv[]{"nane_core_tests.exe", "--test-flag"};
        nane::install_crash_handlers("nane_core_tests", 2, const_cast<char**>(test_argv));
        nane::set_crash_stage("unit_test_stage");
        nane::record_crash_diagnostic("test diagnostic detail");
        const auto written_path = nane::write_crash_log(
            "Test Fatal Error",
            "Simulated failure for crash log verification");
        std::error_code fs_err;
        expect(!written_path.empty() && std::filesystem::is_regular_file(written_path, fs_err),
               "write_crash_log creates a crash log file");
        std::ifstream log_stream(written_path);
        const std::string log_contents(
            (std::istreambuf_iterator<char>(log_stream)),
            std::istreambuf_iterator<char>());
        log_stream.close();
        expect(log_contents.find("Stage: unit_test_stage") != std::string::npos &&
                   log_contents.find("Category: Test Fatal Error") != std::string::npos &&
                   log_contents.find("Message: Simulated failure for crash log verification") !=
                       std::string::npos &&
                   log_contents.find("LastDiagnostic: test diagnostic detail") !=
                       std::string::npos &&
                   log_contents.find("CommandLine: nane_core_tests.exe --test-flag") !=
                       std::string::npos,
               "crash log contains stage, category, message, diagnostic, and command line");
        std::filesystem::remove(written_path, fs_err);
    }

    if (failures != 0) {
        std::cerr << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "All core tests passed\n";
    return 0;
}
