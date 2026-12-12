#pragma once
#include "plugin_manager.hpp"
#include <memory>
#include <optional>

namespace nane::plugins {
struct Reply {
    std::uint64_t token{};
    Json data;
    std::string error;
};

class Panel final {
public:
    Panel();
    ~Panel() noexcept;
    Panel(const Panel&) = delete;
    Panel& operator=(const Panel&) = delete;
    void shutdown() noexcept;
    bool busy() const noexcept { return busy_; }
    void open(Context ctx);
    void submit(Context ctx, Json request, std::uint64_t token);
    std::optional<Reply> poll();
    void draw();
    std::string startup_error;

private:
    struct Worker;
    std::unique_ptr<Worker> worker_;
    Context ctx_;
    Json data_, versions_, confirmation_;
    std::string selected_, registry_id_, message_, operation_, title_;
    std::array<char, 601> url_{};
    std::array<char, 1024> directory_{};
    std::array<char, 140> requested_{};
    bool busy_ = false, show_ = false, adding_ = false, error_ = false;

    void start(Json request, std::uint64_t token = 0);
    void choose(std::string id);
    void version_input(const std::string& url);
    void draw_add();
    void draw_details();
    void confirm(const char* action);
};
} // namespace nane::plugins
