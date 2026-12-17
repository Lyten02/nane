#include "images.hpp"
#include "drop.hpp"
#include "gameplay_session.hpp"
#include "input_actions.hpp"
#include "project_plugin_host.hpp"
#include "scene_document.hpp"
#include <windows.h>
#include <fstream>
#include <iostream>
#include <SDL3/SDL.h>
#include <imgui_internal.h>

namespace {
using namespace nane;
using namespace nane::team;
struct Fixture {
    const fs::path parent = fs::temp_directory_path();
    const fs::path root = parent / ("nane-team-test-" + uid());
    Fixture() {
        require(fs::create_directory(root), "Create fixture");
        std::ofstream(root / "project.naneproject.json") << "{}";
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    ~Fixture() noexcept {
        std::error_code ec;
        // On Windows temp_directory_path may include a trailing separator.
        if (root.is_absolute() && root.filename().native().starts_with(L"nane-team-test-") &&
            fs::equivalent(root.parent_path(), parent, ec)) {
            fs::remove_all(root, ec);
            if (!ec) return;
        }
        std::wcerr << L"Failed to remove " << root << L" (" << ec.value() << L")\n";
    }
};
template <class F> void rejects(F operation) {
    try {
        operation();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("Invalid edit accepted");
}
void records(const fs::path& root) {
    Store a(root), b(root);
    a.refresh();
    require(a.columns.size() == 4 && !fs::exists(a.dir), "Read-only open");
    Item note;
    note.id = uid();
    note.type = "note";
    note.context = {{"scene", "assets/test.json"}, {"node_uuid", "persistent"}, {"placement", "123456"}};
    note.text = "Review shadow";
    a.save(note);
    b.refresh();
    Item stale = note;
    auto layout = a.columns;
    const Column custom{uid(), "In review", "Wait for the art director"};
    layout.insert(layout.begin(), custom);
    a.set_columns(layout);
    rejects([&] { b.set_columns(b.columns); });
    auto task = a.promote(note, custom.id);
    task.assignee = "agent";
    task.status = "qa";
    a.save(task);
    note.text += " and sky";
    a.save(note);
    rejects([&] { b.save(stale); });
    b.refresh();
    require(b.columns == layout && b.find(task.id) && *b.find(task.id) == task &&
                b.inspect(task).at("links").at(0) == Json(note) && b.inspect(note).at("links").at(0) == Json(task),
            "Task and source must stay linked in both directions");
    require(b.handoff(task).contains(note.id) && b.handoff(task).contains(utf8(root)), "Agent handoff");
    rejects([&] { static_cast<void>(a.image("../other.png")); });
    require(!valid_uid("../other") && !valid_uid(std::string(32, 'x')), "UID validation");
    rejects([&] { a.erase(stale); });
    rejects([&] { a.erase(task); });
    std::ofstream(a.dir / (uid() + ".json")) << "{broken";
    b.refresh();
    require(b.invalid == 1 && b.items.size() == 2, "One corrupt file must not hide the board");
    b.erase(note);
    a.refresh();
    require(!a.find(note.id) && a.find(task.id) && a.find(task.id)->source == note.id,
            "Removing a note keeps its linked task");
    rejects([&] { a.save(note); });
}

struct Context {
    Context() { ImGui::CreateContext(); }
    ~Context() noexcept { ImGui::DestroyContext(); }
};
void ui(const fs::path& root) {
    // Simulate an image paste without reading or replacing the user's Windows clipboard.
    const std::array<std::uint32_t, 4> pixels{0x00ff0000, 0x0000ff00, 0x000000ff, 0x00ffffff};
    std::unique_ptr<std::remove_pointer_t<HBITMAP>, decltype(&DeleteObject)> bitmap(
        CreateBitmap(2, 2, 1, 32, pixels.data()), DeleteObject);
    require(bool(bitmap), "Create private bitmap");
    const auto png = clipboard_png(bitmap.get());
    require(png.size() > 32 && png[0] == 137, "Clipboard to PNG");
    SceneDocument scene;
    GameplaySession gameplay;
    InputActionSystem input;
    FramePluginServices services{scene, gameplay, input};
    ProjectPluginHost plugins;
    plugins.load(root, services, true);
    const auto* api = lookup(plugins.services());
    require(api, "Team service");
    Context context;
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1280, 900};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    io.DeltaTime = .1F;
    auto session = api->create(root.c_str());
    require(bool(session), "Open Team");
    Frame f;
    f.clipboard_bitmap = bitmap.get();
    f.snapshot = [](void*, bool) noexcept {
        return R"({"anchor":[1,2,3],"aspect":1.5,"scene":"assets/empty.json","name":"Scene"})";
    };
    bool decoded{};
    f.host = &decoded;
    f.preview = [](void* payload, const char*, int w, int h, const unsigned char* rgba) noexcept -> ImTextureID {
        if (rgba && w == 2 && h == 2) *static_cast<bool*>(payload) = true;
        return *static_cast<bool*>(payload) ? 1 : 0;
    };
    auto tick = [&](Action action = Action::none) {
        ImGui::NewFrame();
        f.action = action;
        api->draw(*session, f);
        ImGui::Render();
    };
    tick(Action::canvas);
    tick();
    io.AddMousePosEvent(500, 480);
    tick();
    io.AddMouseButtonEvent(0, true);
    tick();
    io.AddMousePosEvent(550, 520);
    tick();
    io.AddMouseButtonEvent(0, false);
    tick();
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_V, true);
    tick();
    io.AddKeyEvent(ImGuiKey_V, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    for (int n = 0; n < 9; ++n)
        tick();
    tick(Action::board);
    Store readback(root);
    readback.refresh();
    require(readback.items.size() == 1, "Canvas save");
    const auto i = readback.items.front();
    require(i.type == "canvas" && i.context.at("anchor").at(1) == 2 && i.strokes.size() == 1 &&
                i.strokes.front().points.size() >= 2,
            "Stroke round trip");
    require(decoded && i.images.size() == 1 && i.background == i.images.front() &&
                fs::is_regular_file(readback.image(i.background)),
            "Ctrl+V attachment");
    require(fs::file_size(readback.dir / (i.id + ".png")) > 32 && readback.inspect(i).contains("sketch"),
            "Canvas preview");
    f.seed = i.id.c_str();
    tick(Action::record);
    tick();
    const auto task = readback.promote(i, "todo");
    tick(Action::board);
    tick();
    // Default test font and a 960 px panel, from the first lane to QA.
    io.AddMousePosEvent(162, 229);
    tick();
    io.AddMouseButtonEvent(0, true);
    tick();
    io.AddMousePosEvent(200, 240);
    tick();
    io.AddMousePosEvent(650, 350);
    tick();
    tick();
    io.AddMouseButtonEvent(0, false);
    tick();
    readback.refresh();
    const auto* moved = readback.find(task.id);
    require(moved && moved->status == "qa" && moved->source == task.source, "Drag linked card to QA");
    Item copy = i;
    copy.updated.clear();
    copy.id = uid();
    readback.save(copy);
    readback.erase(i);
    require(!fs::exists(readback.dir / (i.id + ".png")) && fs::exists(readback.image(copy.background)),
            "Delete only the selected sketch and retain shared screenshots");
    readback.erase(copy);
    require(!fs::exists(readback.image(copy.background)), "Delete the last reference to an attachment");

    // The Assets context menu uses a modal while the main Team panel is closed.
    fs::create_directories(root / "assets/plans");
    f.open = false;
    f.editable = true;
    f.asset_path = "plans";
    tick(Action::new_asset);
    tick();
    tick();
    require(f.dialog && !f.open, "Create Canvas dialog");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    tick();
    io.AddKeyEvent(ImGuiKey_Enter, false);
    tick();
    require(!f.dialog && f.assets_changed, "Create from folder");
    f.asset_path = "plans/New Canvas.nanecanvas";
    const auto handle = root / "assets" / f.asset_path;
    readback.refresh();
    auto saved = readback.canvas_asset(f.asset_path);
    require(!saved.context.at("placed").get<bool>() && api->pins(*session).empty(), "Unplaced asset");
    rejects([&] { static_cast<void>(readback.canvas_asset("../plans/New Canvas.nanecanvas")); });
    Item duplicate = saved;
    duplicate.updated.clear();
    duplicate.id = uid();
    rejects([&] { readback.save(duplicate); });
    require(!fs::exists(readback.dir / (duplicate.id + ".json")), "Reject name collision without leaving a record");

    // Deliver a real ImGui payload to the same receiver used in Scene View.
    std::string dropped_path, dropped_uid;
    const std::string file_name = f.asset_path;
    auto drag_frame = [&] {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({500, 180});
        ImGui::Begin("Asset drop", nullptr, ImGuiWindowFlags_NoDecoration);
        ImGui::Button("Canvas", {110, 65});
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload(asset_payload, file_name.c_str(), file_name.size() + 1);
            ImGui::TextUnformatted("Canvas");
            ImGui::EndDragDropSource();
        }
        ImGui::SameLine();
        ImGui::Button("Scene View", {310, 140});
        Action action = Action::none;
        if (ImGui::BeginDragDropTarget()) {
            action = accept_canvas_drop(dropped_path, dropped_uid);
            ImGui::EndDragDropTarget();
        }
        ImGui::End();
        ImGui::Render();
        return action;
    };
    io.AddMousePosEvent(50, 40);
    drag_frame();
    drag_frame();
    io.AddMouseButtonEvent(0, true);
    drag_frame();
    io.AddMousePosEvent(90, 45);
    drag_frame();
    io.AddMousePosEvent(270, 65);
    drag_frame();
    require(drag_frame() == Action::none, "Hover should not place a Canvas");
    io.AddMouseButtonEvent(0, false);
    const auto delivered = drag_frame();
    require(delivered == Action::place_asset && dropped_path == file_name, "Drag from Assets into Scene View");
    f.asset_path = dropped_path.c_str();
    f.drop_point = {4, 5, -2};
    tick(delivered);
    readback.refresh();
    const auto pins = api->pins(*session);
    require(pins.size() == 1 && pins[0].id == saved.id && pins[0].anchor == f.drop_point &&
                pins[0].scene == "assets/empty.json" && readback.canvas_asset(f.asset_path).id == saved.id,
            "Drop on scene and keep UID");
    f.seed = saved.id.c_str();
    tick(Action::remove_placement);
    require(api->pins(*session).empty() && fs::exists(handle), "Detach from scene keeps asset");
    f.drop_point = {10, 1, -7};
    tick(Action::place_asset);
    auto reopened = api->create(root.c_str());
    require(reopened && api->pins(*reopened).size() == 1 && api->pins(*reopened).front().anchor == f.drop_point,
            "Reopen moved Canvas at its new position");
    tick(Action::delete_asset);
    tick();
    io.AddKeyEvent(ImGuiKey_Escape, true);
    tick();
    io.AddKeyEvent(ImGuiKey_Escape, false);
    tick();
    require(!f.dialog && fs::exists(handle), "Cancel deletion");
    tick(Action::delete_asset);
    tick();
    const auto* modal = ImGui::FindWindowByName("Confirm deletion");
    require(modal && modal->Active, "Delete Canvas dialog");
    io.AddMousePosEvent(modal->Pos.x + 95, modal->Pos.y + modal->Size.y - 16);
    tick();
    io.AddMouseButtonEvent(0, true);
    tick();
    io.AddMouseButtonEvent(0, false);
    tick();
    readback.refresh();
    require(!f.dialog && !fs::exists(handle) && !readback.find(saved.id) && api->pins(*session).empty(),
            "Confirm deletion removes Canvas file, record and marker");

