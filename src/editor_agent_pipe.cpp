#include "editor_agent_pipe.hpp"

#include <windows.h>
#include <sddl.h>
#include <array>
#include <atomic>
#include <stdexcept>
#include <thread>
#include <utility>

namespace nane {
namespace {
struct HandleCloser {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;
Handle event_handle() {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) throw std::runtime_error("Cannot create editor collaboration event");
    return event;
}
struct DescriptorCloser {
    void operator()(void* descriptor) const noexcept { LocalFree(descriptor); }
};
Handle create_pipe() {
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
        throw std::runtime_error("Cannot secure editor collaboration endpoint");
    std::unique_ptr<void, DescriptorCloser> security(descriptor);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), security.get(), FALSE};
    const auto name = LR"(\\.\pipe\nane-editor-agents-)" + std::to_wstring(GetCurrentProcessId());
    const auto pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX |
        FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 8192, 8192, 1000, &attributes);
    if (pipe == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open editor collaboration endpoint");
    return Handle(pipe);
}
}
struct EditorAgentPipe::Impl {
    Handle pipe = create_pipe();
    Handle stop = event_handle();
    Handle ready = event_handle();
    Handle io = event_handle();
    std::atomic<bool> pending{};
    std::string request, response;
    std::array<char, 65536> buffer{};
    std::jthread worker{[this] { serve(); }};
    ~Impl() { SetEvent(stop.get()); worker.join(); }

    // Drain a cancelled operation before its OVERLAPPED or buffer leaves scope.
    bool complete(BOOL immediate, OVERLAPPED& op, DWORD& count, DWORD timeout) {
        if (immediate) return true;
        if (GetLastError() != ERROR_IO_PENDING) return false;
        const std::array events{stop.get(), io.get()};
        if (WaitForMultipleObjects(2, events.data(), FALSE, timeout) != WAIT_OBJECT_0 + 1) {
            CancelIoEx(pipe.get(), &op);
            GetOverlappedResult(pipe.get(), &op, &count, TRUE);
            return false;
        }
        return GetOverlappedResult(pipe.get(), &op, &count, FALSE) != FALSE;
    }
    void exchange() {
        OVERLAPPED op{};
        op.hEvent = io.get();
        DWORD count{};
        ResetEvent(io.get());
        const BOOL connected = ConnectNamedPipe(pipe.get(), &op);
        if (!connected && GetLastError() != ERROR_PIPE_CONNECTED &&
            !complete(FALSE, op, count, INFINITE)) return;

        op = {};
        op.hEvent = io.get();
        ResetEvent(io.get());
        if (!complete(ReadFile(pipe.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                               &count, &op), op, count, 3000) || !count) return;
        request.assign(buffer.data(), count);
        ResetEvent(ready.get());
        pending.store(true, std::memory_order_release);
        const std::array events{stop.get(), ready.get()};
        if (WaitForMultipleObjects(2, events.data(), FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
        op = {};
        op.hEvent = io.get();
        ResetEvent(io.get());
        if (!complete(WriteFile(pipe.get(), response.data(), static_cast<DWORD>(response.size()),
                                &count, &op), op, count, 3000)) return;
        // The client closes after receiving the reply. DisconnectNamedPipe
        // discards unread data, so wait for its EOF before reusing the instance.
        op = {};
        op.hEvent = io.get();
        ResetEvent(io.get());
        complete(ReadFile(pipe.get(), buffer.data(), 1, &count, &op), op, count, 3000);
    }
    void serve() {
        while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
            exchange();
            DisconnectNamedPipe(pipe.get());
        }
    }
};
EditorAgentPipe::EditorAgentPipe() : impl_(std::make_unique<Impl>()) {}
EditorAgentPipe::~EditorAgentPipe() = default;
unsigned long EditorAgentPipe::process_id() const noexcept { return GetCurrentProcessId(); }
bool EditorAgentPipe::receive(std::string& message) {
    if (!impl_->pending.load(std::memory_order_acquire)) return false;
    message = std::move(impl_->request);
    impl_->pending.store(false, std::memory_order_relaxed);
    return true;
}
void EditorAgentPipe::reply(std::string message) {
    impl_->response = std::move(message);
    SetEvent(impl_->ready.get());
}
}
