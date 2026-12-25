// lsm — LSM, the Linux Subsystem for macOS: macOS apps as Linux desktop windows.
//
//   lsm doctor                     checks this host and the runtime
//   lsm setup --accept-license     downloads macOS from Apple and sets up the runtime (unattended)
//   lsm run [app ...]              starts the runtime and shows its app windows (stays running)
//   lsm open <app>                 opens a Mac app (bundle id, name or /path) in the running session
//   lsm install <file>             installs a .dmg/.pkg/.zip/.app into the runtime
//   lsm apps [--refresh]           lists the Mac apps in the runtime
//   lsm app <bundle> [what [value]] shows or changes how a Mac app sits on this desktop
//   lsm desktop <bundle> [name]    adds a launcher entry for a Mac app
//   lsm shell [command]            a shell (or one command) inside the runtime
//   lsm screenshot|move|click|drag|scroll|key|type   see and drive the runtime's screen
//   lsm stop                       shuts the runtime down
#include "desktop.hpp"
#include "computer_use.hpp"
#include "library.hpp"
#include "provision.hpp"
#include "setup_status.hpp"
#include "qmp.hpp"
#include "sdl_presenter.hpp"
#include "streamer.hpp"
#include "util.hpp"

#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using namespace lsm::lnx;

namespace {

const std::string kVm = default_vm();

int reims(const std::string& a1, const std::vector<std::string>& rest = {}, std::string* out = nullptr) {
    std::vector<std::string> argv{reims_ctl_bin(), a1};
    for (auto& r : rest) argv.push_back(r);
    return run(argv, out, 600000);
}

bool vm_running() { return QmpClient(vm_dir(kVm) + "/qmp.sock").alive(); }

bool ssh_ready(int timeout_ms = 15000) {
    auto a = ssh_argv(kSshPort);
    a.push_back("true");
    return run(a, nullptr, timeout_ms) == 0;
}

// Shuts macOS down from inside, then lets reims-ctl clean up. The ACPI power button alone can
// leave macOS waiting until reims-ctl powers it off after 90 s, and after such a hard stop the
// next login waits 60 s on macOS's "reopen windows" warning.
bool stop_runtime() {
    std::string r;
    QmpClient(vm_dir(kVm) + "/qmp.sock").execute("{\"execute\":\"cont\"}", r);   // a paused guest can't shut down
    if (vm_running() && ssh_ready(5000)) {
        auto a = ssh_argv(kSshPort);
        a.push_back("sudo -n /sbin/shutdown -h now >/dev/null 2>&1");
        run(a, nullptr, 10000);
        for (int i = 0; i < 450 && vm_running(); ++i) sleep_ms(100);
    }
    return !vm_running() || reims("stop", {kVm}) == 0;
}

// LSM's QEMU options: frames pushed by QEMU's VNC server,
// zero writes stored as nothing, two QMP sockets of LSM's own (input, frame capture), and no
// window for macOS's own screen once it is set up.
// The runtime's screen in points, so macOS sizes and places windows for the host's monitor:
// $LSM_RESOLUTION (WxH), else the monitor's usable area plus macOS's (hidden) menu bar.
std::string wanted_resolution(const HostArea& a) {
    if (!env("RESOLUTION").empty()) return env("RESOLUTION");
    if (!a.ok) return {};
    return std::to_string(a.w & ~7) + "x" + std::to_string((a.h + kMenuBarPt) & ~1);
}

std::string current_resolution() {
    std::string toml = read_file(vm_dir(kVm) + "/vm.toml");
    auto p = toml.find("resolution = \"");
    if (p == std::string::npos) return {};
    p += 14;
    return toml.substr(p, toml.find('"', p) - p);
}

int configured_idle_pause_secs() {
    std::string raw = env("IDLE_PAUSE_SECS");
    if (raw.empty()) raw = setting("idle-pause");
    if (raw.empty()) return 0;
    try {
        size_t pos = 0;
        const int v = std::stoi(raw, &pos);
        return (pos == raw.size() && v >= 0) ? v : 0;
    } catch (...) {
        return 0;
    }
}

void apply_profile() {
    const std::string d = vm_dir(kVm);
    if (std::string want = wanted_resolution(host_area()); !want.empty() && want != current_resolution()) {
        log_line("lsm", "macOS's screen: " + want + " (fits the host monitor)");
        reims("set", {kVm, "--resolution", want});
    }
    std::string toml = read_file(d + "/vm.toml");
    if (fs::exists(lsm_root() + "/runtime-ready") && toml.find("REIMS_VGPU_WINDOW = \"0\"") == std::string::npos)
        reims("set", {kVm, "--env", "REIMS_VGPU_WINDOW=0"});
    const std::string cap = qmp_socket(kVm, "cap");
    // vsock carries LSMCapture's frames (see independent_capture.hpp) where the host has it.
    const std::string vsock = "vhost-vsock-pci,guest-cid=" + std::to_string(kVsockCid);
    const bool can_vsock = access("/dev/vhost-vsock", R_OK | W_OK) == 0;
    if (toml.find(cap) == std::string::npos || (can_vsock && toml.find(vsock) == std::string::npos))
        reims("set", {kVm, "--extra-args", "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -qmp unix:" +
                    qmp_socket(kVm, "in") + ",server=on,wait=off -qmp unix:" + cap + ",server=on,wait=off" +
                    (can_vsock ? " -device " + vsock : "")});
}

bool ensure_running() {
    if (!fs::exists(vm_dir(kVm) + "/vm.toml")) {
        std::cerr << "The macOS runtime isn't set up yet. Run: lsm setup --accept-license\n";
        return false;
    }
    // A runtime started for another monitor size: start it again at this one's.
    if (vm_running()) {
        std::string want = wanted_resolution(host_area());
        if (!want.empty() && want != current_resolution() && env("KEEP_RESOLUTION").empty()) {
            log_line("lsm", "restarting macOS for this monitor (" + want + "); LSM_KEEP_RESOLUTION=1 skips this");
            stop_runtime();
        }
    }
    if (!vm_running()) {
        apply_profile();
        log_line("lsm", "starting the macOS runtime");
        std::string out;
        bool started = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (reims("start", {kVm}, &out) == 0) {
                started = true;
                break;
            }
            // After a clean shutdown, QMP can close before systemd releases QEMU's scope.
            if (out.find("though its pid file names no running QEMU") == std::string::npos) break;
            if (attempt < 2) sleep_ms(300);
        }
        if (!started) { std::cerr << out << "\nThe macOS runtime didn't start.\n"; return false; }
    } else {
        wake_runtime(kVm);
        // QEMU also stops the VM itself, for example as io-error when the disk is full: resume that too.
        std::string r;
        QmpClient(vm_dir(kVm) + "/qmp.sock").execute(R"({"execute":"cont"})", r);
    }
    return true;
}