    // Exercise the library's real right-click menu and confirmation through ImGui.
    Item note;
    note.id = uid();
    note.type = "note";
    note.title = "Check placement";
    readback.save(note);
    f.open = true;
    tick(Action::notes);
    tick();
    auto click = [&](float x, float y, int button) {
        io.AddMousePosEvent(x, y);
        tick();
        io.AddMouseButtonEvent(button, true);
        tick();
        io.AddMouseButtonEvent(button, false);
        tick();
        tick();
    };
    const auto* panel = ImGui::FindWindowByName("Team");
    require(panel && panel->Active, "Notes panel");
    click(panel->Pos.x + 45, panel->Pos.y + 114, ImGuiMouseButton_Right);
    const auto& menus = ImGui::GetCurrentContext()->OpenPopupStack;
    require(!menus.empty() && menus.back().Window, "Right-click note");
    const auto* menu = menus.back().Window;
    click(menu->Pos.x + 35, menu->Pos.y + menu->Size.y - 13, ImGuiMouseButton_Left);
    tick();
    require(f.dialog && modal->Active, "Delete note confirmation");
    click(modal->Pos.x + 96, modal->Pos.y + modal->Size.y - 16, ImGuiMouseButton_Left);
    readback.refresh();
    require(!f.dialog && !readback.find(note.id), "Delete note from its context menu");
}
} // namespace
int main() try {
    for (auto test : {records, ui}) {
        fs::path path;
        {
            Fixture fixture;
            path = fixture.root;
            test(path);
        }
        require(!fs::exists(path), "Test project was not removed");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Team test: " << e.what() << '\n';
    return 1;
}
