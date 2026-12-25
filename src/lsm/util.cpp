#include "util.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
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

std::string config_path() {
    return env_or("XDG_CONFIG_HOME", home() + "/.config") + "/lsm/config";
}

// "key = value" lines; # starts a comment.
static std::map<std::string, std::string> read_config() {
    std::map<std::string, std::string> kv;
    std::stringstream ss(read_file(config_path()));
    std::string line;
    auto trim = [](std::string s) {
        s.erase(0, s.find_first_not_of(" \t"));
        s.erase(s.find_last_not_of(" \t\r") + 1);
        return s;
    };
    while (std::getline(ss, line)) {
        if (auto c = line.find('#'); c != std::string::npos) line.erase(c);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (std::string k = trim(line.substr(0, eq)); !k.empty()) kv[k] = trim(line.substr(eq + 1));
    }
    return kv;
}

std::string setting(const std::string& key) {
    std::string var;
    for (char c : key) var += c == '-' ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (std::string v = env(var.c_str()); !v.empty()) return v;
    auto kv = read_config();
    auto it = kv.find(key);
    return it == kv.end() ? std::string() : it->second;
}

bool set_setting(const std::string& key, const std::string& value) {
    auto kv = read_config();
    if (value.empty()) kv.erase(key);
    else kv[key] = value;
    std::string out;
    for (auto& [k, v] : kv) out += k + " = " + v + "\n";
    fs::create_directories(fs::path(config_path()).parent_path());
    return write_file(config_path(), out);
}

bool tiling_enabled() {
    return setting("window-mode") == "tiled";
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
    for (const std::string& c : {home() + "/.local/bin/reims-ctl", home() + "/.cargo/bin/reims-ctl"})
        if (fs::exists(c)) return c;
    return "reims-ctl";
}

namespace {
bool hypr_socket_live(const std::string& path) {
    if (path.size() >= sizeof(sockaddr_un{}.sun_path)) return false;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    const bool ok = rc == 0 || errno == EAGAIN;   // EAGAIN: alive, its accept queue is full
    ::close(fd);
    return ok;
}
} // namespace

std::string hyprland_signature() {
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt) return {};
    const std::string base = std::string(rt) + "/hypr";
    if (const char* sig = std::getenv("HYPRLAND_INSTANCE_SIGNATURE"); sig && *sig) {
        if (hypr_socket_live(base + "/" + sig + "/.socket2.sock")) return sig;
    }
    // Another desktop's session can have a nested Hyprland running: that one isn't ours.
    if (const char* desktop = std::getenv("XDG_CURRENT_DESKTOP"); desktop && *desktop) {
        std::string d = desktop;
        for (char& c : d) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (d.find("hyprland") == std::string::npos) return {};
    }
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return {};
    std::string best;
    fs::file_time_type best_time{};
    for (const auto& entry : fs::directory_iterator(base, ec)) {
        if (!entry.is_directory(ec)) continue;
        const fs::path sock = entry.path() / ".socket2.sock";
        if (!fs::exists(sock, ec) || !hypr_socket_live(sock.string())) continue;
        const auto mtime = fs::last_write_time(sock, ec);
        if (best.empty() || (!ec && mtime > best_time)) {
            best = entry.path().filename().string();
            best_time = mtime;
        }
    }
    if (!best.empty()) ::setenv("HYPRLAND_INSTANCE_SIGNATURE", best.c_str(), 1);
    return best;
}

namespace {
// A quoted TOML string value on a "key = \"value\"" line; empty when the line isn't that key.
std::string toml_str(const std::string& line, const char* key) {
    size_t i = line.find_first_not_of(" \t");
    const size_t n = std::strlen(key);
    if (i == std::string::npos || line.compare(i, n, key) != 0) return {};
    i = line.find_first_not_of(" \t", i + n);
    if (i == std::string::npos || line[i] != '=') return {};
    const size_t q = line.find('"', i), e = q == std::string::npos ? q : line.rfind('"');
    return (q == std::string::npos || e <= q) ? std::string() : line.substr(q + 1, e - q - 1);
}
} // namespace

