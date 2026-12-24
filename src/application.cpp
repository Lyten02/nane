#include "application.hpp"
#include "weather_control.hpp"
#include "frame_plugins.hpp"
#include "mcp_performance_json.hpp"

#include "crash_log.hpp"
#include "icon_system.hpp"
#include "runtime_assets.hpp"
#include "render_fixture_scene.hpp"
#include "scene_io.hpp"
#include "sdl_input_bridge.hpp"
#include "fatal.hpp"
#include "window_icon_sdl.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace nane {
namespace {

using Json = nlohmann::json;

[[nodiscard]] std::optional<McpInputKey> input_key_from_sdl(
    const SDL_Keycode key) noexcept {
    using Key = McpInputKey;
    switch (key) {
    case SDLK_W: return Key::w;
    case SDLK_A: return Key::a;
    case SDLK_S: return Key::s;
    case SDLK_D: return Key::d;
    case SDLK_LSHIFT:
    case SDLK_RSHIFT: return Key::shift;
    case SDLK_SPACE: return Key::space;
    case SDLK_E: return Key::e;
    case SDLK_LCTRL:
    case SDLK_RCTRL: return Key::control;
    case SDLK_Q: return Key::q;
    case SDLK_ESCAPE: return Key::escape;
    case SDLK_V: return Key::v;
    case SDLK_F: return Key::f;
    case SDLK_R: return Key::r;
    case SDLK_P: return Key::p;
    case SDLK_1: return Key::digit_1;
    case SDLK_2: return Key::digit_2;
    case SDLK_3: return Key::digit_3;
    case SDLK_F4: return Key::f4;
    case SDLK_F6: return Key::f6;
    case SDLK_F7: return Key::f7;
    case SDLK_F8: return Key::f8;
    case SDLK_UP: return Key::arrow_up;
    case SDLK_DOWN: return Key::arrow_down;
    default: return std::nullopt;
    }
}

[[nodiscard]] std::size_t key_index(const McpInputKey key) noexcept {
    return static_cast<std::size_t>(key);
}

} // namespace

void SdlWindowDeleter::operator()(SDL_Window* const window) const noexcept {
    if (window != nullptr) {
        SDL_DestroyWindow(window);
    }
}

Application::Application() = default;

Application::~Application() {
    shutdown();
}

int Application::run(const int argc, char** argv) {
    set_crash_stage("cli_parse");
    const auto parsed = parse_cli_options(argc, argv);
    if (!parsed) {
        const auto log_path = write_crash_log("CLI Error", parsed.error);
        std::cerr << "error: " << parsed.error << "\n\n"
                  << cli_usage(argc > 0 ? argv[0] : "nane");
        if (!log_path.empty()) {
            std::cerr << "crash log written to: " << log_path.string() << '\n';
        }
        return 1;
    }
    if (parsed.options.show_help) {
        std::cout << cli_usage(argc > 0 ? argv[0] : "nane");
        return 0;
    }
    options_ = parsed.options;
    if (options_.mcp_stdio) {
        // MCP stdio reserves stdout exclusively for newline-delimited JSON-RPC.
        // Existing renderer diagnostics remain available on stderr.
        std::streambuf* const original =
            std::cout.rdbuf(std::cerr.rdbuf());
        if (original != nullptr) {
            original_stdout_buffer_.emplace(*original);
        }
    }
    set_crash_stage("initialize");
    initialize(parsed.options);
    if (options_.mcp_stdio) {
#ifdef NANE_TEAM_UI
        mcp_server_.start(team_.ui.enabled());
#else
        mcp_server_.start();
#endif
    }
    set_crash_stage("main_loop");
    main_loop(*plugins_);
    set_crash_stage("shutdown");
    shutdown();
    return exit_code_;
}

