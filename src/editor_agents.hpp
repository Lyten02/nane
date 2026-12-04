#pragma once

#include "editor_agent_pipe.hpp"
#include "scene_history.hpp"

#include <chrono>
#include <deque>
#include <filesystem>
#include <optional>
#include <nlohmann/json_fwd.hpp>

namespace nane {
class EditorUi;

class EditorAgents final {
public:
    ~EditorAgents();
    void tick(SceneDocument& scene, EditorUi& ui);
    void panel(const SceneDocument& scene);
    [[nodiscard]] const char* owner(const SceneDocument& scene, SceneNodeId node,
                                    bool subtree = false) const noexcept;
    [[nodiscard]] bool claimed() const noexcept { return claim_count_ != 0; }
private:
    using Clock = std::chrono::steady_clock;
    struct Claim {
        SceneUuid root, parent;
        bool subtree{};
        std::string ticket;
        std::vector<SceneNodeRecord> before;
    };
    struct Session {
        std::string key, name;
        Clock::time_point expires;
        int ttl{};
        std::optional<Claim> claim;
        std::filesystem::path snapshot_dir;
    };
    struct Event { std::uint64_t seq; std::string action, actor; SceneUuid root; };
    struct Undo {
        std::string owner, ticket;
        SceneHistoryDelta delta;
        std::uint64_t content, structure;
    };
    nlohmann::json dispatch(const nlohmann::json& request, SceneDocument& scene, EditorUi& ui);
    void release(Session& session, std::string action);
    void event(std::string action, std::string actor, SceneUuid root = {});
    EditorAgentPipe pipe_;
    std::vector<Session> sessions_;
    std::deque<Event> events_;
    std::optional<Undo> undo_;
    std::uint64_t seq_{}, document_{}, content_{}, structure_{};
    unsigned claim_count_{};
};
}
