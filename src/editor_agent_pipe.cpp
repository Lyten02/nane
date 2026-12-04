#include "editor_agent_pipe.hpp"

#include <array>
#include <atomic>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <sddl.h>
#else
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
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
#else
namespace nane {
namespace {
// The Python adapter uses multiprocessing.connection over AF_UNIX: each
// message carries a 4-byte big-endian length. Requests mirror the Windows
// pipe's 64 KiB message buffer.
constexpr std::size_t max_request = 65536;
constexpr int io_timeout_ms = 3000;

class Descriptor final {
public:
    Descriptor() noexcept = default;
    explicit Descriptor(int fd) noexcept : fd_(fd) {}
    ~Descriptor() { if (fd_ >= 0) ::close(fd_); }
    Descriptor(Descriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Descriptor& operator=(Descriptor&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) ::close(fd_);
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    [[nodiscard]] int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
private:
    int fd_ = -1;
};

std::filesystem::path endpoint_path() {
    // Same per-user, per-process scope as \\.\pipe\nane-editor-agents-<pid>.
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime == nullptr || *runtime == '\0')
        throw std::runtime_error("Cannot open editor collaboration endpoint: XDG_RUNTIME_DIR is not set");
    return std::filesystem::path(runtime) / ("nane-editor-agents-" + std::to_string(::getpid()));
}

Descriptor create_listener(const std::filesystem::path& path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto& name = path.native();
    if (name.size() >= sizeof(address.sun_path))
        throw std::runtime_error("Editor collaboration endpoint path is too long: " + name);
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    Descriptor listener(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!listener) throw std::runtime_error("Cannot open editor collaboration endpoint");
    const auto* raw = reinterpret_cast<const sockaddr*>(&address);
    if (::bind(listener.get(), raw, sizeof(address)) != 0) {
        // Our PID names the socket, so an existing one belongs to a dead editor.
        struct stat info{};
        if (errno != EADDRINUSE || ::lstat(name.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode) ||
            ::unlink(name.c_str()) != 0 || ::bind(listener.get(), raw, sizeof(address)) != 0)
            throw std::runtime_error("Cannot bind editor collaboration endpoint " + name);
    }
    // Owner-only, like the Windows pipe's D:P(A;;GA;;;OW) descriptor.
    if (::chmod(name.c_str(), S_IRUSR | S_IWUSR) != 0 || ::listen(listener.get(), 1) != 0) {
        ::unlink(name.c_str());
        throw std::runtime_error("Cannot secure editor collaboration endpoint " + name);
    }
    return listener;
}

std::array<Descriptor, 2> stop_pipe() {
    std::array<int, 2> fds{-1, -1};
    if (::pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) != 0)
        throw std::runtime_error("Cannot create editor collaboration event");
    return {Descriptor(fds[0]), Descriptor(fds[1])};
}

bool same_user(int client) noexcept {
#if defined(__linux__)
    ucred peer{};
    socklen_t size = sizeof(peer);
    return ::getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == ::getuid();
#else
    static_cast<void>(client);
    return true; // The 0600 socket inside the private runtime directory gates access.
#endif
}
} // namespace

struct EditorAgentPipe::Impl {
    std::filesystem::path path = endpoint_path();
    Descriptor listener = create_listener(path);
    std::array<Descriptor, 2> stop = stop_pipe();
    std::mutex mutex;
    std::condition_variable replied;
    bool ready = false;
    bool stopping = false;
    std::atomic<bool> pending{};
    std::string request, response;
    std::array<char, max_request> buffer{};
    std::jthread worker{[this] { serve(); }};
    ~Impl() {
        {
            const std::lock_guard lock(mutex);
            stopping = true;
        }
        replied.notify_all();
        const char wake = 1;
        static_cast<void>(::write(stop[1].get(), &wake, 1));
        worker.join();
        ::unlink(path.c_str());
    }

