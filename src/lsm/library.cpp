#include "library.hpp"

#include "qmp.hpp"
#include "util.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <regex>
#include <set>
#include <sstream>

namespace lsm::lnx {

namespace fs = std::filesystem;

bool valid_bundle_id(const std::string& id) {
    bool ok = !id.empty() && id.size() <= 255 && id[0] != '.';
    for (char c : id) ok &= std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_';
    return ok;
}

std::string icon_file(const std::string& id) { return lsm_root() + "/icons/" + id + ".png"; }

static std::string catalog_file() { return lsm_root() + "/apps.tsv"; }

static std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> f;
    std::istringstream in(line);
    for (std::string part; std::getline(in, part, '\t');) f.push_back(part);
    if (!line.empty() && line.back() == '\t') f.emplace_back();
    return f;
}

static bool one_line(const std::string& s) {
    return std::none_of(s.begin(), s.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; });
}

// "id\tname\tversion\tpath\tsystem\tcategory", one app per line.
std::vector<MacApp> load_catalog() {
    std::vector<MacApp> apps;
    std::istringstream in(read_file(catalog_file()));
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        auto f = split_tabs(line);
        if (f.size() < 5 || !valid_bundle_id(f[0])) continue;
        apps.push_back({f[0], f[1], f[2], f[3], f.size() > 5 ? f[5] : "", f[4] == "1"});
    }
    return apps;
}

bool save_catalog(const std::vector<MacApp>& apps) {
    std::string out = "# LSM's list of the Mac apps in the runtime (lsm apps --refresh rewrites it)\n";
    for (auto& a : apps) {
        if (!valid_bundle_id(a.id) || !one_line(a.name + a.version + a.path + a.category)) continue;
        out += a.id + "\t" + a.name + "\t" + a.version + "\t" + a.path + "\t" + (a.system ? "1" : "0") + "\t" + a.category + "\n";
    }
    const std::string tmp = catalog_file() + ".tmp";
    if (!write_file(tmp, out)) return false;
    std::error_code ec;
    fs::rename(tmp, catalog_file(), ec);
    return !ec;
}

const MacApp* find_app(const std::vector<MacApp>& apps, const std::string& id) {
    for (auto& a : apps)
        if (a.id == id) return &a;
    return nullptr;
}

bool refresh_catalog(std::vector<MacApp>& apps, std::string& err) {
    if (!fs::exists(guest_key())) { err = "macOS isn't set up yet"; return false; }
    AwakeHold hold;
    const bool was_paused = runtime_paused();
    if (was_paused) {
        std::string wake_err;
        if (!wake_runtime({}, &wake_err)) {
            err = wake_err.empty() ? "couldn't wake paused macOS" : wake_err;
            return false;
        }
    }
    auto ssh = [](const std::string& cmd, std::string* out, int64_t timeout) {
        auto a = ssh_argv(kSshPort);
        a.push_back(cmd);
        return run(a, out, timeout);
    };
    std::string out;
    int mk_rc = ssh("mkdir -p ~/Library/Caches/LSM/icons", &out, 20000);
    if (mk_rc != 0 && was_paused) {
        sleep_ms(500);
        out.clear();
        mk_rc = ssh("mkdir -p ~/Library/Caches/LSM/icons", &out, 20000);
    }
    if (mk_rc != 0) { err = "macOS isn't reachable yet"; return false; }
    auto cp = scp_argv(kSshPort);
    cp.push_back(guest_scripts_dir() + "/agent/lsm-apps.sh");
    cp.push_back("wsm@127.0.0.1:Library/Caches/LSM/lsm-apps.sh");
    if (run(cp, &out, 30000) != 0) { err = "couldn't copy the app lister into macOS: " + out; return false; }
    // The first run draws every icon (~12 s for macOS's own 67 apps).
    if (ssh("zsh ~/Library/Caches/LSM/lsm-apps.sh", &out, 180000) != 0) { err = "macOS couldn't list its apps: " + out; return false; }

    std::vector<MacApp> found;
    std::vector<std::string> fetch;
    std::istringstream lines(out);
    for (std::string l; std::getline(lines, l);) {
        if (l.rfind("APP ", 0) != 0) continue;
        auto f = split_tabs(l.substr(4));
        if (f.size() < 6 || !valid_bundle_id(f[0])) continue;
        found.push_back({f[0], f[1], f[2], f[3], f.size() > 6 ? f[6] : "", f[4] == "1"});
        if (f[5] == "1" || !fs::exists(icon_file(f[0]))) fetch.push_back(f[0]);
    }
    if (found.empty()) { err = "macOS listed no apps: " + out; return false; }

    // New and redrawn icons in one stream. The names come from checked bundle ids.
    if (!fetch.empty()) {
        std::error_code ec;
        fs::create_directories(lsm_root() + "/icons", ec);
        std::string remote = "cd ~/Library/Caches/LSM/icons && tar -cf -";
        for (auto& id : fetch) remote += " " + sh_quote(id + ".png");
        remote += " 2>/dev/null";
        std::string ssh_cmd;
        for (auto& a : ssh_argv(kSshPort)) ssh_cmd += sh_quote(a) + " ";
        std::string tar_out;
        if (run({"sh", "-c", ssh_cmd + sh_quote(remote) + " | tar -xf - -C " + sh_quote(lsm_root() + "/icons")}, &tar_out, 120000) != 0)
            log_line("apps", "couldn't copy every icon: " + tar_out);
    }
    if (!save_catalog(found)) { err = "couldn't save " + catalog_file(); return false; }
    apps = std::move(found);
    return true;
}

bool runtime_set_up() {
    return fs::exists(vm_dir(default_vm()) + "/vm.toml") && fs::exists(lsm_root() + "/runtime-ready");
}

