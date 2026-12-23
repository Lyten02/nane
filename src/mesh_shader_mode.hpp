#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {
enum class MeshShaderMode : std::uint8_t { off, vegetation, terrain, on };

struct MeshShaderStats {
    MeshShaderMode mode = MeshShaderMode::off;
    std::uint32_t draw_commands = 0, terrain_commands = 0;
    bool enabled = false;
    bool tasks = false;
    std::uint32_t static_batches = 0, static_groups = 0, hiz_dispatches = 0;
};

[[nodiscard]] constexpr std::optional<MeshShaderMode> parse_mesh_shader_mode(std::string_view mode) noexcept {
    if (mode == "off") return MeshShaderMode::off;
    if (mode == "vegetation") return MeshShaderMode::vegetation;
    if (mode == "terrain") return MeshShaderMode::terrain;
    if (mode == "on") return MeshShaderMode::on;
    return std::nullopt;
}
[[nodiscard]] constexpr std::string_view to_token(MeshShaderMode mode) noexcept {
    switch (mode) {
    case MeshShaderMode::vegetation: return "vegetation";
    case MeshShaderMode::terrain: return "terrain";
    case MeshShaderMode::on: return "on";
    default: return "off";
    }
}
} // namespace nane
