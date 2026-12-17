#include "store.hpp"
#include "images.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>

namespace nane::team {
void require(bool success, const char* error) {
    if (!success) throw std::runtime_error(error);
}
std::string utf8(const fs::path& path) {
    const auto u = path.generic_u8string();
    return {reinterpret_cast<const char*>(u.data()), u.size()};
}
std::string uid() {
    std::array<unsigned char, 16> data{};
    require(BCryptGenRandom(nullptr, data.data(), static_cast<ULONG>(data.size()),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0,
            "UID generator failed");
    std::string result;
    for (auto b : data)
        result += std::format("{:02x}", b);
    return result;
}
bool valid_uid(std::string_view text) noexcept {
    return text.size() == 32 && text.find_first_not_of("0123456789abcdef") == text.npos;
}
namespace {
constexpr std::size_t max_json = 4U << 20;
constexpr std::size_t max_items = 10000;
constexpr std::size_t max_library = 64U << 20;
struct Close {
    void operator()(HANDLE h) const noexcept { CloseHandle(h); }
};
using File = std::unique_ptr<void, Close>;
void check(const fs::path& path) {
    const auto attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const auto err = GetLastError();
        require(err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND, "Cannot inspect Team storage");
    } else
        require(!(attrs & FILE_ATTRIBUTE_REPARSE_POINT), "Links are not allowed in Team storage");
}
// Serialize the read/compare/replace interval across editor, game, board and CLI.
// The file is automatically removed on close, including process termination.
File lock(const fs::path& dir) {
    check(dir);
    fs::create_directory(dir);
    const auto path = dir / ".write.lock";
    check(path);
    auto h = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                         FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    require(h != INVALID_HANDLE_VALUE, "Team storage is busy or read-only. Retry save.");
    return File(h);
}
void publish(const fs::path& path, std::span<const unsigned char> bytes, bool replace) {
    check(path);
    const auto temp = path.parent_path() / (uid() + ".tmp");
    auto h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    require(h != INVALID_HANDLE_VALUE, "Cannot create temporary Team file");
    File file(h);
    DWORD written{};
    const bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                    written == bytes.size() && FlushFileBuffers(h);
    file.reset();
    if (!ok || !MoveFileExW(temp.c_str(), path.c_str(),
                            MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0))) {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("Cannot save Team file. Check permissions and free space.");
    }
}
std::size_t write(const fs::path& path, const Json& doc, bool replace, std::size_t other_bytes = 0) {
    const auto bytes = doc.dump(2) + '\n';
    require(bytes.size() <= max_json, "Record exceeds 4 MiB. Start a new Canvas.");
    require(other_bytes <= max_library - bytes.size(), "Team library exceeds 64 MiB. Archive older records.");
    publish(path, {reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()}, replace);
    return other_bytes + bytes.size();
}
Json read(const fs::path& path) {
    check(path);
    require(fs::file_size(path) <= max_json, "Team file exceeds 4 MiB");
    std::ifstream input(path, std::ios::binary);
    require(bool(input), "Cannot open Team file");
    return Json::parse(input);
}
// The file in Assets is a stable handle. Edits and task links use the project UID.
fs::path canvas_path(const fs::path& dir, std::string_view name) {
    require(!name.empty() && name.size() <= 4096 && name.ends_with(".nanecanvas") &&
                name.find_first_of("\\:*?\"<>|") == name.npos && name.find('\0') == name.npos,
            "Invalid Canvas asset path");
    const fs::path relative(std::u8string(reinterpret_cast<const char8_t*>(name.data()), name.size()));
    require(!relative.has_root_path() && !relative.stem().empty() && utf8(relative) == name,
            "Canvas must be inside project assets");
    auto path = dir.parent_path() / "assets";
    check(path);
    for (const auto& component : relative) {
        const auto& text = component.native();
        require(!text.empty() && text.back() != L'.' && text.back() != L' ' &&
                    std::ranges::none_of(text, [](wchar_t c) { return c < 32; }),
                "Invalid Canvas path component");
        path /= component;
        check(path);
    }
    return path;
}
Json descriptor(std::string_view id) {
    return Json{{"format", 1}, {"type", "canvas"}, {"id", id}};
}
void validate(const std::vector<Column>& columns) {
    require(!columns.empty() && columns.size() <= 64, "Use between 1 and 64 columns");
    std::set<std::string> ids;
    for (const auto& c : columns)
        require(!c.id.empty() && ids.insert(c.id).second && !c.name.empty() && c.name.size() <= 160 &&
                    c.description.size() <= 4096,
                "Invalid column. Give each column a name.");
}
std::vector<Column> layout(const fs::path& dir) {
    const auto path = dir / "board.json";
    check(path);
    if (!fs::exists(path))
        return {{"todo", "To do", "Ready to start"},
                {"doing", "In progress", "Work under way"},
                {"qa", "QA", "Verify the result in context"},
                {"done", "Done", "Accepted"}};
    const auto doc = read(path);
    require(doc.at("format") == 1, "Unsupported board format");
    auto columns = doc.at("columns").get<std::vector<Column>>();
    validate(columns);
    return columns;
}
bool image_name(std::string_view name) noexcept {
    return name.ends_with(".png") && valid_uid(name.substr(0, name.size() - 4));
}
void validate(const Item& item) {
    require(item.format == 1 && valid_uid(item.id) &&
                (item.type == "task" || item.type == "note" || item.type == "canvas") && item.context.is_object() &&
                item.title.size() <= 512 && item.text.size() <= 65536 && item.assignee.size() <= 256 &&
                item.images.size() <= 32 &&
                (item.source.empty() || (item.type == "task" && valid_uid(item.source) && item.source != item.id)),
            "Invalid Team record");
    for (const auto& name : item.images)
        require(image_name(name), "Invalid image name");
    require(item.background.empty() || std::ranges::find(item.images, item.background) != item.images.end(),
            "Unknown background");
    std::size_t count{};
    for (const auto& stroke : item.strokes) {
        count += stroke.points.size();
        require(count <= 32768 && !stroke.points.empty() && stroke.width >= 1 && stroke.width <= 24,
                "Invalid or oversized drawing");
        for (const auto& p : stroke.points)
            for (float coord : p)
                require(coord >= 0 && coord <= 1, "Point outside Canvas");
    }
    if (item.type == "canvas") {
        const auto& anchor = item.context.at("anchor");
        require(anchor.is_array() && anchor.size() == 3, "Missing Canvas anchor");
        for (auto& v : anchor)
            require(std::isfinite(v.get<float>()), "Invalid anchor");
    }
    const auto& ctx = item.context;
    for (const auto* k : {"scene", "asset", "node_uuid", "name", "mode", "placement", "canvas_asset"})
        if (ctx.contains(k)) require(ctx.at(k).is_string(), "Invalid context");
    if (ctx.contains("placed")) require(ctx.at("placed").is_boolean(), "Invalid Canvas placement");
    if (ctx.contains("aspect")) {
        const float aspect = ctx.at("aspect").get<float>();
        require(aspect > .01F && aspect < 100, "Invalid Canvas aspect");
    }
}
} // namespace

