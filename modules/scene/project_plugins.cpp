#include "project_plugins.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace nane::plugins {
using std::runtime_error;
namespace {
constexpr auto max_document = 1024U * 1024U;
struct FileCloser {
    void operator()(HANDLE file) const noexcept { CloseHandle(file); }
};
struct HashCloser {
    void operator()(BCRYPT_HASH_HANDLE hash) const noexcept { BCryptDestroyHash(hash); }
};
} // namespace

std::optional<Version> version(std::string_view text) noexcept {
    Version v{};
    for (size_t i = 0; i < v.size(); ++i) {
        if (text.empty()) return {};
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v.at(i));
        if (ec != std::errc{} || (text.front() == '0' && end != text.data() + 1)) return {};
        text.remove_prefix(static_cast<size_t>(end - text.data()));
        if (i != 2) {
            if (!text.starts_with('.')) return {};
            text.remove_prefix(1);
        }
    }
    if (!text.empty()) return {};
    return v;
}

bool compatible(std::string_view engine, std::string_view requirement) {
    const auto current = version(engine);
    if (!current) throw runtime_error("Unknown engine version. Select a plugin-enabled engine.");
    if (requirement == "*") return true;
    std::istringstream tokens{std::string(requirement)};
    bool found = false, ok = true;
    for (std::string token; tokens >> token;) {
        found = true;
        const auto n = token.find_first_not_of("<>=");
        if (n == std::string::npos) throw runtime_error("Invalid engine constraint: " + token);
        const auto op = token.substr(0, n);
        const auto v = version(std::string_view(token).substr(n));
        if (!v) throw runtime_error("Invalid engine version: " + token);
        if (op.empty() || op == "=")
            ok &= *current == *v;
        else if (op == ">=")
            ok &= *current >= *v;
        else if (op == "<=")
            ok &= *current <= *v;
        else if (op == ">")
            ok &= *current > *v;
        else if (op == "<")
            ok &= *current < *v;
        else
            throw runtime_error("Invalid engine constraint: " + token);
    }
    if (!found) throw runtime_error("Missing engine constraint");
    return ok;
}

void check_id(std::string_view id) {
    if (id.empty() || id.size() > 64 || id.front() < 'a' || id.front() > 'z' ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != id.npos)
        throw runtime_error("Plugin id must start with a lowercase letter and use only a-z, 0-9, - or _");
}

void check_digest(std::string_view value, size_t length) {
    if (value.size() != length || value.find_first_not_of("0123456789abcdef") != value.npos)
        throw runtime_error("Invalid plugin commit or binary hash");
}

fs::path checked_child(const fs::path& root, const fs::path& relative) {
    if (relative.has_root_path()) throw runtime_error("Expected a relative plugin path");
    auto path = root;
    for (const auto& part : relative) {
        if (part == ".." || part == ".") throw runtime_error("Invalid plugin path");
        path /= part;
        const auto attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                throw runtime_error("Cannot inspect plugin path");
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            throw runtime_error("Links and junctions are not allowed in plugin storage");
        }
    }
    return path;
}

Json read_json(const fs::path& file) {
    if (fs::file_size(file) > max_document) throw runtime_error("Plugin document exceeds 1 MiB");
    std::ifstream stream(file, std::ios::binary);
    if (!stream) throw runtime_error("Cannot open plugin document");
    return Json::parse(stream);
}

void write_json(const fs::path& file, const Json& data) {
    const auto bytes = data.dump(2) + '\n';
    if (bytes.size() > max_document) throw runtime_error("Plugin document exceeds 1 MiB");
    auto tmp = file;
    tmp += L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetCurrentThreadId());
    const auto handle = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw runtime_error("Cannot create temporary plugin document");
    std::unique_ptr<void, FileCloser> output(handle);
    DWORD count{};
    const bool ok = WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) &&
                    count == bytes.size() && FlushFileBuffers(handle);
    output.reset();
    if (!ok || !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        throw runtime_error("Cannot replace plugin document");
    }
}

std::string host_version(const fs::path& bin) {
    if (bin.empty() || !fs::is_regular_file(bin / host_name))
        throw runtime_error("Select an engine with project plugin support (missing nane-plugin-host.json)");
    const auto host = read_json(bin / host_name);
    if (host.at("abi") != 1 || !version(host.at("version").get<std::string>()))
        throw runtime_error("Unsupported plugin ABI or engine version");
    return host.at("version").get<std::string>();
}

