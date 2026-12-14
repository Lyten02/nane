#pragma once
#include <nlohmann/json.hpp>
#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nane::plugins {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Version = std::array<unsigned, 3>;
inline constexpr auto lock_name = "nane.plugins.json";
inline constexpr auto host_name = "nane-plugin-host.json";
inline constexpr size_t max_packages = 128;

std::optional<Version> version(std::string_view text) noexcept;
bool compatible(std::string_view engine, std::string_view requirement);
void check_id(std::string_view id);
void check_digest(std::string_view value, size_t length);
Json read_json(const fs::path& file);
void write_json(const fs::path& file, const Json& data);
std::string host_version(const fs::path& bin);
std::string digest(const fs::path& file);
fs::path binary_path(const fs::path& root, const Json& package);
fs::path checked_child(const fs::path& root, const fs::path& relative);
struct ProjectLock {
    Json packages = Json::object(); // Only project-owned DLLs and Git pins.
    Json standard = Json::object(); // Per-ID overrides, "*" selects the default.
};
ProjectLock read_project(const fs::path& root);
Json read_lock(const fs::path& root);
inline constexpr auto standard_catalog = "plugins/standard.json";
fs::path standard_binary(const fs::path& bin, const std::string& id);
Json resolve(const ProjectLock& project, const fs::path& bin);
// Returns dependency-first order. Empty roots are allowed. An absent filter
// visits all installed packages, including disabled ones.
std::vector<std::string> order(const Json& packages,
                               const std::optional<std::vector<std::string>>& roots = std::nullopt);
std::vector<std::string> active(const Json& packages);
void check_engine(const Json& packages, const std::vector<std::string>& ids, std::string_view engine);
void ship(const fs::path& root, const fs::path& destination, const fs::path& bin);
} // namespace nane::plugins