std::string wait_for_capture(Streamer& st, int attempts) {
    for (int i = 0; i < attempts && st.running() && !st.watching(); ++i) {
        if (auto error = st.capture_error(); !error.empty()) return error;
        sleep_ms(100);
    }
    return st.running() && st.watching() ? "" : "macOS capture is not ready";
}

// The running session's control socket: one line per request ("open <app>"), one line back.
void serve(Streamer& st, SdlPresenter& view, int lsock) {
    struct Client {
        std::thread t;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Client> clients;
    auto reap_done = [&] {
        for (auto it = clients.begin(); it != clients.end();) {
            if (it->done->load()) {
                if (it->t.joinable()) it->t.join();
                it = clients.erase(it);
            } else {
                ++it;
            }
        }
    };
    for (;;) {
        int c = accept4(lsock, nullptr, nullptr, SOCK_CLOEXEC);
        reap_done();
        if (c < 0) break;
        timeval tv{5, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        auto done = std::make_shared<std::atomic<bool>>(false);
        clients.push_back({std::thread([&st, &view, c, done] {
            std::string req;
            char buf[4096];
            ssize_t n;
            while ((n = read(c, buf, sizeof(buf))) > 0) {
                req.append(buf, static_cast<size_t>(n));
                if (req.find('\n') != std::string::npos) break;
            }
            while (!req.empty() && (req.back() == '\n' || req.back() == '\r')) req.pop_back();
            if (req == "hold") {
                st.add_awake_hold();
                const char ok[] = "ok\n";
                ssize_t w = write(c, ok, sizeof(ok) - 1);
                (void)w;
                while (st.running()) {
                    pollfd pfd{c, POLLIN, 0};
                    int pr = poll(&pfd, 1, 50);
                    if (pr > 0) {
                        char tmp[64];
                        if (read(c, tmp, sizeof(tmp)) <= 0) break;
                    } else if (pr < 0 && errno != EINTR) {
                        break;
                    }
                }
                st.release_awake_hold();
                close(c);
                done->store(true);
                return;
            }
            std::string reply;
            if (req.rfind("open ", 0) == 0) {
                st.wake_vm();
                auto err = wait_for_capture(st, 600);
                reply = err.empty() && st.launch_app(req.substr(5), err) ? "ok" : "error " + err;
            } else if (req == "wake") {
                reply = st.wake_vm() ? "ok" : "error could not resume macOS";
            } else if (req == "status") {
                reply = st.debug_json();
            } else if (req == "quit") {
                reply = "ok";
                view.quit();
            } else {
                reply = "error unknown request";
            }
            reply += "\n";
            ssize_t w = write(c, reply.data(), reply.size());
            (void)w;
            close(c);
            done->store(true);
        }), done});
    }
    for (auto& cl : clients)
        if (cl.t.joinable()) cl.t.join();
}

int listen_control() {
    const std::string p = session_socket();
    fs::create_directories(lsm_root());
    unlink(p.c_str());
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, p.c_str(), sizeof(a.sun_path) - 1);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(s, 8) != 0) { close(s); return -1; }
    return s;
}

// Sends a request to a running `lsm run`. Returns false when none is running.
bool request(const std::string& line, std::string& reply) { return session_request(line, reply); }

int cmd_pause() {
    std::string reply;
    session_request("quit", reply, 2000);
    const auto deadline = now_ms() + 5000;
    while (session_request("status", reply, 250)) {
        if (now_ms() >= deadline) {
            std::cerr << "The LSM window session did not close. macOS is still running.\n";
            return 1;
        }
        reply.clear();
        sleep_ms(50);
    }
    if (!QmpClient(vm_dir(kVm) + "/qmp.sock").execute(R"({"execute":"stop"})", reply)) {
        std::cerr << "Could not pause macOS. Is the runtime running?\n";
        return 1;
    }
    return 0;
}