std::string digest(const fs::path& file) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) throw runtime_error("Missing plugin DLL. Build the plugin first.");
    BCRYPT_HASH_HANDLE raw{};
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &raw, nullptr, 0, nullptr, 0, 0) < 0)
        throw runtime_error("Cannot initialize SHA-256");
    std::unique_ptr<void, HashCloser> hash(raw);
    std::array<unsigned char, 8192> buffer{};
    while (stream.read(reinterpret_cast<char*>(buffer.data()), buffer.size()) || stream.gcount()) {
        if (BCryptHashData(hash.get(), buffer.data(), static_cast<ULONG>(stream.gcount()), 0) < 0)
            throw runtime_error("Cannot hash plugin DLL");
    }
    std::array<unsigned char, 32> output{};
    if (stream.bad() || BCryptFinishHash(hash.get(), output.data(), static_cast<ULONG>(output.size()), 0) < 0)
        throw runtime_error("Cannot verify plugin DLL");
    std::string result;
    constexpr std::string_view hex = "0123456789abcdef";
    for (auto byte : output) {
        result += hex.at(byte >> 4);
        result += hex.at(byte & 15);
    }
    return result;
}

fs::path binary_path(const fs::path& root, const Json& package) {
    const auto hash = package.value("binary", "");
    if (hash.empty()) throw runtime_error("Build the plugin before enabling it");
    check_digest(hash, 64);
    return checked_child(root, fs::path(".nane/plugins/bin") / (hash + ".dll"));
}

ProjectLock read_project(const fs::path& root) {
    if (root.empty()) return {};
    const auto file = checked_child(root, lock_name);
    if (!fs::exists(file)) return {};
    const auto doc = read_json(file);
    if (doc.at("format") != 1 || !doc.at("packages").is_object() || doc.at("packages").size() > max_packages)
        throw runtime_error("Invalid project plugin lock");
    const auto& packages = doc.at("packages");
    // Old nonempty locks describe the entire selection, possibly including
    // replacement services. Do not silently activate competing providers.
    auto standard = doc.value("standard", packages.empty() ? Json::object() : Json{{"*", false}});
    if (!standard.is_object() || standard.size() > max_packages + 1)
        throw runtime_error("Invalid standard plugin settings");
    for (const auto& [id, enabled] : standard.items()) {
        if (id != "*") check_id(id);
        if (!enabled.is_boolean()) throw runtime_error("Expected a boolean for standard plugin " + id);
    }
    for (const auto& [id, p] : packages.items()) {
        check_id(id);
        if (p.contains("standard")) throw runtime_error(id + ": reserved package field");
        if (!version(p.at("version").get<std::string>()) || !p.at("engine").is_string() ||
            !p.at("dependencies").is_array() || !p.at("enabled").is_boolean() || !p.at("direct").is_boolean())
            throw runtime_error(id + ": invalid package");
        if (p.contains("commit")) {
            check_digest(p.at("commit").get<std::string>(), 40);
            if (!p.at("ref").is_string() || !p.at("url").is_string())
                throw runtime_error(id + ": invalid Git source");
        } else if (p.contains("ref") || p.contains("url")) {
            throw runtime_error(id + ": missing Git commit");
        }
        if (p.contains("binary")) check_digest(p.at("binary").get<std::string>(), 64);
    }
    order(packages);
    return {packages, std::move(standard)};
}

Json read_lock(const fs::path& root) {
    return read_project(root).packages;
}

fs::path standard_binary(const fs::path& bin, const std::string& id) {
    check_id(id);
    return checked_child(bin, fs::path("plugins") / id / ("nane_" + id + ".dll"));
}

