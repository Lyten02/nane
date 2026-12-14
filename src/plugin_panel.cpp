#include "plugin_panel.hpp"
#include <imgui.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace nane::plugins {
namespace {
constexpr auto window = "Project plugins";
constexpr auto danger = ImVec4(1.0f, 0.48f, 0.41f, 1.0f);
constexpr auto green = ImVec4(0.38f, 0.86f, 0.63f, 1.0f);
constexpr auto accent = ImVec4(0.42f, 0.75f, 1.0f, 1.0f);

template <size_t N> void assign_text(std::array<char, N>& buffer, const std::string& text) {
    const auto n = (std::min)(N - 1, text.size());
    std::copy_n(text.begin(), n, buffer.begin());
    buffer.at(n) = 0;
}
} // namespace

struct Panel::Worker {
    struct Task {
        Context ctx;
        Json request;
        std::uint64_t token;
    };
    std::mutex mutex;
    std::condition_variable_any wake;
    std::optional<Task> task;
    std::optional<Reply> reply;
    std::jthread thread{[this](const std::stop_token& stop) {
        std::unique_lock lock(mutex);
        while (wake.wait(lock, stop, [this] { return task.has_value(); })) {
            auto job = std::move(*task);
            task.reset();
            lock.unlock();
            Reply result{job.token, {}, {}};
            try {
                result.data = manage(job.ctx, job.request);
            } catch (const std::exception& e) {
                result.error = e.what();
            }
            lock.lock();
            reply = std::move(result);
        }
    }};
};

Panel::Panel() = default;
Panel::~Panel() noexcept = default;
void Panel::shutdown() noexcept {
    worker_.reset();
    busy_ = false;
}

void Panel::start(Json request, std::uint64_t token) {
    if (busy_) throw std::runtime_error("A plugin operation is in progress");
    operation_ = request.at("action").get<std::string>();
    if (!worker_) worker_ = std::make_unique<Worker>();
    {
        std::lock_guard lock(worker_->mutex);
        auto ctx = ctx_;
        if (!token && !data_.empty() && operation_ != "list" && operation_ != "versions") {
            ctx.reviewed = Json{{"packages", data_.at("packages")}, {"standard", data_.at("standard")}};
            for (auto& p : ctx.reviewed->at("packages"))
                for (const auto key : {"active", "built", "source", "error"})
                    p.erase(key);
        }
        worker_->task.emplace(std::move(ctx), std::move(request), token);
    }
    busy_ = true;
    error_ = false;
    message_ = "Working on " + operation_ + "...";
    worker_->wake.notify_one();
}

void Panel::open(Context ctx) { submit(std::move(ctx), Json{{"action", "open"}}, 0); }

void Panel::submit(Context ctx, Json request, std::uint64_t token) {
    if (busy_) throw std::runtime_error("A plugin operation is in progress");
    if (ctx.root != ctx_.root || request.at("action") == "open") {
        data_ = {};
        choose({});
        registry_id_.clear();
        url_.front() = 0;
        const auto name = ctx.root.filename().u8string();
        title_.assign(name.begin(), name.end());
    }
    if (request.at("action") == "open") {
        show_ = true;
        request["action"] = "list";
    }
    ctx_ = std::move(ctx);
    start(std::move(request), token);
}

void Panel::choose(std::string id) {
    selected_ = std::move(id);
    adding_ = selected_.empty();
    versions_ = {};
    requested_.front() = 0;
}