std::string vm_dir(const std::string& vm) {
    // reims-ctl's registry names each VM's folder, which `create --dir` can put anywhere.
    std::istringstream reg(read_file(env_or("XDG_CONFIG_HOME", home() + "/.config") + "/reims-ctl/vms.toml"));
    std::string line, name, dir;
    auto match = [&] { return name == vm && !dir.empty(); };
    while (std::getline(reg, line)) {
        if (line.find("[[vm]]") != std::string::npos) {
            if (match()) return dir;
            name.clear(); dir.clear();
        } else if (std::string v = toml_str(line, "name"); !v.empty()) name = v;
        else if (std::string v = toml_str(line, "dir"); !v.empty()) dir = v;
    }
    if (match()) return dir;
    // Not made yet: where setup will make it (the setup screen's choice).
    if (vm == "lsm-default")
        if (std::string d = setting("vm-dir"); !d.empty()) return d;
    return default_vm_dir(vm);
}
std::string default_vm_dir(const std::string& vm) {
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
    // getenv, not env(): env() reads $LSM_<name>.
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    std::string base = xdg ? xdg : "";
    if (base.empty()) base = "/tmp/lsm-" + std::to_string(getuid());
    std::string d = base + "/lsm";
    std::error_code ec;
    fs::create_directories(d, ec);
    fs::permissions(d, fs::perms::owner_all, ec);
    return d;
}

std::string running_qmp_socket(const std::string& vm, const char* channel) {
    const std::string pid = read_file(vm_dir(vm) + "/qemu.pid");
    if (pid.empty() || std::atoi(pid.c_str()) <= 0) return {};
    const std::string cmdline = read_file("/proc/" + std::to_string(std::atoi(pid.c_str())) + "/cmdline");
    const std::string tail = std::string("-") + channel + ".sock";
    std::vector<std::string> args;
    for (size_t at = 0; at < cmdline.size();) {
        size_t end = cmdline.find('\0', at);
        if (end == std::string::npos) end = cmdline.size();
        args.push_back(cmdline.substr(at, end - at));
        at = end + 1;
    }
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] != "-qmp" || args[i + 1].rfind("unix:", 0) != 0) continue;
        std::string path = args[i + 1].substr(5, args[i + 1].find(',') - 5);
        if (path.size() > tail.size() && path.compare(path.size() - tail.size(), tail.size(), tail) == 0 && fs::exists(path))
            return path;
    }
    return {};
}
std::string qmp_socket(const std::string& vm, const char* channel) {
    const std::string here = runtime_dir() + "/" + vm + "-" + channel + ".sock";
    if (fs::exists(here)) return here;
    // A QEMU started from another session ($XDG_RUNTIME_DIR unset) or by an older LSM (sockets in
    // the VM folder) keeps its sockets where it made them: use those rather than the shared monitor.
    if (std::string p = running_qmp_socket(vm, channel); !p.empty()) return p;
    return here;
}

std::string guest_key() { return lsm_root() + "/guest/id_ed25519"; }

std::string self_dir() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return {};
    exe[n] = 0;
    return fs::path(exe).parent_path().string();
}

std::string guest_scripts_dir() {
    if (std::string e = env("GUEST_DIR"); !e.empty()) return e;
    // Next to the binary (installed: <prefix>/share/lsm/lsm-guest), else the source tree.
    if (std::string d = self_dir(); !d.empty()) {
        fs::path p(d);
        for (auto c : {p / "../share/lsm/lsm-guest", p / "lsm-guest"})
            if (fs::exists(c / "provision")) return fs::weakly_canonical(c).string();
    }
    return LSM_SOURCE_DIR "/src/lsm-guest";
}

std::string prepare_script() {
    // Installed: <prefix>/share/lsm/lsm-prepare.sh, else the source tree.
    if (std::string d = self_dir(); !d.empty())
        for (auto c : {fs::path(d) / "../share/lsm/lsm-prepare.sh", fs::path(d) / "lsm-prepare.sh"})
            if (fs::exists(c)) return fs::weakly_canonical(c).string();
    const std::string src = LSM_SOURCE_DIR "/src/lsm/lsm-prepare.sh";
    return fs::exists(src) ? src : std::string();
}

std::string vsock_sftp_helper() {
    if (std::string d = self_dir(); !d.empty())
        for (auto c : {fs::path(d) / "../share/lsm/lsm-vsock-sftp", fs::path(d) / "lsm-vsock-sftp"})
            if (fs::exists(c)) return fs::weakly_canonical(c).string();
    const fs::path user_copy = fs::path(lsm_root()) / "lsm-vsock-sftp";
    if (fs::exists(user_copy)) return fs::weakly_canonical(user_copy).string();
    const std::string src = LSM_SOURCE_DIR "/scripts/lsm-vsock-sftp";
    return fs::exists(src) ? src : std::string();
}