void Application::initialize(const CliOptions& options) {
    set_crash_stage("sdl_init");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fatal(SDL_GetError());
    }
    const char* const offscreen_env = SDL_getenv("NANE_OFFSCREEN_CAPTURE");
    offscreen_capture_ = offscreen_env != nullptr && std::string_view(offscreen_env) == "1";
    const SDL_WindowFlags window_flags = offscreen_capture_
        ? (Renderer::window_flags() | SDL_WINDOW_HIDDEN)
        : (Renderer::window_flags() | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    window_.reset(SDL_CreateWindow(
        "nane",
        static_cast<int>(options.width),
        static_cast<int>(options.height),
        window_flags));
    if (!window_) {
        fatal(SDL_GetError());
    }

    set_crash_stage("project_and_assets_load");
    std::filesystem::path resolved_project_root{};
    std::filesystem::path scene_asset_root{};
    std::filesystem::path ocean_shader_directory, surface_shader_directory;
    std::optional<SolarDay> solar_day;
    bool project_cluster_lod = false;
    MeshShaderMode project_mesh_shaders = MeshShaderMode::off;
    std::uint32_t scene_draw_capacity = default_scene_draw_capacity;
    float project_cluster_error = 1.F;
    auto initial_aa = options.anti_aliasing;
    std::filesystem::path resolved_project_icon{};
    if (!options.project_path.empty()) {
        const auto explicit_root = find_runtime_asset_root(options.project_path);
        if (!explicit_root) {
            fatal("Unable to open project directory: " + options.project_path);
        }
        project_name_ = explicit_root->project_name;
        resolved_project_root = explicit_root->project_root;
        resolved_project_icon = explicit_root->project_icon_path;
    }
    if (!options.lighting_room && options.scene_count == 0 && options.render_fixture == RenderFixture::none) {
        const auto asset_root = find_runtime_asset_root(options.project_path);
        if (!asset_root) fatal("Unable to locate the runtime assets directory.");
        scene_asset_root = asset_root->path;
        ocean_shader_directory = asset_root->ocean_shader_directory();
        surface_shader_directory = asset_root->surface_shader_directory();
        solar_day = asset_root->solar_day;
        project_cluster_lod = asset_root->cluster_lod;
        project_mesh_shaders = asset_root->mesh_shaders;
        scene_draw_capacity = asset_root->scene_draw_capacity;
        project_cluster_error = asset_root->cluster_error_pixels;
        initial_aa = options.project_anti_aliasing(asset_root->temporal_anti_aliasing);
        project_name_ = asset_root->project_name;
        resolved_project_root = asset_root->project_root;
        resolved_project_icon = asset_root->project_icon_path;
        std::string error;
        if (!load_startup_scene(
                asset_root->path / asset_root->startup_scene_relative_path,
                scene_,
                error))
            fatal(error);
        sublevels_.configure(asset_root->path, scene_.sublevels);
    } else if (resolved_project_root.empty()) {
        if (const auto asset_root = find_runtime_asset_root(options.project_path)) {
            resolved_project_root = asset_root->project_root;
            resolved_project_icon = asset_root->project_icon_path;
            if (project_name_.empty()) {
                project_name_ = asset_root->project_name;
            }
        }
    }
    if (!resolved_project_root.empty()) {
        apply_window_icon_from_file_or_builtin(
            window_.get(),
            resolved_project_icon.empty()
                ? (resolved_project_root / "icon.ico")
                : resolved_project_icon,
            BuiltinIconKind::project_default);
    } else {
        apply_window_builtin_icon(window_.get(), BuiltinIconKind::engine);
    }
    const auto lighting = resolve_scene_lighting(options, scene_.lighting);
#ifdef NANE_TEAM_UI
    const bool enable_team = !options.benchmark && !offscreen_capture_ && !scene_asset_root.empty() &&
        team_.eligible(renderer_,resolved_project_root);
#endif
    set_crash_stage("renderer_init");
    renderer_.initialize(window_.get(), options.validation, options.present, options.initial_mode,
                         options.instances, options.gpu_workload_iterations, initial_aa,
                         options.mcp_stdio, false,
                         options.render_fixture != RenderFixture::material_spheres &&
                             options.render_fixture != RenderFixture::subsurface_profiles,
                         lighting, options.render_fixture, options.model_vertex_format, ocean_shader_directory,
                         options.cluster_lod.value_or(project_cluster_lod) && options.visibility_backend != "cpu", scene_draw_capacity,
                         options.mesh_shaders.value_or(project_mesh_shaders), surface_shader_directory, solar_day);
    std::string font_error;
    if (!configure_project_overlay_font(scene_asset_root, project_overlay_font_, gameplay_, renderer_, font_error)) {
        fatal(font_error);
    }
    if (!renderer_.set_local_light_backend(options.local_light_backend)) {
        fatal("Invalid local-lighting backend");
    }
    static_cast<void>(renderer_.set_tone_mapper(
        resolve_scene_tone_mapper(options, scene_.tone_mapper)));
    renderer_.clear_snow_tracks();
    if (!renderer_.set_fog_settings(resolve_scene_fog(options, scene_.fog))) {
        fatal("Invalid fog settings or unsupported sampled depth/HDR blending");
    }
    if (!renderer_.set_exposure_settings(resolve_scene_exposure(options, scene_.exposure))) {
        fatal("Invalid exposure settings");
    }
    if (!renderer_.set_color_grading(
            options.color_grading, options.color_grading_lut_size)) {
        fatal("Invalid color grading settings");
    }
    if (!renderer_.set_subsurface_mode(
            resolve_scene_subsurface(options, scene_.subsurface))) {
        fatal("Invalid subsurface mode");
    }
    renderer_.set_weighted_transparency(options.wboit);
    renderer_.set_texture_budget(options.texture_budget_mib);
    if (!renderer_.set_bloom_enabled(options.bloom)) fatal("Bloom is unsupported on this device.");
    if (!renderer_.set_motion_blur_settings(options.motion_blur)) {
        fatal("Invalid motion blur settings for the selected AA mode");
    }
    if (!renderer_.set_depth_prepass(options.depth_prepass, options.depth_prepass_override)) {
        fatal("Invalid depth prepass mode");
    }
    if (!renderer_.set_lod_fade(resolve_scene_lod_fade(options, scene_.lod_fade), options.lod_fade_seconds)) {
        fatal("Invalid model LOD fade settings");
    }

    if (!options.benchmark) {
        input_actions_.set_hardware_polling_enabled(true);
        if (const auto root = find_runtime_asset_root(options.project_path)) {
            const std::filesystem::path bindings_path =
                root->path / "config" / "input_bindings.json";
            std::error_code fs_err;
            if (std::filesystem::is_regular_file(bindings_path, fs_err) && !fs_err) {
                std::string bind_err;
                if (!load_input_bindings_file(bindings_path, input_actions_, bind_err)) {
                    std::cerr << "Warning: failed to load input bindings: "
                              << bind_err << '\n';
                }
            }
            std::string audio_err;
            if (!options.no_audio && !audio_engine_.initialize(
                    AudioEngineOptions{
                        .asset_root = root->path,
                        .enable_hardware_output = true,
                    },
                    audio_err)) {
                std::cerr << "Warning: failed to initialize audio engine: "
                          << audio_err << '\n';
            }
        }
    }
    plugins_ = std::make_unique<FramePlugins>(FramePluginServices{
        scene_, gameplay_, input_actions_, &renderer_, &audio_engine_});
#ifdef _WIN32
    const auto plugin_root = find_runtime_asset_root(options_.project_path);
    plugins_->load_project(plugin_root ? plugin_root->project_root : std::filesystem::path{}, false);
#ifdef NANE_TEAM_UI
    if (enable_team && plugin_root && plugin_root->project_owned) {
        team_.path = plugin_root->path / plugin_root->startup_scene_relative_path;
        team_.ui.bind(plugins_->services(),plugin_root->project_root);
    }
#endif
#endif
    renderer_.bind_project_services(plugins_->services());
    renderer_.reset_weather(scene_.weather);
    load_canonical_scene();
    renderer_.set_vegetation_aa(scene_.vegetation_aa);
    if (!gameplay_.active()) {
        camera_ = scene_startup_camera(scene_,
            options.camera_z_explicit || options.animate_camera
                ? std::optional<double>(options.camera_z) : std::nullopt);
    }
    VisibilitySettings visibility{options.frustum_culling, options.occlusion_culling, options.lod,
                                  options.dynamic_shadows};
    visibility.impostor_type = options.impostor_type.value_or(
        options.spherical_impostors ? (*options.spherical_impostors ? ImpostorType::spherical : ImpostorType::off)
        : effective_impostor_type(scene_.impostor_type,scene_.spherical_impostors));
    visibility.spherical_impostors = visibility.impostor_type == ImpostorType::spherical;
    visibility.impostor_debug = options.impostor_debug;
    visibility.impostor_quality = options.impostor_quality.value_or(scene_.impostor_quality);
    visibility.impostor_diameter_pixels = scene_.impostor_diameter_pixels;
    visibility.foliage_alpha = scene_.foliage_alpha;
    visibility.cluster_error_pixels = options.cluster_error_pixels.value_or(
        scene_.lod_error_pixels.value_or(project_cluster_error));
    visibility.coarse_front_to_back = options.coarse_front_to_back;
    visibility.cpu_hierarchy = options.cpu_hierarchy;
    visibility.backend = options.visibility_backend == "cpu" ? VisibilitySettings::Backend::cpu
                         : options.visibility_backend == "gpu"
                             ? VisibilitySettings::Backend::gpu
                             : VisibilitySettings::Backend::automatic;
    if (visibility.backend == VisibilitySettings::Backend::gpu &&
        !renderer_.gpu_visibility_available()) {
        fatal("GPU visibility requires drawIndirectFirstInstance and sufficient compute/storage "
              "limits");
    }
    renderer_.set_visibility_settings(visibility);
    if (options.wireframe && !renderer_.set_wireframe(true))
        fatal("Triangle wireframe requires authored geometry, fillModeNonSolid and independentBlend");
    renderer_.enable_async_assets();
    if (!options.stream_asset.empty()) {
        const auto root = find_runtime_asset_root(options.project_path);
        if (!root) {
            fatal("Unable to locate the runtime assets directory.");
        }
        SceneTransform ignored;
        std::string error;
        static_cast<void>(
            renderer_.prepare_editor_model(root->path, options.stream_asset, ignored, error));
        if (!error.empty()) {
            fatal(error);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    last_camera_tick_ = now;
    last_title_update_ = now;
    if (options.benchmark) {
        benchmark_samples_.prepare();
        benchmark_.configure(
            options.benchmark_warmup_seconds,
            options.benchmark_duration_seconds);
        benchmark_.start();
    }
    running_ = true;
    if (!options.benchmark) {
        if (!options.mcp_stdio) {
            set_mouse_capture(true);
        }
#ifdef NANE_TEAM_UI
        if (team_.ui.enabled()) std::cout << "F2: annotate game objects and resume\n";
#endif
        if (gameplay_.active()) {
            std::cout
                << "Controls: mouse orbit, WASD move/turn, Shift run, "
                   "Space jump, F6 AA type, F7/F8 AA quality, "
                   "Esc release/exit\n";
        } else {
            std::cout
                << "Controls: mouse look, WASD move, Shift boost, "
                   "Space/E up, Ctrl/Q down, F6 AA type, "
                   "F7/F8 AA quality, Esc release/exit\n";
        }
    }
}

void Application::load_canonical_scene() {
    if (options_.render_fixture == RenderFixture::material_spheres ||
        options_.render_fixture == RenderFixture::subsurface_profiles) return;
    const auto asset_root = find_runtime_asset_root(options_.project_path);
    if (!asset_root) {
        fatal("Unable to locate the runtime assets directory.");
    }
    const std::filesystem::path scene_path =
        asset_root->path / asset_root->startup_scene_relative_path;
    std::string error;
    if (options_.render_fixture != RenderFixture::none) {
        const auto layers = options_.render_fixture == RenderFixture::overdraw_16 ? 16U
                          : options_.render_fixture == RenderFixture::overdraw_4 ? 4U : 1U;
        if (options_.render_fixture == RenderFixture::cascade_cache) {
            scene_ = make_cascade_cache_fixture(static_cast<float>(options_.camera_z));
        } else if (options_.render_fixture == RenderFixture::light_swarm) {
            scene_ = make_light_swarm_fixture(
                static_cast<float>(options_.camera_z), options_.local_light_count,
                options_.light_swarm_layout);
        } else if (options_.render_fixture == RenderFixture::aa_wires) {
            scene_ = make_aa_wires_fixture(static_cast<float>(options_.camera_z));
        } else if (options_.render_fixture == RenderFixture::motion_bars) {
            scene_ = make_motion_bars_fixture(static_cast<float>(options_.camera_z));
        } else if (options_.render_fixture == RenderFixture::particle_gallery) {
            scene_ = make_particle_gallery_fixture(static_cast<float>(options_.camera_z));
        } else {
            scene_ = make_overdraw_fixture(static_cast<float>(options_.camera_z), layers);
        }
        scene_instances_.reserve(max_scene_nodes);
        scene_models_.reserve(max_scene_nodes);
        const auto view = scene_.build_render_view(
            scene_instances_, scene_models_, scene_lights_, plugins_->services());
        if (view.cubes.size() > 1) {
            animated_node_ = view.cube_ids[1];
            const auto &caster = view.cubes[1];
            animation_origin_ = {caster.model_row_0, caster.model_row_1, caster.model_row_2};
        }
        if (options_.render_fixture == RenderFixture::motion_bars &&
            view.cubes.size() > 2U) {
            secondary_animated_node_ = view.cube_ids[2];
            const auto& bar = view.cubes[2];
            secondary_animation_origin_ = {
                bar.model_row_0, bar.model_row_1, bar.model_row_2};
        }
        if (!renderer_.update_editor_scene(view, asset_root->path, error)) {
            fatal(error);
        }
        return;
    }
    if (options_.lighting_room) {
        scene_instances_.reserve(max_scene_nodes);
        scene_models_.reserve(max_scene_nodes);
        const auto cube = [&](const char *name, glm::vec3 position, glm::vec3 scale,
                              glm::vec3 color) {
            const auto id = scene_.create_node(name, SceneNodeKind::cube);
            auto &node = scene_.node(id)->get();
            node.transform.translation = position;
            node.transform.scale = scale;
            node.material.base_color = glm::vec4(color, 1);
            return id;
        };
        cube("Floor", {0, -0.25F, -8}, {6, .25F, 6}, {.65F, .65F, .65F});
        cube("Left red wall", {-6, 3, -8}, {.25F, 3, 6}, {.65F, .07F, .03F});
        cube("Right wall", {6, 3, -8}, {.25F, 3, 6}, {.6F, .6F, .6F});
        cube("Back wall", {0, 3, -14}, {6, 3, .25F}, {.6F, .6F, .6F});
        cube("Receiver", {0, 1, -8}, {1, 1, 1}, {.65F, .65F, .65F});
        static_cast<void>(scene_.create_node("Sun", SceneNodeKind::directional_light));
        static_cast<void>(scene_.create_node("Sky", SceneNodeKind::environment));
        set_lighting_room_roof(true);
        return;
    }
    if (options_.scene_count > 0) {
        scene_instances_.reserve(options_.scene_count);
        scene_models_.reserve(options_.scene_count);
        auto &ids = stress_cube_ids_;
        ids.reserve(options_.scene_count);
        for (std::uint32_t i = 0; i < options_.scene_count; ++i) {
            SceneGpuInstance instance;
            instance.model_row_0.w = (static_cast<float>(i % 128) - 64.0F) * 4;
            instance.model_row_1.w = static_cast<float>((i / 128) % 8) * 4 - 10;
            instance.model_row_2.w = -20 - static_cast<float>(i / 1024) * 5;
            // Real opaque wall segments in front of some stress instances.
            if (options_.scene_walls && i < 8) {
                instance.model_row_0 = {3, 0, 0, (static_cast<float>(i) - 3.5F) * 6};
                instance.model_row_1 = {0, 10, 0, 0};
                instance.model_row_2 = {0, 0, 1, -12};
            }
            const SceneNodeId id{i, 1};
            const auto scale = static_cast<float>(options_.scene_scale);
            instance.model_row_0 =
                glm::vec4(glm::vec3(instance.model_row_0) * scale, instance.model_row_0.w);
            instance.model_row_1 =
                glm::vec4(glm::vec3(instance.model_row_1) * scale, instance.model_row_1.w);
            instance.model_row_2 =
                glm::vec4(glm::vec3(instance.model_row_2) * scale, instance.model_row_2.w);
            if (options_.scene_asset.empty()) {
                scene_instances_.push_back(instance);
                ids.push_back(id);
            } else {
                scene_models_.push_back({instance.model_row_0, instance.model_row_1,
                                         instance.model_row_2, options_.scene_asset, id});
            }
        }
        const SceneRenderView view{.cubes = scene_instances_,
                                   .models = scene_models_,
                                   .revision = 2,
                                   .sky_visible = true,
                                   .sun_visible = true,
                                   .cube_ids = ids};
        if (!renderer_.update_editor_scene(view, asset_root->path, error)) {
            fatal(error);
        }
        animated_node_ = {0, 1};
        const auto &instance =
            options_.scene_asset.empty()
                ? scene_instances_.front()
                : SceneGpuInstance{.model_row_0 = scene_models_.front().model_row_0,
                                   .model_row_1 = scene_models_.front().model_row_1,
                                   .model_row_2 = scene_models_.front().model_row_2};
        animation_origin_ = {instance.model_row_0, instance.model_row_1, instance.model_row_2};
        std::cout << "Runtime stress scene: " << options_.scene_count << " objects\n";
        return;
    }
    scene_instances_.reserve(max_scene_nodes);
    scene_models_.reserve(max_scene_nodes);
    SceneRenderView view =
        scene_.build_render_view(scene_instances_, scene_models_, scene_lights_, plugins_->services());
    // Cooked collision geometry must exist before the gameplay session samples
    // the spawn surface (especially imported heightfields without a ground plane).
    if (!renderer_.update_editor_scene(view, asset_root->path, error)) {
        fatal(error);
    }
    initialize_gameplay(view);
    if (gameplay_.active()) {
        view = scene_.build_render_view(
            scene_instances_, scene_models_, scene_lights_, plugins_->services());
        if (!renderer_.update_editor_scene(view, asset_root->path, error)) {
            fatal(error);
        }
    }
    if (!view.cubes.empty()) {
        animated_node_ = view.cube_ids.front();
        const auto &instance = view.cubes.front();
        animation_origin_ = {instance.model_row_0, instance.model_row_1, instance.model_row_2};
    } else if (!view.models.empty()) {
        const auto &instance = view.models.front();
        animated_node_ = instance.id;
        animation_origin_ = {instance.model_row_0, instance.model_row_1, instance.model_row_2};
    }
    std::cout
        << "Loaded scene: " << scene_path
        << " (" << scene_.size() << " nodes)\n";
}

void Application::bind_game_ui_callbacks() noexcept {
    gameplay_renderer_bridge_.video = {
        .context = this,
        .query = [](void* ctx) noexcept {
            auto& app = *static_cast<Application*>(ctx);
            auto& renderer = app.renderer_;
            GameVideoSettings settings;
            settings.fullscreen = app.fullscreen_;
            if (!settings.fullscreen)
                SDL_GetWindowSize(app.window_.get(), &settings.window_size.x, &settings.window_size.y);
            settings.vsync = std::string_view(renderer.present_mode_name()) == "FIFO";
            const auto aa = renderer.anti_aliasing();
            settings.anti_aliasing = aa.method;
            settings.smaa_mode = aa.smaa_mode;
            // The atlas is resized on the next draw. Persist the accepted setting immediately.
            settings.shadow_resolution = renderer.lighting_settings().shadow_resolution;
            settings.bloom = renderer.bloom_enabled();
            return settings;
        },
        .apply = [](void* ctx, const GameVideoSettings& wanted) {
            auto& app = *static_cast<Application*>(ctx);
            auto& renderer = app.renderer_;
            const auto current = app.gameplay_renderer_bridge_.video.query(ctx);
            if ((wanted.window_size != glm::ivec2(0) &&
                 (wanted.window_size.x < 320 || wanted.window_size.y < 200 ||
                  wanted.window_size.x > 16384 || wanted.window_size.y > 16384)) ||
                !renderer.supports_shadow_resolution(wanted.shadow_resolution)) return false;
            if (wanted.anti_aliasing == AntiAliasingMethod::smaa && wanted.smaa_mode != current.smaa_mode &&
                !renderer.set_smaa_mode(wanted.smaa_mode)) return false;
            if (wanted.anti_aliasing != current.anti_aliasing &&
                !renderer.set_anti_aliasing(wanted.anti_aliasing)) return false;
            if (wanted.shadow_resolution != current.shadow_resolution) {
                auto lighting = renderer.lighting_settings();
                lighting.shadow_resolution = wanted.shadow_resolution;
                if (!renderer.set_lighting_settings(lighting)) return false;
            }
            if (wanted.bloom != current.bloom && !renderer.set_bloom_enabled(wanted.bloom)) return false;
            if (wanted.vsync != current.vsync) renderer.set_vsync(wanted.vsync);
            if (wanted.fullscreen != current.fullscreen) {
                if (app.offscreen_capture_) {
                    return false;
                }
                if (!SDL_SetWindowFullscreen(app.window_.get(), wanted.fullscreen)) return false;
                app.fullscreen_ = wanted.fullscreen;
                SDL_SyncWindow(app.window_.get());
            }
            if (!wanted.fullscreen && wanted.window_size != glm::ivec2(0) && wanted.window_size != current.window_size) {
                if (app.offscreen_capture_) {
                    return false;
                }
                if (!SDL_SetWindowSize(app.window_.get(), wanted.window_size.x, wanted.window_size.y)) return false;
                SDL_SyncWindow(app.window_.get());
            }
            return (std::string_view(renderer.present_mode_name()) == "FIFO") == wanted.vsync;
        }
    };
    const GameUiHostCallbacks callbacks{
        .user_data = this,
        .query_host_state = [](void* const ud, GameUiHostState& out_state) noexcept {
            auto* const self = static_cast<Application*>(ud);
            out_state.set_present_mode_label(
                self->renderer_.present_mode_name());
            out_state.fullscreen = self->fullscreen_;
            out_state.set_anti_aliasing_label(
                to_string(self->renderer_.anti_aliasing()));
            out_state.dynamic_shadows = self->renderer_.lighting_settings().dynamic;
            out_state.shadow_resolution = self->renderer_.shadow_resolution();
            bool any_sky = false;
            try {
                self->scene_.build_hierarchy_rows(
                    self->ui_sky_rows_scratch_, {}, SceneHierarchyScope::all);
                for (const SceneHierarchyRow& row : self->ui_sky_rows_scratch_) {
                    if (const auto node = self->scene_.node(row.id)) {
                        if (node->get().kind == SceneNodeKind::environment &&
                            node->get().visible) {
                            any_sky = true;
                            break;
                        }
                    }
                }
            } catch (...) {
                any_sky = true;
            }
            out_state.sky_enabled = any_sky;
            out_state.exposure_ev = self->renderer_.exposure_settings().compensation_ev;
            out_state.impostor_type = self->renderer_.visibility_settings().impostor_type;
            out_state.spherical_impostors = self->renderer_.visibility_settings().spherical_impostors;
            out_state.impostor_diameter_pixels = self->renderer_.visibility_settings().impostor_diameter_pixels;
            out_state.foliage_alpha = self->renderer_.visibility_settings().foliage_alpha;
            out_state.cluster_lod = self->renderer_.cluster_lod_enabled();
            out_state.lod_error_pixels = self->renderer_.visibility_settings().cluster_error_pixels;
            out_state.bloom_enabled = self->renderer_.bloom_enabled();
        },
        .cycle_present_mode = [](void* const ud, const int delta) noexcept {
            auto* const self = static_cast<Application*>(ud);
            const std::string_view cur = self->renderer_.present_mode_name();
            int idx = cur == "IMMEDIATE" ? 0
                    : (cur == "MAILBOX" ? 1 : 2);
            idx = (idx + (delta >= 0 ? 1 : 2)) % 3;
            constexpr std::array<PresentPreference, 3U> kPrefs{
                PresentPreference::immediate,
                PresentPreference::mailbox,
                PresentPreference::fifo,
            };
            self->renderer_.set_present_mode(kPrefs[static_cast<std::size_t>(idx)]);
            self->renderer_.reset_metrics();
        },
        .set_fullscreen = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<Application*>(ud);
            if (!self->window_ || self->offscreen_capture_ || self->fullscreen_ == enabled) {
                return;
            }
            if (SDL_SetWindowFullscreen(self->window_.get(), enabled)) {
                self->fullscreen_ = enabled;
            } else {
                std::cerr << "Unable to toggle fullscreen: " << SDL_GetError() << '\n';
            }
        },
        .cycle_anti_aliasing = [](void* const ud, const int /*delta*/) noexcept {
            auto* const self = static_cast<Application*>(ud);
            self->renderer_.cycle_anti_aliasing();
            self->renderer_.reset_metrics();
        },
        .set_dynamic_shadows = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<Application*>(ud);
            LightingSettings lighting = self->renderer_.lighting_settings();
            lighting.dynamic = enabled;
            if (self->renderer_.set_lighting_settings(lighting)) {
                self->renderer_.reset_metrics();
            }
        },
        .cycle_shadow_resolution = [](void* const ud, const int delta) noexcept {
            auto* const self = static_cast<Application*>(ud);
            LightingSettings lighting = self->renderer_.lighting_settings();
            std::size_t current_idx = 0U;
            for (std::size_t i = 0U; i < shadow_resolutions.size(); ++i) {
                if (shadow_resolutions[i] == lighting.shadow_resolution) {
                    current_idx = i;
                    break;
                }
            }
            for (std::size_t probe = 1U; probe <= shadow_resolutions.size(); ++probe) {
                const std::size_t candidate_idx = delta >= 0
                    ? (current_idx + probe) % shadow_resolutions.size()
                    : (current_idx + shadow_resolutions.size() - (probe % shadow_resolutions.size())) %
                          shadow_resolutions.size();
                const std::uint32_t candidate = shadow_resolutions[candidate_idx];
                if (self->renderer_.supports_shadow_resolution(candidate)) {
                    lighting.shadow_resolution = candidate;
                    static_cast<void>(self->renderer_.set_lighting_settings(lighting));
                    self->renderer_.reset_metrics();
                    break;
                }
            }
        },
        .set_sky_enabled = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<Application*>(ud);
            try {
                bool modified = false;
                self->scene_.build_hierarchy_rows(
                    self->ui_sky_rows_scratch_, {}, SceneHierarchyScope::all);
                for (const SceneHierarchyRow& row : self->ui_sky_rows_scratch_) {
                    if (auto node = self->scene_.node(row.id)) {
                        if (node->get().kind == SceneNodeKind::environment &&
                            node->get().visible != enabled) {
                            node->get().visible = enabled;
                            modified = true;
                        }
                    }
                }
                if (!modified) {
                    return;
                }
                self->scene_.mark_content_changed();
                const auto root = find_runtime_asset_root(self->options_.project_path);
                if (root) {
                    std::string err;
                    const SceneRenderView view = self->scene_.build_render_view(
                        self->scene_instances_, self->scene_models_, self->scene_lights_, self->plugins_->services());
                    static_cast<void>(self->renderer_.update_editor_scene(view, root->path, err));
                }
            } catch (...) {
            }
        },
        .adjust_exposure_ev = [](void* const ud, const float delta_ev) noexcept {
            auto* const self = static_cast<Application*>(ud);
            ExposureSettings exp = self->renderer_.exposure_settings();
            exp.compensation_ev = std::clamp(exp.compensation_ev + delta_ev, -6.0F, 6.0F);
            static_cast<void>(self->renderer_.set_exposure_settings(exp));
        },
        .set_bloom_enabled = [](void* const ud, const bool enabled) noexcept {
            auto* const self = static_cast<Application*>(ud);
            static_cast<void>(self->renderer_.set_bloom_enabled(enabled));
        },
        .set_impostor_type = [](void* ud, ImpostorType type) noexcept {
            auto& renderer = static_cast<Application*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            settings.impostor_type = type;
            settings.spherical_impostors = type == ImpostorType::spherical;
            renderer.set_visibility_settings(settings);
        },
        .set_spherical_impostors = [](void* ud, bool enabled) noexcept {
            auto& renderer = static_cast<Application*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            settings.impostor_type = enabled ? ImpostorType::spherical : ImpostorType::off;
            settings.spherical_impostors = enabled;
            renderer.set_visibility_settings(settings);
        },
        .set_impostor_diameter_pixels = [](void* ud, float pixels) noexcept {
            auto& renderer = static_cast<Application*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            if (settings.impostor_diameter_pixels != pixels) {
                settings.impostor_diameter_pixels = pixels;
                renderer.set_visibility_settings(settings);
            }
        },
        .set_foliage_alpha = [](void* ud, FoliageAlphaSettings value) noexcept {
            auto& renderer = static_cast<Application*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            if (settings.foliage_alpha != value) {
                settings.foliage_alpha = value;
                renderer.set_visibility_settings(settings);
            }
        },
        .set_lod_error_pixels = [](void* ud, float pixels) noexcept {
            auto& renderer = static_cast<Application*>(ud)->renderer_;
            auto settings = renderer.visibility_settings();
            if (renderer.cluster_lod_enabled() && settings.cluster_error_pixels != pixels) {
                settings.cluster_error_pixels = pixels;
                renderer.set_visibility_settings(settings);
            }
        },
        .on_new_game = [](void* const ud) noexcept {
            auto* const self = static_cast<Application*>(ud);
            self->pending_gameplay_restart_ = true;
        },
        .on_restart_game = [](void* const ud) noexcept {
            auto* const self = static_cast<Application*>(ud);
            self->pending_gameplay_restart_ = true;
        },
        .on_quit_requested = [](void* const ud) noexcept {
            auto* const self = static_cast<Application*>(ud);
            self->running_ = false;
        },
    };
    gameplay_.game_ui().set_host_callbacks(callbacks);
}

