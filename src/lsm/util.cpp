#include "util.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <thread>

extern char** environ;

namespace lsm::lnx {

namespace fs = std::filesystem;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void sleep_ms(int64_t ms) { if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64_encode(const std::string& in) {
    std::string out;
    int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        bits += 8;
        while (bits >= 0) { out.push_back(kB64[(val >> bits) & 0x3F]); bits -= 6; }
    }
    if (bits > -6) out.push_back(kB64[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

std::string b64_decode(const std::string& in) {
    int T[256];
    for (int& t : T) t = -1;
    for (int i = 0; i < 64; ++i) T[static_cast<unsigned char>(kB64[i])] = i;
    std::string out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (T[c] == -1) continue;
        val = (val << 6) + T[c];
        bits += 6;
        if (bits >= 0) { out.push_back(static_cast<char>((val >> bits) & 0xFF)); bits -= 8; }
    }
    return out;
}

std::string sh_quote(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o.push_back(c);
    }
    return o + "'";
}

static std::string env_or(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

static std::string home() { return env_or("HOME", "/tmp"); }

std::string env(const char* name) {
    for (const char* pre : {"LSM_", "WSM_"})
        if (const char* v = std::getenv((std::string(pre) + name).c_str()); v && *v) return v;
    return {};
}

std::string lsm_root() {
    if (std::string r = env("ROOT"); !r.empty()) return r;
    const std::string base = env_or("XDG_DATA_HOME", home() + "/.local/share");
    // Set up before the rename (~/.local/share/wsm): keep using it.
    if (!fs::exists(base + "/lsm") &&
        (fs::exists(base + "/wsm/runtime-ready") || fs::exists(base + "/wsm/install-started")))
        return base + "/wsm";
    return base + "/lsm";
}

std::string reims_ctl_bin() {
    if (const char* r = std::getenv("REIMS_CTL"); r && *r) return r;
    std::string c = home() + "/.cargo/bin/reims-ctl";
    if (fs::exists(c)) return c;
    return "reims-ctl";
}

std::string vm_dir(const std::string& vm) {
    return env_or("XDG_DATA_HOME", home() + "/.local/share") + "/reims-ctl/vms/" + vm;
}

std::string default_vm() {
    // The reims-ctl name is part of an existing VM's path. Leave its disk in place.
    if (!fs::exists(vm_dir("lsm-default") + "/vm.toml") &&
        fs::exists(vm_dir("wsm-default") + "/vm.toml")) return "wsm-default";
    return "lsm-default";
}

std::string runtime_dir() {
    // Short, per-login and on tmpfs: unix socket paths top out near 108 bytes, and frame dumps
    // are written many times a second.
    std::string base = env("XDG_RUNTIME_DIR");
    if (base.empty()) base = "/tmp/lsm-" + std::to_string(getuid());
    std::string d = base + "/lsm";
    std::error_code ec;
    fs::create_directories(d, ec);
    fs::permissions(d, fs::perms::owner_all, ec);
    return d;
}

std::string qmp_socket(const std::string& vm, const char* channel) {
    return runtime_dir() + "/" + vm + "-" + channel + ".sock";
}

std::string guest_key() { return lsm_root() + "/guest/id_ed25519"; }

bool spawn(const std::vector<std::string>& argv, Proc& p) {
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) != 0) return false;
    if (pipe2(out, O_CLOEXEC) != 0) { ::close(in[0]); ::close(in[1]); return false; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawn_file_actions_adddup2(&fa, out[1], 2);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    // Own process group, so a Ctrl+C in the terminal reaches LSM and not every ssh it runs.
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    std::vector<char*> args;
    for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, args[0], &fa, &at, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    ::close(in[0]);
    ::close(out[1]);
    if (rc != 0) { ::close(in[1]); ::close(out[0]); return false; }
    p.pid = pid;
    p.in_w = in[1];
    p.out_r = out[0];
    return true;
}

void close_in(Proc& p) {
    if (p.in_w >= 0) { ::close(p.in_w); p.in_w = -1; }
}

int read_some(Proc& p, std::string& into, int wait_ms) {
    if (p.out_r < 0) return -1;
    pollfd pf{p.out_r, POLLIN, 0};
    int r = poll(&pf, 1, wait_ms);
    if (r <= 0) return 0;
    char buf[16384];
    ssize_t n = ::read(p.out_r, buf, sizeof(buf));
    if (n <= 0) { ::close(p.out_r); p.out_r = -1; return -1; }
    into.append(buf, static_cast<size_t>(n));
    return static_cast<int>(n);
}

bool alive(const Proc& p) {
    if (p.pid <= 0) return false;
    int st = 0;
    return waitpid(p.pid, &st, WNOHANG) == 0;
}

void kill_proc(Proc& p) {
    if (p.pid > 0) {
        ::kill(p.pid, SIGTERM);
        int st = 0;
        for (int i = 0; i < 20; ++i) {
            if (waitpid(p.pid, &st, WNOHANG) != 0) { p.pid = -1; break; }
            sleep_ms(25);
        }
        if (p.pid > 0) { ::kill(p.pid, SIGKILL); waitpid(p.pid, &st, 0); p.pid = -1; }
    }
    close_in(p);
    if (p.out_r >= 0) { ::close(p.out_r); p.out_r = -1; }
}

int wait_exit(Proc& p, int64_t timeout_ms) {
    if (p.pid <= 0) return 255;
    int64_t deadline = now_ms() + timeout_ms;
    int st = 0;
    for (;;) {
        pid_t r = waitpid(p.pid, &st, WNOHANG);
        if (r == p.pid) break;
        if (r < 0) return 255;
        if (now_ms() > deadline) { kill_proc(p); return 255; }
        sleep_ms(10);
    }
    p.pid = -1;
    close_in(p);
    if (p.out_r >= 0) { ::close(p.out_r); p.out_r = -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

int run(const std::vector<std::string>& argv, std::string* out, int64_t timeout_ms,
        const std::function<void(const std::string&)>& on_line) {
    Proc p;
    if (!spawn(argv, p)) return -1;
    close_in(p);
    std::string buf;
    size_t fed = 0;
    int64_t deadline = now_ms() + timeout_ms;
    auto feed = [&] {
        if (!on_line) return;
        size_t pos;
        while ((pos = buf.find('\n', fed)) != std::string::npos) {
            std::string line = buf.substr(fed, pos - fed);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            on_line(line);
            fed = pos + 1;
        }
    };
    for (;;) {
        int n = read_some(p, buf, 50);
        if (n > 0) { feed(); continue; }
        if (n < 0) break;   // EOF: the child closed its output
        if (now_ms() > deadline) { kill_proc(p); if (out) *out = buf; return 255; }
    }
    if (on_line && fed < buf.size()) { buf.push_back('\n'); feed(); buf.pop_back(); }
    int rc = wait_exit(p, std::max<int64_t>(1000, deadline - now_ms()));
    if (out) *out = buf;
    return rc;
}

static std::vector<std::string> ssh_opts() {
    // -F /dev/null and IdentitiesOnly: the guest takes LSM's own key only. The user's ssh config
    // and agent can offer enough other keys to hit the guest's auth-attempt limit.
    return {"-F", "/dev/null", "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=10",
            "-o", "ServerAliveCountMax=3"};
}

std::vector<std::string> ssh_argv(int port) {
    std::vector<std::string> a{"ssh", "-i", guest_key(), "-p", std::to_string(port)};
    for (auto& o : ssh_opts()) a.push_back(o);
    a.push_back("wsm@127.0.0.1");
    return a;
}

std::vector<std::string> scp_argv(int port) {
    std::vector<std::string> a{"scp", "-q", "-i", guest_key(), "-P", std::to_string(port)};
    for (auto& o : ssh_opts()) a.push_back(o);
    return a;
}

std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool write_file(const std::string& path, const std::string& data, int mode) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f) return false;
    }
    return ::chmod(path.c_str(), static_cast<mode_t>(mode)) == 0;
}

void log_line(const std::string& tag, const std::string& msg) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    std::time_t t = std::time(nullptr);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%H:%M:%S", std::localtime(&t));
    std::fprintf(stderr, "%s [%s] %s\n", ts, tag.c_str(), msg.c_str());
    std::fflush(stderr);
}

