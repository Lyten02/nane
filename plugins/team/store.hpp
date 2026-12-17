#pragma once
#include <nlohmann/json.hpp>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace nane::team {
using Json = nlohmann::json;
namespace fs = std::filesystem;
std::string utf8(const fs::path& path);
std::string uid();
bool valid_uid(std::string_view text) noexcept;
void require(bool success, const char* error);
struct Column {
    std::string id, name, description;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(Column, id, name, description)
    bool operator==(const Column&) const = default;
};
struct Stroke {
    std::uint32_t color{};
    float width{};
    std::vector<std::array<float, 2>> points;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(Stroke, color, width, points)
    bool operator==(const Stroke&) const = default;
};
struct Item {
    int format = 1;
    std::string id, type, title, text, assignee, status, source, updated;
    Json context = Json::object();
    std::vector<std::string> images;
    std::string background;
    std::vector<Stroke> strokes;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(Item, format, id, type, title, text, assignee, status, source, updated, context,
                                   images, background, strokes)
    bool operator==(const Item&) const = default;
};
struct Store {
    explicit Store(const fs::path& root);
    fs::path dir;
    std::vector<Column> columns;
    std::vector<Item> items;
    unsigned invalid{};
    std::size_t total_bytes{};
    std::string pending_preview;
    void refresh();
    const Item* find(std::string_view id) const noexcept;
    const Column* column(std::string_view id) const noexcept;
    void set_columns(std::vector<Column> next);
    void save(Item& item);
    Item canvas_asset(std::string_view path) const;
    void erase(const Item& item);
    Item promote(const Item& source, const std::string& status);
    fs::path image(const std::string& name) const;
    std::string attach(std::span<const unsigned char> bytes);
    Json inspect(const Item& item) const;
    std::string handoff(const Item& item) const;
};
int command(const wchar_t* root, int argc, const wchar_t* const* argv) noexcept;
} // namespace nane::team