void Application::restart_gameplay_session() {
    if (!gameplay_.active()) {
        return;
    }
    GameUiConfig cfg = gameplay_.game_ui().config();
    cfg.start_in_main_menu = false;
    const std::string saved_locale(gameplay_.localization().locale());

    gameplay_.stop(
        audio_engine_.initialized() ? &audio_engine_ : nullptr,
        &gameplay_renderer_bridge_);
    loaded_game_module_.unload(&gameplay_);
    loaded_module_project_root_.clear();
    loaded_module_asset_root_.clear();

    scene_ = initial_gameplay_scene_snapshot_;
    renderer_.clear_snow_tracks();
    renderer_.reset_weather(scene_.weather);
    scene_.mark_content_changed();
    SceneRenderView view = scene_.build_render_view(
        scene_instances_, scene_models_, scene_lights_, plugins_->services());
    const auto root = find_runtime_asset_root(options_.project_path);
    if (root) sublevels_.configure(root->path, scene_.sublevels);
    project_keyboard_shortcuts_ = root && root->project_keyboard_shortcuts;
    std::string error;
    if (root && !renderer_.update_editor_scene(view, root->path, error)) {
        fatal(error);
    }

    gameplay_.set_content_asset_root(root ? root->path : std::filesystem::path{});
    gameplay_.configure_game_ui(cfg);
    if (root && !root->game_module_path.empty()) {
        loaded_module_project_root_ = root->project_root;
        loaded_module_asset_root_ = root->path;
        const GameModuleHostContext host{
            .project_root = &loaded_module_project_root_,
            .asset_root = &loaded_module_asset_root_,
            .scene = &scene_,
            .session = &gameplay_,
            .audio_engine = audio_engine_.initialized() ? &audio_engine_ : nullptr,
            .input_actions = &input_actions_,
            .services = plugins_->services(),
        };
        if (!loaded_game_module_.load(
                root->game_module_path, host, false, error)) {
            fatal(error);
        }
    }
    bind_game_ui_callbacks();
    const FlyCamera startup_camera = scene_startup_camera(
        scene_,
        options_.camera_z_explicit
            ? std::optional<double>(options_.camera_z)
            : std::nullopt);
    gameplay_.set_startup_cutscene(options_.startup_cutscene);
    if (!gameplay_.start(
            scene_,
            view,
            startup_camera,
            camera_,
            error,
            &gameplay_renderer_bridge_,
            audio_engine_.initialized() ? &audio_engine_ : nullptr,
            &input_actions_)) {
        fatal(error);
    }
    if (!saved_locale.empty()) {
        static_cast<void>(gameplay_.localization().set_locale(saved_locale));
    }
    view = scene_.build_render_view(
        scene_instances_, scene_models_, scene_lights_, plugins_->services());
    if (root && !renderer_.update_editor_scene(view, root->path, error)) {
        fatal(error);
    }
}

void Application::initialize_gameplay(const SceneRenderView& initial_view) {
    if ((options_.benchmark && !options_.benchmark_gameplay) || options_.animate_camera ||
        options_.render_fixture != RenderFixture::none ||
        options_.lighting_room || options_.scene_count != 0U) {
        return;
    }

    initial_gameplay_scene_snapshot_ = scene_;
    const FlyCamera startup_camera = scene_startup_camera(
        scene_,
        options_.camera_z_explicit
            ? std::optional<double>(options_.camera_z)
            : std::nullopt);
    gameplay_renderer_bridge_ = make_gameplay_renderer_bridge(renderer_);
    loaded_game_module_.unload(&gameplay_);
    loaded_module_project_root_.clear();
    loaded_module_asset_root_.clear();
    std::string error;
    const auto root = find_runtime_asset_root(options_.project_path);
    gameplay_.set_content_asset_root(
        root ? root->path : std::filesystem::path{});
    project_keyboard_shortcuts_ = root && root->project_keyboard_shortcuts;
    if (!options_.locale.empty()) {
        static_cast<void>(gameplay_.localization().set_locale(options_.locale));
    }
    if (root && !root->game_module_path.empty()) {
        loaded_module_project_root_ = root->project_root;
        loaded_module_asset_root_ = root->path;
        const GameModuleHostContext host{
            .project_root = &loaded_module_project_root_,
            .asset_root = &loaded_module_asset_root_,
            .scene = &scene_,
            .session = &gameplay_,
            .audio_engine = audio_engine_.initialized() ? &audio_engine_ : nullptr,
            .input_actions = &input_actions_,
            .services = plugins_->services(),
        };
        if (!loaded_game_module_.load(
                root->game_module_path, host, false, error)) {
            fatal(error);
        }
    }
    if (options_.start_in_main_menu) {
        GameUiConfig cfg = gameplay_.game_ui().config();
        cfg.start_in_main_menu = true;
        gameplay_.configure_game_ui(cfg);
    }
    bind_game_ui_callbacks();
    gameplay_.set_startup_cutscene(options_.startup_cutscene);
    if (!gameplay_.start(
            scene_,
            initial_view,
            startup_camera,
            camera_,
            error,
            &gameplay_renderer_bridge_,
            audio_engine_.initialized() ? &audio_engine_ : nullptr,
            &input_actions_)) {
        fatal(error);
    }
    if (!options_.locale.empty()) {
        static_cast<void>(gameplay_.localization().set_locale(options_.locale));
    }
    if (gameplay_.game_ui().wants_mouse_cursor()) {
        set_mouse_capture(false);
    }
}

void Application::set_lighting_room_roof(bool enabled) {
    if (!options_.lighting_room)
        return;
    if (enabled && !scene_.valid(lighting_room_roof_)) {
        lighting_room_roof_ = scene_.create_node("Removable roof", SceneNodeKind::cube);
        auto &node = scene_.node(lighting_room_roof_)->get();
        node.transform.translation = {0, 6.25F, -8};
        node.transform.scale = {6, .25F, 6};
        node.material.base_color = {.6F, .6F, .6F, 1};
    } else if (!enabled && scene_.valid(lighting_room_roof_)) {
        static_cast<void>(scene_.destroy_subtree(lighting_room_roof_));
        lighting_room_roof_ = {};
    }
    scene_.mark_content_changed();
    const auto root = find_runtime_asset_root(options_.project_path);
    if (!root)
        fatal("Unable to locate runtime assets while updating the lighting test room");
    std::string error;
    const auto view = scene_.build_render_view(
        scene_instances_, scene_models_, scene_lights_, plugins_->services());
    if (!renderer_.update_editor_scene(view, root->path, error))
        fatal(error);
}
void Application::service_assets() {
    if (renderer_.poll_assets() && sublevels_.enabled()) {
        // Collision bounds and meshes can become available after the hierarchy is attached.
        scene_.mark_content_changed();
    }
    if (options_.stream_asset.empty() || stream_asset_placed_ || renderer_.assets_pending()) {
        return;
    }
    const auto root = find_runtime_asset_root(options_.project_path);
    if (!root) {
        fatal("Runtime assets root disappeared");
    }
    SceneTransform transform;
    std::string error;
    if (!renderer_.prepare_editor_model(root->path, options_.stream_asset, transform, error)) {
        if (!error.empty()) {
            fatal(error);
        }
        return;
    }
    if (options_.scene_count > 0) {
        if (options_.scene_count >= max_scene_nodes) {
            fatal("No node capacity for streamed model");
        }
        scene_models_.push_back({{transform.scale.x, 0, 0, transform.translation.x},
                                 {0, transform.scale.y, 0, transform.translation.y},
                                 {0, 0, transform.scale.z, transform.translation.z},
                                 options_.stream_asset,
                                 {options_.scene_count, 1}});
        const SceneRenderView view{.cubes = scene_instances_,
                                   .models = scene_models_,
                                   .revision = 3,
                                   .sky_visible = true,
                                   .sun_visible = true,
                                   .cube_ids = stress_cube_ids_};
        if (!renderer_.update_editor_scene(view, root->path, error)) {
            fatal(error);
        }
    } else {
        const auto id = scene_.create_node("Streamed model", SceneNodeKind::model);
        if (!id) {
            fatal("No node capacity for streamed model");
        }
        auto &node = scene_.node(id)->get();
        node.asset_path = options_.stream_asset;
        node.transform = transform;
        const auto view = scene_.build_render_view(
            scene_instances_, scene_models_, scene_lights_, plugins_->services());
        if (!renderer_.update_editor_scene(view, root->path, error)) {
            fatal(error);
        }
    }
    stream_asset_placed_ = true;
}

