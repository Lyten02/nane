#pragma once

namespace nane {
class AudioEngine;
class GameplaySession;
class InputActionSystem;
class Renderer;
class SceneDocument;

struct FramePluginServices {
    SceneDocument& scene;
    GameplaySession& gameplay;
    InputActionSystem& input;
    Renderer* renderer{}; // Optional host-owned services, valid for the plugin's lifetime.
    AudioEngine* audio{};
};

struct PluginFrame {
    bool editor_preview;
    bool submitted;
};
} // namespace nane
