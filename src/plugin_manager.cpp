#include "plugin_manager.hpp"
#include "project_system.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace nane::plugins {
namespace {
using std::runtime_error;

std::string utf8(const fs::path& path) {
    const auto u8 = path.generic_u8string();
    return {u8.begin(), u8.end()};
}

struct CloseLock {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
struct Properties {
    SDL_PropertiesID id = SDL_CreateProperties();
    Properties() = default;
    Properties(const Properties&) = delete;
    Properties& operator=(const Properties&) = delete;
    ~Properties() noexcept {
        if (id) SDL_DestroyProperties(id);
    }
};

// Never interpolate user input into a shell. Capture diagnostics here so child
// output cannot be mistaken for JSON-RPC messages on the editor's stdout.
std::string run(const std::vector<std::string>& args) {
    Properties props;
    std::unique_ptr<SDL_Environment, decltype(&SDL_DestroyEnvironment)> env(SDL_CreateEnvironment(true),
                                                                            SDL_DestroyEnvironment);
    std::vector<const char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args)
        argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    if (!props.id || !env || !SDL_SetEnvironmentVariable(env.get(), "GIT_TERMINAL_PROMPT", "0", true) ||
        !SDL_SetEnvironmentVariable(env.get(), "GCM_INTERACTIVE", "Never", true) ||
        !SDL_SetPointerProperty(props.id, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env.get()) ||
        !SDL_SetPointerProperty(props.id, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, static_cast<void*>(argv.data())) ||
        !SDL_SetBooleanProperty(props.id, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true) ||
        !SDL_SetNumberProperty(props.id, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP) ||
        !SDL_SetBooleanProperty(props.id, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true))
        throw runtime_error(SDL_GetError());
    std::unique_ptr<SDL_Process, decltype(&SDL_DestroyProcess)> child(SDL_CreateProcessWithProperties(props.id),
                                                                      SDL_DestroyProcess);
    if (!child) throw runtime_error("Cannot launch " + args.front() + ": " + SDL_GetError());
    auto* stream = SDL_GetProcessOutput(child.get());
    std::array<char, 8192> buffer{};
    std::string result;
    const auto deadline = std::chrono::steady_clock::now() +
                          (args.front() == "git" ? std::chrono::seconds(90) : std::chrono::seconds(600));
    bool finished = false;
    try {
        while (true) {
            if (!stream || std::chrono::steady_clock::now() > deadline)
                throw runtime_error(args.front() + " timed out or lost its output stream");
            const auto count = SDL_ReadIO(stream, buffer.data(), buffer.size());
            if (count) {
                if (result.size() + count > 4U * 1024U * 1024U)
                    throw runtime_error(args.front() + " exceeded 4 MiB output");
                result.append(buffer.data(), count);
            } else if (finished) {
                break;
            } else if (SDL_WaitProcess(child.get(), false, nullptr)) {
                finished = true; // drain the last writes after exit
            } else {
                SDL_Delay(10);
            }
        }
    } catch (...) {
        if (!finished && SDL_KillProcess(child.get(), true)) SDL_WaitProcess(child.get(), true, nullptr);
        throw;
    }
    while (!result.empty() && (result.back() == '\r' || result.back() == '\n'))
        result.pop_back();
    // SDL's background flag avoids a console window but masks the exit code.
    // SDL retains its process handle (and thus the PID) until child is destroyed.
    const auto pid = SDL_GetNumberProperty(SDL_GetProcessProperties(child.get()), SDL_PROP_PROCESS_PID_NUMBER, 0);
    std::unique_ptr<void, CloseLock> process(
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)));
    DWORD code = 0;
    if (!process || !GetExitCodeProcess(process.get(), &code))
        throw runtime_error("Cannot read exit code for " + args.front());
    if (code)
        throw runtime_error(args.front() +
                            " failed: " + result.substr(result.size() > 4096 ? result.size() - 4096 : 0));
    return result;
}

std::string git(const fs::path& src, std::initializer_list<std::string> args) {
    std::vector<std::string> command{
        "git", "-c", "core.hooksPath=NUL", "-c", "core.fsmonitor=false", "-c", "advice.detachedHead=false"};
    if (!src.empty()) command.insert(command.end(), {"-C", utf8(src)});
    command.insert(command.end(), args);
    return run(command);
}

