#include "independent_capture.hpp"
#include "provision.hpp"

#include <fcntl.h>
#include <linux/vm_sockets.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <mutex>

namespace lsm::lnx {
namespace {
constexpr char kHelper[] = R"("$HOME/Library/Application Support/LSM/LSMCapture.app")";
constexpr char kSocket[] = R"("$HOME/Library/Caches/LSM/capture/socket")";

std::string start_helper() {
    return std::string("test -x ") + kHelper + R"(/Contents/MacOS/LSMCapture || { echo 'E run lsm capture-setup first'; exit 1; }; )" +
           "/usr/bin/open -g " + kHelper;
}

std::mutex token_mu;
std::string token;   // LSMCapture's vsock token, read over SSH once per helper start
std::string read_token(int port) {
    {
        std::lock_guard lock(token_mu);
        if (!token.empty()) return token;
    }
    auto command = ssh_argv(port);
    command.emplace_back(R"(cat "$HOME/Library/Caches/LSM/capture/token")");
    std::string out;
    if (run(command, &out, 1500) != 0 || out.size() != 48 ||
        out.find_first_not_of("0123456789abcdef") != std::string::npos) return {};
    std::lock_guard lock(token_mu);
    if (token.empty()) token = out;
    return token;
}
}

// Probe the socket before using SSH. An old helper or a VM without the device doesn't
// have a listener, and a cold guest may not have reached the desktop yet.
bool CaptureConnection::connect_vsock(int port, const std::string& hello,
                                      const std::atomic<bool>& running, std::string& reply) {
    const int fd = ::socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    const uint64_t buf_size = 4ULL * 1024 * 1024;
    setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_MAX_SIZE, &buf_size, sizeof buf_size);
    setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_SIZE, &buf_size, sizeof buf_size);
    const timeval limit{1, 0};
    if (setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_CONNECT_TIMEOUT, &limit, sizeof limit) != 0) {
        ::close(fd);
        return false;
    }
    sockaddr_vm address{};
    address.svm_family = AF_VSOCK;
    address.svm_cid = kVsockCid;
    address.svm_port = kVsockPort;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
        ::close(fd);
        return false;
    }
    const auto secret = read_token(port);
    const int writer = secret.empty() ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (writer < 0) {
        ::close(fd);
        return false;
    }
    proc_.out_r = fd;
    proc_.in_w = writer;
    vsock_ = true;
    const bool sent = send("AUTH " + secret) && send(hello);
    const bool got = sent && line(reply, running, 3500, 4096);
    if (got && (reply == "H 1" || reply.starts_with("E "))) return true;

    // Only clear the global token on auth failure (peer closed before sending H 1 / E ),
    // not on a transient read timeout under heavy guest load. A peer that closes right after
    // AUTH can make the second send fail already.
    const bool auth_failed = !got && reply.empty() && (!sent || proc_.out_r < 0);
    if (auth_failed) {
        std::lock_guard lock(token_mu);
        if (token == secret) token.clear();
    }
    kill_proc(proc_);
    vsock_ = false;
    buffer_.clear();
    offset_ = 0;
    reply.clear();
    return false;
}

bool CaptureConnection::connect(int port, bool video, int version,
                                const std::atomic<bool>& running, std::string& reply) {
    const std::string hello = video ? "VIDEO " + std::to_string(version) : "INPUT 1";
    const bool try_vsock = env("VSOCK") != "0";
    if (try_vsock) {
        if (connect_vsock(port, hello, running, reply)) return true;
        if (running.load()) {
            // Retry once before falling back to SSH (handles transient connect hiccups or refreshed token).
            sleep_ms(50);
            if (connect_vsock(port, hello, running, reply)) return true;
        }
    }
    if (!running.load()) return false;
    auto command = ssh_argv(port);
    bool started = false;
    if (video && try_vsock) {
        // On a cold start the first probe can run before the helper exists. Start it
        // separately so opening the SSH relay doesn't lock video onto the fallback.
        auto start = command;
        start.push_back(start_helper() + " >/dev/null 2>&1");
        started = run(start, nullptr, 5000) == 0;
        if (started) {
            const auto deadline = now_ms() + 500;
            do {
                if (!running.load()) return false;
                if (connect_vsock(port, hello, running, reply)) return true;
                sleep_ms(50);
            } while (now_ms() < deadline);
        }
    }
    if (!running.load()) return false;
    std::string remote;
    if (video && !started) remote = start_helper() + R"( >/dev/null 2>&1 || exit 1; )";
    if (try_vsock) log_line("capture", hello + ": vsock unavailable, falling back to SSH relay");
    // Only try the legacy protocol when nc actually connected and the helper closed it.
    // An SSH failure or a missing socket during boot is not a version mismatch.
    command.push_back(remote + "/usr/bin/nc -U " + kSocket + (video ? " && printf 'L\\n'" : ""));
    return spawn(command, proc_) && send(hello) && line(reply, running, video ? 5000 : 1500, 4096);
}