Store::Store(const fs::path& root) : dir(fs::absolute(root) / "team") {
    require(fs::is_regular_file(root / "project.naneproject.json"), "Open a Nane project first");
}
void Store::refresh() {
    check(dir);
    auto next = layout(dir);
    std::vector<Item> loaded;
    unsigned skipped{};
    std::size_t total{};
    if (fs::exists(dir))
        for (const auto& entry : fs::directory_iterator(dir)) {
            const auto& path = entry.path();
            if (path.extension() != ".json" || !valid_uid(utf8(path.stem()))) continue;
            try {
                check(path);
                const auto bytes = fs::file_size(path);
                if (loaded.size() >= max_items || bytes > max_library - total) {
                    ++skipped;
                    continue;
                }
                auto item = read(path).get<Item>();
                validate(item);
                require(item.id == utf8(path.stem()), "UID does not match filename");
                loaded.push_back(std::move(item));
                total += static_cast<std::size_t>(bytes);
            } catch (const std::exception&) {
                ++skipped;
            }
        }
    total_bytes = total;
    std::ranges::sort(loaded, std::greater{}, &Item::updated);
    columns = std::move(next);
    items = std::move(loaded);
    invalid = skipped;
}
const Item* Store::find(std::string_view id) const noexcept {
    for (const auto& i : items)
        if (i.id == id) return &i;
    return nullptr;
}
const Column* Store::column(std::string_view id) const noexcept {
    for (const auto& c : columns)
        if (c.id == id) return &c;
    return nullptr;
}
void Store::set_columns(std::vector<Column> next) {
    validate(next);
    const auto guard = lock(dir);
    require(columns == layout(dir), "Columns changed elsewhere. Refresh the board.");
    for (const auto& c : columns)
        require(std::ranges::find(next, c.id, &Column::id) != next.end(), "Cannot drop a column");
    write(dir / "board.json", Json{{"format", 1}, {"columns", next}}, true);
    columns = std::move(next);
}
void Store::save(Item& item) {
    validate(item);
    if (item.type == "task") require(column(item.status), "Choose a valid column");
    const auto* original = find(item.id);
    const bool render =
        item.type == "canvas" && (!original || pending_preview == item.id || original->strokes != item.strokes ||
                                  original->background != item.background || original->context != item.context ||
                                  !fs::is_regular_file(dir / (item.id + ".png")));
    // Do the expensive rasterization before taking the cross-process write lock.
    std::vector<unsigned char> png;
    if (render) png = sketch_png(item, *this);
    const auto guard = lock(dir);
    const auto path = dir / (item.id + ".json");
    if (original) {
        require(original->updated == item.updated && fs::exists(path) && read(path) == Json(*original),
                "Changed elsewhere. Copy your draft, then reload or save a separate copy.");
    } else
        require(item.updated.empty() && items.size() < max_items, "Refresh the board before editing");
    auto next = item;
    next.updated =
        std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now()));
    const auto old_bytes = original ? std::min<std::uintmax_t>(total_bytes, fs::file_size(path)) : 0;
    fs::path handle;
    if (!original && next.type == "canvas" && next.context.contains("canvas_asset")) {
        handle = canvas_path(dir, next.context.at("canvas_asset").get_ref<const std::string&>());
        require(!fs::exists(handle), "This Canvas name is already in use. Choose another name.");
        write(handle, descriptor(next.id), false);
    }
    try {
        total_bytes = write(path, Json(next), original != nullptr, total_bytes - old_bytes);
    } catch (...) {
        if (!handle.empty()) DeleteFileW(handle.c_str());
        throw;
    }
    item.updated = next.updated;
    if (original)
        items[static_cast<std::size_t>(original - items.data())] = std::move(next);
    else
        items.insert(items.begin(), std::move(next));
    if (render) {
        pending_preview = item.id;
        publish(dir / (item.id + ".png"), png, true);
        pending_preview.clear();
    }
}
Item Store::canvas_asset(std::string_view name) const {
    const auto data = read(canvas_path(dir, name));
    const auto& id = data.at("id").get_ref<const std::string&>();
    const auto* item = find(id);
    if (!item || item->type != "canvas" || data != descriptor(id) ||
        item->context.value("canvas_asset", "") != name)
        throw std::runtime_error("Canvas is missing or was moved. Check the project Team files.");
    return *item;
}