std::string repository(std::string url) {
    if (url.ends_with('/')) url.pop_back();
    if (url.starts_with("https://github.com/") && url.ends_with(".git")) url.resize(url.size() - 4);
    const auto slash = url.find('/', 8);
    if (!url.starts_with("https://") || url.size() > 600 || slash == url.npos || slash == 8 ||
        slash + 1 >= url.size() || url.find("..") != url.npos ||
        url.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._/", 8) != url.npos)
        throw runtime_error("Use an HTTPS Git URL without credentials, query or fragment");
    return url;
}

using Tags = std::map<Version, std::string, std::greater<>>;
Tags tags(const std::string& url) {
    Tags result;
    std::istringstream input(git({}, {"ls-remote", "--tags", "--refs", "--", url}));
    for (std::string line; std::getline(input, line);) {
        constexpr std::string_view prefix = "\trefs/tags/";
        const auto pos = line.find(prefix);
        if (pos == line.npos) continue;
        auto name = line.substr(pos + prefix.size());
        if (name.ends_with('\r')) name.pop_back();
        const auto v = version(std::string_view(name).substr(name.starts_with('v') ? 1 : 0));
        if (v) result.try_emplace(*v, name);
    }
    return result;
}

std::string select_ref(const std::string& url, std::string requested) {
    if (requested.starts_with("branch:")) {
        const auto branch = requested.substr(7);
        if (branch.empty() || branch.size() > 128 || branch.starts_with('-') || branch.find("..") != branch.npos ||
            branch.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._/") !=
                branch.npos)
            throw runtime_error("Invalid branch name");
        return "refs/heads/" + branch;
    }
    if (requested.starts_with('v')) requested.erase(0, 1);
    const auto remote = tags(url);
    if (remote.empty()) throw runtime_error("No stable x.y.z tags. Specify branch:main or another branch.");
    if (requested.empty() || requested == "latest") return "refs/tags/" + remote.begin()->second;
    const auto v = version(requested);
    if (!v || !remote.contains(*v)) throw runtime_error("Version not found: " + requested);
    return "refs/tags/" + remote.at(*v);
}

fs::path source(const fs::path& root, const std::string& commit) {
    check_digest(commit, 40);
    return checked_child(root, fs::path(".nane/plugins/src") / commit);
}

void verify_source(const fs::path& src, const std::string& commit) {
    if (!fs::is_directory(checked_child(src, ".git")) || git(src, {"rev-parse", "HEAD"}) != commit ||
        !git(src, {"status", "--porcelain", "--untracked-files=all", "--ignored"}).empty())
        throw runtime_error("Plugin source is missing or modified. Restore the locked checkout: " + utf8(src));
}

struct Checkout {
    fs::path path;
    bool owned = false;
    explicit Checkout(const fs::path& base)
        : path(base / ("fetch-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()))) {
        fs::create_directories(base);
        owned = fs::create_directory(path);
        if (!owned) throw runtime_error("Cannot reserve plugin checkout");
    }
    Checkout(const Checkout&) = delete;
    Checkout& operator=(const Checkout&) = delete;
    ~Checkout() noexcept {
        if (owned) {
            try {
                std::error_code ec;
                fs::remove_all(path, ec);
            } catch (const std::exception&) {
                // Filesystem traversal can fail to allocate during unwinding.
                return;
            }
        }
    }
};

std::string fetch(const fs::path& root, const std::string& url, const std::string& ref) {
    Checkout stage(checked_child(root, ".nane/plugins/src"));
    git({}, {"init", "-q", utf8(stage.path)});
    git(stage.path, {"fetch", "-q", "--no-tags", "--depth=1", "--", url, ref});
    git(stage.path, {"checkout", "-q", "--detach", "FETCH_HEAD"});
    const auto commit = git(stage.path, {"rev-parse", "HEAD"});
    const auto dst = source(root, commit);
    if (!fs::exists(dst)) {
        write_json(stage.path / ".git/nane-managed", commit);
        fs::rename(stage.path, dst);
        stage.owned = false;
    } else {
        verify_source(dst, commit);
    }
    return commit;
}

Json manifest(const fs::path& src) {
    const auto file = checked_child(src, "nane.plugin.json");
    if (!fs::is_regular_file(file) || !fs::is_regular_file(checked_child(src, "CMakeLists.txt")))
        throw runtime_error("Expected nane.plugin.json and CMakeLists.txt at the repository root");
    auto m = read_json(file);
    check_id(m.at("id").get<std::string>());
    if (!version(m.at("version").get<std::string>())) throw runtime_error("Plugin version must be x.y.z");
    if (!m.contains("engine")) m["engine"] = "*";
    if (!m.contains("dependencies")) m["dependencies"] = Json::array();
    if (!m.at("dependencies").is_array() || m.at("dependencies").size() > max_packages)
        throw runtime_error("Invalid dependencies array");
    std::set<std::string> seen;
    for (auto& dep : m.at("dependencies")) {
        const auto id = dep.at("id").get<std::string>();
        check_id(id);
        if (!seen.insert(id).second || !version(dep.at("version").get<std::string>()))
            throw runtime_error("Duplicate dependency or invalid version for " + id);
        dep =
            Json{{"id", id}, {"url", repository(dep.at("url").get<std::string>())}, {"version", dep.at("version")}};
    }
    return m;
}

class Resolver {
    const Context& ctx_;
    const std::string& engine_;
    Json& packages_;
    std::set<std::string> touched_;

public:
    Resolver(const Context& ctx, const std::string& engine, Json& packages)
        : ctx_(ctx), engine_(engine), packages_(packages) {}

    std::string install(const std::string& url, const std::string& request, const std::string& expected,
                        bool direct, bool pull = false) {
        const auto ref = select_ref(url, request);
        const auto commit = fetch(ctx_.root, url, ref);
        const auto m = manifest(source(ctx_.root, commit));
        const auto id = m.at("id").get<std::string>();
        const auto v = m.at("version").get<std::string>();
        if (!expected.empty() && id != expected) throw runtime_error("Expected " + expected + ", received " + id);
        if (ref.starts_with("refs/tags/") && ref != "refs/tags/" + v && ref != "refs/tags/v" + v)
            throw runtime_error(id + ": Git tag and manifest version disagree");
        if (!touched_.insert(id).second) throw runtime_error("Conflicting dependency versions for " + id);
        const bool exists = packages_.contains(id);
        if (!exists && packages_.size() >= max_packages) throw runtime_error("Plugin limit reached");
        if (exists && packages_.at(id).at("url").get_ref<const std::string&>() != url)
            throw runtime_error(id + ": repository conflict");
        if (exists && !direct && packages_.at(id).at("direct") == true)
            throw runtime_error(id + " is explicitly pinned to " +
                                packages_.at(id).at("version").get<std::string>() + ", required " + v);
        if (exists && packages_.at(id).at("commit").get_ref<const std::string&>() != commit &&
            ref.starts_with("refs/tags/") && packages_.at(id).at("ref").get_ref<const std::string&>() == ref)
            throw runtime_error(id + ": tag moved since installation. Refusing to replace the locked commit.");
        if (exists && !pull && direct && expected.empty() && packages_.at(id).at("direct") == true)
            throw runtime_error(id + " is already installed. Use Update or Change version.");
        auto& package = packages_[id];
        if (!exists || package.at("commit").get_ref<const std::string&>() != commit) {
            package = Json{{"url", url},
                           {"ref", ref},
                           {"version", v},
                           {"commit", commit},
                           {"engine", m.at("engine")},
                           {"dependencies", m.at("dependencies")},
                           {"direct", direct},
                           {"enabled", false}};
        } else {
            package["ref"] = ref;
            if (direct) package["direct"] = true;
        }
        check_engine(packages_, {id}, engine_);
        for (const auto& dep : m.at("dependencies")) {
            const auto name = dep.at("id").get<std::string>();
            if (packages_.contains(name) && packages_.at(name).at("version") == dep.at("version")) continue;
            install(dep.at("url").get<std::string>(), dep.at("version").get<std::string>(), name, false);
        }
        return id;
    }
};

void prune(Json& packages) {
    std::vector<std::string> roots;
    for (const auto& [id, p] : packages.items())
        if (p.at("direct") == true) roots.push_back(id);
    const auto live = order(packages, roots);
    for (auto it = packages.begin(); it != packages.end();) {
        if (std::ranges::find(live, it.key()) == live.end())
            it = packages.erase(it);
        else
            ++it;
    }
}

void build(const Context& ctx, const std::string& engine, const std::string& id, Json& packages, bool clean) {
    auto& p = packages.at(id);
    const auto commit = p.at("commit").get<std::string>();
    const auto src = source(ctx.root, commit);
    verify_source(src, commit);
    const auto m = manifest(src);
    if (m.at("id").get_ref<const std::string&>() != id || m.at("version") != p.at("version") ||
        m.at("engine") != p.at("engine") || m.at("dependencies") != p.at("dependencies"))
        throw runtime_error(id + ": checkout differs from lock");
    const auto work = checked_child(ctx.root, fs::path(".nane/plugins/build") / commit);
    if (fs::create_directories(work)) write_json(work / ".nane-managed", commit);
    std::vector<std::string> config{"cmake",
                                    "-S",
                                    utf8(src),
                                    "-B",
                                    utf8(work),
                                    "-G",
                                    "Visual Studio 17 2022",
                                    "-A",
                                    "x64",
                                    "-DNANE_PLUGIN_SDK=" + utf8(ctx.bin),
                                    "-DNANE_ENGINE_VERSION=" + engine};
    for (const auto& dep : p.at("dependencies")) {
        const auto name = dep.at("id").get<std::string>();
        const auto& target = packages.at(name);
        const auto prefix = "-DNANE_DEP_" + name;
        config.push_back(prefix + "_DIR=" + utf8(source(ctx.root, target.at("commit").get<std::string>())));
        config.push_back(prefix + "_DLL=" + utf8(binary_path(ctx.root, target)));
    }
    run(config);
    std::vector<std::string> command{"cmake",   "--build",  utf8(work),   "--config",
                                     "Release", "--target", "nane_plugin"};
    if (clean) command.emplace_back("--clean-first");
    run(command);
    const auto dll = checked_child(work, "Release/nane_plugin.dll");
    p["binary"] = digest(dll);
    const auto output = binary_path(ctx.root, p);
    fs::create_directories(output.parent_path());
    if (!fs::exists(output)) fs::copy_file(dll, output);
    if (digest(output) != p.at("binary").get_ref<const std::string&>())
        throw runtime_error(id + ": DLL checksum mismatch");
}

// Only reclaim manager-owned clean checkouts and generated builds. A modified
// tree, a junction or a DLL still in use is left intact.
void retire(const fs::path& root, const Json& keep) noexcept {
    try {
        std::set<std::string> commits, binaries;
        for (const auto& [name, p] : keep.items()) {
            if (p.contains("commit")) commits.insert(p.at("commit").get<std::string>());
            if (p.contains("binary")) binaries.insert(p.at("binary").get<std::string>());
        }
        for (const auto& kind : {"src", "build", "bin"}) {
            const auto dir = checked_child(root, fs::path(".nane/plugins") / kind);
            if (!fs::is_directory(dir)) continue;
            for (const auto& entry : fs::directory_iterator(dir)) {
                try {
                    const auto name = utf8(entry.path().filename());
                    if (name.ends_with(".dll") && dir.filename() == "bin") {
                        const auto hash = name.substr(0, name.size() - 4);
                        check_digest(hash, 64);
                        if (!binaries.contains(hash) && digest(checked_child(dir, name)) == hash)
                            fs::remove(entry.path());
                        continue;
                    }
                    if (commits.contains(name) || dir.filename() == "bin") continue;
                    check_digest(name, 40);
                    const auto path = checked_child(dir, name);
                    const bool checkout = dir.filename() == "src";
                    if (read_json(checked_child(path, checkout ? ".git/nane-managed" : ".nane-managed"))
                            .get<std::string>() != name)
                        continue;
                    if (checkout) verify_source(path, name);
                    for (const auto& item : fs::recursive_directory_iterator(path)) {
                        if (GetFileAttributesW(item.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
                            throw runtime_error("Linked plugin data");
                    }
                    fs::remove_all(path);
                } catch (const std::exception&) {
                    // Unknown or locked data is never forcibly removed.
                    continue;
                }
            }
        }
    } catch (const std::exception&) {
        // Cleanup must not roll back a committed lock.
        return;
    }
}
struct Cleanup {
    const fs::path& root;
    const Json& previous;
    const Json& next;
    bool committed = false;
    ~Cleanup() noexcept { retire(root, committed ? next : previous); }
};
} // namespace

fs::path registry_path() {
    std::wstring value(32768, L'\0');
    auto size = GetEnvironmentVariableW(L"NANE_LAUNCHER_HOME", value.data(), static_cast<DWORD>(value.size()));
    if (size && size < value.size()) return fs::path(value.substr(0, size)) / "plugins.json";
    size = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), static_cast<DWORD>(value.size()));
    if (!size || size >= value.size()) throw runtime_error("Cannot locate Nane launcher data");
    return fs::path(value.substr(0, size)) / "nane/launcher/plugins.json";
}

Json manage(const Context& ctx, const Json& request) {
    if (!request.is_object()) throw runtime_error("Expected an object");
    for (auto it = request.begin(); it != request.end(); ++it) {
        const auto& key = it.key();
        if (key != "action" && key != "id" && key != "url" && key != "version" && key != "trust" && key != "directory")
            throw runtime_error("Unknown plugin argument: " + key);
    }
    const auto action = request.at("action").get<std::string>();
    auto id = request.value("id", "");
    if (!id.empty()) check_id(id);
    auto url = request.value("url", "");
    const auto requested = request.value("version", "");
    if (ctx.root.empty() || !fs::is_regular_file(ctx.root / project_manifest_filename) ||
        read_json(ctx.root / project_manifest_filename).value("format", "") != project_manifest_format)
        throw runtime_error("Open a Nane project first");
    const auto registry = registry_path();
    auto catalog = fs::is_regular_file(registry) ? read_json(registry) : Json::object();
    if (!catalog.is_object()) throw runtime_error("Invalid plugin registry");
    for (const auto& [key, entry] : catalog.items()) {
        check_id(key);
        repository(entry.at("url").get<std::string>());
        if (!entry.at("name").is_string()) throw runtime_error("Invalid plugin name");
    }
    if ((action == "add" || action == "versions") && url.empty()) {
        if (!catalog.contains(id)) throw runtime_error("Select a registry plugin or specify url");
        url = catalog.at(id).at("url").get<std::string>();
    }
    if (action == "versions") {
        auto versions = Json::array();
        for (const auto& [v, tag] : tags(repository(url)))
            versions.push_back(tag);
        return Json{{"versions", versions}, {"url", url}};
    }
    const bool edit = action != "list";
    std::unique_ptr<void, CloseLock> guard;
    if (edit) {
        const auto lock = checked_child(ctx.root, ".nane/plugins/write.lock");
        if (fs::create_directories(lock.parent_path())) {
            std::ofstream ignore(lock.parent_path() / ".gitignore");
            ignore << "*\n";
        }
        const auto handle =
            CreateFileW(lock.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle == INVALID_HANDLE_VALUE) throw runtime_error("Project plugins are busy or read-only");
        guard.reset(handle);
    }
    auto project = read_project(ctx.root);
    auto& packages = project.packages;
    const auto initial = project;
    const auto before = resolve(project, ctx.bin);
    const bool bulk = action == "enable-standard" || action == "disable-standard";
    const bool bundled = before.contains(id) && !packages.contains(id) && action != "import" && action != "add";
    std::optional<Cleanup> cleanup;
    if (edit) {
        if (ctx.reviewed && *ctx.reviewed != Json{{"packages", before}, {"standard", project.standard}})
            throw runtime_error("Project plugins changed in another window. Refresh and review before continuing.");
        if (!bulk && !bundled) cleanup.emplace(ctx.root, initial.packages, packages, false);
    }
    std::string engine, diagnostic;
    try {
        engine = host_version(ctx.bin);
    } catch (const std::exception& e) {
        if (edit && action != "remove" && action != "disable" && action != "disable-standard" &&
            action != "restore") throw;
        diagnostic = e.what();
    }
    if (bulk) {
        if (!id.empty()) throw runtime_error("Omit id when changing all standard plugins");
        project.standard = action == "enable-standard" ? Json::object() : Json{{"*", false}};
    } else if (bundled) {
        if (action == "disable") {
            project.standard[id] = false;
        } else if (action == "enable") {
            const auto ids = order(before, std::vector{id});
            check_engine(before, ids, engine);
            const auto running = active(before);
            for (const auto& name : ids) {
                if (packages.contains(name)) {
                    if (std::ranges::find(running, name) == running.end())
                        throw runtime_error("Enable the project dependency first: " + name);
                } else {
                    project.standard[name] = true;
                }
            }
        } else {
            throw runtime_error(id + " is supplied by the engine. Disable it here or remove it from the engine.");
        }
    } else if (action == "import") {
        const auto path = request.at("directory").get<std::string>();
        if (path.empty()) throw runtime_error("Choose the extracted plugin directory");
        const auto dir = fs::canonical(fs::path(std::u8string(path.begin(), path.end())));
        const auto incoming = read_lock(dir);
        if (incoming.empty()) throw runtime_error("Missing packages in nane.plugins.json");
        const bool all = id.empty();
        const auto ids = all ? order(incoming) : order(incoming, std::vector{id});
        check_engine(incoming, ids, engine);
        for (const auto& name : ids) {
            const auto& item = incoming.at(name);
            const auto commit = item.at("commit").get<std::string>();
            const auto tag = item.at("version").get<std::string>();
            const auto repo = repository(item.at("url").get<std::string>());
            const auto hash = item.at("binary").get<std::string>();
            for (const auto& dep : item.at("dependencies"))
                repository(dep.at("url").get<std::string>());
            const auto src = binary_path(dir, item);
            if (digest(src) != hash) throw runtime_error(name + ": package DLL checksum mismatch");
            const bool direct = all ? item.at("direct").get<bool>() : name == id;
            if (packages.contains(name)) {
                auto& old = packages.at(name);
                if (old.at("url") != repo || old.at("commit") != commit || old.at("version") != tag ||
                    old.at("dependencies") != item.at("dependencies") || old.at("engine") != item.at("engine") ||
                    (old.contains("binary") && old.at("binary") != hash))
                    throw runtime_error(name + ": conflicting installed package. Remove it first.");
                if (direct) old["direct"] = true;
                old["binary"] = hash;
            } else {
                if (packages.size() >= max_packages) throw runtime_error("Too many plugins");
                packages[name] = Json{{"engine", item.at("engine")}, {"version", tag}, {"url", repo},
                                      {"ref", "refs/tags/" + tag}, {"commit", commit}, {"binary", hash},
                                      {"dependencies", item.at("dependencies")}, {"direct", direct}, {"enabled", false}};
            }
            const auto dst = binary_path(ctx.root, item);
            fs::create_directories(dst.parent_path());
            if (!fs::exists(dst)) fs::copy_file(src, dst);
            if (digest(dst) != hash) throw runtime_error(name + ": installed DLL checksum mismatch");
            if (id.empty() && direct) id = name;
        }
        order(packages);
    } else if (action == "add" || action == "update" || action == "pull") {
        const bool add = action == "add";
        const bool pull = action == "pull";
        std::string ref = requested;
        if (!add) {
            if (!packages.contains(id)) throw runtime_error("Plugin is not installed: " + id);
            const auto& p = packages.at(id);
            if (!p.at("direct").get<bool>()) throw runtime_error("Update the plugin requiring " + id);
            url = p.at("url").get<std::string>();
            if (pull) {
                const auto pinned = p.at("ref").get<std::string>();
                ref = pinned.starts_with("refs/heads/") ? "branch:" + pinned.substr(11)
                                                        : p.at("version").get<std::string>();
            }
        } else if (!id.empty() && packages.contains(id) && packages.at(id).at("direct") == true) {
            throw runtime_error(id + " is already installed");
        }
        Resolver resolver(ctx, engine, packages);
        id = resolver.install(repository(url), ref, id, true, pull);
        prune(packages);
        check_engine(packages, order(packages, std::vector{id}), engine);
        // A branch can change a dependency without changing its semantic version.
        std::set<std::string> changed;
        for (const auto& name : order(packages)) {
            auto& item = packages.at(name);
            if (!initial.packages.contains(name) || item.at("commit") != initial.packages.at(name).at("commit") ||
                std::ranges::any_of(item.at("dependencies"), [&](const Json& dep) {
                    return changed.contains(dep.at("id").get<std::string>());
                })) {
                changed.insert(name);
                item.erase("binary");
                item["enabled"] = false;
            }
        }
    } else if (action == "restore") {
        for (const auto& [name, p] : packages.items()) {
            const auto commit = p.at("commit").get<std::string>();
            if (!fs::exists(source(ctx.root, commit)) &&
                fetch(ctx.root, repository(p.at("url").get<std::string>()), commit) != commit)
                throw runtime_error(name + ": could not restore commit");
            verify_source(source(ctx.root, commit), commit);
        }
    } else if (edit) {
        if (!packages.contains(id)) throw runtime_error("Plugin is not installed: " + id);
        auto& p = packages.at(id);
        const auto ids = order(packages, std::vector{id});
        if (action == "remove" || action == "disable") {
            p["enabled"] = false;
            if (action == "remove") {
                p["direct"] = false;
                prune(packages);
                if (packages.contains(id)) throw runtime_error(id + " is required by another installed plugin");
            } else {
                const auto enabled = active(packages);
                if (std::ranges::find(enabled, id) != enabled.end())
                    throw runtime_error(id + " is required by an enabled plugin. Disable its dependents first.");
            }
        } else if (action == "enable" || action == "build" || action == "rebuild") {
            check_engine(packages, ids, engine);
            if (!request.value("trust", false))
                throw runtime_error("Review the plugin and dependencies, then pass trust=true to run native code");
            if (action == "enable") {
                for (const auto& name : ids) {
                    const auto& dep = packages.at(name);
                    if (!dep.contains("binary")) throw runtime_error("Build " + name + " before enabling " + id);
                    if (digest(binary_path(ctx.root, dep)) != dep.at("binary").get_ref<const std::string&>())
                        throw runtime_error(name + ": corrupt DLL");
                }
                p["enabled"] = true;
            } else {
                for (const auto& name : ids)
                    build(ctx, engine, name, packages, action == "rebuild");
            }
        } else {
            throw runtime_error("Unknown plugin action");
        }
    }
    auto effective = edit ? resolve(project, ctx.bin) : before;
    if (action == "remove") {
        // Removing a pin must not implicitly enable a different copy.
        for (const auto& [name, p] : initial.packages.items())
            if (!packages.contains(name) && effective.contains(name)) project.standard[name] = false;
        effective = resolve(project, ctx.bin);
    }
    const auto enabled = active(effective);
    const bool changed = packages != initial.packages || project.standard != initial.standard;
    for (const auto& [name, p] : effective.items())
        if (p.value("standard", false)) catalog.erase(name);
    Json result{{"engine", engine},
                {"diagnostic", diagnostic},
                {"registry", catalog},
                {"active", enabled},
                {"packages", effective},
                {"standard", project.standard},
                {"id", id},
                {"changed", changed}};
    for (const auto& [name, p] : effective.items()) {
        auto& view = result.at("packages").at(name);
        view["active"] = std::ranges::find(enabled, name) != enabled.end();
        const bool standard = p.value("standard", false);
        view["built"] = standard || (p.contains("binary") && fs::is_regular_file(binary_path(ctx.root, p)));
        if (standard && view["active"] == true && (action == "enable" || action == "enable-standard")) {
            check_engine(effective, {name}, engine);
            if (digest(standard_binary(ctx.bin, name)) != p.at("binary").get_ref<const std::string&>())
                throw runtime_error(name + ": corrupt standard DLL");
        }
        view["source"] =
            p.contains("commit") &&
            fs::is_regular_file(source(ctx.root, p.at("commit").get<std::string>()) / "nane.plugin.json");
        try {
            check_engine(effective, order(effective, std::vector{name}), engine);
        } catch (const std::exception& e) {
            view["error"] = e.what();
        }
    }
    if (edit && changed)
        write_json(ctx.root / lock_name, Json{{"format", 1}, {"packages", packages}, {"standard", project.standard}});
    if (cleanup) cleanup->committed = true;
    return result;
}

Json tool_schema() {
    return Json{
        {"name", "project.plugins"},
        {"description",
         "Manage project plugins. list includes the registry, installed graph and effective activation. "
         "import takes an extracted package directory, verifies DLL hashes and installs disabled. "
         "versions/add use registry id or HTTPS url. add installs disabled. update with no version selects latest. "
         "pull follows the current branch or verifies a pinned tag. restore fetches locked sources. "
         "Use enable/disable for individual plugins, enable-standard/disable-standard for engine defaults. "
         "Project builds and activation require trust=true. Restart the host to apply changes."},
        {"inputSchema",
         {{"type", "object"},
          {"required", {"action"}},
          {"additionalProperties", false},
          {"properties",
           {{"action",
             {{"type", "string"},
              {"enum",
               {"list", "versions", "add", "import", "update", "pull", "restore", "build", "rebuild", "enable", "disable",
                "remove", "enable-standard", "disable-standard"}}}},
            {"id", {{"type", "string"}, {"maxLength", 64}}},
            {"url", {{"type", "string"}, {"maxLength", 600}}},
            {"directory", {{"type", "string"}}},
            {"version", {{"type", "string"}, {"description", "x.y.z, vx.y.z, latest or branch:name"}}},
            {"trust", {{"type", "boolean"}}}}}}}};
}
} // namespace nane::plugins
