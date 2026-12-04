#include "editor_agents.hpp"
#include "editor_ui.hpp"
#include "scene_transform.hpp"
#include "scene_io.hpp"
#include "project_system.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace nane {
namespace {
using Json = nlohmann::json;
constexpr std::size_t max_claim_nodes = 256;
std::string utf8(const std::filesystem::path& path) {
    auto value = path.u8string();
    return {value.begin(), value.end()};
}
void discard_snapshot(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove(dir / "scene.json", ec);
    std::filesystem::remove(dir / "scene.json.tmp", ec);
    std::filesystem::remove(dir, ec);
}
void require(bool ok, const char* message) {
    if (!ok) throw std::invalid_argument(message);
}
SceneUuid uuid(const Json& value) {
    const auto id = parse_scene_uuid(value.get<std::string>());
    require(id && *id, "Invalid UUID");
    return *id;
}
SceneUuid parent_uuid(const SceneDocument& scene, SceneNodeId id) {
    return scene.uuid(scene.parent(id)).value_or(SceneUuid{});
}
struct NodeScope { SceneNodeId root; bool subtree; };
bool inside(const SceneDocument& scene, SceneNodeId target, NodeScope scope) noexcept {
    for (auto id = target; id; id = scene.parent(id)) {
        if (id == scope.root) return true;
        if (!scope.subtree) break;
    }
    return false;
}
std::vector<SceneNodeRecord> capture(const SceneDocument& scene, SceneNodeId root, bool descendants) {
    std::vector<SceneNodeRecord> records;
    require(root && scene.build_node_records(records, root, descendants, max_claim_nodes),
            "Missing node or branch exceeds 256 nodes; choose a smaller scope");
    // Expanding the hierarchy is navigation, not an authored edit.
    for (auto& record : records) record.value.expanded = false;
    return records;
}
Json vec(glm::vec3 v) { return {v.x, v.y, v.z}; }
glm::vec3 vector3(const Json& a) {
    require(a.is_array() && a.size() == 3, "Expected three numbers");
    glm::vec3 result{a[0].get<float>(), a[1].get<float>(), a[2].get<float>()};
    require(std::isfinite(result.x) && std::isfinite(result.y) && std::isfinite(result.z), "Nonfinite vector");
    return result;
}
std::string name(const Json& object) {
    auto s = object.at("name").get<std::string>();
    require(!s.empty() && s.size() <= max_scene_node_name_bytes && s.find('\0') == s.npos, "Invalid node name");
    return s;
}
void fields(const Json& object, std::initializer_list<std::string_view> allowed) {
    require(object.is_object(), "Expected an operation object");
    for (auto it = object.begin(); it != object.end(); ++it)
        require(std::ranges::find(allowed, it.key()) != allowed.end(), "Unknown operation field");
}
void edit(SceneDocument& scene, const Json& op, SceneUuid scope, bool subtree,
          SceneNodeId human_selection) {
    const auto root = scene.find_by_uuid(scope);
    const auto type = op.at("op").get<std::string>();
    const auto target_uuid = uuid(op.at("uuid"));
    auto id = scene.find_by_uuid(target_uuid);
    if (type == "create" || type == "reparent") {
        const auto parent = scene.find_by_uuid(uuid(op.at("parent")));
        require(subtree && inside(scene, parent, {root, true}), "Destination outside reserved branch");
        if (type == "create") {
            fields(op, {"op","uuid","parent","kind","name"});
            const auto kind = op.at("kind").get<std::string>();
            SceneNodeKind value{};
            if (kind == "folder") value = SceneNodeKind::folder;
            else if (kind == "cube") value = SceneNodeKind::cube;
            else if (kind == "point_light") value = SceneNodeKind::point_light;
            else if (kind == "spot_light") value = SceneNodeKind::spot_light;
            else throw std::invalid_argument("Unsupported new node kind");
            if (value == SceneNodeKind::point_light || value == SceneNodeKind::spot_light)
                require(scene.local_light_count() < maximum_local_lights, "Scene local light capacity exceeded");
            require(static_cast<bool>(scene.create_node_with_uuid(name(op), value, target_uuid, parent)), "Cannot create node");
            return;
        }
        fields(op, {"op","uuid","parent"});
        require(id != root && inside(scene, id, {root, true}) && scene.reparent(id, parent), "Invalid or out-of-scope reparent");
        return;
    }
    require(inside(scene, id, {root, subtree}), "Target outside reservation");
    if (type == "delete") {
        fields(op, {"op","uuid"});
        require(subtree && id != root && !inside(scene, human_selection, {id, true}) && scene.destroy_subtree(id),
                "Delete requires a reserved ancestor and must preserve the user's selected node");
        return;
    }
    require(type == "update" && op.size() > 2, "Expected update, create, delete or reparent");
    fields(op, {"op","uuid","name","visible","translation","rotation_degrees","scale","intensity_candela","range"});
    auto target = scene.node(id);
    if (!target) throw std::invalid_argument("Target no longer exists");
    auto& node = target->get();
    if (op.contains("name")) static_cast<void>(scene.rename_node(id, name(op)));
    if (op.contains("visible")) node.visible = op.at("visible").get<bool>();
    if (op.contains("translation")) node.transform.translation = vector3(op.at("translation"));
    if (op.contains("rotation_degrees")) node.transform.rotation_degrees = vector3(op.at("rotation_degrees"));
    if (op.contains("scale")) node.transform.scale = vector3(op.at("scale"));
    require(finite_scene_transform(node.transform) && glm::all(glm::greaterThanEqual(node.transform.scale, glm::vec3(0.0001F))), "Invalid transform");
    if (op.contains("intensity_candela") || op.contains("range")) {
        require(node.kind == SceneNodeKind::point_light || node.kind == SceneNodeKind::spot_light, "Expected punctual light");
        if (op.contains("intensity_candela")) node.light.intensity_candela = op.at("intensity_candela").get<float>();
        if (op.contains("range")) node.light.range = op.at("range").get<float>();
        require(valid_punctual_light(node.light, node.kind == SceneNodeKind::point_light ?
                PunctualLightType::point : PunctualLightType::spot), "Invalid light values");
    }
    scene.mark_content_changed();
}
}
void EditorAgents::event(std::string action, std::string actor, SceneUuid root) {
    if (events_.size() == 128) events_.pop_front();
    events_.push_back({++seq_, std::move(action), std::move(actor), root});
}
EditorAgents::~EditorAgents() {
    for (const auto& s : sessions_) discard_snapshot(s.snapshot_dir);
}
void EditorAgents::release(Session& session, std::string action) {
    if (session.claim) {
        event(std::move(action), session.name, session.claim->root);
        session.claim.reset();
        --claim_count_;
    }
}
const char* EditorAgents::owner(const SceneDocument& scene, SceneNodeId id, bool subtree) const noexcept {
    if (!claim_count_ || !id) return nullptr;
    for (const auto& s : sessions_) {
        if (!s.claim) continue;
        const auto root = scene.find_by_uuid(s.claim->root);
        if (inside(scene, id, {root, s.claim->subtree}) || inside(scene, root, {id, subtree})) return s.name.c_str();
    }
    return nullptr;
}
void EditorAgents::tick(SceneDocument& scene, EditorUi& ui) {
    if (document_ != scene.instance_id()) {
        for (auto& s : sessions_) release(s, "document_replaced");
        undo_.reset();
        document_ = scene.instance_id();
    }
    if (content_ != scene.content_revision() || structure_ != scene.structure_revision()) {
        if (!sessions_.empty() && ui.play_state() == EditorPlayState::edit) event("scene_changed", "editor");
        content_ = scene.content_revision();
        structure_ = scene.structure_revision();
    }
    const auto now = Clock::now();
    std::erase_if(sessions_, [&](Session& s) {
        if (s.expires > now) return false;
        discard_snapshot(s.snapshot_dir);
        release(s, "expired");
        event("disconnected", s.name);
        if (undo_ && undo_->owner == s.key) undo_.reset();
        return true;
    });
    std::string message;
    if (!pipe_.receive(message)) return;
    try {
        const auto parsed = Json::parse(message, [](int depth, Json::parse_event_t, Json&) {
            require(depth < 32, "Request nesting limit exceeded");
            return true;
        });
        pipe_.reply(Json{{"ok",true},{"result",dispatch(parsed, scene, ui)}}.dump());
    } catch (const std::exception& e) {
        pipe_.reply(Json{{"ok",false},{"error",e.what()}}.dump(-1, ' ', false, Json::error_handler_t::replace));
    }
}
void EditorAgents::panel(const SceneDocument& scene) {
    ImGui::Text("Editor PID: %lu", pipe_.process_id());
    if (sessions_.empty()) ImGui::TextDisabled("Waiting for agents");
    for (auto& s : sessions_) {
        ImGui::PushID(s.key.c_str());
        ImGui::TextUnformatted(s.name.c_str());
        if (s.claim) {
            auto n = scene.node(scene.find_by_uuid(s.claim->root));
            ImGui::SameLine();
            ImGui::TextDisabled("%s (%s)", n ? n->get().name.c_str() : "Removed", s.claim->subtree ? "branch" : "node");
            ImGui::SameLine();
            if (ImGui::SmallButton("Take over")) release(s, "taken_over");
        }
        ImGui::PopID();
    }
}
Json EditorAgents::dispatch(const Json& r, SceneDocument& scene, EditorUi& ui) {
    const std::string action = r.at("action").get<std::string>();
    if (action == "join") {
        const auto label = name(r);
        require(label.size() <= 64 && sessions_.size() < 8, "Session capacity or name limit exceeded");
        require(std::ranges::find(sessions_, label, &Session::name) == sessions_.end(), "Participant name already in use");
        auto key = format_scene_uuid(generate_scene_uuid());
        int ttl = r.value("ttl", 90);
        require(ttl >= 3 && ttl <= 300, "TTL must be 3..300 seconds");
        sessions_.push_back({key, label, Clock::now() + std::chrono::seconds(ttl), ttl, {}, {}});
        event("joined", label);
        return {{"session",key},{"ttl",ttl},{"editor_pid",pipe_.process_id()}};
    }
    auto it = std::ranges::find(sessions_, r.at("session").get<std::string>(), &Session::key);
    require(it != sessions_.end(), "Session closed or expired; reconnect");
    auto& s = *it;
    s.expires = Clock::now() + std::chrono::seconds(s.ttl);
    if (action == "leave") {
        discard_snapshot(s.snapshot_dir);
        release(s, "released");
        event("disconnected", s.name);
        if (undo_ && undo_->owner == s.key) undo_.reset();
        sessions_.erase(it);
        return Json::object();
    }
    if (action == "status") {
        Json members = Json::array(), events = Json::array();
        for (const auto& member : sessions_) {
            Json entry{{"name",member.name}};
            if (member.claim) {
                entry["root"] = format_scene_uuid(member.claim->root);
                entry["subtree"] = member.claim->subtree;
            }
            members.push_back(std::move(entry));
        }
        const auto after = r.value("after", std::uint64_t{});
        for (const auto& e : events_) if (e.seq > after)
            events.push_back({{"seq",e.seq},{"action",e.action},{"actor",e.actor},
                              {"root",e.root ? Json(format_scene_uuid(e.root)) : Json(nullptr)}});
        return {{"participants",members},{"events",events},{"cursor",seq_},
                {"ticket",s.claim ? Json(s.claim->ticket) : Json(nullptr)},
                {"history_gap",!events_.empty() && after < events_.front().seq - 1},
                {"editing",ui.play_state() == EditorPlayState::edit}};
    }
    if (action == "nodes") {
        std::vector<SceneHierarchyRow> rows;
        scene.build_hierarchy_rows(rows, {}, SceneHierarchyScope::all);
        auto offset = r.value("offset", std::size_t{});
        auto limit = std::clamp(r.value("limit", 32), 1, 64);
        Json list = Json::array();
        for (;offset < rows.size() && limit-- > 0; ++offset) {
            const auto id = rows[offset].id;
            const auto node = scene.node(id);
            const auto node_uuid = scene.uuid(id);
            if (!node || !node_uuid) throw std::logic_error("Invalid node in scene hierarchy");
            const auto& n = node->get();
            const auto parent = parent_uuid(scene, id);
            list.push_back({{"uuid",format_scene_uuid(*node_uuid)},{"name",n.name},{"kind",to_string(n.kind)},
                {"parent",parent ? Json(format_scene_uuid(parent)) : Json(nullptr)},{"visible",n.visible},
                {"translation",vec(n.transform.translation)},{"rotation_degrees",vec(n.transform.rotation_degrees)},
                {"scale",vec(n.transform.scale)},{"intensity_candela",n.light.intensity_candela},{"range",n.light.range}});
        }
        return {{"nodes",list},{"next",offset},{"total",rows.size()}};
    }
    if (action == "release") {
        require(s.claim && r.at("ticket") == s.claim->ticket, "Stale reservation");
        release(s, "released");
        return Json::object();
    }
    if (action == "snapshot") {
        require(ui.play_state() == EditorPlayState::edit && !ui.sequencer_preview_active() &&
                !ui.agent_edit_in_progress(), "Finish the active edit before exporting a playtest");
        if (s.snapshot_dir.empty()) {
            const auto dir = std::filesystem::temp_directory_path() / ("nane-agent-snapshot-" + format_scene_uuid(generate_scene_uuid()));
            require(std::filesystem::create_directory(dir), "Cannot create snapshot directory");
            s.snapshot_dir = dir;
        }
        const auto path = s.snapshot_dir / "scene.json";
        std::string error;
        if (!save_scene_file(scene, path, error)) throw std::runtime_error(error);
        const auto project = inspect_project_directory(ui.asset_root().parent_path());
        const char* base = SDL_GetBasePath();
        require(base != nullptr, "Cannot locate editor runtime");
        return {{"scene",utf8(path)},{"asset_root",utf8(ui.asset_root())},{"editor_bin",base},
                {"game_module",utf8(resolve_project_game_module_path(project))}};
    }
    require(ui.play_state() == EditorPlayState::edit && !ui.sequencer_preview_active(), "Playback in progress; retry");
    if (action == "claim" || action == "create_branch") {
        require(!s.claim, "Release your existing reservation first");
        const auto root = uuid(r.at("uuid"));
        if (action == "create_branch") {
            require(!scene.find_by_uuid(root) && scene.size() < max_scene_nodes, "UUID already exists or scene is full");
            const auto label = name(r);
            ui.checkpoint_agent_transaction(scene);
            require(static_cast<bool>(scene.create_node_with_uuid(label, SceneNodeKind::folder, root)),
                    "Cannot create root folder");
            event("created_branch", s.name, root);
        }
        const auto id = scene.find_by_uuid(root);
        const bool subtree = action == "create_branch" || r.value("subtree", false);
        require(!ui.agent_scope_busy(scene, id, subtree), "Human edit in progress; retry");
        if (const auto* occupant = owner(scene, id, subtree))
            throw std::invalid_argument(std::string("Reserved by ") + occupant);
        auto records = capture(scene, id, subtree);
        auto ticket = format_scene_uuid(generate_scene_uuid());
        s.claim.emplace(Claim{root, parent_uuid(scene, id), subtree, ticket, std::move(records)});
        ++claim_count_;
        event("claimed", s.name, root);
        return {{"ticket",ticket},{"node_count",s.claim->before.size()}};
    }
    require(s.claim && r.at("ticket") == s.claim->ticket, "Stale reservation");
    auto& claim = *s.claim;
    const auto root_id = scene.find_by_uuid(claim.root);
    require(!ui.agent_scope_busy(scene, root_id, claim.subtree), "Human edit in progress; retry");
    require(root_id && parent_uuid(scene, root_id) == claim.parent &&
            capture(scene, root_id, claim.subtree) == claim.before,
            "Reserved objects changed; release and read the current state");
    SceneDocument candidate = scene;
    if (action == "undo") {
        if (!undo_ || undo_->owner != s.key || undo_->structure != scene.structure_revision() ||
            undo_->content != scene.content_revision() || undo_->ticket != claim.ticket)
            throw std::invalid_argument("Undo requires your latest unchanged transaction and reservation");
        candidate = undo_->delta.restore(scene);
    } else {
        require(action == "commit", "Unknown agent action");
        const auto& ops = r.at("operations");
        require(ops.is_array() && !ops.empty() && ops.size() <= 64, "Expected 1..64 operations");
        for (const auto& op : ops) {
            // Visibility and transforms affect descendants in world space, even
            // when their author owns only the parent node.
            if (!claim.subtree && (op.contains("visible") || op.contains("translation") ||
                op.contains("rotation_degrees") || op.contains("scale"))) {
                for (const auto& other : sessions_) {
                    if (&other != &s && other.claim &&
                        inside(scene, scene.find_by_uuid(other.claim->root), {root_id, true}))
                        throw std::invalid_argument("Descendant reserved by " + other.name);
                }
            }
            edit(candidate, op, claim.root, claim.subtree, ui.selected_node());
        }
    }
    require(ui.agent_selection_valid(candidate), "Transaction would remove the user's selection");
    auto next = capture(candidate, candidate.find_by_uuid(claim.root), claim.subtree);
    auto ticket = format_scene_uuid(generate_scene_uuid());
    if (action == "undo") undo_.reset();
    else {
        undo_.emplace(Undo{s.key, ticket, SceneHistoryDelta(scene, candidate), candidate.content_revision(), candidate.structure_revision()});
    }
    ui.checkpoint_agent_transaction(scene);
    scene = std::move(candidate);
    ui.agent_scene_committed();
    document_ = scene.instance_id();
    structure_ = scene.structure_revision();
    content_ = scene.content_revision();
    claim.before = std::move(next);
    claim.ticket = ticket;
    event(action, s.name, claim.root);
    return {{"ticket",ticket},{"cursor",seq_}};
}
}
