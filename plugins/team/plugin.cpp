#define NANE_PLUGIN_IMPLEMENTATION
#include "team.hpp"
#include "store.hpp"
#include <iostream>

namespace nane::team {
Session create(const wchar_t*) noexcept;
void draw(Panel&, Frame&) noexcept;
bool flush(Panel&) noexcept;
std::span<const Pin> pins(Panel&) noexcept;

int command(const wchar_t* root, int argc, const wchar_t* const* argv) noexcept try {
    Store store(root);
    store.refresh();
    const auto arg = [&](int i) {
        require(i < argc, "Missing argument");
        const std::u8string bytes = fs::path(argv[i]).u8string();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    const auto op = arg(0);
    Json result;
    if (op == "--list") {
        result = {{"columns", store.columns}, {"skipped", store.invalid}, {"items", Json::array()}};
        for (const auto& i : store.items)
            result["items"].push_back({{"id", i.id},
                                       {"type", i.type},
                                       {"title", i.title},
                                       {"status", i.status},
                                       {"assignee", i.assignee},
                                       {"source", i.source}});
    } else if (op == "--add-column") {
        auto columns = store.columns;
        columns.push_back({uid(), arg(1), arg(2)});
        store.set_columns(std::move(columns));
        result = store.columns.back();
    } else if (op == "--task") {
        Item item;
        item.id = uid();
        item.type = "task";
        item.title = arg(1);
        item.status = argc > 2 ? arg(2) : store.columns.front().id;
        store.save(item);
        result = store.inspect(item);
    } else {
        const auto* found = store.find(arg(1));
        require(found, "UID not found in this project");
        auto item = *found;
        if (op == "--promote") {
            item = store.promote(item, argc > 2 ? arg(2) : store.columns.front().id);
        } else if (op == "--move" || op == "--assign") {
            require(item.type == "task", "Select a task UID");
            (op == "--move" ? item.status : item.assignee) = arg(2);
            store.save(item);
        } else
            require(op == "--get", "Unknown board command");
        result = store.inspect(item);
    }
    std::cout << result.dump(2) << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Team: " << e.what() << '\n';
    return 1;
}
} // namespace nane::team
extern "C" const NanePluginV2* nane_plugin_v2() {
    using namespace nane::team;
    static constexpr Service api{IMGUI_VERSION_NUM, create, draw, flush, command, pins};
    static constexpr NaneService table{"nane.team", 1, sizeof(api), &api};
    static constexpr NanePluginV2 plugin{sizeof(NanePluginV2), "team", PLUGIN_VERSION, 1, &table};
    return &plugin;
}