int cmd_wake() {
    std::string reply;
    if (request("wake", reply)) {
        std::cout << reply << "\n";
        return reply == "ok" ? 0 : 1;
    }
    if (!QmpClient(vm_dir(kVm) + "/qmp.sock").execute(R"({"execute":"cont"})", reply)) {
        std::cerr << "Could not resume macOS. Is the runtime running?\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}

CaptureMode configured_capture_mode() {
    return setting("capture-mode") == "independent" ? CaptureMode::Independent : CaptureMode::DesktopCrop;
}

int cmd_run(const std::vector<std::string>& apps, CaptureMode mode = configured_capture_mode(),
            bool explicit_mode = false, int idle_pause_secs = configured_idle_pause_secs()) {
    std::string reply;
    if (request("status", reply)) {
        if (explicit_mode && reply.find(mode == CaptureMode::Independent ? "\"capture\":\"independent\"" :
                                                                        "\"capture\":\"desktop-crop\"") == std::string::npos) {
            std::cerr << "A session is already running with a different capture mode. Run lsm disconnect, then start the new session.\n";
            return 1;
        }
        // Already running: hand the apps to that session.
        for (auto& a : apps) { reply.clear(); request("open " + a, reply); std::cout << a << ": " << reply << "\n"; }
        return 0;
    }
    if (!fs::exists(guest_key())) { std::cerr << "No runtime key; run: lsm setup --accept-license\n"; return 1; }
    if (!ensure_running()) return 1;
    SdlPresenter view;
    view.set_inline_modals(setting("inline-modals") != "off");
    view.set_background_clipboard(setting("background-clipboard") == "on");
    if (tiling_enabled()) {
        view.set_tiling(true);
        log_line("lsm", "window-mode = tiled (experimental): Hyprland tiles the windows; `lsm config window-mode floating` turns it off");
    }
    std::string err;
    if (!view.init(err)) { std::cerr << "SDL: " << err << "\n"; return 1; }
    Streamer st(view, kVm, kSshPort, mode);
    st.set_idle_pause_secs(idle_pause_secs);
    if (idle_pause_secs > 0)
        log_line("lsm", "idle-pause enabled (" + std::to_string(idle_pause_secs) + "s with 0 visible windows)");
    view.attach(&st);
    st.start(apps);
    int ls = listen_control();
    std::thread srv;
    if (ls >= 0) srv = std::thread(serve, std::ref(st), std::ref(view), ls);
    std::thread launch;
    if (!apps.empty()) {
        launch = std::thread([&st, apps] {
            if (const auto error = wait_for_capture(st, 3000); !error.empty()) {
                if (st.running()) log_line("lsm", "couldn't open apps: " + error);
            } else {
                for (auto& a : apps) {
                    if (!st.running() || !st.watching()) break;
                    std::string e;
                    if (!st.launch_app(a, e)) log_line("lsm", "couldn't open " + a + ": " + e);
                }
            }
            st.initial_launch_complete();
        });
    }
    log_line("lsm", "waiting for macOS (first start can take a minute); Ctrl+C to quit (the runtime keeps running)");
    view.loop();
    if (ls >= 0) {
        unlink(session_socket().c_str());
        shutdown(ls, SHUT_RDWR);
        close(ls);
    }
    st.stop();
    if (srv.joinable()) srv.join();
    if (launch.joinable()) launch.join();
    return 0;
}

int cmd_open(const std::string& app) {
    std::string reply;
    if (request("open " + app, reply)) {
        std::cout << reply << "\n";
        return reply == "ok" ? 0 : 1;
    }
    // No session yet: become it.
    return cmd_run({app});
}

int cmd_doctor() {
    auto line = [](bool ok, const std::string& what, const std::string& hint = "") {
        std::cout << (ok ? "  ok    " : "  FAIL  ") << what << (ok || hint.empty() ? "" : "  -> " + hint) << "\n";
        return ok;
    };
    bool all = true;
    all &= line(access("/dev/kvm", R_OK | W_OK) == 0, "/dev/kvm usable", "enable virtualization; sudo usermod -aG kvm $USER");
    all &= line(access("/dev/udmabuf", R_OK | W_OK) == 0, "/dev/udmabuf usable", "join the kvm group and log in again");
    std::string out;
    bool rc = run({reims_ctl_bin(), "--version"}, &out, 10000) == 0;
    all &= line(rc, "reims-ctl (" + reims_ctl_bin() + ")", "install reims-vgpu: scripts/install-ctl.sh");
    all &= line(fs::exists(guest_scripts_dir() + "/provision/lsm-offline-setup.sh"), "guest scripts (" + guest_scripts_dir() + ")");
    bool made = fs::exists(vm_dir(kVm) + "/vm.toml");
    line(made, "runtime created (" + vm_dir(kVm) + ")", "lsm setup --accept-license");
    line(fs::exists(lsm_root() + "/runtime-ready"), "macOS installed and set up for LSM", "lsm setup --accept-license");
    bool up = vm_running();
    line(up, "runtime running", "lsm run");
    if (up) {
        if (runtime_paused(kVm))
            line(true, "macOS paused in memory (run lsm wake or lsm open to resume)");
        else
            line(ssh_ready(), "macOS reachable over SSH", "wait for it to boot, or: lsm setup --repair");
    }
    std::string reply;
    line(request("status", reply), "window session (lsm run) active");
    if (rc) { std::cout << "\nreims-ctl doctor:\n"; run({reims_ctl_bin(), "doctor"}, &out, 60000); std::cout << out; }
    return all ? 0 : 1;
}

int cmd_install(const std::string& file) {
    if (!fs::exists(file)) { std::cerr << file << ": not found\n"; return 1; }
    AwakeHold hold;
    if (!ensure_running()) return 1;
    for (int i = 0; i < 120 && !ssh_ready(5000); ++i) sleep_ms(2000);
    auto ex = [](const std::string& c, std::string* out = nullptr, int64_t to = 60000) {
        auto a = ssh_argv(kSshPort);
        a.push_back(c);
        return run(a, out, to, [](const std::string& l) { std::cerr << l << "\n"; });
    };
    ex("mkdir -p ~/Library/Caches/LSM/inbox ~/Library/Caches/LSM/icons");
    std::string name = fs::path(file).filename().string();
    auto cp = [](const std::string& from, const std::string& to) {
        auto a = scp_argv(kSshPort);
        if (fs::is_directory(from)) a.push_back("-r");
        a.push_back(from);
        a.push_back("wsm@127.0.0.1:" + to);
        return run(a, nullptr, 3600 * 1000) == 0;
    };
    log_line("install", "copying " + name + " into macOS");
    if (!cp(guest_scripts_dir() + "/agent/lsm-install.sh", "Library/Caches/LSM/lsm-install.sh") ||
        !cp(file, "Library/Caches/LSM/inbox/" + name)) {
        std::cerr << "copy failed\n";
        return 1;
    }
    std::string out;
    int rc = ex("zsh ~/Library/Caches/LSM/lsm-install.sh ~/Library/Caches/LSM/inbox/" + sh_quote(name) +
                "; rc=$?; rm -rf ~/Library/Caches/LSM/inbox/" + sh_quote(name) + "; exit $rc", &out, 3600 * 1000);
    // Every line was already shown on stderr as it came. stdout gets only the
    // "APP <id>\t<name>\t<version>\t<path>\t<icon>" lines, and each app's icon (rendered
    // inside macOS) is copied to the host, where `lsm desktop` looks for it.
    std::istringstream lines(out);
    for (std::string l; std::getline(lines, l);) {
        if (l.rfind("APP ", 0) != 0) continue;
        std::cout << l << "\n";
        std::vector<std::string> f;
        std::istringstream fields(l.substr(4));
        for (std::string part; std::getline(fields, part, '\t');) f.push_back(part);
        if (f.size() < 2 || !valid_bundle_id(f[0])) continue;
        const std::string local = lsm_root() + "/icons/" + f[0] + ".png";
        std::error_code ec;
        fs::create_directories(lsm_root() + "/icons", ec);
        // Build the guest path from the checked id instead of using the path the guest printed.
        auto a = scp_argv(kSshPort);
        a.push_back("wsm@127.0.0.1:Library/Caches/LSM/icons/" + f[0] + ".png");
        a.push_back(local);
        if (run(a, nullptr, 60000) != 0) log_line("install", "couldn't copy the icon of " + f[0]);
        log_line("install", "add it to your app menu: lsm app " + f[0] + " menu on");
    }
    // The library (and the launcher) see the new apps right away.
    std::vector<MacApp> apps;
    std::string err;
    if (rc == 0 && refresh_catalog(apps, err)) update_entries(detect_desktop(), apps);
    else if (rc == 0) log_line("install", "couldn't update the app list: " + err);
    return rc;
}

int cmd_apps(const std::vector<std::string>& rest) {
    bool refresh = false, tsv = false;
    for (auto& r : rest) {
        if (r == "--refresh") refresh = true;
        else if (r == "--tsv") tsv = true;
        else { std::cerr << "Usage: lsm apps [--refresh] [--tsv]\n"; return 2; }
    }
    std::vector<MacApp> apps = load_catalog();
    HostDesktop d = detect_desktop();
    if (refresh) {
        std::string err;
        if (!runtime_running()) { std::cerr << "macOS isn't running; start it with: lsm run\n"; return 1; }
        if (!refresh_catalog(apps, err)) { std::cerr << "Couldn't list the apps: " << err << "\n"; return 1; }
        update_entries(d, apps);
    } else if (apps.empty()) {
        std::cerr << "No app list yet. Start macOS (lsm run) and run: lsm apps --refresh\n";
        return 1;
    }
    std::sort(apps.begin(), apps.end(), [](const MacApp& a, const MacApp& b) {
        return a.system != b.system ? !a.system : a.name < b.name;
    });
    for (auto& a : apps) {
        AppIntegration in = integration(d, a.id);
        if (tsv) {
            std::cout << a.id << "\t" << a.name << "\t" << a.version << "\t" << a.path << "\t" << (a.system ? 1 : 0) << "\t"
                      << (in.menu ? 1 : 0) << "\t" << (in.login ? 1 : 0) << "\t" << (in.pinned ? 1 : 0) << "\t"
                      << (in.desktop_icon ? 1 : 0) << "\t" << in.shortcut << "\n";
            continue;
        }
        std::string marks;
        if (in.menu) marks += " [menu]";
        if (in.pinned) marks += " [pinned]";
        if (in.desktop_icon) marks += " [desktop]";
        if (in.login) marks += " [login]";
        if (!in.shortcut.empty()) marks += " [" + in.shortcut + "]";
        std::cout << a.name << (a.version.empty() ? "" : " " + a.version) << "  (" << a.id << ")" << marks << "\n";
    }
    return 0;
}

// What LSM can do on this desktop, one "key: value" per line.
int cmd_integration() {
    HostDesktop d = detect_desktop();
    std::cout << "distro: " << (d.distro_name.empty() ? "unknown" : d.distro_name) << " (" << d.distro_id
              << (d.distro_like.empty() ? "" : ", like " + d.distro_like) << ")\n"
              << "desktop: " << d.kind_name() << (d.desktop.empty() ? "" : " (XDG_CURRENT_DESKTOP=" + d.desktop + ")") << "\n"
              << "app menu: " << d.apps_dir << ", shown in " << d.menu_name() << "\n"
              << "open at login: " << (d.xdg_autostart ? "XDG autostart (" + std::string(std::getenv("XDG_CONFIG_HOME") ? "$XDG_CONFIG_HOME" : "~/.config") + "/autostart/lsm.desktop)"
                                                       : "Hyprland start hook in " + d.hypr_file) << "\n"
              << "pin: " << (d.can_pin ? "yes, to " + d.pin_name() : "no") << "\n"
              << "desktop icons: " << (d.can_desktop_icon ? "yes, in " + d.desktop_dir : "no") << "\n"
              << "keyboard shortcuts: " << (d.can_shortcut ? "yes, in " + d.hypr_file : "no") << "\n"
              << "launchers run: " << lsm_command() << "\n";
    return 0;
}

bool on_off(const std::string& v, bool& out) {
    if (v == "on" || v == "yes" || v == "true" || v == "1") { out = true; return true; }
    if (v == "off" || v == "no" || v == "false" || v == "0") { out = false; return true; }
    return false;
}

// lsm app <bundle> [menu|pin|desktop|login|shortcut [value]]
int cmd_app(const std::vector<std::string>& rest) {
    static const char* kUsage =
        "Usage: lsm app <bundle id> [menu|pin|desktop|login on|off] [shortcut \"SUPER + ALT + X\"|off]\n";
    if (rest.empty() || !valid_bundle_id(rest[0])) { std::cerr << kUsage; return 2; }
    const std::string& id = rest[0];
    HostDesktop d = detect_desktop();
    auto apps = load_catalog();
    const MacApp* app = find_app(apps, id);
    if (rest.size() == 1) {
        AppIntegration in = integration(d, id);
        if (app) std::cout << app->name << " " << app->version << " (" << app->path << ")\n";
        std::cout << "menu: " << (in.menu ? "on" : "off") << "\n";
        if (d.can_pin) std::cout << "pin: " << (in.pinned ? "on" : "off") << "\n";
        if (d.can_desktop_icon || in.desktop_icon) std::cout << "desktop: " << (in.desktop_icon ? "on" : "off") << "\n";
        std::cout << "login: " << (in.login ? "on" : "off") << "\n";
        if (d.can_shortcut) std::cout << "shortcut: " << (in.shortcut.empty() ? "off" : in.shortcut) << "\n";
        return 0;
    }
    if (rest.size() != 3) { std::cerr << kUsage; return 2; }
    const std::string& what = rest[1];
    std::string err;
    bool ok;
    if (what == "shortcut") {
        std::string keys = rest[2] == "off" ? "" : rest[2];
        if (!keys.empty()) {
            if (std::string c = shortcut_conflict(keys, id); !c.empty())
                std::cerr << "Note: " << normalize_shortcut(keys) << " is also bound to: " << c << "\n";
        }
        ok = set_shortcut(d, id, app, keys, err);
    } else {
        bool on;
        if (!on_off(rest[2], on)) { std::cerr << kUsage; return 2; }
        if (what == "menu") ok = set_menu(d, id, app, on, err);
        else if (what == "pin") ok = set_pinned(d, id, app, on, err);
        else if (what == "desktop") ok = set_desktop_icon(d, id, app, on, err);
        else if (what == "login") ok = set_login(d, id, on, err);
        else { std::cerr << kUsage; return 2; }
    }
    if (!ok) { std::cerr << err << "\n"; return 1; }
    if (!app) std::cerr << "Note: " << id << " isn't in the app list (lsm apps --refresh); it's named by its id.\n";
    std::cout << id << " " << what << " = " << (what == "shortcut" && rest[2] != "off" ? normalize_shortcut(rest[2]) : rest[2]) << "\n";
    return 0;
}

// The older form: lsm desktop <bundle> [name] adds a menu entry, --remove takes it away.
int cmd_desktop(const std::vector<std::string>& rest) {
    if (rest.empty()) { std::cerr << "Usage: lsm desktop <bundle id> [name] | lsm desktop --remove <bundle id>\n"; return 2; }
    const bool remove = rest[0] == "--remove";
    if (remove && rest.size() != 2) { std::cerr << "Usage: lsm desktop --remove <bundle id>\n"; return 2; }
    const std::string id = remove ? rest[1] : rest[0];
    if (!valid_bundle_id(id)) { std::cerr << "Expected a bundle id such as com.apple.Safari, got: " << id << "\n"; return 2; }
    auto apps = load_catalog();
    MacApp named;
    const MacApp* app = find_app(apps, id);
    if (!remove && rest.size() > 1) {
        for (char c : rest[1])
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) { std::cerr << "The name can't contain control characters.\n"; return 2; }
        named = app ? *app : MacApp{id, "", "", "", "", false};
        named.name = rest[1];
        app = &named;
    }
    HostDesktop d = detect_desktop();
    std::string err;
    if (!set_menu(d, id, app, !remove, err)) { std::cerr << err << "\n"; return 1; }
    std::cout << (remove ? "removed " : "wrote ") << d.apps_dir << "/" << (fs::exists(d.apps_dir + "/wsm-" + id + ".desktop") ? "wsm-" : "lsm-") << id << ".desktop\n";
    return 0;
}

// Settings that live in ~/.config/lsm/config. Each can be overridden by its LSM_* variable.
int cmd_config(const std::vector<std::string>& rest) {
    struct Key { const char* name; std::vector<std::string> values; const char* about; };
    static const std::vector<Key> keys = {
        {"window-mode", {"floating", "tiled"},
         "floating (default): overlapping windows. tiled (experimental, Hyprland): tile larger windows\n"
         "    like native apps. With independent capture, macOS follows Linux window sizes in both modes.\n"
         "    Takes effect at the next `lsm run`."},
        {"capture-mode", {"desktop-crop", "independent"},
         "independent: capture each Mac window separately and match its size to Linux.\n"
         "    Requires `lsm capture-setup` and macOS permissions. Takes effect at the next `lsm run`."},
        {"inline-modals", {"on", "off"},
         "on (experimental): show attached modal dialogs inside their app's window in independent capture.\n"
         "    off: show those dialogs in separate windows. Takes effect at the next `lsm run`."},
        {"background-clipboard", {"off", "on"},
         "off: sync copied text while an LSM window has the focus. on (Wayland, needs wl-clipboard): also sync\n"
         "    in the background, with PNG images. Hands everything you copy on Linux to macOS, except entries\n"
         "    marked as secret by a password manager, which wait for the focus. Takes effect at the next `lsm run`."},
        {"preload-apps", {"3", "0", "1", "2", "4", "5", "6", "7", "8", "9"},
         "how many of the Mac apps opened last to start hidden when the window session connects,\n"
         "    so opening them takes a fraction of a second. 0 turns it off. Costs memory in macOS."},
        {"idle-pause", {"0", "60", "120", "180", "300"},
         "seconds with no visible Mac windows before auto-pausing the VM to 0% CPU (0 disables).\n"
         "    Suppressed during lsm shell, lsm install, and active sshfs mounts. Override via --idle-pause-secs or $LSM_IDLE_PAUSE_SECS."},
        {"start-at-login", {"no", "yes"},
         "yes: start macOS when you log in, so Mac apps open in seconds. Apps set to open at login\n"
         "    (lsm app <bundle> login on) start macOS anyway."},
    };
    auto find = [&](const std::string& k) -> const Key* {
        for (auto& key : keys) if (k == key.name) return &key;
        return nullptr;
    };
    if (rest.empty()) {
        for (auto& k : keys) {
            std::string v = setting(k.name);
            std::cout << k.name << " = " << (v.empty() ? k.values.front() + " (default)" : v) << "\n    " << k.about << "\n";
        }
        std::cout << "(" << config_path() << ")\n";
        return 0;
    }
    const Key* k = find(rest[0]);
    if (!k) { std::cerr << "Unknown setting: " << rest[0] << "\n"; return 2; }
    if (rest.size() == 1) { std::string v = setting(k->name); std::cout << (v.empty() ? k->values.front() : v) << "\n"; return 0; }
    if (std::find(k->values.begin(), k->values.end(), rest[1]) == k->values.end()) {
        std::cerr << k->name << " is one of:";
        for (auto& v : k->values) std::cerr << " " << v;
        std::cerr << "\n";
        return 2;
    }
    if (std::string(k->name) == "start-at-login") {
        std::string err;
        if (!set_start_at_login(detect_desktop(), rest[1] == "yes", err)) { std::cerr << err << "\n"; return 1; }
        std::cout << k->name << " = " << rest[1] << "\n";
        return 0;
    }
    if (!set_setting(k->name, rest[1] == k->values.front() ? "" : rest[1])) { std::cerr << "Can't write " << config_path() << "\n"; return 1; }
    std::cout << k->name << " = " << rest[1] << "\n";
    std::string reply;
    if (request("status", reply)) std::cout << "Restart the running `lsm run` session to apply it.\n";
    return 0;
}

void usage() {
    std::cout <<
        "lsm " LSM_VERSION " — Linux Subsystem for macOS: macOS apps as Linux desktop windows (alpha preview)\n\n"
        "  lsm doctor                     check this host and the runtime\n"
        "  lsm prepare [--prebuilt|--upgrade]  install or upgrade Reims, which runs macOS\n"
        "  lsm setup --accept-license     download macOS from Apple and set it up (unattended, ~1-2 h)\n"
        "  lsm setup --repair             only redo the account/SSH/auto-login step\n"
        "  lsm setup ... --vm-dir <dir>   put macOS in <dir> (before it is set up)\n"
        "  lsm run [--independent|--desktop-crop] [--idle-pause-secs N] [app ...]  show macOS app windows\n"
        "  lsm capture-setup              install the independent capture helper in macOS\n"
        "  lsm disconnect                 close the window session; keep macOS running\n"
        "  lsm pause                      close the window session and pause macOS until lsm open or run\n"
        "  lsm wake                       resume an idle-paused macOS VM\n"
        "  lsm status                     show capture mode and current guest windows\n"
        "  lsm open <app>                 open a Mac app: bundle id (com.apple.Safari), name, or /path\n"
        "  lsm install <file>             install a .dmg/.pkg/.zip/.app into the runtime\n"
        "  lsm apps [--refresh]           list the Mac apps (--refresh asks the running macOS)\n"
        "  lsm app <bundle> [what value]  show or change how an app sits on this desktop:\n"
        "                                 menu|pin|desktop|login on|off, shortcut \"SUPER + ALT + X\"|off\n"
        "  lsm integration                what this distro and desktop support\n"
        "  lsm desktop <bundle> [name]    add a launcher entry for a Mac app (--remove takes it away)\n"
        "  lsm-launcher                   the LSM app: all of the above in a window\n"
        "  lsm shell [command]            shell (or one command) inside the runtime\n"
        "  lsm mount [dir]                mount macOS home (~/MacHome) via AF_VSOCK or TCP sshfs\n"
        "  lsm unmount [dir]              unmount macOS home\n"
        "  lsm screenshot <file.png>      the runtime's screen as a PNG (--json for agents)\n"
        "  lsm move <x> <y>               move the pointer in the runtime\n"
        "  lsm click <x> <y>              click in the runtime (--double, --button right)\n"
        "  lsm drag <x1> <y1> <x2> <y2>   drag in the runtime\n"
        "  lsm scroll <x> <y> <delta>     scroll in the runtime (up is positive)\n"
        "  lsm key <qcode> [qcode ...]    press a key or a chord (lsm key meta_l v)\n"
        "  lsm type <text>                type text into the runtime\n"
        "  lsm stop                       shut the runtime down\n"
        "  lsm config [key [value]]       show or change a setting\n"
        "  lsm --version                  print the version\n\n"
        "By using `lsm setup --accept-license` you accept Apple's macOS Software License Agreement\n"
        "(https://www.apple.com/legal/sla/). Run macOS only on hardware its license allows.\n";
}

} // namespace

