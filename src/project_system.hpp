#pragma once
#include "mesh_shader_mode.hpp"
#include "scene_draw_capacity.hpp"
#include "solar_day.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace nane {

inline constexpr std::string_view project_manifest_filename =
    "project.naneproject.json";
inline constexpr std::string_view project_manifest_format =
    "nane_project";
inline constexpr std::uint32_t project_manifest_version = 1U;

inline constexpr std::string_view project_registry_filename =
    "project_registry.json";
inline constexpr std::string_view project_registry_format =
    "nane_project_registry";
inline constexpr std::uint32_t project_registry_version = 1U;

inline constexpr std::string_view engine_shared_library_filename =
#if defined(_WIN32)
    "nane_engine.dll";
#else
    "libnane_engine.so";
#endif
inline constexpr std::string_view engine_import_library_filename =
#if defined(_WIN32)
    "nane_engine.lib";
#else
    "libnane_engine.so";
#endif
// Engine and project build trees are build/<prefix>{release,debug,asan}.
inline constexpr std::string_view build_tree_prefix =
#if defined(_WIN32)
    "windows-";
#else
    "linux-";
#endif

inline constexpr std::size_t maximum_registered_projects = 1024U;
inline constexpr std::size_t maximum_project_name_bytes = 128U;
inline constexpr std::size_t maximum_project_description_bytes = 1024U;
inline constexpr std::uintmax_t maximum_project_manifest_bytes =
    1U * 1024U * 1024U;
inline constexpr std::uintmax_t maximum_project_registry_bytes =
    8U * 1024U * 1024U;

enum class ProjectTemplateKind : std::uint8_t {
    standard,
    empty,
    cpp_module,
};

[[nodiscard]] std::string_view to_token(ProjectTemplateKind kind) noexcept;
[[nodiscard]] std::optional<ProjectTemplateKind> parse_project_template_kind(
    std::string_view token) noexcept;
[[nodiscard]] const char* project_template_display_name(
    ProjectTemplateKind kind) noexcept;
[[nodiscard]] const char* project_template_description(
    ProjectTemplateKind kind) noexcept;

struct ProjectManifest {
    std::string name{};
    std::string description{};
    std::string template_id{"standard"};
    std::string startup_scene{"scenes/editor_scene.json"};
    std::string executable{};
    std::string icon_path{"icon.ico"};
    std::string game_module{};
    std::string created_utc{};
    bool project_keyboard_shortcuts = false;
    std::string ocean_shader{};
    std::string surface_shader{};
    bool temporal_anti_aliasing = false;
    bool cluster_lod = false;
    MeshShaderMode mesh_shaders = MeshShaderMode::off;
    bool editor_light_preview = false;
    bool editor_snow_preview = false;
    float cluster_error_pixels = 1.F;
    std::uint32_t scene_draw_capacity = default_scene_draw_capacity;
    std::optional<SolarDay> solar_day{};
};

enum class ProjectDiskState : std::uint8_t {
    ready,
    missing_directory,
    missing_manifest,
    invalid_manifest,
    missing_assets,
};

[[nodiscard]] const char* project_disk_state_label(
    ProjectDiskState state) noexcept;

struct ProjectInspection {
    ProjectDiskState state = ProjectDiskState::missing_directory;
    ProjectManifest manifest{};
    std::filesystem::path project_directory{};
    std::filesystem::path assets_directory{};
    std::filesystem::path executable_path{};
    std::filesystem::path engine_dll_path{};
    std::filesystem::path game_module_path{};
    std::filesystem::path cmake_lists_path{};
    std::filesystem::path icon_file_path{};
    std::vector<std::string> scene_relative_paths{};
    bool startup_scene_exists = false;
    bool runtime_bundled = false;
    bool engine_dll_exists = false;
    bool has_cpp_code = false;
    bool game_module_built = false;
    bool icon_exists = false;
    std::string diagnostic{};
};