Json resolve(const ProjectLock& project, const fs::path& bin) {
    auto packages = project.packages;
    if (bin.empty()) return packages;
    const auto file = checked_child(bin, standard_catalog);
    if (!fs::is_regular_file(file)) return packages;
    const auto doc = read_json(file);
    const auto& catalog = doc.at("packages");
    if (doc.at("format") != 1 || !catalog.is_object() || catalog.size() > max_packages)
        throw runtime_error("Invalid standard plugin catalog");

    // A project pin takes precedence, even when disabled. Only supplement it
    // with compatible defaults. A default must never activate local code.
    const auto local = active(packages);
    std::set<std::string> running(local.begin(), local.end());
    const bool defaults = project.standard.value("*", true);
    std::set<std::string> visited;
    const auto include = [&](auto&& self, const std::string& id) -> void {
        if (packages.contains(id) || !catalog.contains(id) || !visited.insert(id).second) return;
        if (!fs::is_regular_file(standard_binary(bin, id))) return;
        const auto& spec = catalog.at(id);
        check_digest(spec.at("binary").get_ref<const std::string&>(), 64);
        if (!version(spec.at("version").get_ref<const std::string&>()) || !spec.at("engine").is_string() ||
            !spec.at("dependencies").is_array())
            throw runtime_error(id + ": invalid standard plugin");
        bool enabled = project.standard.value(id, defaults);
        for (const auto& dep : spec.at("dependencies")) {
            const auto& name = dep.at("id").get_ref<const std::string&>();
            self(self, name);
            if (!packages.contains(name) || packages.at(name).at("version") != dep.at("version")) return;
            enabled = enabled && running.contains(name);
        }
        packages[id] = Json{{"standard", true}, {"direct", true}, {"enabled", enabled},
                            {"development", spec.value("development", false)},
                            {"name", spec.value("name", id)}, {"version", spec.at("version")},
                            {"engine", spec.at("engine")}, {"binary", spec.at("binary")},
                            {"dependencies", spec.at("dependencies")}};
        if (enabled) running.insert(id);
    };
    for (auto it = catalog.begin(); it != catalog.end(); ++it) include(include, it.key());
    return packages;
}

std::vector<std::string> order(const Json& packages, const std::optional<std::vector<std::string>>& roots) {
    std::vector<std::string> result;
    std::set<std::string> visiting, done;
    const auto visit = [&](auto&& self, const std::string& id) -> void {
        if (done.contains(id)) return;
        if (!visiting.insert(id).second) throw runtime_error("Plugin dependency cycle at " + id);
        if (!packages.contains(id)) throw runtime_error("Missing plugin: " + id);
        for (const auto& dep : packages.at(id).at("dependencies")) {
            const auto name = dep.at("id").get<std::string>();
            self(self, name);
            const auto& target = packages.at(name);
            if (target.at("version") != dep.at("version") ||
                (dep.contains("url") && target.at("url") != dep.at("url")))
                throw runtime_error(id + " requires " + name + " " + dep.at("version").get<std::string>() +
                                    " from its declared repository, installed " +
                                    target.at("version").get<std::string>());
        }
        visiting.erase(id);
        done.insert(id);
        result.push_back(id);
    };
    if (roots) {
        for (const auto& id : *roots)
            visit(visit, id);
    } else {
        for (auto it = packages.begin(); it != packages.end(); ++it)
            visit(visit, it.key());
    }
    return result;
}

std::vector<std::string> active(const Json& packages) {
    std::vector<std::string> roots;
    for (const auto& [id, p] : packages.items())
        if (p.at("enabled") == true) roots.push_back(id);
    return order(packages, roots);
}

void check_engine(const Json& packages, const std::vector<std::string>& ids, std::string_view engine) {
    for (const auto& id : ids) {
        const auto requirement = packages.at(id).at("engine").get<std::string>();
        if (!compatible(engine, requirement))
            throw runtime_error(id + " requires nane " + requirement + ", selected " + std::string(engine));
    }
}

void ship(const fs::path& root, const fs::path& destination, const fs::path& bin) {
    const auto project = read_project(root);
    const auto packages = resolve(project, bin);
    const auto ids = active(packages);
    if (ids.empty() && packages.empty() && project.standard.empty()) return;
    if (!ids.empty()) check_engine(packages, ids, host_version(bin));
    Json shipped = Json::object();
    Json standard{{"*", false}};
    for (const auto& id : ids) {
        auto p = packages.at(id);
        if (p.value("standard", false)) {
            if (p.value("development", false)) continue;
            // The runtime bundler stages these from the selected Release bin.
            standard[id] = true;
            continue;
        }
        const auto src = binary_path(root, p);
        const auto dst = binary_path(destination, p);
        fs::create_directories(dst.parent_path());
        fs::copy_file(src, dst);
        if (digest(dst) != p.at("binary").get_ref<const std::string&>())
            throw runtime_error(id + ": plugin DLL checksum mismatch");
        for (auto key : {"url", "commit", "ref"})
            p.erase(key);
        for (auto& dep : p.at("dependencies"))
            dep.erase("url");
        shipped[id] = std::move(p);
    }
    write_json(destination / lock_name, Json{{"format", 1}, {"packages", std::move(shipped)}, {"standard", standard}});
}
} // namespace nane::plugins
