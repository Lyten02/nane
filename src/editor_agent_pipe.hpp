#pragma once

#include <memory>
#include <string>

namespace nane {
// One bounded request in flight. The editor thread owns the scene; pipe I/O
// and waits for clients run exclusively on the worker.
class EditorAgentPipe final {
public:
    EditorAgentPipe();
    ~EditorAgentPipe();
    EditorAgentPipe(const EditorAgentPipe&) = delete;
    EditorAgentPipe& operator=(const EditorAgentPipe&) = delete;
    bool receive(std::string& message);
    void reply(std::string message);
    [[nodiscard]] unsigned long process_id() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