    // False on stop, timeout or error; hang-up counts as readable (EOF).
    bool wait_for(int fd, short events, int timeout_ms) {
        std::array<pollfd, 2> fds{pollfd{fd, events, 0}, pollfd{stop[0].get(), POLLIN, 0}};
        for (;;) {
            const int count = ::poll(fds.data(), fds.size(), timeout_ms);
            if (count < 0 && errno == EINTR) continue;
            return count > 0 && fds[1].revents == 0 && (fds[0].revents & (events | POLLHUP)) != 0;
        }
    }
    bool read_exact(int fd, char* data, std::size_t size) {
        while (size > 0) {
            if (!wait_for(fd, POLLIN, io_timeout_ms)) return false;
            const auto got = ::recv(fd, data, size, 0);
            if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (got <= 0) return false;
            data += got;
            size -= static_cast<std::size_t>(got);
        }
        return true;
    }
    bool write_all(int fd, const char* data, std::size_t size) {
        while (size > 0) {
            if (!wait_for(fd, POLLOUT, io_timeout_ms)) return false;
            const auto sent = ::send(fd, data, size, MSG_NOSIGNAL);
            if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (sent <= 0) return false;
            data += sent;
            size -= static_cast<std::size_t>(sent);
        }
        return true;
    }
    void exchange() {
        if (!wait_for(listener.get(), POLLIN, -1)) return;
        const Descriptor client(::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (!client || !same_user(client.get())) return;

        std::array<unsigned char, 4> header{};
        if (!read_exact(client.get(), reinterpret_cast<char*>(header.data()), header.size())) return;
        const auto length = static_cast<std::int32_t>(
            std::uint32_t{header[0]} << 24U | std::uint32_t{header[1]} << 16U |
            std::uint32_t{header[2]} << 8U | std::uint32_t{header[3]});
        if (length <= 0 || static_cast<std::size_t>(length) > buffer.size()) return;
        const auto count = static_cast<std::size_t>(length);
        if (!read_exact(client.get(), buffer.data(), count)) return;
        request.assign(buffer.data(), count);
        {
            const std::lock_guard lock(mutex);
            ready = false;
        }
        pending.store(true, std::memory_order_release);
        {
            std::unique_lock lock(mutex);
            replied.wait(lock, [this] { return ready || stopping; });
            if (stopping) return;
        }
        if (response.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) return;
        const auto size = static_cast<std::uint32_t>(response.size());
        const std::array<char, 4> prefix{static_cast<char>(size >> 24U), static_cast<char>(size >> 16U),
                                         static_cast<char>(size >> 8U), static_cast<char>(size)};
        if (!write_all(client.get(), prefix.data(), prefix.size()) ||
            !write_all(client.get(), response.data(), response.size())) return;
        // Mirror the Windows instance: let the client read the reply and close.
        if (wait_for(client.get(), POLLIN, io_timeout_ms))
            static_cast<void>(::recv(client.get(), buffer.data(), 1, 0));
    }
    void serve() {
        for (;;) {
            {
                const std::lock_guard lock(mutex);
                if (stopping) return;
            }
            exchange();
        }
    }
};
EditorAgentPipe::EditorAgentPipe() : impl_(std::make_unique<Impl>()) {}
EditorAgentPipe::~EditorAgentPipe() = default;
unsigned long EditorAgentPipe::process_id() const noexcept { return static_cast<unsigned long>(::getpid()); }
bool EditorAgentPipe::receive(std::string& message) {
    if (!impl_->pending.load(std::memory_order_acquire)) return false;
    message = std::move(impl_->request);
    impl_->pending.store(false, std::memory_order_relaxed);
    return true;
}
void EditorAgentPipe::reply(std::string message) {
    {
        const std::lock_guard lock(impl_->mutex);
        impl_->response = std::move(message);
        impl_->ready = true;
    }
    impl_->replied.notify_one();
}
}
#endif
