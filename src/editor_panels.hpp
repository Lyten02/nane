#pragma once
#include "nane_editor_panels.h"
#include <imgui.h>
#include <string_view>
#include <utility>

namespace nane::editor_panels {

// The editor owns this ImGui context. The shared IO slot also reaches native
// panels hosted by a DLL with its own ImGui globals. Never cache DLL pointers.
class Scope {
    NaneServices plugins_, module_;
    void* previous_; // borrowed from the host
public:
    Scope(NaneServices plugins, NaneServices module) noexcept
        : plugins_(plugins), module_(module), previous_(std::exchange(ImGui::GetIO().UserData,this)) {}
    ~Scope() { ImGui::GetIO().UserData = previous_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    static void draw(const char* panel, const char* tab = nullptr) {
        const auto* scope = static_cast<const Scope*>(ImGui::GetIO().UserData);
        if (!scope) return;
        const NaneEditorUiV1 ui{
            panel,tab,
            [](const char* label) { ImGui::SeparatorText(label); },
            [](const char* text) { ImGui::TextWrapped("%s",text); },
            [](const char* text) {
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s",text);
            },
            [](const char* label, int* value) -> int {
                bool checked = *value != 0;
                if (!ImGui::Checkbox(label,&checked)) return 0;
                *value = checked;
                return 1;
            },
            [](const char* label, float* value, float step, float lo, float hi) -> int {
                return ImGui::DragFloat(label,value,step,lo,hi,"%.2f",ImGuiSliderFlags_AlwaysClamp);
            },
            [](const char* label, int* value, float step, int lo, int hi) -> int {
                return ImGui::DragInt(label,value,step,lo,hi,"%d",ImGuiSliderFlags_AlwaysClamp);
            },
            [](const char* label, int* value, const char* const* options, int count) -> int {
                return options && count > 0 && ImGui::Combo(label,value,options,count);
            },
            [](const char* label, char* text, uint32_t bytes) -> int {
                return text && bytes && ImGui::InputText(label,text,bytes);
            },
            [](const char* label) -> int { return ImGui::Button(label); },
            []() -> int { return ImGui::IsItemDeactivatedAfterEdit(); }
        };
        int source = 0;
        for (auto services : {scope->plugins_,scope->module_}) {
            ++source;
            if (!services.at) continue;
            for (uint32_t i=0; const auto* service = services.at(services.context,i); ++i) {
                if (!service->name || !std::string_view(service->name).starts_with(NANE_EDITOR_PANEL_PREFIX) ||
                    service->version != NANE_EDITOR_PANEL_VERSION || service->bytes < sizeof(NaneEditorPanelV1) ||
                    !service->table) continue;
                const auto& part = *static_cast<const NaneEditorPanelV1*>(service->table);
                if (!part.draw || !part.panel || std::string_view(part.panel) != panel ||
                    std::string_view(part.tab ? part.tab : "") != (tab ? tab : "")) continue;
                ImGui::PushID(source);
                ImGui::PushID(service->name);
                part.draw(part.context, &ui);
                ImGui::PopID();
                ImGui::PopID();
            }
        }
    }
};

// Use these two entry points for every editor window and nested tab. They
// preserve ImGui's Begin/End contract, including collapsed or hidden panels.
template<class Header>
inline bool begin(const char* name, bool* open, ImGuiWindowFlags flags, Header header) {
    if (!ImGui::Begin(name,open,flags)) return false;
    header();
    Scope::draw(name);
    return true;
}
inline bool begin(const char* name, bool* open = nullptr, ImGuiWindowFlags flags = 0) {
    return begin(name,open,flags,[] {});
}
inline bool begin_tab(const char* panel, const char* name, bool* open = nullptr, ImGuiTabItemFlags flags = 0) {
    if (!ImGui::BeginTabItem(name,open,flags)) return false;
    Scope::draw(panel,name);
    return true;
}

} // namespace nane::editor_panels