bool runtime_running() {
    const std::string sock = vm_dir(default_vm()) + "/qmp.sock";
    return fs::exists(sock) && QmpClient(sock).alive();
}

bool qmp_status_is_paused(const std::string& reply) {
    size_t pos = 0;
    while ((pos = reply.find("\"status\"", pos)) != std::string::npos) {
        size_t i = pos + 8;
        while (i < reply.size() && (reply[i] == ' ' || reply[i] == '\t' || reply[i] == '\r' || reply[i] == '\n')) ++i;
        if (i < reply.size() && reply[i] == ':') {
            ++i;
            while (i < reply.size() && (reply[i] == ' ' || reply[i] == '\t' || reply[i] == '\r' || reply[i] == '\n')) ++i;
            if (reply.compare(i, 8, "\"paused\"") == 0) return true;
        }
        pos += 8;
    }
    return false;
}

bool runtime_paused(const std::string& vm) {
    std::string reply;
    if (session_request("status", reply, 1000) && reply.find("\"paused\":true") != std::string::npos)
        return true;
    reply.clear();
    const std::string target_vm = vm.empty() ? default_vm() : vm;
    if (QmpClient(vm_dir(target_vm) + "/qmp.sock").execute(R"({"execute":"query-status"})", reply, 1000))
        return qmp_status_is_paused(reply);
    return false;
}

bool wake_runtime(const std::string& vm, std::string* err) {
    std::string reply;
    if (session_request("wake", reply, 3000)) {
        if (reply == "ok") return true;
        if (err) *err = reply.empty() ? "could not resume paused macOS" : reply;
        return false;
    }
    const std::string target_vm = vm.empty() ? default_vm() : vm;
    const std::string sock = vm_dir(target_vm) + "/qmp.sock";
    reply.clear();
    std::string qmp_err;
    if (!QmpClient(sock).execute(R"({"execute":"query-status"})", reply, 1500, &qmp_err)) {
        if (err) *err = qmp_err;
        return false;
    }
    if (!qmp_status_is_paused(reply)) return true;
    reply.clear();
    if (!QmpClient(sock).execute(R"({"execute":"cont"})", reply, 3000, &qmp_err)) {
        if (err) *err = qmp_err.empty() ? "could not resume paused macOS" : qmp_err;
        return false;
    }
    return true;
}

std::string awake_holds_dir() {
    // Store alongside lsm.sock under lsm_root() so CLI calls without XDG_RUNTIME_DIR
    // (cron, SSH, systemd services) coordinate with an active desktop session.
    return lsm_root() + "/awake-holds";
}

namespace {
std::atomic<uint64_t> g_hold_seq{0};
} // namespace

AwakeHold::AwakeHold() {
    const std::string dir = awake_holds_dir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string id = std::to_string(getpid()) + "-" + std::to_string(++g_hold_seq);
    const std::string tmp = dir + "/.tmp-" + id;
    const std::string final_path = dir + "/hold-" + id + ".lock";
    int fd = ::open(tmp.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        ::unlink(tmp.c_str());
        return;
    }
    // Publish the lock file only after LOCK_EX is held, so count_awake_holds() never sees an unlocked live file.
    if (::rename(tmp.c_str(), final_path.c_str()) != 0) {
        ::close(fd);
        ::unlink(tmp.c_str());
        return;
    }
    fd_ = fd;
    path_ = final_path;
}

void AwakeHold::release() {
    if (fd_ >= 0) {
        if (!path_.empty()) ::unlink(path_.c_str());
        ::close(fd_);
        fd_ = -1;
        path_.clear();
    }
}

AwakeHold::~AwakeHold() { release(); }

AwakeHold::AwakeHold(AwakeHold&& other) noexcept : fd_(other.fd_), path_(std::move(other.path_)) {
    other.fd_ = -1;
    other.path_.clear();
}

AwakeHold& AwakeHold::operator=(AwakeHold&& other) noexcept {
    if (this != &other) {
        release();
        fd_ = other.fd_;
        path_ = std::move(other.path_);
        other.fd_ = -1;
        other.path_.clear();
    }
    return *this;
}

int count_awake_holds() {
    const std::string dir = awake_holds_dir();
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    int active = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("hold-") || !name.ends_with(".lock")) continue;
        const std::string path = entry.path().string();
        // O_RDWR avoids EBADF from flock(LOCK_EX) on NFS mounts where a writable fd is required.
        int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            // Unlocked hold-* file belongs to a terminated process; reap it safely.
            ::unlink(path.c_str());
        } else if (errno == EWOULDBLOCK || errno == EAGAIN) {
            ++active;
        }
        ::close(fd);
    }
    return active;
}

std::string session_socket() { return lsm_root() + "/lsm.sock"; }

bool session_request(const std::string& line, std::string& reply, int timeout_ms) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, session_socket().c_str(), sizeof(a.sun_path) - 1);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { close(s); return false; }
    std::string l = line + "\n";
    if (write(s, l.data(), l.size()) < 0) { close(s); return false; }
    char buf[65536];
    ssize_t n;
    while ((n = read(s, buf, sizeof(buf))) > 0) reply.append(buf, static_cast<size_t>(n));
    close(s);
    while (!reply.empty() && reply.back() == '\n') reply.pop_back();
    return true;
}

std::vector<std::string> open_bundles(const std::string& status_json) {
    std::set<std::string> ids;
    static const std::regex re("\"bundle\":\"([A-Za-z0-9._-]+)\"");
    for (auto it = std::sregex_iterator(status_json.begin(), status_json.end(), re); it != std::sregex_iterator(); ++it)
        ids.insert((*it)[1]);
    return {ids.begin(), ids.end()};
}

} // namespace lsm::lnx
