#include "images.hpp"
#include "editor_panels.hpp"
#include "drop.hpp"
#include <misc/cpp/imgui_stdlib.h>
#include <SDL3/SDL.h>
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <optional>
#include <utility>

namespace nane::team {
namespace {
constexpr ImVec4 accent{.36F, .82F, .91F, 1};
constexpr ImVec4 muted{.60F, .68F, .75F, 1};
constexpr ImVec4 warning{1, .64F, .38F, 1};
constexpr std::array colors{IM_COL32(255, 105, 83, 255), IM_COL32(255, 205, 51, 255),  IM_COL32(63, 216, 164, 255),
                            IM_COL32(60, 175, 255, 255), IM_COL32(255, 255, 255, 255), IM_COL32(28, 33, 44, 255)};
const char* str(const Json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get_ref<const std::string&>().c_str() : "";
}
const char* label(const Item& i) {
    return !i.title.empty() ? i.title.c_str() : !i.text.empty() ? i.text.c_str() : i.type.c_str();
}
void copy(const std::string& text) {
    require(SDL_SetClipboardText(text.c_str()), "Could not copy to clipboard");
}
bool active_button(const char* name, bool active) {
    if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.08F, .39F, .49F, 1));
    const bool clicked = ImGui::Button(name);
    if (active) ImGui::PopStyleColor();
    return clicked;
}
} // namespace
struct Panel {
    explicit Panel(const wchar_t* path) : store(path) {}
    Store store;
    Action page = Action::board;
    std::optional<Item> draft, deleting;
    std::vector<Pin> markers;
    std::string canvas_name, folder;
    bool creating{}, show_dialog{};
    std::string error, notice, preview_name, edit_column;
    Column column_draft;
    bool loaded{}, dirty{}, failed{}, drawing{}, straight{}, column_modal{}, selection_only{}, properties{}, left{};
    bool initialized{}, focused{}, focus_text{};
    double changed{}, notified{};
    std::uint32_t ink = colors[0];
    float thickness = 4, aspect = 1;
    std::size_t points{};
    std::string target_node, target_asset, target_scene;
    ImGuiTextFilter filter;
    void message(std::string text) {
        notice = std::move(text);
        notified = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0;
        error.clear();
    }
    template <class F> bool attempt(F&& operation) {
        try {
            operation();
            return true;
        } catch (const std::exception& e) {
            error = e.what();
            return false;
        }
    }
    void touch() {
        dirty = true;
        failed = false;
        changed = ImGui::GetTime();
    }
    void rebuild_markers() {
        markers.clear();
        for (const auto& i : store.items) {
            if (i.type != "canvas" || !i.context.value("placed", true)) continue;
            markers.push_back(
                {i.id, str(i.context, "scene"), label(i), i.context.at("anchor").get<std::array<float, 3>>()});
        }
    }
    bool save() {
        if (!draft || !dirty) return true;
        failed = !attempt([&] {
            if (draft->title.empty()) {
                if (draft->text.empty())
                    draft->title = draft->type == "canvas" ? "Scene sketch" : "Untitled";
                else {
                    auto length = std::min<std::size_t>(draft->text.find_first_of("\r\n"), 96);
                    length = std::min(length, draft->text.size());
                    while (length && (draft->text[length] & 0xc0) == 0x80)
                        --length;
                    draft->title = draft->text.substr(0, length);
                }
            }
            store.save(*draft);
            if (draft->type == "canvas") rebuild_markers();
            dirty = false;
            message("Saved");
        });
        return !failed;
    }
    ~Panel() noexcept {
        if (dirty && !save()) std::fprintf(stderr, "Team draft not saved: %s\n", error.c_str());
    }
    bool refresh() {
        return attempt([&] {
            store.refresh();
            rebuild_markers();
            if (draft && !dirty && !draft->updated.empty() && !store.find(draft->id)) draft.reset();
            loaded = true;
            error.clear();
        });
    }
    void open(Item item) {
        if (!save()) return;
        draft = std::move(item);
        focus_text = draft->updated.empty() && draft->text.empty() && draft->type != "canvas";
        const auto& i = *draft;
        page = i.type == "task" ? Action::board : i.type == "canvas" ? Action::canvas_list : Action::notes;
        drawing = false;
        points = 0;
        for (const auto& stroke : i.strokes)
            points += stroke.points.size();
        preview_name = i.type != "canvas" && !i.images.empty() ? i.images.front() : i.background;
        error.clear();
    }
    void navigate(Action to) {
        if (!save()) return;
        draft.reset();
        page = to;
        selection_only = false;
        filter.Clear();
        refresh();
    }
    Json snapshot(Frame& frame, bool asset = false) {
        const auto* json = frame.snapshot ? frame.snapshot(frame.host, asset) : nullptr;
        require(json, "No active scene or asset");
        return Json::parse(json);
    }
    void create_item(Frame& frame, Action action, const std::string& column = {}) {
        if (!save()) return;
        attempt([&] {
            Item i;
            i.id = uid();
            if (action == Action::board) {
                i.type = "task";
                i.status = column;
            } else {
                i.type = action == Action::canvas ? "canvas" : "note";
                i.context = snapshot(frame, action == Action::asset);
                if (action == Action::canvas) {
                    i.title = "Scene sketch";
                    if (frame.current_folder) {
                        const std::string_view path(frame.current_folder);
                        const auto prefix = path == "/" || path.empty() ? std::string{} : std::string(path) + "/";
                        i.context["canvas_asset"] = prefix + "Canvas-" + i.id.substr(0, 8) + ".nanecanvas";
                        i.context["placed"] = true;
                    }
                }
            }
            const bool seeded = frame.action == action && frame.seed && *frame.seed;
            if (seeded) i.text = frame.seed;
            open(std::move(i));
            if (action == Action::canvas || seeded) touch();
            if (action == Action::canvas && frame.current_folder)
                frame.assets_changed = save();
            else if (seeded)
                save();
        });
    }
    void filter_selection(Frame& frame) {
        selection_only = attempt([&] {
            const auto ctx = snapshot(frame);
            target_node = str(ctx, "node_uuid");
            target_asset = str(ctx, "asset");
            target_scene = str(ctx, "scene");
        });
    }
    void request_delete(const Item& item) {
        deleting = item;
        show_dialog = true;
    }
    void dialogs(Frame& frame) {
        if (std::exchange(show_dialog, false)) ImGui::OpenPopup(creating ? "Create Canvas" : "Confirm deletion");
        if (creating && ImGui::BeginPopupModal("Create Canvas", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextDisabled("Assets / %s", folder.c_str());
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(322);
            bool accept = ImGui::InputText(
                "Name", &canvas_name, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
            if (!error.empty()) ImGui::TextColored(warning, "%s", error.c_str());
            accept |= ImGui::Button("Create");
            ImGui::SameLine();
            const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape);
            if (cancel || (accept && attempt([&] {
                               require(!canvas_name.empty() && canvas_name.size() <= 180 &&
                                           canvas_name.find_first_of("/\\:*?\"<>|") == canvas_name.npos &&
                                           canvas_name.front() != ' ' && canvas_name.back() != '.' &&
                                           canvas_name.back() != ' ',
                                       "Choose a valid file name without the extension.");
                               Item item;
                               item.id = uid();
                               item.type = "canvas";
                               item.title = canvas_name;
                               item.context = {{"canvas_asset",
                                                (folder.empty() ? "" : folder + "/") + canvas_name + ".nanecanvas"},
                                               {"placed", false},
                                               {"anchor", {0, 0, 0}},
                                               {"name", "Canvas"}};
                               store.save(item);
                               frame.assets_changed = true;
                               message("Canvas created. Drag it into Scene View.");
                           }))) {
                creating = false;
                error.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (deleting && ImGui::BeginPopupModal("Confirm deletion", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            const bool canvas = deleting->type == "canvas";
            ImGui::PushTextWrapPos(390);
            ImGui::TextWrapped("Delete %s \"%s\"?", canvas ? "Canvas" : "note", label(*deleting));
            if (canvas) ImGui::TextWrapped("This removes the asset, its scene marker and the sketch.");
            ImGui::TextWrapped(
                "Unused images will be removed. Linked tasks stay on the board. This cannot be undone.");
            if (!error.empty()) ImGui::TextColored(warning, "%s", error.c_str());
            ImGui::PopTextWrapPos();
            const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape);
            ImGui::SameLine();
            if (cancel || (ImGui::Button(canvas ? "Delete Canvas" : "Delete note") && attempt([&] {
                               store.erase(*deleting);
                               if (draft && draft->id == deleting->id) {
                                   draft.reset();
                                   dirty = failed = drawing = false;
                               }
                               rebuild_markers();
                               frame.assets_changed = canvas;
                               message(canvas ? "Canvas deleted" : "Note deleted");
                           }))) {
                deleting.reset();
                error.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        frame.dialog = creating || deleting.has_value();
    }
    void canvas_action(Frame& frame) {
        const auto action = frame.action;
        const bool from_file = action == Action::open_asset || action == Action::place_asset ||
                               action == Action::center_asset || action == Action::delete_asset;
        Item item;
        if (from_file) {
            item = store.canvas_asset(frame.asset_path);
        } else {
            const auto* found = store.find(frame.seed);
            if (!found || found->type != "canvas")
                throw std::runtime_error("Canvas no longer exists. Refresh the folder.");
            item = *found;
        }
        if (action == Action::delete_asset || action == Action::delete_canvas) {
            request_delete(item);
            return;
        }
        if (action == Action::place_asset || action == Action::center_asset || action == Action::place_canvas) {
            require(frame.editable, "Switch to Edit mode to place a Canvas.");
            auto ctx = snapshot(frame);
            if (item.context.contains("canvas_asset")) ctx["canvas_asset"] = item.context.at("canvas_asset");
            if (action != Action::center_asset) ctx["anchor"] = frame.drop_point;
            ctx["placed"] = true;
            item.context = std::move(ctx);
            store.save(item);
            rebuild_markers();
            message("Placed in Scene View");
        } else if (action == Action::remove_placement) {
            item.context["placed"] = false;
            store.save(item);
            rebuild_markers();
            message("Removed from scene");
        }
        if (action == Action::open_asset || (draft && draft->id == item.id)) open(std::move(item));
    }
    void dispatch(Frame& frame) {
        if (!initialized && frame.action == Action::none) {
            initialized = true;
            refresh();
        }
        if (frame.action != Action::none && save() && refresh()) {
            initialized = true;
            switch (frame.action) {
            case Action::new_asset:
                folder = frame.asset_path;
                canvas_name = "New Canvas";
                creating = show_dialog = true;
                break;
            case Action::refresh_assets:
                if (draft && !draft->updated.empty())
                    if (const auto* fresh = store.find(draft->id)) open(*fresh);
                break;
            case Action::open_asset:
            case Action::place_asset:
            case Action::center_asset:
            case Action::place_canvas:
            case Action::remove_placement:
            case Action::delete_asset:
            case Action::delete_canvas:
                attempt([&] { canvas_action(frame); });
                break;
            case Action::record:
                if (const auto* item = store.find(frame.seed))
                    open(*item);
                else
                    error = "Record not found";
                break;
            case Action::board:
            case Action::canvas_list:
            case Action::notes:
            case Action::selection_notes:
                draft.reset();
                page = frame.action == Action::selection_notes ? Action::notes : frame.action;
                selection_only = false;
                if (frame.action == Action::selection_notes) filter_selection(frame);
                filter.Clear();
                break;
            default:
                create_item(frame, frame.action);
                break;
            }
        }
    }
    void columns_dialog() {
        if (std::exchange(column_modal, false)) ImGui::OpenPopup("Column settings");
        if (!ImGui::BeginPopupModal("Column settings", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
        ImGui::SetNextItemWidth(360);
        ImGui::InputTextWithHint("##name", "Column name", &column_draft.name);
        ImGui::InputTextMultiline("##desc", &column_draft.description, {360, 92});
        ImGui::TextDisabled("Describe what belongs here or the criteria to leave this stage.");
        if (ImGui::Button("Save column") && attempt([&] {
                auto next = store.columns;
                if (edit_column.empty())
                    next.push_back(column_draft);
                else
                    for (auto& c : next)
                        if (c.id == edit_column) c = column_draft;
                store.set_columns(std::move(next));
                message("Column saved");
            }))
            ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        if (!error.empty()) ImGui::TextColored(warning, "%s", error.c_str());
        ImGui::EndPopup();
    }
    void board(Frame& frame) {
        if (ImGui::Button("+ Task")) create_item(frame, Action::board, store.columns.front().id);
        ImGui::SameLine();
        if (ImGui::Button("+ Column"))
            attempt([&] {
                edit_column.clear();
                column_draft = {uid(), {}, {}};
                column_modal = true;
            });
        ImGui::SameLine();
        filter.Draw("Search##task", -75);
        columns_dialog();
        ImGui::BeginChild("Lanes", {0, 0}, 0, ImGuiWindowFlags_HorizontalScrollbar);
        const auto count = store.columns.size();
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float width = std::max(
            206.F,
            (ImGui::GetContentRegionAvail().x + gap) / static_cast<float>(std::min<std::size_t>(count, 4)) - gap);
        std::optional<Item> moved;
        std::optional<std::size_t> swap;
        for (std::size_t n = 0; n < count; ++n) {
            const auto& col = store.columns[n];
            if (n) ImGui::SameLine();
            ImGui::PushID(col.id.c_str());
            ImGui::BeginChild("Column", {width, -18}, ImGuiChildFlags_Borders);
            ImGui::TextColored(accent, "%s", col.name.c_str());
            if (ImGui::SmallButton("+ Task")) create_item(frame, Action::board, col.id);
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit")) {
                column_draft = col;
                edit_column = col.id;
                column_modal = true;
            }
            if (n) {
                ImGui::SameLine();
                if (ImGui::SmallButton("<")) swap = n - 1;
            }
            if (n + 1 < count) {
                ImGui::SameLine();
                if (ImGui::SmallButton(">")) swap = n;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, muted);
            ImGui::TextWrapped("%s", col.description.c_str());
            ImGui::PopStyleColor();
            ImGui::Separator();
            for (const auto& i : store.items) {
                if (i.type != "task" || i.status != col.id || !matches(i)) continue;
                ImGui::PushID(i.id.c_str());
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                const float w = ImGui::GetContentRegionAvail().x;
                const float height = ImGui::GetTextLineHeightWithSpacing() * 3 + 16;
                if (ImGui::InvisibleButton("Task", {std::max(w, 1.F), height})) open(i);
                const bool hover = ImGui::IsItemHovered();
                auto* dl = ImGui::GetWindowDrawList();
                const ImVec2 end{pos.x + w, pos.y + height};
                dl->AddRectFilled(pos, end, hover ? IM_COL32(16, 37, 46, 255) : IM_COL32(8, 13, 19, 255), 6);
                dl->AddRectFilled(pos, {pos.x + 3, end.y}, colors[(n + 3) % 4], 3);
                const ImVec4 clip{pos.x, pos.y, end.x - 6, end.y - ImGui::GetTextLineHeightWithSpacing() - 5};
                dl->AddText(nullptr, 0, {pos.x + 10, pos.y + 6}, IM_COL32_WHITE, label(i), nullptr, w - 18, &clip);
                dl->PushClipRect(pos, end, true);
                dl->AddText({pos.x + 10, clip.w}, ImGui::GetColorU32(muted),
                            i.assignee.empty() ? "Unassigned" : i.assignee.c_str());
                if (!i.source.empty()) dl->AddCircleFilled({end.x - 11, clip.w + 6}, 4, ImGui::GetColorU32(accent));
                dl->PopClipRect();
                if (ImGui::BeginDragDropSource()) {
                    ImGui::SetDragDropPayload("TeamTask", i.id.c_str(), i.id.size() + 1);
                    ImGui::TextUnformatted(label(i));
                    ImGui::EndDragDropSource();
                }
                ImGui::PopID();
            }
            ImGui::EndChild();
            if (ImGui::BeginDragDropTarget()) {
                if (const auto* payload = ImGui::AcceptDragDropPayload("TeamTask");
                    payload && payload->DataSize == 33) {
                    const auto* item = store.find(std::string_view(static_cast<const char*>(payload->Data), 32));
                    if (item && item->type == "task" && item->status != col.id) {
                        moved = *item;
                        moved->status = col.id;
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        if (swap)
            attempt([&] {
                auto next = store.columns;
                std::swap(next[*swap], next[*swap + 1]);
                store.set_columns(std::move(next));
                message("Column moved");
            });
        if (moved)
            attempt([&] {
                store.save(*moved);
                message("Task moved");
            });
    }
    bool matches(const Item& i) const {
        return filter.PassFilter(i.title.c_str()) || filter.PassFilter(i.text.c_str()) ||
               filter.PassFilter(i.assignee.c_str()) || filter.PassFilter(i.id.c_str()) ||
               filter.PassFilter(str(i.context, "name")) || filter.PassFilter(str(i.context, "asset"));
    }
    void library(Frame& frame) {
        const bool canvas = page == Action::canvas_list;
        if (frame.mode == Mode::editor) {
            if (ImGui::Button(canvas ? "+ Canvas from view" : "+ Note on selection"))
                create_item(frame, canvas ? Action::canvas : Action::annotate);
            ImGui::SameLine();
            if (ImGui::Checkbox("Selection only", &selection_only) && selection_only) filter_selection(frame);
        }
        filter.Draw("Find by text, asset or UID", -215);
        ImGui::Separator();
        int visible = 0;
        for (const auto& i : store.items) {
            if (i.type != (canvas ? "canvas" : "note") || !matches(i)) continue;
            const auto& c = i.context;
            if (selection_only && !(target_scene == str(c, "scene") && target_node == str(c, "node_uuid")) &&
                (*str(c, "node_uuid") || target_asset.empty() || target_asset != str(c, "asset")))
                continue;
            ++visible;
            ImGui::PushID(i.id.c_str());
            if (ImGui::Selectable(label(i))) open(i);
            if (canvas && frame.mode == Mode::editor && ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(uid_payload, i.id.c_str(), i.id.size() + 1);
                ImGui::TextUnformatted(label(i));
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem(canvas ? "Open Canvas" : "Open note")) open(i);
                if (ImGui::MenuItem(canvas ? "Delete Canvas..." : "Delete note...")) request_delete(i);
                ImGui::EndPopup();
            }
            if (canvas)
                ImGui::TextColored(muted, "%s   %s", str(c, "canvas_asset"),
                                   c.value("placed", true) ? str(c, "scene") : "Not placed");
            else
                ImGui::TextColored(muted, "%s   %s   %s", str(c, "name"), str(c, "asset"), str(c, "scene"));
            ImGui::Separator();
            ImGui::PopID();
        }
        if (!visible) ImGui::TextDisabled("No matching entries. Create one from a scene or asset in the editor.");
    }
    void drawing_area(Item&, Frame&);
    void detail(Frame&);
    void render(Frame&);
};

Session create(const wchar_t* root) noexcept {
    const auto release = +[](Panel* p) noexcept { std::unique_ptr<Panel> owned(p); };
    try {
        auto panel = std::make_unique<Panel>(root);
        return Session(panel.release(), release);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Team: %s\n", e.what());
        return Session(nullptr, release);
    }
}
std::span<const Pin> pins(Panel& p) noexcept {
    if (!p.initialized) {
        p.initialized = true;
        p.refresh();
    }
    return p.markers;
}
bool flush(Panel& p) noexcept {
    return p.save();
}
void draw(Panel& p, Frame& frame) noexcept {
    ImGui::SetAllocatorFunctions(frame.alloc, frame.free_memory, frame.allocator_data);
    ImGui::SetCurrentContext(frame.imgui);
    p.render(frame);
    ImGui::SetCurrentContext(nullptr);
}
} // namespace nane::team

namespace nane::team {
void Panel::drawing_area(Item& item, Frame& frame) {
    const bool canvas = item.type == "canvas";
    if (!canvas && item.images.empty()) return;
    if (canvas) {
        auto anchor = item.context.at("anchor").get<std::array<float, 3>>();
        ImGui::SetNextItemWidth(235);
        if (ImGui::DragFloat3("World anchor", anchor.data(), .1F)) {
            item.context["anchor"] = anchor;
            touch();
        }
        if (frame.editable) {
            ImGui::SameLine();
            if (ImGui::Button("Use current view"))
                attempt([&] {
                    auto next = snapshot(frame);
                    next["anchor"] = item.context.at("anchor");
                    if (item.context.contains("canvas_asset"))
                        next["canvas_asset"] = item.context.at("canvas_asset");
                    next["placed"] = true;
                    item.context = std::move(next);
                    touch();
                });
        }
        if (active_button("Pen", !straight)) straight = false;
        ImGui::SameLine();
        if (active_button("Line", straight)) straight = true;
        for (auto color : colors) {
            ImGui::SameLine();
            ImGui::PushID(static_cast<int>(color));
            if (ImGui::ColorButton("Ink", ImGui::ColorConvertU32ToFloat4(color), ImGuiColorEditFlags_NoTooltip))
                ink = color;
            if (ink == color)
                ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                                    IM_COL32_WHITE, 3.F, 2.F);
            ImGui::PopID();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(96);
        ImGui::SliderFloat("##width", &thickness, 1, 16, "%.0f px");
        ImGui::SameLine();
        if (ImGui::Button("Undo") && !item.strokes.empty()) {
            points -= item.strokes.back().points.size();
            item.strokes.pop_back();
            drawing = false;
            touch();
        }
        if (ImGui::GetContentRegionAvail().x > 550) {
            ImGui::SameLine();
            ImGui::TextDisabled("Alt+click to place anchor");
        }
        if (!preview_name.empty() && ImGui::SmallButton("Hide background")) {
            preview_name.clear();
            item.background.clear();
            touch();
        }
    }
    for (std::size_t n = 0; n < item.images.size(); ++n) {
        if (n % 5) ImGui::SameLine();
        char key[32];
        std::snprintf(key, sizeof(key), "Image %zu", n + 1);
        if (active_button(key, preview_name == item.images[n])) {
            preview_name = item.images[n];
            if (canvas) {
                item.background = preview_name;
                touch();
            }
            error.clear();
        }
    }
    ImTextureID texture{};
    if (!preview_name.empty() && !attempt([&] { texture = preview(frame, store, preview_name, aspect); }))
        preview_name.clear();
    if (canvas && !texture && frame.scene && frame.scene_path &&
        std::string_view(str(item.context, "scene")) == frame.scene_path) {
        const auto& ctx = item.context;
        const auto match = [&](const char* key, const float* xyz) {
            if (!ctx.contains(key)) return false;
            const auto& a = ctx.at(key);
            if (!a.is_array() || a.size() != 3) return false;
            for (int n = 0; n < 3; ++n)
                if (!a[n].is_number() || std::abs(a[n].get<float>() - xyz[n]) > .001F) return false;
            return true;
        };
        if (match("eye", frame.eye) && match("angles", frame.angles) && ctx.contains("fov") &&
            ctx.at("fov").is_number() && std::abs(ctx.at("fov").get<float>() - frame.fov) < .01F)
            texture = frame.scene;
        else
            ImGui::TextDisabled("Restore view to use the scene as a guide.");
    }
    if (!canvas && !texture) return;
    const float ratio = canvas ? item.context.value("aspect", 1.77778F) : aspect;
    const auto avail = ImGui::GetContentRegionAvail();
    const float width = std::max(1.F, std::min(avail.x, std::max(180.F, avail.y - 4) * ratio));
    const float height = width / ratio;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.F, (avail.x - width) * .5F));
    const ImVec2 pos = ImGui::GetCursorScreenPos(), end{pos.x + width, pos.y + height};
    auto* dl = ImGui::GetWindowDrawList();
    ImGui::InvisibleButton("Sketch", {width, height});
    dl->AddRectFilled(pos, end, IM_COL32(26, 33, 44, 255));
    if (texture)
        dl->AddImage(texture, pos, end);
    else
        for (int n = 1; n < 12; ++n) {
            const float x = pos.x + width * static_cast<float>(n) / 12,
                        y = pos.y + height * static_cast<float>(n) / 12;
            dl->AddLine({x, pos.y}, {x, end.y}, IM_COL32(51, 63, 75, 255));
            dl->AddLine({pos.x, y}, {end.x, y}, IM_COL32(51, 63, 75, 255));
        }
    if (!canvas) return;
    const auto mouse = ImGui::GetIO().MousePos;
    const std::array point{std::clamp((mouse.x - pos.x) / width, 0.F, 1.F),
                           std::clamp((mouse.y - pos.y) / height, 0.F, 1.F)};
    if (ImGui::IsItemClicked() && ImGui::GetIO().KeyAlt) {
        // Intersect the camera ray with the horizontal plane at the chosen height.
        attempt([&] {
            const auto& c = item.context;
            const auto eye = c.at("eye").get<std::array<float, 3>>();
            auto d = c.at("forward").get<std::array<float, 3>>();
            const auto up = c.at("up").get<std::array<float, 3>>();
            const auto right = c.at("right").get<std::array<float, 3>>();
            const float slope = std::tan(c.at("fov").get<float>() * .00872664626F);
            for (int k = 0; k < 3; ++k)
                d[k] += slope * (right[k] * (2 * point[0] - 1) * ratio + up[k] * (1 - 2 * point[1]));
            const float y = c.at("anchor").at(1).get<float>();
            const float t = std::abs(d[1]) > .00001F ? (y - eye[1]) / d[1] : -1;
            require(t > 0 && t < 5000, "Pick a point on the anchor plane in front of the camera.");
            item.context["anchor"] = {eye[0] + t * d[0], y, eye[2] + t * d[2]};
            touch();
        });
    } else if (ImGui::IsItemClicked() && points < 32768) {
        item.strokes.push_back({ink, thickness, {point}});
        ++points;
        drawing = true;
        touch();
    } else if (drawing && ImGui::IsItemActive() && !item.strokes.empty() && points < 32768) {
        auto& line = item.strokes.back().points;
        if (std::abs(point[0] - line.back()[0]) * width + std::abs(point[1] - line.back()[1]) * height >= 1) {
            if (straight && line.size() > 1)
                line.back() = point;
            else {
                line.push_back(point);
                ++points;
            }
            touch();
        }
    } else
        drawing = false;
    dl->PushClipRect(pos, end, true);
    for (const auto& s : item.strokes) {
        const float weight = std::max(1.F, s.width * width / 900);
        ImVec2 last;
        for (std::size_t k = 0; k < s.points.size(); ++k) {
            const ImVec2 p{pos.x + s.points[k][0] * width, pos.y + s.points[k][1] * height};
            if (k)
                dl->AddLine(last, p, s.color, weight);
            else
                dl->AddCircleFilled(p, weight * .5F, s.color);
            last = p;
        }
    }
    dl->PopClipRect();
    if (points >= 32768) ImGui::TextColored(warning, "Point limit reached. Undo or start a new sketch.");
}
void Panel::detail(Frame& frame) {
    auto& i = *draft;
    const bool task = i.type == "task";
    const bool game = frame.mode == Mode::game;
    const bool canvas = i.type == "canvas";
    if (!game) {
        if (ImGui::Button(task ? "< Board" : canvas ? "< Canvases" : "< Notes")) {
            navigate(page);
            return;
        }
        ImGui::SameLine();
    }
    if (ImGui::Button(dirty || i.updated.empty() ? "Save *" : "Save")) {
        touch();
        save();
    }
    ImGui::SameLine();
    if (ImGui::Button("Copy UID")) {
        if (i.updated.empty()) touch();
        if (save())
            attempt([&] {
                copy(i.id);
                message("UID copied");
            });
    }
    ImGui::SameLine();
    if (ImGui::Button("Copy for agent")) {
        if (i.updated.empty()) touch();
        if (save())
            attempt([&] {
                copy(store.handoff(i));
                message("Context and paths copied");
            });
    }
    if (failed) {
        if (ImGui::Button("Save as new copy")) {
            attempt([&] {
                i.id = uid();
                i.context.erase("canvas_asset");
                i.updated.clear();
                touch();
                save();
            });
        }
        ImGui::SameLine();
        if (ImGui::Button("Discard & reload")) {
            dirty = failed = false;
            const auto id = i.id;
            if (refresh()) {
                if (auto* entry = store.find(id))
                    open(*entry);
                else
                    draft.reset();
            }
            return;
        }
    }
    if (canvas) {
        ImGui::SameLine();
        if (active_button("Details", properties)) properties = !properties;
        if (frame.editable) {
            ImGui::SameLine();
            if (ImGui::Button("Restore view") && !frame.restore(frame.host, i.context.dump().c_str()))
                error = "Open the recorded scene in Edit mode.";
        }
    }
    if (!task && !i.updated.empty() &&
        ImGui::BeginPopupContextWindow("RecordMenu",
                                       ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems)) {
        if (ImGui::MenuItem(canvas ? "Delete Canvas..." : "Delete note...") && save()) request_delete(i);
        ImGui::EndPopup();
    }
    if (canvas && !i.context.value("placed", true))
        ImGui::TextColored(accent, "Not placed   /   Drag this asset from Assets into Scene View");
    if (canvas && !properties) {
        ImGui::TextColored(accent, "%s  /  %s", label(i), str(i.context, "scene"));
    } else {
        ImGui::TextColored(muted, "%s   %.12s   %s", i.type.c_str(), i.id.c_str(), i.updated.c_str());
        if (!task) {
            ImGui::TextColored(accent, "%s", str(i.context, "name"));
            ImGui::TextWrapped("%s  %s", str(i.context, "scene"), str(i.context, "asset"));
            if (frame.editable && ImGui::SmallButton("Restore view & select")) {
                if (frame.restore(frame.host, i.context.dump().c_str()))
                    message("View restored");
                else
                    error = "Open the recorded scene in Edit mode. The original object may be missing.";
            }
        }
        ImGui::SetNextItemWidth(-1);
        if (task && std::exchange(focus_text, false)) ImGui::SetKeyboardFocusHere();
        if (ImGui::InputTextWithHint("##title", "Title", &i.title)) touch();
        if (task) {
            const auto* current = store.column(i.status);
            if (ImGui::BeginCombo("Status", current ? current->name.c_str() : "Choose column")) {
                for (const auto& c : store.columns) {
                    ImGui::PushID(c.id.c_str());
                    if (ImGui::Selectable(c.name.c_str(), i.status == c.id)) {
                        i.status = c.id;
                        touch();
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", c.description.c_str());
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        }
        if (!game && ImGui::InputTextWithHint("Assignee", "Person or agent", &i.assignee)) touch();
        ImGui::TextDisabled("Details   /   Ctrl+V to attach a screenshot");
        if (std::exchange(focus_text, false)) ImGui::SetKeyboardFocusHere();
        if (ImGui::InputTextMultiline("##text", &i.text, {-1, canvas ? 60.F : 105.F})) touch();
    }
    const auto& io = ImGui::GetIO();
    const bool paste = io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false) &&
                       ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                       (frame.clipboard_bitmap || IsClipboardFormatAvailable(CF_BITMAP) ||
                        IsClipboardFormatAvailable(RegisterClipboardFormatW(L"PNG")));
    if (ImGui::SmallButton("Paste image") || paste)
        attempt([&] {
            require(i.images.size() < 32, "Limit of 32 images per record");
            i.images.push_back(store.attach(clipboard_png(frame.clipboard_bitmap)));
            preview_name = i.images.back();
            if (canvas) i.background = preview_name;
            touch();
            save();
        });
    if (!game && !task) {
        ImGui::SameLine();
        if (ImGui::SmallButton("+ Linked task")) {
            if (i.updated.empty()) touch();
            if (save()) attempt([&] { open(store.promote(i, store.columns.front().id)); });
            return;
        }
    }
    if (!game) {
        if (!i.source.empty() && !store.find(i.source))
            ImGui::TextColored(warning, "Missing source %s", i.source.c_str());
        std::optional<Item> next;
        for (const auto& link : store.items)
            if (link.source == i.id || link.id == i.source) {
                const auto* col = store.column(link.status);
                ImGui::PushID(link.id.c_str());
                ImGui::TextColored(accent, "%s", col ? col->name.c_str() : "Source");
                ImGui::SameLine();
                if (ImGui::SmallButton(link.type == "task" ? "Open on board" : "Open source")) next = link;
                ImGui::SameLine();
                if (!link.assignee.empty()) {
                    ImGui::TextDisabled("%s", link.assignee.c_str());
                    ImGui::SameLine();
                }
                ImGui::TextUnformatted(label(link));
                ImGui::PopID();
            }
        if (next) {
            open(std::move(*next));
            return;
        }
    }
    drawing_area(i, frame);
}
void Panel::render(Frame& frame) {
    const bool game = frame.mode == Mode::game;
    dispatch(frame);
    dialogs(frame);
    if (!frame.open && !error.empty() && !frame.dialog) frame.open = true;
    if (!frame.open) return;
    auto* vp = ImGui::GetMainViewport();
    ImGuiWindowFlags flags = 0;
    if (game || frame.mode == Mode::board) {
        const float width = game ? std::min(396.F, vp->WorkSize.x * .55F) : vp->WorkSize.x;
        ImGui::SetNextWindowPos({vp->WorkPos.x + (left ? 0.F : vp->WorkSize.x - width), vp->WorkPos.y});
        ImGui::SetNextWindowSize({width, vp->WorkSize.y});
        flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    } else {
        ImGui::SetNextWindowSize({std::min(960.F, vp->WorkSize.x * .9F), std::min(735.F, vp->WorkSize.y * .9F)},
                                 ImGuiCond_FirstUseEver);
        if (frame.action != Action::none) ImGui::SetNextWindowFocus();
    }
    if (frame.mode == Mode::editor ? editor_panels::begin("Team", &frame.open, flags)
                                   : ImGui::Begin("Team", nullptr, flags)) {
        const bool now_focused =
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().AppFocusLost;
        if (now_focused && !focused && loaded && !dirty && frame.action == Action::none && !game && refresh() &&
            draft) {
            if (const auto* fresh = store.find(draft->id); fresh && *fresh != *draft) open(*fresh);
        }
        focused = now_focused;
        if (game) {
            ImGui::TextColored(accent, "ANNOTATE    /    F2 to resume");
            ImGui::SameLine();
            if (ImGui::SmallButton(left ? "Move right" : "Move left")) left = !left;
            ImGui::TextWrapped("%s", frame.picking ? "Picking..." : "Click a scene object to start a note.");
        } else if (loaded) {
            if (active_button("Board", page == Action::board)) navigate(Action::board);
            ImGui::SameLine();
            if (active_button("Notes", page == Action::notes)) navigate(Action::notes);
            ImGui::SameLine();
            if (active_button("Canvases", page == Action::canvas_list)) navigate(Action::canvas_list);
            ImGui::SameLine();
        }
        if (!game || !loaded) {
            if (ImGui::Button("Refresh") && save() && refresh() && draft) {
                if (const auto* found = store.find(draft->id)) open(*found);
            }
        }
        if (!error.empty())
            ImGui::TextColored(warning, "%s", error.c_str());
        else if (loaded && store.invalid)
            ImGui::TextColored(warning, "%u unreadable records skipped", store.invalid);
        else if (!notice.empty() && ImGui::GetTime() - notified < 2.5) {
            ImGui::SameLine();
            ImGui::TextColored(accent, "%s", notice.c_str());
        }
        ImGui::Separator();
        if (loaded) {
            if (draft) {
                ImGui::PushID(draft->id.c_str());
                detail(frame);
                ImGui::PopID();
            } else if (!game && page == Action::board)
                board(frame);
            else if (!game)
                library(frame);
        }
    }
    ImGui::End();
    if (!frame.open && !save()) frame.open = true;
    if (dirty && !failed && !drawing && ImGui::GetTime() - changed > .5) save();
}
} // namespace nane::team