void Application::main_loop(FramePlugins& plugins) {
    auto previous_fog = scene_.fog;
    using Clock = std::chrono::steady_clock;
    FrameTimings pending_timings{};
    Clock::time_point pending_begin{};
    bool pending_frame = false;
    while (running_) {
        const auto frame_begin = Clock::now();
        if (pending_frame) {
            // Start-to-start includes metrics/title work and scheduler gaps.
            // Flush before the benchmark tick resets or completes the run.
            pending_timings.cpu_frame_ms =
                std::chrono::duration<double, std::milli>(
                    frame_begin - pending_begin).count();
            renderer_.record_metrics(pending_timings);
            if (options_.benchmark && benchmark_.is_measuring()) {
                benchmark_samples_.record(pending_timings.cpu_frame_ms);
            }
            pending_frame = false;
        }
        const float camera_delta_seconds = static_cast<float>(
            std::chrono::duration<double>(
                frame_begin - last_camera_tick_).count());
        last_camera_tick_ = frame_begin;
        if (options_.benchmark) {
            const auto tick = benchmark_.tick(frame_begin);
            if (tick.measurement_began) {
                renderer_.reset_metrics();
                benchmark_measurement_begin_ = frame_begin;
                std::cout << "Benchmark measurement started ("
                          << options_.benchmark_duration_seconds
                          << " s)\n" << std::flush;
            }
            if (tick.completed) {
                benchmark_measurement_seconds_ =
                    std::chrono::duration<double>(
                        frame_begin - benchmark_measurement_begin_).count();
                finish_benchmark();
                running_ = false;
                break;
            }
        }
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            process_event(event);
        }
        if (options_.mcp_stdio) {
            process_mcp_commands();
            complete_mcp_screenshot();
        }
        if (!running_) {
            break;
        }
        if (sublevels_.enabled() || (!sublevels_.asset_root().empty() && renderer_.editor_scene_needs_sync())) {
            std::string error;
            const bool changed = sublevels_.enabled() && sublevels_.update(scene_, camera_.position(), error);
            if (changed || renderer_.editor_scene_needs_sync()) {
                const auto view = scene_.build_render_view(scene_instances_, scene_models_, scene_lights_, plugins_->services());
                std::string asset_error;
                if (!renderer_.update_editor_scene(view, sublevels_.asset_root(), asset_error) && !asset_error.empty())
                    std::cerr << "Scene asset: " << asset_error << '\n';
            }
            if (!error.empty()) std::cerr << "Sublevel: " << error << '\n';
        }
#ifdef NANE_TEAM_UI
        const bool overlay_active = team_.active;
#else
        constexpr bool overlay_active = false;
#endif
        if (!overlay_active) {
            plugins.before_update(camera_delta_seconds);
            update_camera(camera_delta_seconds);
        }
        service_assets();
        if (options_.animate_camera && !overlay_active) {
            camera_animation_time_ += camera_delta_seconds;
            camera_ = FlyCamera({4.0F * static_cast<float>(std::sin(camera_animation_time_ * .6)),
                                 4, static_cast<float>(options_.camera_z)});
        }
        if (options_.animate_scene && animated_node_ && !overlay_active) {
            const double animation_delta_seconds =
                options_.render_fixture == RenderFixture::motion_bars &&
                        options_.motion_fixture_fps != 0U
                    ? 1.0 / static_cast<double>(options_.motion_fixture_fps)
                    : camera_delta_seconds;
            animation_time_ += animation_delta_seconds;
            auto transform = animation_origin_;
            transform.x.w += 2.0F * static_cast<float>(std::sin(animation_time_ * 1.3));
            transform.y.w += 0.5F * static_cast<float>(std::sin(animation_time_ * 0.7));
            static_cast<void>(renderer_.set_runtime_transform(animated_node_, transform));
            if (secondary_animated_node_) {
                auto secondary = secondary_animation_origin_;
                secondary.x.w -= 1.6F * static_cast<float>(
                    std::sin(animation_time_ * 1.3));
                secondary.y.w -= 0.7F * static_cast<float>(
                    std::sin(animation_time_ * 0.9));
                static_cast<void>(renderer_.set_runtime_transform(
                    secondary_animated_node_, secondary));
            }
        }

        int pixel_width = 0;
        int pixel_height = 0;
        SDL_GetWindowSizeInPixels(
            window_.get(), &pixel_width, &pixel_height);
        if (pixel_width > 0 && pixel_height > 0) {
            FrameTimings timings{};
            const glm::mat4 view = camera_.view_matrix();
            renderer_.set_weather(scene_.weather);
            if (scene_.fog != previous_fog) {
                if (!renderer_.set_fog_settings(resolve_scene_fog(options_, scene_.fog)))
                    fatal("Invalid runtime fog settings or unsupported sampled depth/HDR blending");
                previous_fog = scene_.fog;
            }
            renderer_.update_baked_probe_volume(scene_);
            renderer_.update_rain_shelters(scene_, camera_.position());
            ImDrawData* overlay{};
#ifdef NANE_TEAM_UI
            if (team_.active) overlay = team_.draw(renderer_,scene_,camera_);
#endif
            const bool rendered = renderer_.draw_frame(timings, view, overlay, loaded_game_module_.spot_shadow_selector());
            plugins.after_render({.editor_preview = false, .submitted = rendered});
            if (options_.mcp_stdio) {
                complete_mcp_screenshot();
            }
            if (rendered) {
                pending_timings = timings;
                pending_begin = frame_begin;
                pending_frame = true;
                update_window_title();
            }
        } else {
            SDL_WaitEventTimeout(nullptr, 50);
        }
    }
}

#ifdef NANE_TEAM_UI
void Application::toggle_team() {
    input_actions_.release_all();
    pending_mouse_delta_x_ = pending_mouse_delta_y_ = 0;
    mouse_left_down_ = mouse_left_pressed_ = false;
    if (team_.active) {
        if (!team_.ui.api->flush(*team_.ui.session)) return;
        team_.ui.seed.clear();
        team_.active = team_.waiting = false;
        ++team_.token;
        ImGui::GetIO().ClearInputKeys();
        ImGui::GetIO().ClearInputMouse();
        SDL_StopTextInput(window_.get());
        renderer_.set_lighting_paused(gameplay_.game_ui().blocks_gameplay_simulation());
        renderer_.set_weather_paused(false);
        audio_engine_.set_gameplay_paused(team_.paused);
        set_mouse_capture(team_.captured && SDL_GetKeyboardFocus() == window_.get());
    } else {
        team_.captured = mouse_captured_;
        team_.paused = audio_engine_.gameplay_paused();
        set_mouse_capture(false);
        team_.start(window_.get(),renderer_);
        renderer_.set_lighting_paused(true);
        renderer_.set_weather_paused(true);
        audio_engine_.set_gameplay_paused(true);
    }
}
#endif

void Application::process_event(const SDL_Event& event) {
    if (event.type == SDL_EVENT_QUIT) {
        running_ = false;
        return;
    }
    if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        event.type == SDL_EVENT_WINDOW_RESIZED) {
        renderer_.request_resize();
        return;
    }
#ifdef NANE_TEAM_UI
    if (team_.ui.enabled() && event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
        (event.key.key == SDLK_F2 || (team_.active && event.key.key == SDLK_ESCAPE && !ImGui::GetIO().WantTextInput))) {
        toggle_team();
        return;
    }
    if (team_.active) {
        team_.event(event);
        return;
    }
#endif
    if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        input_actions_.release_all();
        set_mouse_capture(false);
        return;
    }
    if (event.type == SDL_EVENT_MOUSE_MOTION) {
        if (mouse_captured_ && !options_.benchmark) {
            pending_mouse_delta_x_ += event.motion.xrel;
            pending_mouse_delta_y_ += event.motion.yrel;
        } else if (window_ && !options_.benchmark) {
            int win_w = 0;
            int win_h = 0;
            SDL_GetWindowSize(window_.get(), &win_w, &win_h);
            const RenderExtent swap_ext = renderer_.surface_extent();
            if (win_w > 0 && win_h > 0 && swap_ext.width > 0U && swap_ext.height > 0U) {
                mouse_pos_px_ = glm::vec2(
                    event.motion.x * (static_cast<float>(swap_ext.width) / static_cast<float>(win_w)),
                    event.motion.y * (static_cast<float>(swap_ext.height) / static_cast<float>(win_h)));
            }
        }
        return;
    }
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
        event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (!options_.benchmark) {
            if (window_ && !mouse_captured_) {
                int win_w = 0;
                int win_h = 0;
                SDL_GetWindowSize(window_.get(), &win_w, &win_h);
                const RenderExtent swap_ext = renderer_.surface_extent();
                if (win_w > 0 && win_h > 0 && swap_ext.width > 0U && swap_ext.height > 0U) {
                    mouse_pos_px_ = glm::vec2(
                        event.button.x * (static_cast<float>(swap_ext.width) / static_cast<float>(win_w)),
                        event.button.y * (static_cast<float>(swap_ext.height) / static_cast<float>(win_h)));
                }
            }
            if (event.button.button == SDL_BUTTON_LEFT) {
                const bool down = (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                if (down && !mouse_left_down_) {
                    mouse_left_pressed_ = true;
                }
                mouse_left_down_ = down;
            }
            const InputKey btn =
                input_key_from_sdl_mouse_button(event.button.button);
            if (btn != InputKey::none) {
                input_actions_.set_key_down(
                    btn, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            }
            const bool ui_cursor =
                gameplay_.active() && gameplay_.game_ui().wants_mouse_cursor();
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                !mouse_captured_ &&
                !ui_cursor) {
                set_mouse_capture(true);
            }
        }
        return;
    }
    if (event.type == SDL_EVENT_KEY_UP) {
        if (!options_.benchmark) {
            const InputKey mapped = input_key_from_sdl_keycode(event.key.key);
            if (mapped != InputKey::none) {
                input_actions_.set_key_down(mapped, false);
            }
        }
        return;
    }
    if (event.type != SDL_EVENT_KEY_DOWN || event.key.repeat) {
        return;
    }
    if (!options_.benchmark) {
        const InputKey mapped = input_key_from_sdl_keycode(event.key.key);
        if (mapped != InputKey::none) {
            input_actions_.set_key_down(mapped, true);
        }
    }
    const auto key = input_key_from_sdl(event.key.key);
    if (gameplay_.active() && !(project_keyboard_shortcuts_ && loaded_game_module_.is_loaded()) &&
        (event.key.key == SDLK_F9 || event.key.key == SDLK_F10)) {
        if (const auto root = find_runtime_asset_root(options_.project_path)) {
            const auto path = root->path / "saves/quicksave.nanesave.json";
            std::string error;
            std::filesystem::create_directories(path.parent_path());
            const bool ok = event.key.key == SDLK_F9
                ? gameplay_.save_game_state(path, error)
                : gameplay_.load_game_state(path, scene_, gameplay_renderer_bridge_, camera_, error);
            std::cout << (ok ? "Game state updated: " + path.string() : error) << '\n';
        }
    }
    if (key) {
        handle_key_action(*key, true);
    }
}

void Application::handle_key_action(
    const McpInputKey key,
    const bool allow_quit) {
    if (gameplay_.active() && project_keyboard_shortcuts_ && loaded_game_module_.is_loaded()) return;
    switch (key) {
    case McpInputKey::escape:
        if (gameplay_.active() && gameplay_.game_ui().handles_escape_key()) {
            if (mouse_captured_ && !options_.benchmark) {
                set_mouse_capture(false);
            }
            break;
        }
        if (gameplay_.active() && gameplay_.cutscene_player().captures_input()) {
            break;
        }
        if (mouse_captured_ && !options_.benchmark) {
            set_mouse_capture(false);
        } else if (allow_quit) {
            running_ = false;
        }
        break;
    case McpInputKey::v:
        renderer_.toggle_vsync();
        renderer_.reset_metrics();
        break;
    case McpInputKey::f:
        if (offscreen_capture_) {
            break;
        }
        fullscreen_ = !fullscreen_;
        if (!SDL_SetWindowFullscreen(window_.get(), fullscreen_)) {
            std::cerr << "Unable to toggle fullscreen: " << SDL_GetError() << '\n';
            fullscreen_ = !fullscreen_;
        }
        break;
    case McpInputKey::r:
        renderer_.reset_metrics();
        break;
    case McpInputKey::p:
        renderer_.print_metrics();
        break;
    case McpInputKey::digit_1:
        renderer_.set_mode(RunMode::scene);
        renderer_.reset_metrics();
        break;
    case McpInputKey::digit_2:
        renderer_.set_mode(RunMode::instancing);
        renderer_.reset_metrics();
        break;
    case McpInputKey::digit_3:
        renderer_.set_mode(RunMode::gpu_saturation);
        renderer_.reset_metrics();
        break;
    case McpInputKey::f4:
        static_cast<void>(renderer_.set_wireframe(!renderer_.wireframe()));
        break;
    case McpInputKey::f6:
        renderer_.cycle_anti_aliasing();
        renderer_.reset_metrics();
        break;
    case McpInputKey::f7:
        renderer_.adjust_anti_aliasing_quality(-1);
        renderer_.reset_metrics();
        break;
    case McpInputKey::f8:
        renderer_.adjust_anti_aliasing_quality(1);
        renderer_.reset_metrics();
        break;
    case McpInputKey::arrow_up:
        renderer_.adjust_load(1);
        renderer_.reset_metrics();
        break;
    case McpInputKey::arrow_down:
        renderer_.adjust_load(-1);
        renderer_.reset_metrics();
        break;
    default:
        break;
    }
}

void Application::apply_mcp_key(
    const McpInputKey key,
    const McpInputAction action) {
    // Feed the same action system used by the physical keyboard and gamepad.
    InputKey mapped = InputKey::none;
    switch (key) {
    case McpInputKey::w: mapped = InputKey::w; break;
    case McpInputKey::s: mapped = InputKey::s; break;
    case McpInputKey::a: mapped = InputKey::a; break;
    case McpInputKey::d: mapped = InputKey::d; break;
    case McpInputKey::e: mapped = InputKey::e; break;
    case McpInputKey::space: mapped = InputKey::space; break;
    case McpInputKey::shift: mapped = InputKey::left_shift; break;
    case McpInputKey::p: mapped = InputKey::p; break;
    case McpInputKey::escape: mapped = InputKey::escape; break;
    case McpInputKey::r: mapped = InputKey::r; break;
    case McpInputKey::f: mapped = InputKey::f; break;
    case McpInputKey::q: mapped = InputKey::q; break;
    case McpInputKey::control: mapped = InputKey::left_ctrl; break;
    case McpInputKey::v: mapped = InputKey::v; break;
    case McpInputKey::digit_1: mapped = InputKey::digit_1; break;
    case McpInputKey::digit_2: mapped = InputKey::digit_2; break;
    case McpInputKey::digit_3: mapped = InputKey::digit_3; break;
    case McpInputKey::f6: mapped = InputKey::f6; break;
    case McpInputKey::f7: mapped = InputKey::f7; break;
    case McpInputKey::f8: mapped = InputKey::f8; break;
    case McpInputKey::arrow_up: mapped = InputKey::up; break;
    case McpInputKey::arrow_down: mapped = InputKey::down; break;
    default: break;
    }
    if (mapped != InputKey::none) {
        if (action == McpInputAction::press) input_actions_.pulse_key(mapped);
        else input_actions_.set_key_down(mapped, action == McpInputAction::down);
    }
    const std::size_t index = key_index(key);
    if (action == McpInputAction::up) {
        mcp_keys_down_.reset(index);
        mcp_keys_pressed_.reset(index);
        return;
    }
    if (action == McpInputAction::press) {
        mcp_keys_pressed_.set(index);
        handle_key_action(key, false);
        return;
    }
    const bool was_down = mcp_keys_down_.test(index);
    mcp_keys_down_.set(index);
    if (!was_down) {
        handle_key_action(key, false);
    }
}

void Application::set_mouse_capture(const bool enabled) noexcept {
    if (!window_ || mouse_captured_ == enabled) {
        return;
    }
    if (!SDL_SetWindowRelativeMouseMode(window_.get(), enabled)) {
        std::fprintf(stderr, "Unable to change relative mouse mode: %s\n",
                     SDL_GetError());
        return;
    }
    mouse_captured_ = enabled;
    pending_mouse_delta_x_ = 0.0F;
    pending_mouse_delta_y_ = 0.0F;
}