std::optional<Reply> Panel::poll() {
    if (!busy_) return {};
    Reply reply;
    {
        std::lock_guard lock(worker_->mutex);
        if (!worker_->reply) return {};
        reply = std::move(*worker_->reply);
        worker_->reply.reset();
    }
    busy_ = false;
    error_ = !reply.error.empty();
    if (error_) {
        message_ = reply.error;
    } else if (operation_ == "versions") {
        versions_ = reply.data.at("versions");
        message_ = versions_.empty() ? "No stable tags. Enter branch:main or another branch."
                                     : std::to_string(versions_.size()) + " tags available, newest first.";
    } else {
        data_ = reply.data;
        const auto& all = data_.at("packages");
        const auto& catalog = data_.at("registry");
        if (!catalog.contains(registry_id_)) registry_id_.clear();
        if (!url_.front() && !catalog.empty()) {
            registry_id_ = catalog.begin().key();
            assign_text(url_, catalog.begin().value().at("url").get_ref<const std::string&>());
        }
        const auto id = data_.value("id", "");
        if (!id.empty() && all.contains(id))
            choose(id);
        else if (!all.contains(selected_))
            choose(all.empty() ? "" : all.begin().key());
        message_ = operation_ == "list" ? data_.value("diagnostic", "")
                                        : "Completed " + operation_ + (id.empty() ? "." : " for " + id + ".");
        if (operation_ == "import") message_ += " Review the package and enable it.";
        if (operation_ == "add") message_ += " Review the sources, build and enable.";
        if (operation_ == "update" || operation_ == "pull") message_ += " Build and enable changed packages.";
        error_ = !data_.value("diagnostic", "").empty();
    }
    if (reply.token != 0) return reply;
    return {};
}

void Panel::version_input(const std::string& url) {
    ImGui::TextDisabled("Version");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##version", "Latest stable, v1.0.0 or branch:main", requested_.data(),
                             requested_.size());
    ImGui::BeginDisabled(url.empty());
    if (ImGui::Button("Find versions")) start({{"action", "versions"}, {"url", url}});
    ImGui::EndDisabled();
    if (!versions_.empty()) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##tags", requested_.front() ? requested_.data() : "Latest stable")) {
            if (ImGui::Selectable("Latest stable")) requested_.front() = 0;
            for (const auto& tag : versions_) {
                const auto& name = tag.get_ref<const std::string&>();
                if (ImGui::Selectable(name.c_str())) assign_text(requested_, name);
            }
            ImGui::EndCombo();
        }
    }
}

void Panel::draw_add() {
    ImGui::TextColored(accent, "Add to project");
    ImGui::Spacing();
    ImGui::TextDisabled("Prebuilt DLLs");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##directory", "Extracted folder containing nane.plugins.json",
                             directory_.data(), directory_.size());
    ImGui::BeginDisabled(!directory_.front());
    if (ImGui::Button("Import package", ImVec2(-1, 0)))
        start({{"action", "import"}, {"directory", directory_.data()}});
    ImGui::EndDisabled();
    ImGui::SeparatorText("Build from source");
    ImGui::TextDisabled("Nane registry");
    const auto& registry = data_.at("registry");
    ImGui::SetNextItemWidth(-1);
    const auto label = registry_id_.empty()
                           ? "Custom Git repository"
                           : registry.at(registry_id_).at("name").get_ref<const std::string&>().c_str();
    if (ImGui::BeginCombo("##registry", label)) {
        if (ImGui::Selectable("Custom Git repository")) {
            registry_id_.clear();
            url_.front() = 0;
            choose({});
        }
        for (const auto& [id, entry] : registry.items()) {
            if (ImGui::Selectable(entry.at("name").get_ref<const std::string&>().c_str())) {
                registry_id_ = id;
                assign_text(url_, entry.at("url").get_ref<const std::string&>());
                choose({});
            }
        }
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("Repository URL");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##url", "https://github.com/owner/plugin", url_.data(), url_.size())) {
        registry_id_.clear();
        versions_ = {};
    }
    version_input(url_.data());
    ImGui::Spacing();
    ImGui::TextWrapped("Adding downloads source and resolves dependencies. The plugin stays disabled until you "
                       "build and enable it.");
    ImGui::Spacing();
    ImGui::BeginDisabled(!url_.front());
    if (ImGui::Button("Add plugin", ImVec2(-1, 0)))
        start({{"action", "add"}, {"id", registry_id_}, {"url", url_.data()}, {"version", requested_.data()}});
    ImGui::EndDisabled();
}