// Resolves the configuration-matching game module DLL path evaluated in the
// caller's build mode (Debug/ASan check <project>/build/<build_tree_prefix>{debug,asan},
// Release returns inspection.game_module_path in <project>/bin/).
[[nodiscard]] inline std::filesystem::path resolve_project_game_module_path(
    const ProjectInspection& inspection) {
    if (inspection.manifest.game_module.empty() ||
        inspection.game_module_path.empty()) {
        return {};
    }
#if defined(_DEBUG) || defined(__SANITIZE_ADDRESS__)
#if defined(_DEBUG)
    constexpr std::string_view build_dir_suffix = "debug";
#else
    constexpr std::string_view build_dir_suffix = "asan";
#endif
    const std::filesystem::path rel =
        inspection.game_module_path.lexically_relative(
            inspection.project_directory);
    const std::filesystem::path cfg_root = inspection.project_directory / "build" /
        (std::string(build_tree_prefix) + std::string(build_dir_suffix));
    const std::array<std::filesystem::path, 2U> candidates{
        cfg_root / rel,
        cfg_root / "bin" / inspection.game_module_path.filename(),
    };
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
            return candidate;
        }
    }
#endif
    return inspection.game_module_path;
}

struct ProjectRegistryEntry {
    std::string name{};
    std::string description{};
    std::filesystem::path project_directory{};
    std::string template_id{"standard"};
    std::string startup_scene{"scenes/editor_scene.json"};
    std::string last_opened_utc{};
    bool pinned = false;
};

struct CreateProjectOptions {
    std::string name{};
    std::string description{};
    std::filesystem::path parent_directory{};
    std::string folder_name{};
    ProjectTemplateKind template_kind = ProjectTemplateKind::standard;
    bool bundle_runtime = true;
};

struct CreateProjectResult {
    std::filesystem::path project_directory{};
    ProjectManifest manifest{};
    bool runtime_bundled = false;
    std::string bundle_warning{};
};

struct BundleProjectRuntimeResult {
    std::filesystem::path project_directory{};
    std::filesystem::path executable_path{};
    std::filesystem::path engine_dll_path{};
    std::filesystem::path icon_path{};
    std::size_t copied_shaders = 0U;
    bool copied_engine_dll = false;
    bool copied_fsr3_dll = false;
    bool icon_embedded = false;
};

struct CompileProjectModuleResult {
    std::filesystem::path project_directory{};
    std::filesystem::path build_directory{};
    std::filesystem::path module_path{};
    bool built = false;
};

struct ShipProjectResult {
    std::filesystem::path output_directory{};
    std::filesystem::path executable_path{};
    std::size_t cooked_textures = 0U;
};

class ProjectRegistry final {
public:
    [[nodiscard]] bool load_or_initialize(
        const std::filesystem::path& registry_file,
        std::string& error);
    [[nodiscard]] bool save(
        const std::filesystem::path& registry_file,
        std::string& error) const;

    [[nodiscard]] bool register_project_directory(
        const std::filesystem::path& project_directory,
        std::string& error,
        bool mark_opened = false);

    [[nodiscard]] bool upsert_entry(
        ProjectRegistryEntry entry,
        std::string& error);

    [[nodiscard]] bool remove_by_directory(
        const std::filesystem::path& project_directory) noexcept;

    [[nodiscard]] bool set_pinned(
        const std::filesystem::path& project_directory,
        bool pinned) noexcept;

    [[nodiscard]] bool touch_last_opened(
        const std::filesystem::path& project_directory);

    // Scans immediate subdirectories of parent_directory for valid project
    // manifests and registers any discovered projects.
    [[nodiscard]] std::size_t scan_directory(
        const std::filesystem::path& parent_directory,
        std::string& error);

    [[nodiscard]] std::span<const ProjectRegistryEntry> entries() const noexcept {
        return entries_;
    }

    void clear() noexcept {
        entries_.clear();
    }

private:
    std::vector<ProjectRegistryEntry> entries_{};
};

// Converts an arbitrary UTF-8 project name into a clean filesystem slug.
[[nodiscard]] std::string make_project_folder_slug(std::string_view name);

// Validates a relative scene path under <project>/assets (e.g. "scenes/foo.json").
[[nodiscard]] bool valid_project_scene_relative_path(
    std::string_view path) noexcept;

// Returns a default Windows executable filename derived from a project slug/name
// (e.g. "sample_game" -> "sample_game.exe").
[[nodiscard]] std::string default_project_executable_filename(
    std::string_view slug_or_name);

// Validates a project executable filename (single .exe filename, no directories).
[[nodiscard]] bool valid_project_executable_filename(
    std::string_view filename) noexcept;