void Application::update_camera(const float delta_seconds) {
    FlyCameraInput input{};
    glm::vec2 action_move_axis{0.0F, 0.0F};
    bool character_jump = false;
    bool character_run = false;
    bool character_interact = false;
    if (!options_.benchmark) {
        if (gameplay_.active()) {
            const bool ui_wants_cursor = gameplay_.game_ui().wants_mouse_cursor();
            const bool cutscene_captures =
                gameplay_.cutscene_player().captures_input();
            if (ui_wants_cursor) {
                if (input_actions_.context() != InputContext::ui) {
                    input_actions_.set_context(InputContext::ui);
                }
            } else if (cutscene_captures) {
                if (input_actions_.context() != InputContext::cutscene) {
                    input_actions_.set_context(InputContext::cutscene);
                }
            } else if (input_actions_.context() == InputContext::ui ||
                       input_actions_.context() == InputContext::cutscene) {
                input_actions_.set_context(InputContext::gameplay);
            }
            if (ui_wants_cursor && mouse_captured_) {
                set_mouse_capture(false);
            }
        }
        if (mouse_captured_) {
            input_actions_.add_mouse_delta(
                pending_mouse_delta_x_, pending_mouse_delta_y_);
        }
        input_actions_.begin_frame(delta_seconds);
        const glm::vec2 look = input_actions_.look_delta();
        if (mouse_captured_ || input_actions_.gamepad_state().connected) {
            input.mouse_delta_x = look.x;
            input.mouse_delta_y = look.y;
        }
        if (mouse_captured_ || input_actions_.gamepad_state().connected) {
            action_move_axis = input_actions_.move_axis();
            character_jump = input_actions_.action_down(InputAction::jump);
            character_run = input_actions_.action_down(InputAction::run);
            character_interact =
                input_actions_.action_pressed(InputAction::interact);
        }

        if (mouse_captured_) {
            int key_count = 0;
            const bool* const keys = SDL_GetKeyboardState(&key_count);
            const auto key_down = [keys, key_count](const SDL_Scancode scancode) {
                const int index = static_cast<int>(scancode);
                return keys != nullptr && index >= 0 && index < key_count &&
                       keys[index];
            };
            input.forward = action_move_axis.y > 0.25F || key_down(SDL_SCANCODE_W);
            input.backward = action_move_axis.y < -0.25F || key_down(SDL_SCANCODE_S);
            input.left = action_move_axis.x < -0.25F || key_down(SDL_SCANCODE_A);
            input.right = action_move_axis.x > 0.25F || key_down(SDL_SCANCODE_D);
            input.up =
                character_jump ||
                key_down(SDL_SCANCODE_SPACE) ||
                key_down(SDL_SCANCODE_E);
            input.down =
                key_down(SDL_SCANCODE_LCTRL) ||
                key_down(SDL_SCANCODE_RCTRL) ||
                key_down(SDL_SCANCODE_Q);
            input.boost =
                character_run ||
                key_down(SDL_SCANCODE_LSHIFT) ||
                key_down(SDL_SCANCODE_RSHIFT);
        }
    }
    const auto mcp_key_active = [this](const McpInputKey key) {
        const std::size_t index = key_index(key);
        return mcp_keys_down_.test(index) ||
               mcp_keys_pressed_.test(index);
    };
    const bool mcp_w = mcp_key_active(McpInputKey::w);
    const bool mcp_s = mcp_key_active(McpInputKey::s);
    const bool mcp_a = mcp_key_active(McpInputKey::a);
    const bool mcp_d = mcp_key_active(McpInputKey::d);
    input.forward = input.forward || mcp_w;
    input.backward = input.backward || mcp_s;
    input.left = input.left || mcp_a;
    input.right = input.right || mcp_d;
    input.up = input.up ||
        mcp_key_active(McpInputKey::space) ||
        mcp_key_active(McpInputKey::e);
    input.down = input.down ||
        mcp_key_active(McpInputKey::control) ||
        mcp_key_active(McpInputKey::q);
    input.boost =
        input.boost || mcp_key_active(McpInputKey::shift);
    character_jump =
        character_jump || mcp_key_active(McpInputKey::space);
    character_run = character_run || mcp_key_active(McpInputKey::shift);
    character_interact =
        character_interact || mcp_key_active(McpInputKey::e);
    input.mouse_delta_x += pending_mcp_mouse_delta_x_;
    input.mouse_delta_y += pending_mcp_mouse_delta_y_;
    pending_mouse_delta_x_ = 0.0F;
    pending_mouse_delta_y_ = 0.0F;
    pending_mcp_mouse_delta_x_ = 0.0F;
    pending_mcp_mouse_delta_y_ = 0.0F;
    mcp_keys_pressed_.reset();
    if (!gameplay_.active()) {
        camera_.update(input, delta_seconds);
        if (!options_.benchmark && audio_engine_.initialized()) {
            audio_engine_.set_listener(AudioListenerState{
                .position = camera_.position(),
                .forward = camera_.forward(),
                .up = {0.0F, 1.0F, 0.0F},
            });
            audio_engine_.update(delta_seconds);
        }
        return;
    }

    if (pending_gameplay_restart_) {
        pending_gameplay_restart_ = false;
        restart_gameplay_session();
    }
    if (gameplay_.game_ui().wants_mouse_cursor() && mouse_captured_) {
        set_mouse_capture(false);
    }

    if (!gameplay_.update(
        GameplayFrameInput{
            .character = CharacterInput{
                .move_axis = action_move_axis,
                .forward = mcp_w,
                .backward = mcp_s,
                .left = mcp_a,
                .right = mcp_d,
                .jump = character_jump,
                .run = character_run,
                .interact = character_interact,
            },
            .mouse_delta_x = input.mouse_delta_x,
            .mouse_delta_y = input.mouse_delta_y,
            .mouse_pos_px = mouse_pos_px_,
            .mouse_left_down = mouse_left_down_,
            .mouse_left_pressed = std::exchange(mouse_left_pressed_, false),
            .display_fps = static_cast<float>(
                renderer_.metrics_snapshot(false).one_second_average_fps),
        },
        delta_seconds,
        scene_,
        gameplay_renderer_bridge_,
        camera_,
        audio_engine_.initialized() ? &audio_engine_ : nullptr,
        &input_actions_)) {
        fatal("Gameplay runtime lost its player scene node.");
    }
    renderer_.set_lighting_paused(gameplay_.game_ui().blocks_gameplay_simulation());
    if (gameplay_.game_ui().wants_mouse_cursor() && mouse_captured_) {
        set_mouse_capture(false);
    }
}

void Application::complete_mcp_result(
    const std::uint64_t token,
    const bool success,
    std::string message,
    std::string structured_json) {
    McpCommandResult result{
        .token = token,
        .success = success,
        .message = std::move(message),
        .structured_json = std::move(structured_json),
    };
    if (!mcp_control_.complete(std::move(result))) {
        std::cerr << "MCP response queue overflow\n";
        exit_code_ = 1;
        running_ = false;
    }
}

void Application::process_mcp_commands() {
    McpCommand command{};
    while (mcp_control_.try_next_command(command)) {
        execute_mcp_command(command);
        if (!running_) {
            break;
        }
    }
}

