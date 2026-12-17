#pragma once
#include "team.hpp"

namespace nane::team {
inline constexpr char asset_payload[] = "NANE_CANVAS_ASSET";
inline constexpr char uid_payload[] = "NANE_CANVAS_UID";

// Handle only a delivered Canvas. The host computes the world point after
// delivery, so dragging over a large scene never rebuilds collision geometry.
inline Action accept_canvas_drop(std::string& path, std::string& id) {
    const auto* payload = ImGui::AcceptDragDropPayload(asset_payload);
    const bool file = payload != nullptr;
    if (!payload) payload = ImGui::AcceptDragDropPayload(uid_payload);
    if (!payload || !payload->Data || payload->DataSize < 2 || payload->DataSize > 4097) return Action::none;
    const std::string_view bytes(static_cast<const char*>(payload->Data), payload->DataSize);
    if (bytes.find('\0') != bytes.size() - 1) return Action::none;
    (file ? path : id).assign(bytes.substr(0, bytes.size() - 1));
    return file ? Action::place_asset : Action::place_canvas;
}
} // namespace nane::team