int main(int argc, char** argv) {
    end_children_on_signals();   // `lsm run` replaces it with its own, which closes the session
    std::signal(SIGPIPE, SIG_IGN);
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") { usage(); return args.empty() ? 1 : 0; }
    if (args[0] == "--version" || args[0] == "version") { std::cout << "lsm " LSM_VERSION "\n"; return 0; }
    const std::string cmd = args[0];
    std::vector<std::string> rest(args.begin() + 1, args.end());
    // These take no arguments: `lsm stop --help` must not shut macOS down.
    for (const char* bare : {"doctor", "status", "pause", "wake", "stop", "integration", "disconnect"})
        if (cmd == bare && !rest.empty()) { usage(); return 2; }
    if (cmd == "doctor") return cmd_doctor();
    if (cmd == "prepare" && (rest.empty() || (rest.size() == 1 && (rest[0] == "--prebuilt" || rest[0] == "--upgrade")))) {
        const std::string script = prepare_script();
        if (script.empty()) { std::cerr << "lsm-prepare.sh is missing. Reinstall LSM.\n"; return 1; }
        if (rest.size() == 1)
            execl("/bin/bash", "bash", script.c_str(), rest[0].c_str(), static_cast<char*>(nullptr));
        else
            execl("/bin/bash", "bash", script.c_str(), static_cast<char*>(nullptr));
        std::perror("bash");
        return 1;
    }
    if (cmd == "setup") {
        bool accept = false, repair = false;
        std::string where;
        for (size_t i = 0; i < rest.size(); ++i) {
            if (rest[i] == "--accept-license") accept = true;
            else if (rest[i] == "--repair") repair = true;
            else if (rest[i] == "--vm-dir" && i + 1 < rest.size()) where = rest[++i];
            else { usage(); return 2; }
        }
        if (SetupStatus st; read_setup_status(st) && setup_alive(st) && st.pid != getpid()) {
            std::cerr << "Setup is already running (process " << st.pid << "). The LSM app shows its progress.\n";
            return 1;
        }
        if (!where.empty()) {
            if (fs::exists(vm_dir(kVm) + "/vm.toml")) {
                std::cerr << "macOS is already in " << vm_dir(kVm) << ". Delete it with reims-ctl first to move it.\n";
                return 2;
            }
            std::error_code ec;
            set_setting("vm-dir", fs::weakly_canonical(fs::absolute(where), ec).string());
        }
        Provisioner p(kVm, kSshPort);
        if (repair) return p.repair_first_boot() ? 0 : 1;
        if (!accept) {
            std::cerr << "Setup downloads macOS from Apple and installs it. Read Apple's macOS Software License\n"
                         "Agreement (https://www.apple.com/legal/sla/) and run: lsm setup --accept-license\n";
            return 2;
        }
        write_file(lsm_root() + "/license-acceptance", "Apple macOS Software License Agreement accepted via `lsm setup --accept-license`\n");
        return p.run() ? 0 : 1;
    }
    if (cmd == "run") {
        CaptureMode mode = configured_capture_mode();
        bool explicit_mode = false;
        int idle_pause_secs = configured_idle_pause_secs();
        while (!rest.empty()) {
            if (rest.front() == "--independent" || rest.front() == "--desktop-crop") {
                mode = rest.front() == "--independent" ? CaptureMode::Independent : CaptureMode::DesktopCrop;
                explicit_mode = true;
                rest.erase(rest.begin());
            } else if (rest.front() == "--idle-pause-secs" && rest.size() >= 2) {
                try {
                    size_t pos = 0;
                    const int v = std::stoi(rest[1], &pos);
                    if (pos != rest[1].size() || v < 0) { usage(); return 2; }
                    idle_pause_secs = v;
                } catch (...) {
                    usage();
                    return 2;
                }
                rest.erase(rest.begin(), rest.begin() + 2);
            } else if (rest.front().rfind("--idle-pause-secs=", 0) == 0) {
                const std::string val = rest.front().substr(18);
                try {
                    size_t pos = 0;
                    const int v = std::stoi(val, &pos);
                    if (pos != val.size() || v < 0) { usage(); return 2; }
                    idle_pause_secs = v;
                } catch (...) {
                    usage();
                    return 2;
                }
                rest.erase(rest.begin());
            } else {
                break;
            }
        }
        return cmd_run(rest, mode, explicit_mode, idle_pause_secs);
    }
    if (cmd == "capture-setup" && rest.empty()) {
        if (!ensure_running() || !ssh_ready(30000)) return 1;
        return install_capture_helper(kSshPort);
    }
    if (cmd == "open" && rest.size() == 1) return cmd_open(rest[0]);
    if (cmd == "screenshot" || cmd == "move" || cmd == "click" || cmd == "drag" || cmd == "scroll" ||
        cmd == "key" || cmd == "type")
        return computer_use_command(cmd, rest);
    if (cmd == "install" && rest.size() == 1) return cmd_install(rest[0]);
    if (cmd == "desktop") return cmd_desktop(rest);
    if (cmd == "apps") return cmd_apps(rest);
    if (cmd == "app") return cmd_app(rest);
    if (cmd == "integration") return cmd_integration();
    if (cmd == "status") { std::string r; if (!request("status", r)) { std::cout << "no session\n"; return 1; } std::cout << r << "\n"; return 0; }
    if (cmd == "shell") {
        AwakeHold hold;
        if (vm_running()) wake_runtime(kVm);
        auto a = ssh_argv(kSshPort);
        a.insert(a.begin() + 1, "-t");
        std::string c;
        for (auto& r : rest) c += (c.empty() ? "" : " ") + r;
        if (!c.empty()) a.push_back(c);
        std::vector<char*> av;
        for (auto& s : a) av.push_back(s.data());
        av.push_back(nullptr);
        // Keep the parent alive while ssh runs so AwakeHold stays active until the command finishes.
        const pid_t parent_pid = getpid();
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) {
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (getppid() != parent_pid) _exit(128 + SIGTERM);
            execvp(av[0], av.data());
            perror("ssh");
            _exit(127);
        }
        auto prev_int = std::signal(SIGINT, SIG_IGN);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        std::signal(SIGINT, prev_int);
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
    }
    if (cmd == "config") return cmd_config(rest);
    if (cmd == "mount") {
        if (rest.size() > 1 || (!rest.empty() && (rest[0].empty() || rest[0][0] == '-'))) {
            std::cerr << "Usage: lsm mount [dir]\n";
            return 2;
        }
        const std::string target = rest.empty() ? (std::string(std::getenv("HOME") ? std::getenv("HOME") : "/tmp") + "/MacHome") : rest[0];
        AwakeHold hold;   // until sshfs is up; from then on the mount itself blocks idle pause
        if (!ensure_running() || !ssh_ready(15000)) return 1;
        std::error_code ec;
        if (is_mounted(target)) {
            // An sshfs that died leaves a mount that only gives ENOTCONN: replace that one.
            (void)fs::status(target, ec);
            if (ec != std::errc::not_connected) {
                std::cout << "already mounted at " << target << "\n";
                return 0;
            }
            run({"fusermount3", "-uz", mount_path(target)}, nullptr, 3000);
        }
        fs::create_directories(target, ec);
        std::string out;
        int rc = run(sshfs_mount_argv(kVm, target, kSshPort), &out, 15000);
        if (rc == 0) {
            std::cout << "mounted macOS home at " << target << "\n";
        } else {
            if (!out.empty()) std::cerr << out << (out.back() == '\n' ? "" : "\n");
            else if (rc < 0) std::cerr << "sshfs is not installed; install sshfs first\n";
            else std::cerr << "sshfs failed with exit " << rc << "\n";
        }
        return rc == 0 ? 0 : 1;
    }
    if (cmd == "unmount") {
        if (rest.size() > 1 || (!rest.empty() && (rest[0].empty() || rest[0][0] == '-'))) {
            std::cerr << "Usage: lsm unmount [dir]\n";
            return 2;
        }
        const std::string target = mount_path(rest.empty() ? (std::string(std::getenv("HOME") ? std::getenv("HOME") : "/tmp") + "/MacHome") : rest[0]);
        if (!is_mounted(target)) {
            std::cerr << target << " is not mounted\n";
            return 1;
        }
        std::string out;
        int rc = run({"fusermount3", "-u", target}, &out, 5000);
        if (rc != 0) {
            out.clear();
            rc = run({"fusermount3", "-uz", target}, &out, 5000);
        }
        if (rc == 0) std::cout << "unmounted " << target << "\n";
        else if (!out.empty()) std::cerr << out << (out.back() == '\n' ? "" : "\n");
        return rc == 0 ? 0 : 1;
    }
    if (cmd == "disconnect") { std::string r; request("quit", r); return 0; }
    if (cmd == "pause") return cmd_pause();
    if (cmd == "wake") return cmd_wake();
    if (cmd == "stop") {
        std::string r;
        request("quit", r);   // close the window session first
        return stop_runtime() ? 0 : 1;
    }
    usage();
    return 1;
}
