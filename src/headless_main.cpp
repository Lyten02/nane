#include "game_module_loader.hpp"
#include "frame_plugins.hpp"
#include "fly_camera.hpp"
#include "gameplay_session.hpp"
#include "runtime_assets.hpp"
#include "scene_io.hpp"

#include <charconv>
#include <iostream>

namespace {
int simulate(const nane::RuntimeAssetRoot& root, std::uint32_t ticks) {
    nane::SceneDocument scene;
    std::string error;
    if (!nane::load_startup_scene(root.path / root.startup_scene_relative_path, scene, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    nane::InputActionSystem input;
    input.set_hardware_polling_enabled(false);
    nane::GameplaySession session;
    nane::FramePlugins plugins({scene, session, input});
#ifdef _WIN32
    if (root.project_owned) plugins.load_project(root.project_root, false);
#endif
    nane::LoadedGameModule module;
    session.set_content_asset_root(root.path);
    const nane::GameModuleHostContext host{
        .project_root = &root.project_root, .asset_root = &root.path,
        .scene = &scene, .session = &session, .input_actions = &input, .services = plugins.services(),
    };
    if (!root.game_module_path.empty() && !module.load(root.game_module_path, host, false, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::vector<nane::SceneGpuInstance> instances;
    std::vector<nane::SceneModelInstance> models;
    std::vector<nane::ScenePunctualLight> lights;
    const auto initial = scene.build_render_view(instances, models, lights, plugins.services());
    const auto start_camera = nane::scene_startup_camera(scene);
    auto camera = start_camera;
    if (!session.start(scene, initial, start_camera, camera, error, nullptr, nullptr, &input)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::uint32_t completed = 0;
    constexpr float step = 1.0F / 60.0F;
    while (completed < ticks) {
        input.begin_frame(step);
        plugins.before_update(step);
        if (!session.update_headless({}, step, scene, camera, {}, {}, {1280U, 720U}, nullptr, &input)) break;
        ++completed;
    }
    session.stop();
    module.unload(&session);
    std::cout << "Simulated " << completed << " ticks for " << root.project_name << '\n';
    return completed == ticks ? 0 : 1;
}
}

int main(int argc, char** argv) {
    if ((argc != 3 && argc != 5) || std::string_view(argv[1]) != "--project" ||
        (argc == 5 && std::string_view(argv[3]) != "--ticks")) {
        std::cerr << "Usage: nane_headless --project <directory> [--ticks <positive count>]\n";
        return 2;
    }
    std::uint32_t ticks = 1;
    if (argc == 5) {
        const std::string_view text = argv[4];
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), ticks);
        if (error != std::errc{} || end != text.data() + text.size() || !ticks) {
            std::cerr << "Invalid tick count\n";
            return 2;
        }
    }
    try {
        const auto root = nane::find_runtime_asset_root(argv[2]);
        if (root) return simulate(*root, ticks);
        std::cerr << "Cannot open project " << argv[2] << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