HostArea host_area() {
    HostArea a;
    if (!std::getenv("HYPRLAND_INSTANCE_SIGNATURE")) return a;
    std::string out;
    if (run({"hyprctl", "monitors", "-j"}, &out, 5000) != 0) return a;
    // One top-level object per monitor (nested ones, like activeWorkspace, end in "},\n").
    std::vector<std::string> mons;
    for (size_t pos = 0;;) {
        size_t next = out.find("\n},{", pos);
        mons.push_back(out.substr(pos, next == std::string::npos ? std::string::npos : next - pos));
        if (next == std::string::npos) break;
        pos = next + 4;
    }
    auto num = [](const std::string& m, const char* key, double& v) {
        std::smatch r;
        if (!std::regex_search(m, r, std::regex(std::string("\"") + key + "\": (-?[0-9.]+)"))) return false;
        v = std::stod(r[1]);
        return true;
    };
    // $LSM_MONITOR by name, else the largest monitor (not the focused one: macOS restarts
    // when its screen size changes, so the choice must not follow the focus around).
    const std::string want = env("MONITOR");
    double best = -1;
    for (const std::string& m : mons) {
        std::smatch nm;
        std::string name = std::regex_search(m, nm, std::regex("\"name\": \"([^\"]+)\"")) ? std::string(nm[1]) : "";
        double mw = 0, mh = 0;
        num(m, "width", mw); num(m, "height", mh);
        if (!want.empty() ? name != want : mw * mh <= best) continue;
        best = mw * mh;
        double x, y, w, h, sc = 1;
        if (!num(m, "x", x) || !num(m, "y", y) || !num(m, "width", w) || !num(m, "height", h)) continue;
        num(m, "scale", sc);
        int rl = 0, rt = 0, rr = 0, rb = 0;
        std::smatch r;
        if (std::regex_search(m, r, std::regex("\"reserved\": \\[(\\d+), (\\d+), (\\d+), (\\d+)\\]"))) {
            rl = std::stoi(r[1]); rt = std::stoi(r[2]); rr = std::stoi(r[3]); rb = std::stoi(r[4]);
        }
        a.name = name;
        a.x = static_cast<int>(x) + rl;
        a.y = static_cast<int>(y) + rt;
        a.w = static_cast<int>(w / sc) - rl - rr;
        a.h = static_cast<int>(h / sc) - rt - rb;
        a.ok = a.w > 0 && a.h > 0;
    }
    return a;
}

} // namespace lsm::lnx