void Application::execute_mcp_command(const McpCommand& command) {
    const auto succeed = [this, &command](
                             std::string message,
                             Json structured) {
        complete_mcp_result(
            command.token,
            true,
            std::move(message),
            structured.dump());
    };
    const auto fail = [this, &command](std::string message) {
        complete_mcp_result(
            command.token,
            false,
            std::move(message));
    };

    switch (command.type) {
    case McpCommandType::debug_get_capabilities: {
        const auto present_modes = renderer_.available_present_modes();
        const auto properties = renderer_.device_info();
        succeed(
            "renderer capabilities",
            Json{
                {"protocol_version", "2025-11-25"},
                {"toolsets", Json::array({
                    "debug", "test", "capture", "render",
                    "window", "input", "engine",
                })},
                {"gpu", Json{
                    {"name", properties.name},
                    {"vendor_id", properties.vendor_id},
                    {"device_id", properties.device_id},
                    {"driver_version", properties.driver_version},
                    {"backend", properties.backend},
                    {std::string(properties.backend) + "_api", Json{
                        {"major", properties.api_major},
                        {"minor", properties.api_minor},
                        {"patch", properties.api_patch},
                    }},
                }},
                {"validation_enabled", properties.validation},
                {"gpu_timestamps",
                 properties.gpu_timestamps},
                {"screenshot_supported",
                 renderer_.screenshot_supported()},
                {"spom", Json{{"supported", renderer_.spom_supported()}}},
                {"tessellation", Json{
                    {"supported", properties.tessellation},
                    {"material_driven", false},
                    {"maximum_factor",
                     properties.max_tessellation_level},
                }},
                {"anti_aliasing", Json{
                    {"methods", Json::array({
                        "off", "smaa", "fsr3", "msaa2x", "msaa4x"})},
                    {"smaa_modes", Json::array({"1x", "t2x"})},
                    {"smaa_edge_detection", "color"},
                    {"smaa_qualities", Json::array({
                        "low", "medium", "high", "ultra"})},
                    {"fsr3_qualities", Json::array({
                        "native-aa", "quality", "balanced",
                        "performance", "ultra-performance"})},
                    {"fsr3_available", renderer_.fsr3_available()},
                    {"fsr3_version",
                     std::string(renderer_.fsr3_version())},
                    {"msaa_2x_available", renderer_.supports_msaa(AntiAliasingMethod::msaa2x)},
                    {"msaa_4x_available", renderer_.supports_msaa(AntiAliasingMethod::msaa4x)},
                    {"msaa_sample_shading", false},
                    {"msaa_color_format", "rgba16f"},
                    {"msaa_depth_format", std::string(renderer_.msaa_depth_format_name())},
                    {"msaa_color_resolve", "average"},
                    {"msaa_depth_resolve", "none"},
                }},
                {"present_modes", std::move(present_modes)},
                {"limits", Json{
                    {"max_instances",
                     renderer_.max_instance_capacity()},
                    {"max_gpu_workload_iterations",
                     Renderer::max_gpu_workload_iterations()},
                    {"max_screenshot_bytes",
                     256U * 1024U * 1024U},
                }},
                {"input_scope", "engine-local"},
                {"transport", "stdio"},
            });
        return;
    }
    case McpCommandType::debug_get_state: {
        const auto hair = renderer_.hair_render_settings();
        const auto hair_draws = renderer_.hair_draw_stats();
        const auto mesh = renderer_.mesh_shader_stats();
        int window_width = 0;
        int window_height = 0;
        SDL_GetWindowSize(
            window_.get(), &window_width, &window_height);
        const RenderExtent extent = renderer_.surface_extent();
        const glm::vec3 position = camera_.position();
        const glm::vec3 forward = camera_.forward();
        const AntiAliasingSettings anti_aliasing =
            renderer_.anti_aliasing();
        Json state{
                {"running", running_},
                {"mcp_running", mcp_server_.running()},
                {"audio_hardware_output", audio_engine_.hardware_output_active()},
                {"benchmark", options_.benchmark},
                {"render",
                 Json{
                     {"mode", std::string(to_string(renderer_.mode()))},
                     {"instances", renderer_.instance_count()},
                     {"triangles", renderer_.triangle_count()},
                     {"tessellation", Json{{"supported", renderer_.tessellation_supported()},
                                           {"active_materials", renderer_.tessellated_material_count()}}},
                     {"spom", Json{
                         {"supported", renderer_.spom_supported()},
                         {"active_materials",
                          renderer_.spom_material_count()},
                     }},
                     {"depth_convention", "reverse-z"},
                     {"render_fixture", to_token(options_.render_fixture)},
                     {"tone_mapper", to_token(renderer_.tone_mapper())},
                     {"exposure",
                      Json{
                          {"mode_requested", to_token(renderer_.exposure_settings().mode)},
                          {"mode_actual", to_token(renderer_.exposure_mode_actual())},
                          {"metering", to_token(renderer_.exposure_settings().metering)},
                          {"compensation_ev", renderer_.exposure_settings().compensation_ev},
                          {"minimum_ev", renderer_.exposure_settings().minimum_ev},
                          {"maximum_ev", renderer_.exposure_settings().maximum_ev},
                          {"low_percentile", renderer_.exposure_settings().low_percentile},
                          {"high_percentile", renderer_.exposure_settings().high_percentile},
                          {"brighten_seconds", renderer_.exposure_settings().brighten_seconds},
                          {"darken_seconds", renderer_.exposure_settings().darken_seconds},
                          {"multiplier", renderer_.exposure_mode_actual() == ExposureMode::fixed
                              ? fixed_exposure_multiplier(renderer_.exposure_settings())
                              : renderer_.exposure_state().exposure},
                          {"target_multiplier", renderer_.exposure_mode_actual() == ExposureMode::fixed
                              ? fixed_exposure_multiplier(renderer_.exposure_settings())
                              : renderer_.exposure_state().target_exposure},
                          {"average_luminance", renderer_.exposure_state().average_luminance},
                          {"sample_weight", renderer_.exposure_state().sample_weight},
                          {"invalid_samples", renderer_.exposure_state().invalid_sample_count},
                      }},
                      {"color_grading",
                      Json{
                          {"mode_requested", to_token(renderer_.color_grading())},
                          {"mode_actual", to_token(renderer_.color_grading_actual())},
                          {"lut", "identity"},
                          {"size", grading_lut_size(renderer_.color_grading_lut_size())},
                          {"format", "rgba16f"},
                          {"domain", "linear-rec709-[0,1]"},
                           {"resident_bytes", 2'359'296U},
                       }},
                      {"subsurface", Json{
                          {"mode_requested", to_token(renderer_.subsurface_mode())},
                          {"mode_actual", to_token(renderer_.subsurface_mode_actual())},
                          {"supported", true},
                          {"provisioned", renderer_.subsurface_resources_provisioned()},
                          {"active_material_count", renderer_.subsurface_active_material_count()},
                          {"render_width", renderer_.render_extent().width},
                          {"render_height", renderer_.render_extent().height},
                          {"resident_bytes", renderer_.subsurface_resident_bytes()},
                      }},
                      {"motion_blur", Json{
                          {"mode_requested", to_token(renderer_.motion_blur_settings().mode)},
                          {"mode_actual", to_token(renderer_.motion_blur_mode_actual())},
                          {"quality", to_token(renderer_.motion_blur_settings().quality)},
                          {"shutter", to_token(renderer_.motion_blur_settings().shutter)},
                          {"angle_degrees", renderer_.motion_blur_settings().shutter_angle_degrees},
                          {"maximum_radius_pixels", renderer_.motion_blur_settings().maximum_radius_pixels},
                          {"camera_fade_start", renderer_.motion_blur_settings().camera_fade_start},
                          {"camera_fade_end", renderer_.motion_blur_settings().camera_fade_end},
                      }},
                      {"depth_prepass", to_token(renderer_.depth_prepass())},
                      {"depth_prepass_actual", to_token(renderer_.depth_prepass_actual())},
                     {"hair", {{"mode", to_token(hair.mode)}, {"fiber_fraction", hair.fiber_fraction},
                         {"simulated_nodes", hair_draws.simulated_nodes}, {"guides", hair_draws.guides},
                         {"fibers", hair_draws.fibers}}},
                     {"lod_fade_requested", to_token(renderer_.lod_fade_pattern())},
                     {"lod_fade_actual", to_token(renderer_.lod_fade_actual())},
                     {"lod_fade_seconds_requested", renderer_.lod_fade_seconds()},
                     {"lod_fade_seconds_actual", renderer_.lod_fade_seconds()},
                     {"front_to_back_requested",
                      renderer_.visibility_settings().coarse_front_to_back ? "coarse" : "off"},
                     {"cpu_culling_requested",
                      renderer_.visibility_settings().cpu_hierarchy ? "hierarchy" : "linear"},
                     {"cpu_culling_actual", renderer_.cpu_culling_path()},
                     {"front_to_back_actual", renderer_.coarse_depth_order_active() ? "coarse" : "off"},
                     {"lighting",
                      Json{{"dynamic", renderer_.lighting_settings().dynamic},
                           {"hour", renderer_.lighting_settings().hour},
                           {"sky_intensity", renderer_.lighting_settings().sky_intensity},
                           {"cycle", renderer_.lighting_settings().cycle},
                           {"voxel_gi", renderer_.lighting_settings().voxel_gi},
                           {"background_gi_requested", renderer_.lighting_settings().background_gi},
                           {"background_gi_supported", renderer_.background_gi_supported()},
                           {"background_gi_actual", renderer_.background_gi_enabled()},
                           {"background_clouds_requested", renderer_.lighting_settings().background_clouds},
                           {"background_clouds_actual", renderer_.background_clouds_enabled()},
                           {"background_snow_requested", renderer_.lighting_settings().background_snow},
                           {"background_snow_actual", renderer_.background_snow_enabled()},
                           {"gi_strength", renderer_.lighting_settings().gi_strength},
                           {"gi_distance", renderer_.lighting_settings().gi_distance},
                           {"gi_effective_distance", gi_effective_distance(renderer_.lighting_settings())},
                           {"gi_ready_cascades", renderer_.lighting_statistics().ready_cascades},
                           {"shadow_resolution", renderer_.shadow_resolution()},
                           {"shadow_depth_requested", to_token(renderer_.lighting_settings().shadow_depth)},
                           {"shadow_depth_actual", renderer_.shadow_depth_format()},
                           {"shadow_linear_filter", renderer_.shadow_linear_filter()},
                           {"cascade_cache", renderer_.lighting_settings().cascade_cache},
                           {"local_light_backend_requested",
                            to_token(renderer_.local_light_backend())},
                           {"local_light_backend_actual",
                            to_token(renderer_.local_light_backend_actual())},
                           {"local_light_count", renderer_.local_light_count()},
                           {"local_light_assignments",
                            renderer_.local_light_statistics().assignments},
                           {"local_light_maximum_list",
                            renderer_.local_light_statistics().maximum_list_length},
                           {"local_light_overflow_clusters",
                            renderer_.local_light_statistics().overflow_clusters},
                           {"local_light_dropped",
                            renderer_.local_light_statistics().dropped_lights},
                           {"shadow_passes", renderer_.lighting_statistics().shadow_passes},
                           {"shadow_tiles", renderer_.lighting_statistics().shadow_tiles},
                           {"last_shadow_mask", renderer_.lighting_statistics().last_shadow_mask},
                           {"shadow_resolution_requested", renderer_.lighting_settings().shadow_resolution},
                           {"geometry_updates", renderer_.lighting_statistics().geometry_updates},
                           {"radiance_updates", renderer_.lighting_statistics().radiance_updates},
                           {"cloud_density_bakes", renderer_.lighting_statistics().cloud_density_bakes},
                           {"cloud_shadow_bakes", renderer_.lighting_statistics().cloud_shadow_bakes},
                           {"pending_bricks", renderer_.lighting_statistics().pending_bricks},
                           {"oldest_geometry_ms",
                            renderer_.lighting_statistics().oldest_geometry_ms}}},
                     {"assets_pending", renderer_.assets_pending()},
                     {"weighted_transparency_active", renderer_.weighted_transparency_active()},
                     {"texture_budget_bytes", renderer_.texture_budget()},
                     {"texture_resident_bytes", renderer_.editor_texture_gpu_bytes()},
                     {"texture_evictions", renderer_.texture_evictions()},
                     {"textures_reduced", renderer_.reduced_textures()},
                     {"visibility_backend", renderer_.visibility_backend()},
                     {"wireframe", renderer_.wireframe()},
                     {"mesh_shaders", to_token(mesh.mode)},
                     {"mesh_shaders_enabled", mesh.enabled},
                     {"mesh_shader_draws", mesh.draw_commands},
                     {"mesh_shader_terrain_draws", mesh.terrain_commands},
                     {"task_shader_draws", mesh.tasks ? mesh.draw_commands : 0U},
                     {"hiz_dispatches", mesh.hiz_dispatches},
                     {"snow_grid_triangles", renderer_.snow_grid_triangles()},
                     {"spherical_impostors", renderer_.visibility_settings().spherical_impostors},
                     {"impostor_type", impostor_names[static_cast<unsigned>(renderer_.visibility_settings().impostor_type)]},
                     {"impostor_debug", impostor_debug_names[static_cast<unsigned>(renderer_.visibility_settings().impostor_debug)]},
                     {"impostor_quality", impostor_quality_names[static_cast<unsigned>(renderer_.visibility_settings().impostor_quality)]},
                     {"impostor_triangles", renderer_.visibility_statistics().impostor_triangles},
                     {"impostor_atlas_bytes", renderer_.visibility_statistics().impostor_atlas_bytes},
                     {"impostor_diameter_pixels", renderer_.visibility_settings().impostor_diameter_pixels},
                     {"foliage_alpha", {{"mode", to_token(renderer_.visibility_settings().foliage_alpha.mode)},
                                       {"distance_m", renderer_.visibility_settings().foliage_alpha.distance_m}}},
                     {"impostor_instances", renderer_.visibility_statistics().impostors},
                     {"lod_error_pixels", renderer_.visibility_settings().lod_pixel_error},
                {"cluster_error_pixels", renderer_.visibility_settings().cluster_error_pixels},
                     {"skinning_active_nodes", renderer_.skinning_active_node_count()},
                     {"runtime_transform_revision", renderer_.runtime_transform_revision()},
                     {"gpu_grass_instances", renderer_.gpu_grass_instances()},
                     {"gpu_grass_wind_seconds", renderer_.gpu_grass_wind_seconds()},
                     {"upload_high_water_bytes", renderer_.upload_high_water()},
                     {"visibility",
                      Json{
                          {"submitted", renderer_.visibility_statistics().submitted},
                          {"visible", renderer_.visibility_statistics().visible},
                          {"frustum_rejected", renderer_.visibility_statistics().frustum_rejected},
                          {"weather_rejected", renderer_.weather_rejected()},
                          {"occlusion_rejected",
                           renderer_.visibility_statistics().occlusion_rejected},
                          {"triangles", renderer_.visibility_statistics().triangles},
                          {"lod_instances", renderer_.visibility_statistics().lod_instances},
                          {"model_groups", renderer_.visibility_statistics().model_groups},
                          {"cluster_groups", renderer_.visibility_statistics().cluster_groups},
                          {"clusters", renderer_.visibility_statistics().clusters},
                          {"cluster_leaves", renderer_.visibility_statistics().cluster_leaves},
                          {"packet_revision", renderer_.visibility_statistics().packet_revision},
                      }},
                     {"gpu_workload_iterations", renderer_.gpu_workload_iterations()},
                      {"anti_aliasing",
                       Json{
                           {"requested_method", std::string(to_token(
                               renderer_.anti_aliasing_requested_method()))},
                           {"method", std::string(to_token(anti_aliasing.method))},
                           {"vegetation_aa", renderer_.vegetation_aa_enabled()},
                           {"vegetation_aa_active", renderer_.vegetation_aa_active()},
                           {"display_name", std::string(to_string(anti_aliasing))},
                           {"quality", std::string(renderer_.anti_aliasing_quality_name())},
                           {"smaa_mode", std::string(to_string(anti_aliasing.smaa_mode))},
                           {"smaa_temporal", is_temporal_smaa(anti_aliasing)},
                           {"smaa_history_valid", renderer_.smaa_history_valid()},
                           {"smaa_temporal_phase", renderer_.smaa_temporal_phase()},
                           {"smaa_history_resident_bytes", is_temporal_smaa(anti_aliasing)
                                ? renderer_.smaa_history_resident_bytes() : 0U},
                           {"smaa_history_width", is_temporal_smaa(anti_aliasing)
                                ? renderer_.render_extent().width : 0U},
                           {"smaa_history_height", is_temporal_smaa(anti_aliasing)
                                ? renderer_.render_extent().height : 0U},
                           {"smaa_history_incremental_bytes", 0U},
                           {"smaa_history_reuses_fsr_output", is_temporal_smaa(anti_aliasing)},
                           {"fsr3_available", renderer_.fsr3_available()},
                           {"requested_sample_count", anti_aliasing_sample_count(
                               renderer_.anti_aliasing_requested_method())},
                           {"sample_count", renderer_.anti_aliasing_sample_count_actual()},
                           {"msaa_2x_available", renderer_.supports_msaa(AntiAliasingMethod::msaa2x)},
                           {"msaa_4x_available", renderer_.supports_msaa(AntiAliasingMethod::msaa4x)},
                           {"sample_shading", false},
                           {"color_format", "rgba16f"},
                           {"depth_format", std::string(renderer_.msaa_depth_format_name())},
                           {"color_resolve", is_msaa(anti_aliasing.method) ? "average" : "none"},
                           {"depth_resolve", "none"},
                           {"resident_bytes", renderer_.msaa_resident_bytes()},
                           {"target_width", renderer_.msaa_target_extent().width},
                           {"target_height", renderer_.msaa_target_extent().height},
                       }},
                     {"present_mode",
                      renderer_.present_mode_name()},
                     {"screenshot_pending", renderer_.screenshot_pending()},
                 }},
                {"gameplay", [&]() {
                    Json gameplay_json{
                        {"active", gameplay_.active()},
                        {"player_position",
                         {gameplay_.animated_player().world_position().x,
                          gameplay_.animated_player().world_position().y,
                          gameplay_.animated_player().world_position().z}},
                        {"module_loaded", loaded_game_module_.is_loaded()},
                        {"module_name", loaded_game_module_.module_name()},
                    };
                    if (loaded_game_module_.is_loaded()) {
                        std::string project_state_json;
                        gameplay_.query_project_debug_state(project_state_json);
                        if (!project_state_json.empty()) {
                            const Json parsed = Json::parse(
                                project_state_json, nullptr, false);
                            if (parsed.is_object()) {
                                for (const auto& [k, v] : parsed.items()) {
                                    gameplay_json[k] = v;
                                }
                            }
                        }
                    }
                    return gameplay_json;
                }()},
                {"window",
                 Json{
                     {"logical_width", window_width},
                     {"logical_height", window_height},
                     {"pixel_width", extent.width},
                     {"pixel_height", extent.height},
                     {"fullscreen", fullscreen_},
                     {"mouse_captured", mouse_captured_},
                 }},
                {"camera",
                 Json{
                     {"position", Json::array({position.x, position.y, position.z})},
                     {"forward", Json::array({forward.x, forward.y, forward.z})},
                 }},
                {"virtual_keys_held", mcp_keys_down_.count()},
            };
        const auto draw_info = [&](bool skinned_only) {
            Json draws = Json::array();
            for (const auto& draw : renderer_.visible_model_lods(skinned_only)) {
                const auto node = scene_.node(draw.node);
                if (node) draws.push_back({{"node", node->get().name}, {"material", draw.material},
                                           {"lod", draw.level}, {"triangles", draw.triangles}});
            }
            return draws;
        };
        if (command.enabled) state["render"]["cpu_skinned_lod_draws"] = draw_info(true);
        if (command.include_model_draws) state["render"]["cpu_model_draws"] = draw_info(false);
        succeed("live engine state", std::move(state));
        return;
    }
    case McpCommandType::debug_get_metrics:
        succeed("performance metrics", performance_metrics_json(renderer_.metrics_snapshot()));
        return;
    case McpCommandType::debug_reset_metrics:
        renderer_.reset_metrics();
        succeed(
            "performance metrics reset",
            Json{{"reset", true}});
        return;
    case McpCommandType::test_run_self_check: {
        const RenderExtent extent = renderer_.surface_extent();
        Json checks = Json::array({
            Json{
                {"name", "renderer_initialized"},
                {"passed", renderer_.initialized()},
            },
            Json{
                {"name", std::string(renderer_.device_info().backend) + "_device"},
                {"passed", renderer_.initialized()},
            },
            Json{
                {"name", "swapchain"},
                {"passed",
                 renderer_.surface_image_count() > 0U},
            },
            Json{
                {"name", "nonzero_extent"},
                {"passed", extent.width > 0U && extent.height > 0U},
            },
            Json{
                {"name", "instance_bounds"},
                {"passed",
                 renderer_.instance_count() > 0U &&
                 renderer_.instance_count() <=
                     renderer_.max_instance_capacity()},
            },
            Json{
                {"name", "workload_bounds"},
                {"passed",
                 renderer_.gpu_workload_iterations() <=
                     Renderer::max_gpu_workload_iterations()},
            },
        });
        bool passed = true;
        for (const auto& check : checks) {
            passed = passed && check["passed"].get<bool>();
        }
        succeed(
            passed
                ? "runtime self-check passed"
                : "runtime self-check failed",
            Json{
                {"passed", passed},
                {"checks", std::move(checks)},
            });
        return;
    }
    case McpCommandType::capture_screenshot: {
        if (pending_screenshot_token_ != 0U ||
            renderer_.screenshot_pending()) {
            fail("a screenshot capture is already pending");
            return;
        }
        int pixel_width = 0;
        int pixel_height = 0;
        SDL_GetWindowSizeInPixels(
            window_.get(), &pixel_width, &pixel_height);
        if (pixel_width <= 0 || pixel_height <= 0) {
            fail("cannot capture a minimized or zero-sized window");
            return;
        }
        if (!renderer_.screenshot_supported()) {
            fail(
                "the selected surface/format does not support "
                "surface capture support");
            return;
        }
        if (!renderer_.request_screenshot()) {
            fail("renderer rejected the screenshot request");
            return;
        }
        pending_screenshot_token_ = command.token;
        return;
    }
    case McpCommandType::render_set_mode:
        renderer_.set_mode(command.mode);
        renderer_.reset_metrics();
        succeed(
            "render mode updated",
            Json{{"mode", std::string(to_string(renderer_.mode()))}});
        return;
    case McpCommandType::render_set_instances:
        if (command.value == 0U ||
            command.value > renderer_.max_instance_capacity()) {
            fail(
                "instance count exceeds the detected renderer limit of " +
                std::to_string(renderer_.max_instance_capacity()));
            return;
        }
        renderer_.set_instance_count(command.value);
        renderer_.reset_metrics();
        succeed(
            "instance count updated",
            Json{
                {"instances", command.value},
                {"max_instances",
                 renderer_.max_instance_capacity()},
            });
        return;
    case McpCommandType::render_set_shadow_resolution: {
        auto settings = renderer_.lighting_settings();
        settings.shadow_resolution = command.value;
        if (!renderer_.set_lighting_settings(settings)) {
            fail("Shadow resolution is unsupported by this GPU");
            return;
        }
        succeed("Shadow resolution requested; applies at the next rendered frame",
                Json{{"resolution", settings.shadow_resolution}});
        return;
    }
    case McpCommandType::render_set_tone_mapper: {
        if (!renderer_.set_tone_mapper(static_cast<ToneMapper>(command.value))) {
            fail("Invalid tone mapper");
            return;
        }
        succeed("Tone mapper applied", Json{{"tone_mapper", to_token(renderer_.tone_mapper())}});
        return;
    }
    case McpCommandType::render_set_exposure: {
        if (!renderer_.set_exposure_settings(command.exposure)) {
            fail("Invalid exposure settings");
            return;
        }
        renderer_.reset_metrics();
        succeed("Exposure settings applied", Json{
            {"mode_requested", to_token(renderer_.exposure_settings().mode)},
            {"mode_actual", to_token(renderer_.exposure_mode_actual())},
            {"metering", to_token(renderer_.exposure_settings().metering)},
            {"compensation_ev", renderer_.exposure_settings().compensation_ev},
            {"minimum_ev", renderer_.exposure_settings().minimum_ev},
            {"maximum_ev", renderer_.exposure_settings().maximum_ev},
            {"low_percentile", renderer_.exposure_settings().low_percentile},
            {"high_percentile", renderer_.exposure_settings().high_percentile},
            {"brighten_seconds", renderer_.exposure_settings().brighten_seconds},
            {"darken_seconds", renderer_.exposure_settings().darken_seconds},
        });
        return;
    }
    case McpCommandType::render_set_color_grading: {
        if (!renderer_.set_color_grading(
                command.color_grading, command.color_grading_lut_size)) {
            fail("Invalid color grading settings");
            return;
        }
        renderer_.reset_metrics();
        succeed("Color grading settings applied", Json{
            {"mode_requested", to_token(renderer_.color_grading())},
            {"mode_actual", to_token(renderer_.color_grading_actual())},
            {"lut", "identity"},
            {"size", grading_lut_size(renderer_.color_grading_lut_size())},
            {"format", "rgba16f"},
            {"domain", "linear-rec709-[0,1]"},
        });
        return;
    }
    case McpCommandType::render_set_subsurface: {
        if (!renderer_.set_subsurface_mode(command.subsurface)) {
            fail("Invalid subsurface mode");
            return;
        }
        renderer_.reset_metrics();
        succeed("Subsurface mode requested; lazy resources apply at the next rendered frame", Json{
            {"mode_requested", to_token(renderer_.subsurface_mode())},
            {"mode_actual", to_token(renderer_.subsurface_mode_actual())},
            {"provisioned", renderer_.subsurface_resources_provisioned()},
            {"resident_bytes", renderer_.subsurface_resident_bytes()},
        });
        return;
    }
    case McpCommandType::weather_simulate:
        if (!renderer_.weather().available() || !renderer_.weather().channels().clouds ||
            !renderer_.thunderstorm().available()) {
            fail("Thunderstorm simulation requires active Weather, Clouds and Storm providers");
            return;
        }
        renderer_.thunderstorm().set_override(command.enabled);
        if (!command.enabled) audio_engine_.stop_thunder();
        succeed("Weather simulation updated", weather_state(scene_, renderer_, loaded_game_module_.snow_controls()));
        return;
    case McpCommandType::weather_get:
        succeed("Weather", weather_state(scene_, renderer_, loaded_game_module_.snow_controls()));
        return;
    case McpCommandType::weather_set: {
        std::string error;
        const auto patch = Json::parse(command.text.data());
        if (!apply_weather_command(patch, scene_, renderer_, [] {}, error, loaded_game_module_.snow_controls())) {
            fail(std::move(error));
            return;
        }
        succeed("Weather updated", weather_state(scene_, renderer_, loaded_game_module_.snow_controls()));
        return;
    }
    case McpCommandType::render_set_motion_blur: {
        if (!renderer_.set_motion_blur_settings(command.motion_blur)) {
            fail("Motion blur settings are invalid or incompatible with the active AA mode");
            return;
        }
        renderer_.reset_metrics();
        const auto settings = renderer_.motion_blur_settings();
        succeed("Motion blur settings applied", Json{
            {"mode_requested", to_token(settings.mode)},
            {"mode_actual", to_token(renderer_.motion_blur_mode_actual())},
            {"quality", to_token(settings.quality)},
            {"shutter", to_token(settings.shutter)},
            {"angle_degrees", settings.shutter_angle_degrees},
            {"maximum_radius_pixels", settings.maximum_radius_pixels},
            {"camera_fade_start", settings.camera_fade_start},
            {"camera_fade_end", settings.camera_fade_end},
        });
        return;
    }
    case McpCommandType::render_set_mesh_shaders:
        renderer_.set_mesh_shader_drawing(command.enabled);
        succeed("Mesh drawing updated", Json{{"enabled", renderer_.mesh_shader_stats().enabled},
                                            {"mode", to_token(renderer_.mesh_shader_stats().mode)}});
        return;
    case McpCommandType::render_set_vegetation_aa:
        renderer_.set_vegetation_aa(command.enabled);
        succeed("Vegetation AA applied", Json{{"enabled", renderer_.vegetation_aa_enabled()},
                                               {"active", renderer_.vegetation_aa_active()}});
        return;
    case McpCommandType::render_set_anti_aliasing: {
        const auto method = static_cast<AntiAliasingMethod>(command.value);
        if (!renderer_.set_anti_aliasing(method)) {
            fail("Anti-aliasing method is unsupported or incompatible with full SSS");
            return;
        }
        if (command.smaa_mode_supplied &&
            !renderer_.set_smaa_mode(command.smaa_mode)) {
            fail("Invalid SMAA mode");
            return;
        }
        renderer_.reset_metrics();
        succeed("Anti-aliasing applied", Json{
            {"requested_method", to_token(renderer_.anti_aliasing_requested_method())},
            {"method", to_token(renderer_.anti_aliasing().method)},
            {"smaa_mode", to_string(renderer_.anti_aliasing().smaa_mode)},
            {"smaa_temporal", is_temporal_smaa(renderer_.anti_aliasing())},
            {"smaa_history_valid", renderer_.smaa_history_valid()},
            {"smaa_history_resident_bytes", is_temporal_smaa(renderer_.anti_aliasing())
                ? renderer_.smaa_history_resident_bytes() : 0U},
            {"smaa_history_width", is_temporal_smaa(renderer_.anti_aliasing())
                ? renderer_.render_extent().width : 0U},
            {"smaa_history_height", is_temporal_smaa(renderer_.anti_aliasing())
                ? renderer_.render_extent().height : 0U},
            {"smaa_history_incremental_bytes", 0U},
            {"smaa_history_reuses_fsr_output", is_temporal_smaa(renderer_.anti_aliasing())},
            {"sample_count", renderer_.anti_aliasing_sample_count_actual()},
            {"sample_shading", false},
            {"color_resolve", is_msaa(renderer_.anti_aliasing().method) ? "average" : "none"},
            {"depth_resolve", "none"},
            {"resident_bytes", renderer_.msaa_resident_bytes()},
        });
        return;
    }
    case McpCommandType::render_set_depth_prepass: {
        if (!renderer_.set_depth_prepass(static_cast<DepthPrepass>(command.value))) {
            fail("Invalid depth prepass mode");
            return;
        }
        succeed("Depth prepass applied", Json{{"depth_prepass", to_token(renderer_.depth_prepass())}});
        return;
    }
    case McpCommandType::render_set_foliage_alpha: {
        auto settings = renderer_.visibility_settings();
        settings.foliage_alpha.mode = command.foliage_alpha_mode;
        if (command.foliage_alpha_distance_m) settings.foliage_alpha.distance_m = *command.foliage_alpha_distance_m;
        renderer_.set_visibility_settings(settings);
        succeed("Leaf alpha mask updated", Json{{"mode", to_token(settings.foliage_alpha.mode)}, {"distance_m", settings.foliage_alpha.distance_m}});
        return;
    }
    case McpCommandType::render_set_impostors:
    case McpCommandType::render_set_spherical_impostors: {
        auto settings = renderer_.visibility_settings();
        if (command.type == McpCommandType::render_set_spherical_impostors)
            settings.impostor_type = command.enabled ? ImpostorType::spherical : ImpostorType::off;
        if (command.impostor_type) settings.impostor_type = *command.impostor_type;
        if (command.impostor_debug) settings.impostor_debug = *command.impostor_debug;
        if (command.impostor_quality) settings.impostor_quality = *command.impostor_quality;
        settings.spherical_impostors = settings.impostor_type == ImpostorType::spherical;
        if (command.impostor_diameter_pixels) settings.impostor_diameter_pixels = *command.impostor_diameter_pixels;
        renderer_.set_visibility_settings(settings);
        succeed("Impostor setting applied", Json{{"enabled", settings.impostor_type != ImpostorType::off},
                                                     {"type", impostor_names[static_cast<unsigned>(settings.impostor_type)]},
                                                     {"debug", impostor_debug_names[static_cast<unsigned>(settings.impostor_debug)]},
                                                     {"quality", impostor_quality_names[static_cast<unsigned>(settings.impostor_quality)]},
                                                     {"diameter_pixels", settings.impostor_diameter_pixels}});
        return;
    }
    case McpCommandType::render_set_hair:
        if (!renderer_.set_hair_render_settings(command.hair)) {
            fail("Requested hair mode unavailable. Check NANE_TRESSFX and NANE_TRESSFX_DETAIL at startup.");
            return;
        }
        succeed("Hair quality set", Json{{"mode", to_token(command.hair.mode)},
                                        {"fiber_fraction", command.hair.fiber_fraction}});
        return;
    case McpCommandType::render_set_lod_fade: {
        const float seconds = command.lod_fade_seconds_supplied
            ? command.lod_fade_seconds : renderer_.lod_fade_seconds();
        if (!renderer_.set_lod_fade(static_cast<LodFadePattern>(command.value), seconds)) {
            fail("Invalid model LOD fade pattern or duration");
            return;
        }
        succeed("Model LOD fade applied", Json{
            {"lod_fade_requested", to_token(renderer_.lod_fade_pattern())},
            {"lod_fade_actual", to_token(renderer_.lod_fade_actual())},
            {"lod_fade_seconds_requested", renderer_.lod_fade_seconds()},
            {"lod_fade_seconds_actual", renderer_.lod_fade_seconds()}});
        return;
    }
    case McpCommandType::render_set_shadow_cache: {
        auto settings = renderer_.lighting_settings();
        settings.cascade_cache = command.enabled;
        if (!renderer_.set_lighting_settings(settings)) {
            fail("Shadow cache settings rejected");
            return;
        }
        succeed("Shadow cache selected", Json{{"cascade_cache", settings.cascade_cache}});
        return;
    }
    case McpCommandType::lighting_set: {
        auto settings = renderer_.lighting_settings();
        settings.hour = command.lighting.hour;
        settings.cycle = command.lighting.cycle;
        settings.voxel_gi = command.lighting.voxel_gi;
        if (command.background_gi_supplied) settings.background_gi = command.lighting.background_gi;
        if (command.background_clouds_supplied) settings.background_clouds = command.lighting.background_clouds;
        if (command.background_snow_supplied) settings.background_snow = command.lighting.background_snow;
        if (command.gi_distance_supplied) settings.gi_distance = command.lighting.gi_distance;
        if (command.gi_strength_supplied) settings.gi_strength = command.lighting.gi_strength;
        settings.dynamic = true;
        if (!renderer_.set_lighting_settings(settings)) {
            fail("GI was not provisioned; restart without --gi off");
            return;
        }
        succeed("Lighting updated", Json{
            {"background_gi_actual", renderer_.background_gi_enabled()},
            {"background_clouds_actual", renderer_.background_clouds_enabled()},
            {"background_snow_actual", renderer_.background_snow_enabled()}});
        return;
    }
    case McpCommandType::test_set_roof:
        if (!options_.lighting_room) {
            fail("This tool requires --lighting-room");
            return;
        }
        set_lighting_room_roof(command.enabled);
        succeed("Test-room roof updated", Json::object());
        return;
    case McpCommandType::render_set_gpu_workload:
        if (command.value >
            Renderer::max_gpu_workload_iterations()) {
            fail("GPU workload exceeds 4096 iterations");
            return;
        }
        renderer_.set_gpu_workload_iterations(command.value);
        renderer_.reset_metrics();
        succeed(
            "GPU workload updated",
            Json{{"iterations", command.value}});
        return;
    case McpCommandType::render_set_present_mode:
        renderer_.set_present_mode(command.present);
        renderer_.reset_metrics();
        succeed(
            "present mode updated",
            Json{
                {"requested", std::string(to_string(command.present))},
                {"actual",
                 renderer_.present_mode_name()},
            });
        return;
    case McpCommandType::window_set_fullscreen:
        if (fullscreen_ != command.enabled) {
            if (!SDL_SetWindowFullscreen(
                    window_.get(), command.enabled)) {
                fail(std::string{
                    "unable to set fullscreen: "} + SDL_GetError());
                return;
            }
            fullscreen_ = command.enabled;
        }
        succeed(
            "fullscreen state updated",
            Json{{"enabled", fullscreen_}});
        return;
    case McpCommandType::window_set_size:
        if (!SDL_SetWindowSize(
                window_.get(),
                static_cast<int>(command.width),
                static_cast<int>(command.height))) {
            fail(std::string{"unable to resize window: "} +
                 SDL_GetError());
            return;
        }
        renderer_.request_resize();
        succeed(
            "window size requested",
            Json{
                {"width", command.width},
                {"height", command.height},
            });
        return;
    case McpCommandType::window_set_mouse_capture:
        set_mouse_capture(command.enabled);
        if (mouse_captured_ != command.enabled) {
            fail(std::string{"unable to change mouse capture: "} +
                 SDL_GetError());
            return;
        }
        succeed(
            "mouse capture updated",
            Json{{"enabled", mouse_captured_}});
        return;
    case McpCommandType::input_key:
        apply_mcp_key(command.key, command.input_action);
        succeed(
            "engine-local key input injected",
            Json{
                {"injected", true},
                {"scope", "engine-local"},
            });
        return;
    case McpCommandType::input_mouse_move:
        pending_mcp_mouse_delta_x_ = std::clamp(
            pending_mcp_mouse_delta_x_ + command.mouse_delta_x,
            -1'000'000.0F,
            1'000'000.0F);
        pending_mcp_mouse_delta_y_ = std::clamp(
            pending_mcp_mouse_delta_y_ + command.mouse_delta_y,
            -1'000'000.0F,
            1'000'000.0F);
        succeed(
            "engine-local mouse movement injected",
            Json{
                {"delta_x", command.mouse_delta_x},
                {"delta_y", command.mouse_delta_y},
                {"scope", "engine-local"},
            });
        return;
    case McpCommandType::input_mouse_button:
        if (command.mouse_button == McpMouseButton::left &&
            command.input_action != McpInputAction::up) {
            set_mouse_capture(true);
        }
        succeed(
            "engine-local mouse button injected",
            Json{
                {"button", "left"},
                {"mouse_captured", mouse_captured_},
                {"scope", "engine-local"},
            });
        return;
    case McpCommandType::team_open:
#ifdef NANE_TEAM_UI
        if (team_.ui.enabled()) {
            const bool open = std::string_view(command.text.data()) != "close";
            if (open != team_.active) toggle_team();
            if (command.viewport_pick) {
                if (!team_.pick(renderer_,scene_,*command.viewport_pick)) return fail("Pick unavailable or pending");
                team_.ui.seed = command.secondary_text.data();
            }
            succeed("Team overlay",Json{{"open",team_.active},{"picking",team_.waiting}});
            return;
        }
#endif
        fail("Team is not enabled for this game");
        return;
    case McpCommandType::input_release_all:
        mcp_keys_down_.reset();
        mcp_keys_pressed_.reset();
        input_actions_.release_all();
        pending_mcp_mouse_delta_x_ = 0.0F;
        pending_mcp_mouse_delta_y_ = 0.0F;
        succeed(
            "all virtual input released",
            Json{{"released", true}});
        return;
    case McpCommandType::editor_set_geometry_lod:
    case McpCommandType::editor_get_state:
#ifdef _WIN32
    case McpCommandType::project_plugins:
#endif
    case McpCommandType::editor_weather_preview:
    case McpCommandType::editor_set_selection:
    case McpCommandType::editor_list_nodes:
    case McpCommandType::editor_get_node:
    case McpCommandType::editor_create_node:
    case McpCommandType::editor_update_node:
    case McpCommandType::editor_delete_node:
    case McpCommandType::editor_reparent_node:
    case McpCommandType::editor_duplicate_node:
    case McpCommandType::editor_focus_selection:
    case McpCommandType::editor_save_scene:
    case McpCommandType::editor_undo:
    case McpCommandType::editor_redo:
    case McpCommandType::editor_list_assets:
    case McpCommandType::editor_import_asset:
    case McpCommandType::editor_get_material:
    case McpCommandType::editor_set_material_tessellation:
    case McpCommandType::editor_create_flat_ground:
    case McpCommandType::editor_place_white_box:
    case McpCommandType::editor_find_by_uuid:
    case McpCommandType::editor_set_collider:
    case McpCommandType::editor_remove_collider:
    case McpCommandType::editor_set_rigid_body:
    case McpCommandType::editor_remove_rigid_body:
    case McpCommandType::editor_set_audio_source:
    case McpCommandType::editor_remove_audio_source:
    case McpCommandType::editor_set_audio_listener:
    case McpCommandType::editor_remove_audio_listener:
    case McpCommandType::editor_set_reverb_zone:
    case McpCommandType::editor_remove_reverb_zone:
    case McpCommandType::editor_audio_set_bus:
    case McpCommandType::editor_audio_preview:
    case McpCommandType::editor_prefab_save:
    case McpCommandType::editor_prefab_instantiate:
    case McpCommandType::editor_prefab_unpack:
    case McpCommandType::editor_scatter_model:
        fail("editor-only MCP command is unavailable in the runtime profile");
        return;
    case McpCommandType::engine_request_quit:
        succeed(
            "engine shutdown accepted",
            Json{{"shutting_down", true}});
        return;
    case McpCommandType::engine_commit_quit:
        running_ = false;
        return;
    }
}

