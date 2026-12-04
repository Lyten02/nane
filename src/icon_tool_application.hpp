#pragma once

#include "gui_window.hpp"
#include "editor_ui_kit.hpp"
#include "icon_system.hpp"
#include "project_system.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nane {

struct IconToolCliOptions {
    bool show_help = false;
    bool cli_export_builtins = false;
    bool cli_convert = false;
    bool cli_apply_exe = false;
    bool reset_default = false;
    bool bundle_runtime = false;

    std::string registry_path{};
    std::string project_dir{};
    std::string exe_path{};
    std::string icon_path{};
    std::string output_path{};

    std::uint32_t width = 1240U;
    std::uint32_t height = 780U;
    bool validation = NANE_VALIDATION_DEFAULT != 0;
    PresentPreference preferred_present_mode = PresentPreference::immediate;
    std::uint32_t smoke_frames = 0U;
};

struct IconToolWindowDeleter {
    void operator()(SDL_Window* window) const noexcept;
};

class IconToolApplication final {
public:
    IconToolApplication() = default;
    ~IconToolApplication() noexcept;

    IconToolApplication(const IconToolApplication&) = delete;
    IconToolApplication& operator=(const IconToolApplication&) = delete;

    [[nodiscard]] int run(int argc, char** argv);

private:
    enum class BrowserTarget : std::uint8_t {
        none,
        project_folder,
        icon_file,
    };

    struct RegisteredItem {
        ProjectRegistryEntry entry{};
        ProjectInspection inspection{};
        std::string directory_utf8{};
    };

    [[nodiscard]] bool parse_cli(
        int argc,
        char** argv,
        IconToolCliOptions& out,
        std::string& error) const;
    [[nodiscard]] int run_cli_action(const IconToolCliOptions& options) const;

    void initialize_gui(const IconToolCliOptions& options);
    void handle_swapchain_resize();
    void main_loop();
    void process_event(const SDL_Event& event);
    void sync_gpu_previews();
    void draw_frame();
    void shutdown() noexcept;

    void reload_registry();
    void select_project_directory(const std::filesystem::path& project_dir);
    void refresh_target_inspection();
    void queue_candidate_from_file(const std::filesystem::path& file_path);
    void queue_candidate_from_builtin(BuiltinIconKind kind, const char* label);

    void apply_candidate_to_project();
    void reset_target_to_default_icon();
    void bundle_target_project_runtime();
    void launch_target_game();

    void open_browser_modal(
        BrowserTarget target,
        const std::filesystem::path& initial_dir);
    void navigate_browser(const std::filesystem::path& directory);

    void build_ui();
    void build_header_bar();
    void build_left_panel();
    void build_right_panel();
    void build_browser_modal();

    IconToolCliOptions options_{};
    std::filesystem::path registry_file_path_{};
    ProjectRegistry registry_{};
    std::vector<RegisteredItem> projects_{};
    std::optional<std::size_t> selected_project_index_{};

    std::filesystem::path target_project_dir_{};
    ProjectInspection target_inspection_{};
    std::uint32_t target_pe_icon_frames_ = 0U;
    std::string target_pe_diagnostic_{};
    std::array<char, 512U> target_project_buffer_{};
    std::array<char, 512U> candidate_icon_buffer_{};

    std::unique_ptr<SDL_Window, IconToolWindowDeleter> window_{};
    GuiWindow surface_{};
    std::uint32_t rendered_frames_ = 0U;
    bool resize_requested_ = false;
    bool running_ = false;
    bool sdl_initialized_ = false;
    bool gui_initialized_ = false;

    EditorUiKit ui_kit_{};

    RenderPreview current_preview_{};
    RenderPreview candidate_preview_{};
    std::vector<RenderPreview> retired_previews_{};
    IconRgbaImage pending_current_rgba_{};
    IconRgbaImage pending_candidate_rgba_{};
    bool current_preview_dirty_ = false;
    bool candidate_preview_dirty_ = false;
    std::string candidate_source_label_{};
    std::optional<BuiltinIconKind> candidate_builtin_{};

    std::string status_message_{};
    EditorTone status_tone_ = EditorTone::neutral;

    // Built-in directory and icon file browser modal.
    bool open_browser_requested_ = false;
    BrowserTarget browser_target_ = BrowserTarget::none;
    std::filesystem::path browser_current_dir_{};
    std::string browser_current_utf8_{};
    std::vector<std::filesystem::path> browser_drives_{};
    std::vector<std::filesystem::path> browser_subdirs_{};
    std::vector<std::filesystem::path> browser_files_{};
    std::string browser_error_{};
};

} // namespace nane
