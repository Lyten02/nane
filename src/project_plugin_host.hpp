#pragma once
#include "frame_plugin.hpp"
#include "nane_services.h"
#include <filesystem>
#include <memory>

namespace nane {
class ProjectPluginHost final {
public:
    ProjectPluginHost() noexcept;
    ~ProjectPluginHost() noexcept;
    ProjectPluginHost(const ProjectPluginHost&) = delete;
    ProjectPluginHost& operator=(const ProjectPluginHost&) = delete;
    void load(const std::filesystem::path& root, FramePluginServices& services, bool editor);
    [[nodiscard]] NaneServices services() const noexcept;
    void update(float seconds) const noexcept;
    void render(const PluginFrame& frame) const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace nane