void Application::complete_mcp_screenshot() {
    if (pending_screenshot_token_ == 0U) {
        return;
    }
    std::optional<ScreenshotCapture> capture =
        renderer_.take_completed_screenshot();
    if (!capture) {
        return;
    }

    McpCommandResult result{
        .token = pending_screenshot_token_,
        .success = static_cast<bool>(*capture),
        .message = static_cast<bool>(*capture)
            ? "frame captured"
            : capture->error,
        .structured_json = Json{
            {"captured", static_cast<bool>(*capture)},
        }.dump(),
    };
    if (*capture) {
        result.image = McpImage{
            .rgba = std::move(capture->rgba),
            .width = capture->width,
            .height = capture->height,
        };
    }
    pending_screenshot_token_ = 0U;
    if (!mcp_control_.complete(std::move(result))) {
        std::cerr << "MCP screenshot response queue overflow\n";
        exit_code_ = 1;
        running_ = false;
    }
}

void Application::update_window_title() {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (now - last_title_update_ < std::chrono::milliseconds(250)) {
        return;
    }
    last_title_update_ = now;
    const auto stats = renderer_.metrics_snapshot(false);
    const glm::vec3 camera_position = camera_.position();
    const char* const app_label =
        project_name_.empty() ? "nane" : project_name_.c_str();
    char title[512]{};
    std::snprintf(
        title,
        sizeof(title),
        "%s | %.0f FPS | avg %.3f ms | CPU %.3f ms | "
        "GPU %.3f ms | cam %.1f %.1f %.1f | %u inst | "
        "%llu tris | %s/%u | AA %s/%s | %s",
        app_label,
        stats.one_second_average_fps,
        stats.average.cpu_frame_ms,
        stats.latest.cpu_frame_ms,
        stats.latest.gpu_frame_ms,
        static_cast<double>(camera_position.x),
        static_cast<double>(camera_position.y),
        static_cast<double>(camera_position.z),
        renderer_.instance_count(),
        static_cast<unsigned long long>(renderer_.triangle_count()),
        to_string(renderer_.mode()).data(),
        renderer_.gpu_workload_iterations(),
        to_string(renderer_.anti_aliasing()).data(),
        renderer_.anti_aliasing_quality_name().data(),
        renderer_.present_mode_name());
    SDL_SetWindowTitle(window_.get(), title);
}