void Store::erase(const Item& item) {
    validate(item);
    require(item.type == "note" || item.type == "canvas", "Select a note or Canvas");
    const auto guard = lock(dir);
    const auto record = dir / (item.id + ".json");
    require(fs::exists(record) && read(record) == Json(item), "Changed elsewhere. Refresh before deleting.");
    // Re-read while holding the project lock. A saved copy can share a screenshot.
    Store current(dir.parent_path());
    current.refresh();
    std::set<fs::path> files{record};
    if (item.type == "canvas") {
        if (item.context.contains("canvas_asset")) {
            const auto path = canvas_path(dir, item.context.at("canvas_asset").get_ref<const std::string&>());
            if (fs::exists(path)) {
                require(read(path) == descriptor(item.id), "Canvas file changed. Refresh before deleting.");
                files.insert(path);
            }
        }
        const auto preview = dir / (item.id + ".png");
        check(preview);
        if (fs::exists(preview)) files.insert(preview);
    }
    if (!current.invalid) {
        for (const auto& name : item.images) {
            const bool shared = std::ranges::any_of(current.items, [&](const Item& other) {
                return other.id != item.id && std::ranges::find(other.images, name) != other.images.end();
            });
            if (shared) continue;
            const auto path = image(name);
            if (fs::exists(path)) files.insert(path);
        }
    }
    // Stage the exact files before unlinking any of them. A locked file cancels the whole edit.
    std::vector<std::pair<fs::path, fs::path>> staged;
    for (const auto& file : files) {
        const auto attrs = GetFileAttributesW(file.c_str());
        require(attrs != INVALID_FILE_ATTRIBUTES &&
                    !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_REPARSE_POINT)),
                "Cannot delete a read-only or invalid Team file");
        staged.emplace_back(file, file.parent_path() / (uid() + ".tmp"));
    }
    std::size_t count{};
    for (const auto& [source, temp] : staged) {
        if (!MoveFileW(source.c_str(), temp.c_str())) {
            bool restored = true;
            while (count) {
                const auto& [old, moved] = staged[--count];
                if (!MoveFileW(moved.c_str(), old.c_str())) restored = false;
            }
            require(restored, "Unable to restore a locked file. Check the project for .tmp files.");
            throw std::runtime_error("Cannot delete a locked file. Close it and retry.");
        }
        ++count;
    }
    bool clean = true;
    for (const auto& pair : staged)
        if (!DeleteFileW(pair.second.c_str())) clean = false;
    refresh();
    require(clean, "Record removed. A temporary file is still locked.");
}
Item Store::promote(const Item& source, const std::string& status) {
    require(source.type != "task" && find(source.id), "Select a saved note or Canvas");
    Item task;
    task.id = uid();
    task.type = "task";
    task.source = source.id;
    task.title = source.title;
    task.text = source.text;
    task.assignee = source.assignee;
    task.status = status;
    save(task);
    return task;
}
fs::path Store::image(const std::string& name) const {
    require(image_name(name), "Invalid image UID");
    check(dir);
    check(dir / "images");
    const auto path = dir / "images" / name;
    check(path);
    return path;
}
std::string Store::attach(std::span<const unsigned char> bytes) {
    require(!bytes.empty() && bytes.size() <= (80U << 20), "Invalid image size");
    const auto guard = lock(dir);
    const auto name = uid() + ".png";
    const auto path = image(name);
    fs::create_directory(path.parent_path());
    publish(path, bytes, false);
    return name;
}
Json Store::inspect(const Item& item) const {
    Json result{{"project", utf8(dir.parent_path())},
                {"record", item},
                {"columns", columns},
                {"links", Json::array()},
                {"screenshots", Json::array()}};
    auto add = [&](const Item& i) {
        if (i.type == "canvas") result["sketch"] = utf8(dir / (i.id + ".png"));
        for (const auto& name : i.images)
            result["screenshots"].push_back(utf8(image(name)));
    };
    add(item);
    for (const auto& other : items) {
        if (other.source == item.id || other.id == item.source) {
            result["links"].push_back(other);
            add(other);
        }
    }
    return result;
}
std::string Store::handoff(const Item& item) const {
    std::string out = "Nane " + item.type + " " + item.id + "\nProject: " + utf8(dir.parent_path()) +
                      "\nRecord: " + utf8(dir / (item.id + ".json")) + "\n" + item.title + "\n" + item.text;
    auto add = [&](const Item& i) {
        if (i.type == "canvas") out += "\nSketch: " + utf8(dir / (i.id + ".png"));
        for (const auto& name : i.images)
            out += "\nScreenshot: " + utf8(image(name));
    };
    add(item);
    for (const auto& i : items)
        if (i.source == item.id || i.id == item.source) {
            out += "\nLinked " + i.type + ": " + utf8(dir / (i.id + ".json"));
            add(i);
        }
    return out;
}
} // namespace nane::team
