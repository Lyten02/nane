#pragma once

#include "scene_document.hpp"
#include "ocean_spectrum.hpp"
#include <glm/geometric.hpp>

namespace nane {
// Evaluated on the host for the active listener. Overlapping reaches share an
// ambience layer so adjoining pieces of one river do not double its level.
[[nodiscard]] inline WaterSoundMix water_sound_at(glm::vec3 listener, const OceanSettings* ocean,
    float level, const OceanSpectrum& spectrum, std::span<const SceneWaterBody> inland) noexcept {
    WaterSoundMix mix{};
    if (ocean && ocean->sound_volume > 0) {
        const auto& sea = *ocean;
        const float gain = sea.sound_volume / (1.0F + std::abs(listener.y-level) / 35.0F);
        const float energy = std::clamp(sea.wave_height / 5.0F, 0.0F, 1.0F);
        const float crest = ocean_listener_crest(spectrum, {listener.x, listener.z});
        mix.wash = gain * sea.sound_wash * (0.045F + std::sqrt(energy) * (0.45F + 0.49F * crest));
        mix.breakers = gain * sea.sound_breakers * sea.foam * energy * (0.18F + 0.82F*crest*crest);
    }
    for (const auto& b : inland) {
        if (b.optics.y <= 0) continue;
        const glm::vec3 d = listener - glm::vec3(b.origin_flow);
        const auto& a = b.across_kind;
        const auto& l = b.along_bend;
        const float det = a.x*l.z-a.z*l.x;
        const float v = std::clamp((a.x*d.z-a.z*d.x)/det, -1.0F, 1.0F);
        const bool lake = a.w == static_cast<float>(WaterKind::lake);
        const float pv = 3.141593F*v;
        const float center = lake ? 0.14F*(1-v*v)*std::sin(3.9F*v) :
            l.w*(std::sin(pv)+0.23F*std::sin(2*pv));
        const float radius = lake ? std::sqrt(std::max(0.0F,1-v*v))*(0.95F+0.05F*std::cos(7.1F*v+0.8F)) :
            0.91F+0.09F*std::cos(2*pv+0.65F);
        const auto from_center = d - v*glm::vec3(l) - center*glm::vec3(a);
        const auto cross_axis = glm::vec3(a);
        const float u = std::clamp(glm::dot(from_center,cross_axis)/glm::dot(cross_axis,cross_axis),-radius,radius);
        const float distance = glm::length(from_center-u*cross_axis);
        const float range = lake ? 24.0F : a.w == static_cast<float>(WaterKind::river) ? 32.0F : 12.0F;
        const float proximity = std::max(0.0F, 1.0F-distance/range);
        const float gain = proximity*proximity*b.optics.y;
        const float flow = std::clamp(b.origin_flow.w/2.0F,0.0F,1.0F);
        if (!lake) {
            const float ripple = std::min(1.0F,b.waves.x*b.waves.z);
            mix.wash = std::max(mix.wash, gain * ripple * 0.20F);
        }
        if (lake) {
            mix.wash = std::max(mix.wash, gain * (0.035F + 0.42F*std::min(1.0F,b.waves.x)));
        } else if (a.w == static_cast<float>(WaterKind::river)) {
            mix.current = std::max(mix.current, gain*flow);
            mix.breakers = std::max(mix.breakers, gain*flow*b.waves.w*0.22F);
        } else {
            mix.brook = std::max(mix.brook, gain*std::sqrt(flow)*(0.72F+0.28F*b.waves.w));
            mix.current = std::max(mix.current, gain*flow*0.26F);
        }
    }
    return mix;
}
} // namespace nane