bool CaptureConnection::send(const std::string& line) {
    const std::string bytes = line + "\n";
    size_t pos = 0;
    while (pos < bytes.size()) {
        const auto n = vsock_ ? ::send(proc_.in_w, bytes.data() + pos, bytes.size() - pos, MSG_NOSIGNAL)
                              : ::write(proc_.in_w, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += static_cast<size_t>(n);
    }
    return true;
}

bool CaptureConnection::fill(const std::atomic<bool>& running, int64_t deadline) {
    compact();
    while (running.load() && now_ms() < deadline) {
        const int n = read_some(proc_, buffer_, 100);
        if (n != 0) return n > 0;
    }
    return false;
}

void CaptureConnection::compact() {
    if (offset_ && (offset_ == buffer_.size() || offset_ >= 65536)) {
        buffer_.erase(0, offset_);
        offset_ = 0;
    }
}

bool CaptureConnection::line(std::string& out, const std::atomic<bool>& running, int timeout, size_t max_size) {
    const auto deadline = now_ms() + timeout;
    for (;;) {
        const auto end = buffer_.find('\n', offset_);
        if (end != std::string::npos) {
            if (end - offset_ > max_size) return false;
            out.assign(buffer_, offset_, end - offset_);
            offset_ = end + 1;
            return true;
        }
        if (buffer_.size() - offset_ > max_size || !fill(running, deadline)) return false;
    }
}

bool CaptureConnection::payload(std::string& out, size_t size, const std::atomic<bool>& running, int timeout) {
    std::string_view view;
    if (!payload_view(view, size, running, timeout)) return false;
    out.assign(view.data(), view.size());
    consume(size);
    return true;
}

bool CaptureConnection::payload_view(std::string_view& out, size_t size, const std::atomic<bool>& running, int timeout) {
    const auto deadline = now_ms() + timeout;
    while (buffer_.size() - offset_ < size)
        if (!fill(running, deadline)) return false;
    out = std::string_view(buffer_.data() + offset_, size);
    return true;
}

void CaptureConnection::consume(size_t size) {
    offset_ += size;
    compact();
}

int install_capture_helper(int port) {
    const auto ssh = ssh_argv(port);
    auto command = ssh;
    command.push_back("mktemp -d /tmp/lsm-capture.XXXXXXXX");
    std::string temp;
    if (run(command, &temp, 15000) != 0) {
        log_line("capture", "could not connect to macOS over SSH");
        return 1;
    }
    while (!temp.empty() && (temp.back() == '\n' || temp.back() == '\r')) temp.pop_back();
    if (temp.rfind("/tmp/lsm-capture.", 0) != 0 ||
        temp.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-./") != std::string::npos) {
        log_line("capture", "macOS did not return a build directory");
        return 1;
    }
    auto scp = scp_argv(port);
    scp.insert(scp.end(), {"-r", guest_scripts_dir() + "/capture", "wsm@127.0.0.1:" + temp + "/"});
    int result = run(scp, nullptr, 30000);
    if (result == 0) {
        command = ssh;
        auto identity = env("CAPTURE_SIGN_IDENTITY");
        command.push_back("cd " + sh_quote(temp + "/capture") + " && /bin/sh ./install.sh " + sh_quote(identity));
        // A cold swiftc -O build warming the Swift SDK module cache on virtualized CPUs can exceed 4 min.
        result = run(command, nullptr, 600000, [](const std::string& line) { log_line("capture", line); });
    }
    command = ssh;
    command.push_back("rm -rf -- " + sh_quote(temp));
    run(command, nullptr, 15000);
    return result == 0 ? 0 : 1;
}

} // namespace lsm::lnx