void Panel::confirm(const char* action) {
    confirmation_ = {{"action", action}, {"id", selected_}, {"trust", true}};
    ImGui::OpenPopup("Trust native code?");
}

void Panel::draw_details() {
    const auto& packages = data_.at("packages");
    const auto& p = packages.at(selected_);
    const bool enabled = p.at("active"), direct = p.at("direct"), built = p.at("built");
    ImGui::TextColored(accent, "%s   %s", selected_.c_str(), p.at("version").get_ref<const std::string&>().c_str());
    ImGui::SameLine();
    ImGui::TextColored(enabled ? green : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%s",
                       enabled ? "Enabled" : "Disabled");
    const bool standard = p.value("standard", false);
    if (standard)
        ImGui::TextWrapped("%s  /  Included with the engine", p.at("name").get_ref<const std::string&>().c_str());
    else
        ImGui::TextWrapped("%s", p.value("url", "Packaged plugin").c_str());
    ImGui::TextDisabled("nane %s   |   %s   |   %.10s", p.value("engine", "").c_str(),
                        built ? "Built" : "Not built", p.value("commit", "").c_str());
    if (p.value("ref", "").starts_with("refs/heads/"))
        ImGui::Text("Tracking %s", p.value("ref", "").substr(11).c_str());
    if (p.contains("error")) ImGui::TextColored(danger, "%s", p.value("error", "").c_str());
    if (!direct) ImGui::TextWrapped("Managed as a dependency. Change its version through the parent plugin.");
    if (!p.at("dependencies").empty()) {
        ImGui::SeparatorText("Requires");
        for (const auto& dep : p.at("dependencies"))
            ImGui::BulletText("%s   %s", dep.value("id", "").c_str(), dep.value("version", "").c_str());
    }
    ImGui::SeparatorText("Activation");
    if (standard) {
        ImGui::TextWrapped("Disabling this service also turns off standard plugins that require it. "
                           "Enabling it restores its standard dependencies.");
    } else {
        ImGui::BeginDisabled(!p.at("source").get<bool>() || p.contains("error"));
        if (ImGui::Button("Build")) confirm("build");
        ImGui::SameLine();
        if (ImGui::Button("Rebuild")) confirm("rebuild");
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    ImGui::BeginDisabled(!enabled && (!built || p.contains("error")));
    if (ImGui::Button(enabled ? "Disable" : "Enable")) {
        if (enabled || standard)
            start({{"action", enabled ? "disable" : "enable"}, {"id", selected_}});
        else
            confirm("enable");
    }
    ImGui::EndDisabled();
    if (standard) {
        ImGui::Spacing();
        ImGui::TextWrapped("To remove it from the installation, close the engine and delete bin/plugins/%s. "
                           "This affects all projects using this installation.", selected_.c_str());
    } else if (direct) {
        ImGui::SeparatorText("Source");
        version_input(p.value("url", ""));
        ImGui::Spacing();
        if (ImGui::Button(requested_.front() ? "Change version" : "Update to latest"))
            start({{"action", "update"}, {"id", selected_}, {"version", requested_.data()}});
        ImGui::SameLine();
        if (ImGui::Button("Pull")) start({{"action", "pull"}, {"id", selected_}});
        ImGui::SetItemTooltip("Refresh the current branch or verify the pinned tag.");
        ImGui::SameLine();
        if (ImGui::Button("Remove")) ImGui::OpenPopup("Remove plugin?");
        ImGui::TextDisabled("A changed commit needs a new build and activation.");
        if (ImGui::BeginPopupModal("Remove plugin?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Remove %s and unused dependencies from the project?", selected_.c_str());
            if (ImGui::Button("Remove")) {
                start({{"action", "remove"}, {"id", selected_}});
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
    ImGui::SetNextWindowSize(ImVec2(480, 280), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Trust native code?")) {
        ImGui::TextWrapped("Build scripts and native DLLs run with your permissions. Review these sources first.");
        if (ImGui::BeginChild("##review", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() - 6))) {
            for (const auto& id : order(packages, std::vector{selected_})) {
                const auto& item = packages.at(id);
                ImGui::TextColored(accent, "%s  %s", id.c_str(), item.value("version", "").c_str());
                ImGui::TextWrapped("%s", item.value("url", "").c_str());
                ImGui::TextWrapped("%s", item.value("commit", "").c_str());
                if (item.contains("binary")) ImGui::TextWrapped("SHA-256  %s", item.value("binary", "").c_str());
            }
        }
        ImGui::EndChild();
        if (ImGui::Button("Trust and continue")) {
            start(confirmation_);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void Panel::draw() {
    if (show_) {
        show_ = false;
        ImGui::OpenPopup(window);
    }
    if (!ImGui::IsPopupOpen(window)) return;
    const auto& viewport = *ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(
        {(std::min)(830.f, viewport.WorkSize.x - 24.f), (std::min)(570.f, viewport.WorkSize.y - 24.f)},
        ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(viewport.GetCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
    if (!ImGui::BeginPopupModal(window, nullptr, ImGuiWindowFlags_NoCollapse)) return;
    ImGui::Text("%s", title_.c_str());
    ImGui::SameLine();
    if (!data_.empty()) ImGui::TextDisabled(" /  nane %s", data_.value("engine", "").c_str());
    if (!startup_error.empty()) ImGui::TextColored(danger, "%s", startup_error.c_str());
    ImGui::Separator();
    ImGui::BeginDisabled(busy_);
    const float height = (std::max)(120.f, ImGui::GetContentRegionAvail().y - 94.f);
    if (!data_.empty()) {
        const auto& all = data_.at("packages");
        if (ImGui::BeginChild("##installed", {(std::min)(245.f, ImGui::GetContentRegionAvail().x * 0.34f), height},
                              ImGuiChildFlags_Borders)) {
            if (ImGui::Button("+  Add plugin", {-1, 0})) choose({});
            if (std::ranges::any_of(all, [](const Json& p) { return p.value("standard", false); })) {
                ImGui::SeparatorText("Standard plugins");
                if (ImGui::Button("Enable all")) start({{"action", "enable-standard"}});
                ImGui::SameLine();
                if (ImGui::Button("Disable all")) start({{"action", "disable-standard"}});
            }
            ImGui::SeparatorText("Installed");
            if (all.empty()) ImGui::TextDisabled("No plugins yet");
            for (const auto& [id, item] : all.items()) {
                if (ImGui::Selectable(id.c_str(), selected_ == id)) choose(id);
                ImGui::TextColored(
                    item.at("active").get<bool>() ? green : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled),
                    "%s  %s%s", item.value("version", "").c_str(), item.at("active") == true ? "On" : "Off",
                    item.contains("standard") ? "  /  Standard" : (item.at("direct") == true ? "" : "  /  Required"));
            }
        }
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("##details", {0, height}, ImGuiChildFlags_Borders)) {
            if (adding_)
                draw_add();
            else
                draw_details();
        }
        ImGui::EndChild();
    }
    if (ImGui::BeginChild("##status", {0, 36})) {
        if (error_) ImGui::PushStyleColor(ImGuiCol_Text, danger);
        ImGui::TextWrapped("%s", message_.c_str());
        if (error_) ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::TextDisabled("Activation changes take effect on next launch.");
    if (ImGui::Button("Refresh")) start({{"action", "list"}});
    ImGui::SameLine();
    if (ImGui::Button("Restore sources")) start({{"action", "restore"}});
    ImGui::SameLine();
    if (ImGui::Button("Close")) ImGui::CloseCurrentPopup();
    ImGui::EndDisabled();
    ImGui::EndPopup();
}
} // namespace nane::plugins
