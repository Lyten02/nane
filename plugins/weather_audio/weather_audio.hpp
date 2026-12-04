#pragma once
#include "audio_engine.hpp"
#include "frame_plugin.hpp"
#include "renderer.hpp"

namespace nane {
class WeatherAudio final {
public:
    explicit WeatherAudio(const FramePluginServices& services) : renderer_(*services.renderer), audio_(*services.audio) {}

    void after_render(const PluginFrame& frame) noexcept {
        auto& storm = renderer_.thunderstorm();
        if (storm.take_cancel()) audio_.stop_thunder();
        while (const auto event = storm.take_sound()) {
            audio_.play_thunder(event->position, event->volume, event->duration, event->seed, frame.editor_preview);
        }
        const auto& weather = renderer_.weather();
        audio_.set_water(renderer_.water_sound(audio_.listener_position()), frame.editor_preview);
        audio_.set_rain(renderer_.rain_active() ? weather.rainfall() : 0.0F, weather.rain().volume,
                        renderer_.rain_sheltered(), frame.editor_preview);
    }

private:
    Renderer& renderer_;
    AudioEngine& audio_;
};
} // namespace nane