uint32_t vm_vsock_cid(const std::string& vm) {
    const std::string toml = read_file(vm_dir(vm) + "/vm.toml");
    std::smatch m;
    if (std::regex_search(toml, m, std::regex("guest-cid=([0-9]+)"))) {
        try {
            return static_cast<uint32_t>(std::stoul(m[1].str()));
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

// The helper starts through `env python3`; without it the mount has to go over TCP.
static bool have_python3() {
    std::stringstream dirs(std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin");
    for (std::string d; std::getline(dirs, d, ':');)
        if (!d.empty() && access((d + "/python3").c_str(), X_OK) == 0) return true;
    return false;
}

std::string mount_path(const std::string& path) {
    std::error_code ec;
    fs::path p = fs::absolute(path, ec).lexically_normal();
    if (!p.has_filename()) p = p.parent_path();   // trailing slash
    const fs::path parent = fs::weakly_canonical(p.parent_path(), ec);
    return ec ? p.string() : (parent / p.filename()).string();
}

bool is_mounted(const std::string& path) {
    const std::string want = mount_path(path);
    std::istringstream lines(read_file("/proc/self/mountinfo"));
    for (std::string l; std::getline(lines, l);) {
        std::istringstream f(l);
        std::string skip, raw, at;
        f >> skip >> skip >> skip >> skip >> raw;
        for (size_t i = 0; i < raw.size(); ++i) {   // space, tab, newline and backslash are \ooo
            if (raw[i] == '\\' && i + 3 < raw.size()) {
                at += static_cast<char>(std::stoi(raw.substr(i + 1, 3), nullptr, 8));
                i += 3;
            } else {
                at += raw[i];
            }
        }
        if (at == want) return true;
    }
    return false;
}

std::vector<std::string> sshfs_mount_argv(const std::string& vm, const std::string& target, int ssh_port) {
    const std::string helper = vsock_sftp_helper();
    const bool force_tcp = env("MOUNT_TRANSPORT") == "tcp";
    if (!force_tcp && !helper.empty() && have_python3() && fs::exists("/dev/vsock") && vm_vsock_cid(vm) > 0) {
        return {
            "sshfs",
            "-o", "ssh_command=" + helper,
            "-o", "reconnect,cache=yes,kernel_cache,compression=no",
            "wsm@127.0.0.1:/Users/wsm", target
        };
    }
    return {
        "sshfs",
        "-o", "IdentityFile=" + guest_key(),
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "reconnect,ServerAliveInterval=15,cache=yes,kernel_cache,compression=no",
        "-p", std::to_string(ssh_port),
        "wsm@127.0.0.1:/Users/wsm", target
    };
}

namespace {
// Live children (each leads its own process group), for the signal handler below. Fixed slots,
// so the handler only reads atomics.
std::atomic<int> g_kids[64];
void remember_child(int pid) {
    for (auto& k : g_kids) { int z = 0; if (k.compare_exchange_strong(z, pid)) return; }
}
void forget_child(int pid) {
    for (auto& k : g_kids) { int v = pid; if (k.compare_exchange_strong(v, 0)) return; }
}
extern "C" void end_children(int sig) {
    for (auto& k : g_kids) if (int pid = k.load(); pid > 0) ::kill(-pid, SIGTERM);
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}
} // namespace

void end_children_on_signals() {
    struct sigaction sa{};
    sa.sa_handler = end_children;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGTERM, SIGINT, SIGHUP}) sigaction(sig, &sa, nullptr);
}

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
    remember_child(pid);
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
    const pid_t r = waitpid(p.pid, &st, WNOHANG);
    if (r == p.pid) forget_child(p.pid);
    return r == 0;
}

void kill_proc(Proc& p) {
    if (p.pid > 0) {
        forget_child(p.pid);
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
        if (r == p.pid) { forget_child(p.pid); break; }
        if (r < 0) { forget_child(p.pid); return 255; }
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
    // One master connection carries every session: a new one costs about 20 ms instead of the
    // 250 ms of a fresh handshake. The master outlives the command that started it for a while,
    // and dies with the guest; the next command then starts a new one.
    return {"-F", "/dev/null", "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=10",
            "-o", "ServerAliveCountMax=3", "-o", "ControlMaster=auto",
            "-o", "ControlPath=" + runtime_dir() + "/ssh-%C", "-o", "ControlPersist=600"};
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
    if (hyprland_signature().empty()) return a;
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
