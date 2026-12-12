#pragma once
#include "nane_services.h"
#if defined(_WIN32) && defined(NANE_TEST_HOST)
#include "gameplay_session.hpp"
#include "input_actions.hpp"
#include "project_plugin_host.hpp"
#include "scene_document.hpp"
#include <memory>
#include <stdexcept>
#endif

// Additional integration pass with an explicitly supplied trusted DLL graph.
// The ordinary CTest pass exercises the standalone engine.
class ProviderProject {
#if defined(_WIN32) && defined(NANE_TEST_HOST)
    struct Fixture {
        nane::SceneDocument scene;
        nane::GameplaySession session;
        nane::InputActionSystem input;
        nane::FramePluginServices frame{scene, session, input};
        nane::ProjectPluginHost host;
    };
    std::unique_ptr<Fixture> fixture_;
#endif
public:
    NaneServices services{};
    ProviderProject([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
#if defined(_WIN32) && defined(NANE_TEST_HOST)
        if (argc == 3 && std::string_view(argv[1]) == "--plugins") {
            fixture_ = std::make_unique<Fixture>();
            auto& f = *fixture_;
            f.host.load(std::filesystem::canonical(argv[2]), f.frame, false);
            services = f.host.services();
            if (!services.find) throw std::runtime_error("No active providers");
        }
#endif
    }
};
