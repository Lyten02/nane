#include "audio_engine.hpp"
#include <algorithm>

namespace nane {
// The SDK keeps its audio ABI when a host is built without playback.
struct AudioEngineState {};
AudioEngine::AudioEngine() noexcept = default;
AudioEngine::~AudioEngine() noexcept = default;
AudioEngine::AudioEngine(AudioEngine&&) noexcept = default;
AudioEngine& AudioEngine::operator=(AudioEngine&&) noexcept = default;

bool AudioEngine::initialize(const AudioEngineOptions&, std::string& error) {
    error = "Audio playback is disabled in this build.";
    return false;
}
void AudioEngine::shutdown() noexcept {}
bool AudioEngine::initialized() const noexcept { return false; }
bool AudioEngine::hardware_output_active() const noexcept { return false; }
std::uint32_t AudioEngine::sample_rate() const noexcept { return 0; }
const std::filesystem::path& AudioEngine::asset_root() const noexcept {
    static const std::filesystem::path empty;
    return empty;
}
void AudioEngine::set_bus_volume(AudioBusId, float) noexcept {}
float AudioEngine::bus_volume(AudioBusId) const noexcept { return 0; }
void AudioEngine::set_bus_muted(AudioBusId, bool) noexcept {}
bool AudioEngine::bus_muted(AudioBusId) const noexcept { return true; }
void AudioEngine::set_gameplay_paused(bool) noexcept {}
bool AudioEngine::gameplay_paused() const noexcept { return false; }
void AudioEngine::stop_gameplay_audio(float) noexcept {}
void AudioEngine::stop_all_audio() noexcept {}
AudioVoiceHandle AudioEngine::play_asset(std::string_view, const AudioPlayParams&, std::string& error) {
    error = "Audio playback is disabled in this build.";
    return {};
}
AudioVoiceHandle AudioEngine::play_pcm_clip(std::string_view, std::span<const float>, std::uint32_t,
                                            const AudioPlayParams&, std::string& error) {
    error = "Audio playback is disabled in this build.";
    return {};
}
AudioVoiceHandle AudioEngine::play_thunder(glm::vec3, float, float, std::uint32_t, bool) noexcept { return {}; }
void AudioEngine::stop_thunder() noexcept {}
glm::vec3 AudioEngine::listener_position() const noexcept { return {}; }
void AudioEngine::set_water(WaterSoundMix, bool) noexcept {}
void AudioEngine::set_rain(float, float, bool, bool) noexcept {}
void AudioEngine::stop_voice(AudioVoiceHandle, float) noexcept {}
bool AudioEngine::is_voice_active(AudioVoiceHandle) const noexcept { return false; }
void AudioEngine::update_voice(AudioVoiceHandle, float, float, const AudioSpatialParams&) noexcept {}
bool AudioEngine::crossfade_music(std::string_view, float, bool, std::string& error) {
    error = "Audio playback is disabled in this build.";
    return false;
}
void AudioEngine::stop_music(float) noexcept {}
std::string_view AudioEngine::current_music_path() const noexcept { return {}; }
bool AudioEngine::play_preview(std::string_view, std::string& error) {
    error = "Audio playback is disabled in this build.";
    return false;
}
void AudioEngine::stop_preview() noexcept {}
bool AudioEngine::is_preview_playing() const noexcept { return false; }
std::string_view AudioEngine::preview_asset_path() const noexcept { return {}; }
void AudioEngine::set_listener(const AudioListenerState&) noexcept {}
void AudioEngine::set_reverb_state(const AudioReverbState&) noexcept {}
void AudioEngine::update(float) noexcept {}
AudioEngineTelemetry AudioEngine::telemetry() const noexcept { return {}; }
void AudioEngine::pump_streams_sync_for_test() noexcept {}
void AudioEngine::render_frames_for_test(std::span<float> samples) noexcept { std::ranges::fill(samples, 0.0F); }
} // namespace nane