void Application::finish_benchmark() {
    if (options_.benchmark_gameplay) {
        std::string state;
        gameplay_.query_project_debug_state(state);
        std::cout << "Gameplay benchmark state: " << state << '\n';
    }
    renderer_.print_metrics();
    const auto stats = renderer_.metrics_snapshot();
    const auto extent = renderer_.surface_extent();
    char resolution[64]{};
    std::snprintf(
        resolution,
        sizeof(resolution),
        "%ux%u",
        extent.width,
        extent.height);
    const auto render_extent = renderer_.render_extent();
    char render_resolution[64]{};
    std::snprintf(
        render_resolution,
        sizeof(render_resolution),
        "%ux%u",
        render_extent.width,
        render_extent.height);
    const auto properties = renderer_.device_info();
    auto result = make_benchmark_result(
        std::string(properties.name),
        std::to_string(properties.driver_version),
        resolution,
        render_resolution,
        renderer_.present_mode_name(),
        std::string(to_string(renderer_.anti_aliasing())),
        std::string(renderer_.anti_aliasing_quality_name()),
        renderer_.instance_count(),
        renderer_.gpu_workload_iterations(),
        stats);
    if (!benchmark_samples_.complete() || benchmark_samples_.size() == 0U ||
        benchmark_measurement_seconds_ <= 0.0) {
        std::cerr << "Benchmark sample capacity exceeded or invalid samples; "
                     "no partial percentile is reported. Use a shorter run.\n";
        exit_code_ = 1;
        return;
    }
    result.one_percent_low_fps = benchmark_samples_.one_percent_low_fps();
    result.percentile_samples = benchmark_samples_.size();
    result.measurement_seconds = benchmark_measurement_seconds_;
    result.average_fps = static_cast<double>(stats.frames_rendered) /
                         benchmark_measurement_seconds_;
    result.mode = to_string(renderer_.mode());
    const auto &visibility = renderer_.visibility_statistics();
    result.visible_instances = visibility.visible;
    result.frustum_rejected = visibility.frustum_rejected;
    result.occlusion_rejected = visibility.occlusion_rejected;
    result.lod_instances = visibility.lod_instances;
    result.clusters = visibility.clusters;
    result.cluster_leaves = visibility.cluster_leaves;
    result.cluster_groups = visibility.cluster_groups;
    result.model_groups = visibility.model_groups;
    result.frustum_culling = options_.frustum_culling;
    result.occlusion_culling = options_.occlusion_culling;
    result.lod = options_.lod;
    result.dynamic_shadows = options_.dynamic_shadows;
    result.animated = options_.animate_scene;
    result.animated_camera = options_.animate_camera;
    result.visibility_backend = renderer_.visibility_backend();
    result.model_vertex_format_requested = to_token(options_.model_vertex_format);
    result.model_vertex_format_actual = to_token(renderer_.model_vertex_format_actual());
    const auto mesh = renderer_.mesh_shader_stats();
    result.mesh_shaders = to_token(mesh.mode);
    result.mesh_shader_draws = mesh.draw_commands;
    result.mesh_shader_terrain_draws = mesh.terrain_commands;
    result.static_batches = mesh.static_batches;
    result.static_groups = mesh.static_groups;
    result.hiz_dispatches = mesh.hiz_dispatches;
    result.mesh_tasks = mesh.tasks;
    result.gpu_grass_instances = renderer_.gpu_grass_instances();
    result.gpu_grass_wind_seconds = renderer_.gpu_grass_wind_seconds();
    result.lighting = renderer_.lighting_settings();
    result.shadow_depth_actual = renderer_.shadow_depth_format();
    result.shadow_linear_filter = renderer_.shadow_linear_filter();
    result.tone_mapper = renderer_.tone_mapper();
    result.exposure = renderer_.exposure_settings();
    result.exposure_mode_actual = to_token(renderer_.exposure_mode_actual());
    result.exposure_state = renderer_.exposure_state();
    if (renderer_.exposure_mode_actual() == ExposureMode::fixed) {
        result.exposure_state.exposure = fixed_exposure_multiplier(result.exposure);
        result.exposure_state.target_exposure = result.exposure_state.exposure;
        result.exposure_state.average_luminance = exposure_middle_grey;
        result.exposure_state.sample_weight = 0U;
        result.exposure_state.invalid_sample_count = 0U;
    }
    result.color_grading = renderer_.color_grading();
    result.color_grading_actual = renderer_.color_grading_actual();
    result.color_grading_lut_size = renderer_.color_grading_lut_size();
    result.subsurface = renderer_.subsurface_mode();
    result.subsurface_actual = renderer_.subsurface_mode_actual();
    result.subsurface_provisioned = renderer_.subsurface_resources_provisioned();
    result.subsurface_active_material_count = renderer_.subsurface_active_material_count();
    result.subsurface_resident_bytes = renderer_.subsurface_resident_bytes();
    result.motion_blur = renderer_.motion_blur_settings();
    result.motion_blur_actual = to_token(renderer_.motion_blur_mode_actual());
    result.anti_aliasing_requested = to_token(
        renderer_.anti_aliasing_requested_method());
    result.anti_aliasing_actual = to_token(renderer_.anti_aliasing().method);
    result.smaa_mode = to_string(renderer_.anti_aliasing().smaa_mode);
    result.smaa_temporal_samples = is_temporal_smaa(renderer_.anti_aliasing()) ? 2U : 1U;
    result.smaa_history_resident_bytes = is_temporal_smaa(renderer_.anti_aliasing())
        ? renderer_.smaa_history_resident_bytes() : 0U;
    result.smaa_history_incremental_bytes = 0U;
    result.smaa_history_reuses_fsr_output = is_temporal_smaa(renderer_.anti_aliasing());
    result.msaa_samples_requested = anti_aliasing_sample_count(
        renderer_.anti_aliasing_requested_method());
    result.msaa_samples_actual = renderer_.anti_aliasing_sample_count_actual();
    result.msaa_2x_supported = renderer_.supports_msaa(AntiAliasingMethod::msaa2x);
    result.msaa_4x_supported = renderer_.supports_msaa(AntiAliasingMethod::msaa4x);
    result.msaa_resident_bytes = renderer_.msaa_resident_bytes();
    result.depth_prepass_requested = to_token(options_.depth_prepass);
    result.depth_prepass_actual = to_token(renderer_.depth_prepass_actual());
    result.lod_fade_requested = to_token(renderer_.lod_fade_pattern());
    result.lod_fade_actual = to_token(renderer_.lod_fade_actual());
    result.lod_fade_seconds_requested = options_.lod_fade_seconds;
    result.lod_fade_seconds_actual = renderer_.lod_fade_seconds();
    result.front_to_back_requested = options_.coarse_front_to_back ? "coarse" : "off";
    result.cpu_culling_requested = options_.cpu_hierarchy ? "hierarchy" : "linear";
    result.cpu_culling_actual = renderer_.cpu_culling_path();
    result.front_to_back_actual = renderer_.coarse_depth_order_active() ? "coarse" : "off";
    result.lighting_statistics = renderer_.lighting_statistics();
    result.lighting_room = options_.lighting_room;
    result.render_fixture = to_token(options_.render_fixture);
    result.motion_fixture_fps = options_.motion_fixture_fps;
    result.light_swarm_layout = to_token(options_.light_swarm_layout);
    result.local_light_backend_requested = to_token(renderer_.local_light_backend());
    result.local_light_backend_actual = to_token(renderer_.local_light_backend_actual());
    result.local_light_count = renderer_.local_light_count();
    const auto& local_light_statistics = renderer_.local_light_statistics();
    result.local_light_assignments = local_light_statistics.assignments;
    result.local_light_maximum_list = local_light_statistics.maximum_list_length;
    result.local_light_overflow_clusters = local_light_statistics.overflow_clusters;
    result.local_light_dropped = local_light_statistics.dropped_lights;
    result.camera_z = options_.camera_z;
    result.scene_scale = options_.scene_scale;
    result.scene_walls = options_.scene_walls;
    result.scene_count = options_.scene_count;
    result.scene_asset = options_.scene_asset;
    result.source_instances = visibility.submitted;
    result.terrain_lod = renderer_.terrain_lod();
    if (renderer_.mode() == RunMode::instancing) {
        result.source_instances = result.instances;
        result.visible_instances = result.instances;
        result.frustum_rejected = 0;
        result.occlusion_rejected = 0;
        result.lod_instances = {result.instances, 0, 0, 0};
        result.visibility_backend = "direct";
        result.frustum_culling = result.occlusion_culling = result.lod = result.dynamic_shadows =
            false;
    }
    result.build_type = NANE_BUILD_TYPE;
    result.triangles = renderer_.triangle_count();
    std::string error;
    if (!write_benchmark_json("benchmark.json", result, &error)) {
        std::cerr << "Unable to write benchmark.json: " << error << '\n';
        exit_code_ = 1;
        return;
    }
    std::cout << "\nBenchmark result written to benchmark.json\n"
              << benchmark_result_to_json(result) << std::flush;
}

void Application::shutdown() noexcept {
    running_ = false;
    mcp_server_.stop();
    pending_screenshot_token_ = 0U;
    mcp_keys_down_.reset();
    mcp_keys_pressed_.reset();
    set_mouse_capture(false);
    gameplay_.stop(
        audio_engine_.initialized() ? &audio_engine_ : nullptr,
        gameplay_renderer_bridge_.context != nullptr
            ? &gameplay_renderer_bridge_
            : nullptr);
    loaded_game_module_.unload(&gameplay_);
#ifdef NANE_TEAM_UI
    team_.shutdown(renderer_);
#endif
    renderer_.bind_project_services({});
    plugins_.reset();
    input_actions_.stop_rumble();
    input_actions_.set_hardware_polling_enabled(false);
    audio_engine_.shutdown();
    renderer_.shutdown();
    window_.reset();
    SDL_Quit();
    if (original_stdout_buffer_) {
        try {
            std::cout.rdbuf(&original_stdout_buffer_->get());
        } catch (...) {
            std::fputs("Unable to restore stdout stream state\n", stderr);
        }
        original_stdout_buffer_.reset();
    }
}

} // namespace nane