// Validates a relative .ico path inside <project>/ (e.g. "icon.ico").
[[nodiscard]] bool valid_project_icon_relative_path(
    std::string_view path) noexcept;

// Returns default relative game module DLL path (e.g. "bin/foo_game.dll").
[[nodiscard]] std::string default_project_module_relative_path(
    std::string_view slug_or_name);

// Validates a relative .dll path inside <project>/ (e.g. "bin/foo_game.dll").
[[nodiscard]] bool valid_project_module_relative_path(
    std::string_view path) noexcept;

// Finds nane.exe suitable for packaging into a standalone project,
// preferring an uninstrumented Release build when available.
[[nodiscard]] std::optional<std::filesystem::path>
find_packable_engine_runtime_binary();

// Windows development builds bind to the selected Release, even when an
// explicit executable is given. Only Ship stages an engine in its output.
enum class ProjectRuntimeTarget { development, ship };
[[nodiscard]] bool bundle_project_runtime(
    const std::filesystem::path& project_directory,
    BundleProjectRuntimeResult& output,
    std::string& error,
    const std::filesystem::path& explicit_engine_exe = {},
    ProjectRuntimeTarget target = ProjectRuntimeTarget::development);

// Configures and compiles <project>/CMakeLists.txt into <project>/build/windows-<cfg>
// using native CMake + Ninja + MSVC, producing the project game DLL.
[[nodiscard]] bool compile_project_game_module(
    const std::filesystem::path& project_directory,
    CompileProjectModuleResult& output,
    std::string& error,
    std::string_view build_config = "Release");

// Publishes a new, standalone Windows Release game directory. Copies only
// runtime content, cooks texture payloads, and never overwrites an existing
// destination. Failed exports are removed without touching the source project.
[[nodiscard]] bool ship_project(
    const std::filesystem::path& project_directory,
    const std::filesystem::path& output_directory,
    ShipProjectResult& output,
    std::string& error);

// Converts/validates source_image_or_ico into multi-resolution .ico bytes,
// writes <project>/<manifest.icon_path>, bundles runtime if missing & packable
// binary is found, and updates the project executable's embedded PE icon.
[[nodiscard]] bool set_project_icon(
    const std::filesystem::path& project_directory,
    const std::filesystem::path& source_image_or_ico,
    std::string& error);

// Restores <project>/<manifest.icon_path> to the built-in Default Project Icon
// and re-embeds it into the project executable if present.
[[nodiscard]] bool reset_project_icon_to_default(
    const std::filesystem::path& project_directory,
    std::string& error);

[[nodiscard]] bool save_project_manifest(
    const ProjectManifest& manifest,
    const std::filesystem::path& manifest_file,
    std::string& error);

[[nodiscard]] bool load_project_manifest(
    const std::filesystem::path& manifest_file,
    ProjectManifest& output,
    std::string& error);

[[nodiscard]] ProjectInspection inspect_project_directory(
    const std::filesystem::path& candidate_path);

// Creates a new self-contained project directory with manifest, assets, and
// starter scene/assets according to options.template_kind.
[[nodiscard]] bool create_project_on_disk(
    const CreateProjectOptions& options,
    CreateProjectResult& output,
    std::string& error);

// Writes a default project.naneproject.json inside an existing directory that
// already contains an assets/ folder (creating assets/scenes/editor_scene.json
// if no scene file exists yet).
[[nodiscard]] bool initialize_manifest_for_existing_directory(
    const std::filesystem::path& project_directory,
    std::string_view display_name,
    std::string& error);

[[nodiscard]] std::filesystem::path default_projects_root_directory();

[[nodiscard]] std::filesystem::path default_project_registry_path(
    std::string_view explicit_registry_path = {});

[[nodiscard]] std::optional<std::filesystem::path> find_sibling_executable(
    std::string_view executable_filename);

[[nodiscard]] bool launch_detached_executable(
    const std::filesystem::path& executable_path,
    std::span<const std::string> arguments,
    const std::filesystem::path& working_directory,
    std::string& error);

[[nodiscard]] bool open_directory_in_file_explorer(
    const std::filesystem::path& directory,
    std::string& error);

[[nodiscard]] std::string current_utc_iso8601();

} // namespace nane
