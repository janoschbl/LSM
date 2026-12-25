#include "streamer.hpp"
#include "library.hpp"
#include "window_scene.hpp"
#include "provision.hpp"
#include "qmp.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <climits>
#include <cstring>
#include <filesystem>
#include <set>
#include <sstream>
#include <tuple>

namespace fs = std::filesystem;

namespace lsm::lnx {

namespace {

const char* kDisconnected = "\x01";

// Runtime-side window reporter. Prints "S <w> <h>" once, then "W <list>" whenever the set of
// windows or their geometry changes ("K" as a keepalive otherwise), and "C <base64>" when an
// app copies text. Entries are wid|pid|layer|x|y|w|h|owner|bundle|overlay, separated by ';'.
const char* kWindowScript = R"JXA(
ObjC.import('CoreGraphics'); ObjC.import('AppKit');
var so = $.NSFileHandle.fileHandleWithStandardOutput;
function out(s) { so.writeData($(s + "\n").dataUsingEncoding($.NSUTF8StringEncoding)); }
function screenFrame() { try { if ($.NSScreen.screens.count > 0) { var fr = $.NSScreen.mainScreen.frame; if (fr && fr.size && fr.size.width > 0) return fr; } } catch (e) {} return null; }
// AppKit keeps the screen list it first saw, so before the login session has a screen this
// process never sees one: say so and quit; the host connects again shortly.
if (!screenFrame()) { out("N"); ObjC.import('stdlib'); $.exit(0); }
// The runtime's desktop is one flat dark navy, a colour no neutral (dark-mode) UI uses, so the host
// can tell it from window pixels when it measures and cuts the rounded corners.
try {
  var dir = "/Users/wsm/Library/Application Support/LSM", png = dir + "/backdrop-navy.png";
  var fm = $.NSFileManager.defaultManager;
  fm.createDirectoryAtPathWithIntermediateDirectoriesAttributesError(dir, true, $(), null);
  if (!fm.fileExistsAtPath(png)) {
    var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
      null, 8, 8, 8, 3, false, false, "NSDeviceRGBColorSpace", 0, 0);
    var c = $.NSColor.colorWithDeviceRedGreenBlueAlpha(16/255, 18/255, 48/255, 1);
    for (var y = 0; y < 8; y++) for (var x = 0; x < 8; x++) rep.setColorAtXY(c, x, y);
    rep.representationUsingTypeProperties(4 /* PNG */, $()).writeToFileAtomically(png, true);
  }
  var u = $.NSURL.fileURLWithPath(png), ws = $.NSWorkspace.sharedWorkspace, sc = $.NSScreen.mainScreen;
  var cur = ws.desktopImageURLForScreen(sc);
  if (!cur || cur.isNil() || ObjC.unwrap(cur.path) != png) ws.setDesktopImageURLForScreenOptionsError(u, sc, $(), null);
} catch (e) {}
var f = screenFrame() || $.NSScreen.mainScreen.frame;
out("S " + Math.round(f.size.width) + " " + Math.round(f.size.height));
var skip = {"Window Server":1,"Dock":1,"SystemUIServer":1,"Control Center":1,"Spotlight":1,
  "Notification Center":1,"NotificationCenter":1,"WindowManager":1,"Wallpaper":1,"loginwindow":1,
  "TextInputMenuAgent":1,"TextInputSwitcher":1,"universalAccessAuthWarn":1,"CursorUIViewService":1,
  "Finder":1,"KeyboardSetupAssistant":1,"Installer Progress":1,"SetupAssistantSpringboard":1};
var bundles = {};
function bid(pid) {
  if (bundles[pid] !== undefined) return bundles[pid];
  var a = $.NSRunningApplication.runningApplicationWithProcessIdentifier(pid);
  var b = (a && a.bundleIdentifier && !a.bundleIdentifier.isNil()) ? ObjC.unwrap(a.bundleIdentifier) : "";
  bundles[pid] = b; return b;
}
var last = "", n = 0;
var pb = $.NSPasteboard.generalPasteboard, pbCount = pb.changeCount;
while (true) {
  if (pb.changeCount != pbCount) {
    pbCount = pb.changeCount;
    var t = pb.stringForType("public.utf8-plain-text");
    if (t && !t.isNil() && t.length < 1000000)
      out("C " + ObjC.unwrap(t.dataUsingEncoding($.NSUTF8StringEncoding).base64EncodedStringWithOptions(0)));
  }
  var l = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo(1 | 16, 0))) || [];
  var r = [];
  for (var i = l.length - 1; i >= 0; i--) {   // back to front
    var w = l[i], L = w.kCGWindowLayer, o = w.kCGWindowOwnerName || "";
    if (w.kCGWindowAlpha === 0) continue;
    var b = w.kCGWindowBounds;
    if (b.Width < 24 || b.Height < 16) continue;
    if (b.Width > 2 * f.size.width || b.Height > 2 * f.size.height) continue;
    var bundle = bid(w.kCGWindowOwnerPID);
    var systemOverlay = o == "Notification Center" || o == "NotificationCenter" ||
        o == "UserNotificationCenter" || o == "Control Center" ||
        bundle == "com.apple.notificationcenterui" || bundle == "com.apple.dt.CommandLineTools.installondemand";
    if (systemOverlay) {
      // These processes also own transparent, screen-size event surfaces.
      if (b.Width >= f.size.width && b.Height >= f.size.height) continue;
    } else if (skip[o] || L < 0 || L >= 500 || L == 20 || L == 24 || L == 25) continue;
    r.push([w.kCGWindowNumber, w.kCGWindowOwnerPID, L, Math.round(b.X), Math.round(b.Y),
            Math.round(b.Width), Math.round(b.Height), o.replace(/[|;]/g, " "), bundle, systemOverlay ? 1 : 0].join("|"));
  }
  var s = r.join(";");
  if (s != last || ++n % 40 == 0) { out("W " + s); last = s; } else out("K");
  delay(0.1);
}
)JXA";

// A corner over the desktop shows the backdrop colour from the window's edge inward; the run's
// length along the top row gives the corner radius (a circle of radius R leaves about
// R - sqrt(R) there). 0 when neither top corner shows the desktop.
int measure_radius(const uint8_t* px, int w, int h, const uint8_t key[3]) {
    if (w < 64 || h < 64) return 0;
    auto is_key = [&](int x, int y) {
        const uint8_t* p = px + (static_cast<size_t>(y) * w + x) * 4;
        return std::abs(p[0] - key[0]) <= 12 && std::abs(p[1] - key[1]) <= 12 && std::abs(p[2] - key[2]) <= 12;
    };
    for (int side = 0; side < 2; ++side) {
        int run = 0;
        while (run < 48 && is_key(side ? w - 1 - run : run, 0)) ++run;
        // Also the left/right column, so a window whose top row is merely dark isn't misread.
        int col = 0;
        while (col < 48 && is_key(side ? w - 1 : 0, col)) ++col;
        if (run >= 3 && run < 48 && std::abs(run - col) <= 3) return static_cast<int>(run + std::sqrt(run) + 0.5);
    }
    return 0;
}

// Cuts the window's rounded corners (radius R) out of its rectangle, premultiplied BGRA. The shape
// is geometric, so pixels inside the curve are never touched (a dark-mode button there once
// matched the backdrop colour and vanished), and whatever shows behind a corner in the runtime
// (the desktop, or another app's window) goes. Only the 1 px edge is un-blended from the
// backdrop colour, which is what's behind a corner most of the time.
void shape_corners(uint8_t* px, int w, int h, int R, const uint8_t key[3]) {
    if (R < 2 || R * 2 > std::min(w, h)) return;
    const double r = R;
    const int cx[4] = {0, w - R, 0, w - R}, cy[4] = {0, 0, h - R, h - R};
    for (int c = 0; c < 4; ++c) {
        const double ox = (c & 1) ? w - r : r, oy = (c & 2) ? h - r : r;   // circle centre
        for (int y = cy[c]; y < cy[c] + R; ++y) {
            uint8_t* p = px + (static_cast<size_t>(y) * w + cx[c]) * 4;
            for (int x = cx[c]; x < cx[c] + R; ++x, p += 4) {
                const double dx = x + 0.5 - ox, dy = y + 0.5 - oy;
                if (((c & 1) ? dx < 0 : dx > 0) || ((c & 2) ? dy < 0 : dy > 0)) continue;   // inside
                const double a = r - std::sqrt(dx * dx + dy * dy) + 0.5;                   // coverage
                if (a >= 1) continue;
                if (a <= 0) { p[0] = p[1] = p[2] = p[3] = 0; continue; }
                for (int k = 0; k < 3; ++k) {
                    double v = p[k] - (1.0 - a) * key[k];
                    p[k] = static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v + 0.5));
                }
                p[3] = static_cast<uint8_t>(a * 255.0 + 0.5);
            }
        }
    }
}

bool sock_read(int s, void* buf, size_t len, bool* timed_out = nullptr) {
    auto* p = static_cast<char*>(buf);
    while (len) {
        ssize_t n = recv(s, p, len, 0);
        if (n <= 0) {
            if (timed_out) *timed_out = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && p == buf;
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool sock_write(int s, const void* buf, size_t len) {
    auto* p = static_cast<const char*>(buf);
    while (len) {
        ssize_t n = send(s, p, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

std::string key_ev(const std::string& q, bool down) {
    return std::string("E{\"type\":\"key\",\"data\":{\"down\":") + (down ? "true" : "false") +
           ",\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}";
}

std::string btn_ev(const char* b, bool down) {
    return std::string("E{\"type\":\"btn\",\"data\":{\"down\":") + (down ? "true" : "false") + ",\"button\":\"" + b + "\"}}";
}

} // namespace

bool has_active_guest_mount(const std::string& mounts_content) {
    const std::string text = mounts_content.empty() ? read_file("/proc/mounts") : mounts_content;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        std::istringstream fields(line);
        std::string src, target, fstype;
        if (!(fields >> src >> target >> fstype)) continue;
        if (fstype == "fuse.sshfs" && src.rfind("wsm@127.0.0.1:", 0) == 0) return true;
    }
    return false;
}

bool should_idle_pause(int idle_pause_secs, bool vm_paused, bool watching, bool opening_apps,
                       size_t window_count, int64_t now, int64_t idle_since_ms,
                       int awake_holds, bool active_mount) {
    if (idle_pause_secs <= 0 || vm_paused || !watching || opening_apps || window_count > 0 ||
        awake_holds > 0 || active_mount || idle_since_ms <= 0)
        return false;
    return now - idle_since_ms >= static_cast<int64_t>(idle_pause_secs) * 1000;
}

Streamer::Streamer(Presenter& out, std::string vm, int ssh_port, CaptureMode mode)
    : out_(out), vm_(std::move(vm)), vm_dir_(vm_dir(vm_)), root_(lsm_root()), ssh_port_(ssh_port), mode_(mode) {}

Streamer::~Streamer() { stop(); }

void Streamer::set_idle_pause_secs(int secs) {
    idle_pause_secs_.store(std::max(0, secs));
}

bool Streamer::wake_vm() {
    bool woke = false;
    {
        std::lock_guard<std::mutex> lk(pause_mu_);
        ++wake_gen_;
        idle_since_ms_.store(0);
        if (!vm_paused_.load()) return true;
        std::string reply;
        if (!QmpClient(vm_dir_ + "/qmp.sock").execute(R"({"execute":"cont"})", reply, 3000)) {
            log_line("stream", "failed to resume paused macOS VM via QMP");
            return false;
        }
        vm_paused_.store(false);
        capture_active_.store(true);
        woke = true;
    }
    if (woke) {
        log_line("stream", "resumed macOS VM from idle pause");
        pause_cv_.notify_all();
        cap_cv_.notify_all();
        in_cv_.notify_all();
        ar_cv_.notify_all();
    }
    return true;
}

void Streamer::add_awake_hold() {
    ++awake_holds_;
    wake_vm();
}

void Streamer::release_awake_hold() {
    std::lock_guard<std::mutex> lk(pause_mu_);
    int cur = awake_holds_.load();
    while (cur > 0 && !awake_holds_.compare_exchange_weak(cur, cur - 1)) {}
    idle_since_ms_.store(0);
}

int Streamer::awake_holds() const {
    return awake_holds_.load() + count_awake_holds();
}

void Streamer::idle_loop() {
    while (running_.load()) {
        {
            std::unique_lock<std::mutex> lk(pause_mu_);
            pause_cv_.wait_for(lk, std::chrono::seconds(1), [&] { return !running_.load(); });
            if (!running_.load()) break;
        }
        const int secs = idle_pause_secs_.load();
        const int holds = awake_holds();
        if (secs <= 0 || vm_paused_.load() || !watching_.load() || opening_apps_.load() ||
            window_count() > 0 || holds > 0 || has_active_guest_mount()) {
            idle_since_ms_.store(0);
            continue;
        }
        const int64_t now = now_ms();
        int64_t since = idle_since_ms_.load();
        if (since == 0) {
            idle_since_ms_.store(now);
            continue;
        }
        const uint64_t gen = wake_gen_.load();
        if (!should_idle_pause(secs, vm_paused_.load(), watching_.load(), opening_apps_.load(),
                               window_count(), now, since, holds, has_active_guest_mount()))
            continue;

        bool paused_ok = false;
        {
            std::unique_lock<std::mutex> lk(pause_mu_);
            if (!running_.load() || vm_paused_.load() || !watching_.load() || opening_apps_.load() ||
                window_count() > 0 || awake_holds() > 0 || wake_gen_.load() != gen ||
                has_active_guest_mount()) {
                idle_since_ms_.store(0);
                continue;
            }
            // Close active capture streams before freezing vCPUs so desktop-crop and independent
            // capture park immediately without hitting read timeouts or retrying SSH.
            vm_paused_.store(true);
            capture_active_.store(false);
            if (int p = watch_pid_.load(); p > 0) ::kill(p, SIGTERM);
            if (int p = clip_pid_.load(); p > 0) ::kill(p, SIGTERM);
            if (int s = vnc_sock_.load(); s >= 0) shutdown(s, SHUT_RDWR);
            cap_cv_.notify_all();
            in_cv_.notify_all();
            ar_cv_.notify_all();

            std::string reply;
            if (QmpClient(vm_dir_ + "/qmp.sock").execute(R"({"execute":"stop"})", reply, 3000)) {
                idle_since_ms_.store(0);
                paused_ok = true;
            } else {
                vm_paused_.store(false);
                capture_active_.store(true);
                idle_since_ms_.store(0);
            }
        }
        if (paused_ok) {
            log_line("stream", "no visible Mac windows for " + std::to_string(secs) + "s; paused macOS VM to save CPU");
        } else {
            pause_cv_.notify_all();
            cap_cv_.notify_all();
            in_cv_.notify_all();
            ar_cv_.notify_all();
        }
    }
}

void Streamer::start(const std::vector<std::string>& apps) {
    if (running_.exchange(true)) return;
    startup_apps_ = apps;
    opening_apps_.store(!apps.empty());
    vm_paused_.store(false);
    capture_active_.store(true);
    idle_since_ms_.store(0);
    fs::create_directories(root_ + "/tmp");
    clip_t_ = std::thread(&Streamer::clip_loop, this);
    if (mode_ == CaptureMode::Independent) {
        watch_t_ = std::thread(&Streamer::independent_watch, this);
        input_t_ = std::thread(&Streamer::independent_input, this);
    } else {
        watch_t_ = std::thread(&Streamer::watch_loop, this);
        capture_t_ = std::thread(&Streamer::capture_loop, this);
        vnc_t_ = std::thread(&Streamer::vnc_loop, this);
        input_t_ = std::thread(&Streamer::input_loop, this);
        arrange_t_ = std::thread(&Streamer::arrange_loop, this);
    }
    if (idle_pause_secs_.load() > 0)
        idle_t_ = std::thread(&Streamer::idle_loop, this);
}

void Streamer::initial_launch_complete() {
    opening_apps_.store(false);
    opening_apps_.notify_all();
}

void Streamer::stop() {
    if (!running_.exchange(false)) return;
    capture_active_.store(false);
    {
        std::lock_guard<std::mutex> lk(pause_mu_);
        vm_paused_.store(false);
    }
    pause_cv_.notify_all();
    initial_launch_complete();
    if (int p = watch_pid_.load(); p > 0) ::kill(p, SIGTERM);
    if (int p = clip_pid_.load(); p > 0) ::kill(p, SIGTERM);
    if (int s = vnc_sock_.load(); s >= 0) shutdown(s, SHUT_RDWR);
    in_cv_.notify_all();
    cap_cv_.notify_all();
    ar_cv_.notify_all();
    clip_cv_.notify_all();
    for (auto* t : {&idle_t_, &watch_t_, &capture_t_, &vnc_t_, &input_t_, &arrange_t_, &clip_t_})
        if (t->joinable()) t->join();
    if (profile_t_.joinable()) profile_t_.join();
    std::lock_guard<std::mutex> lk(sh_mu_);
    kill_proc(sh_);
}

int Streamer::guest_exec(const std::string& command, std::string* out, int64_t timeout_ms) const {
    auto a = ssh_argv(ssh_port_);
    a.push_back(command);
    return run(a, out, timeout_ms);
}

static bool write_all_fd(int fd, const char* data, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        const ssize_t n = ::write(fd, data + pos, len - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += static_cast<size_t>(n);
    }
    return true;
}

// One SSH session kept open with a shell on the other end: commands run in milliseconds
// instead of paying for a new SSH connection each time.
int Streamer::quick(const std::string& command, std::string* out, int64_t timeout_ms) {
    std::lock_guard<std::mutex> lk(sh_mu_);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!alive(sh_)) {
            kill_proc(sh_);
            auto a = ssh_argv(ssh_port_);
            a.push_back("exec /bin/zsh -s");
            if (!spawn(a, sh_)) return -1;
        }
        std::string line = command + " 2>&1; echo \"__LSM_RC__ $?\"\n";
        if (!write_all_fd(sh_.in_w, line.data(), line.size())) {
            kill_proc(sh_);
            continue;
        }
        std::string buf;
        int64_t deadline = now_ms() + timeout_ms;
        for (;;) {
            size_t m = buf.find("__LSM_RC__ ");
            if (m != std::string::npos && buf.find('\n', m) != std::string::npos) {
                if (out) *out = buf.substr(0, m);
                return std::atoi(buf.c_str() + m + 11);
            }
            int n = read_some(sh_, buf, 20);
            if (n < 0) { kill_proc(sh_); break; }          // shell died: start over
            if (now_ms() > deadline) { kill_proc(sh_); return -1; }
        }
    }
    return -1;
}

void Streamer::clip_loop() {
    while (running_.load()) {
        PendingClip item;
        {
            std::unique_lock<std::mutex> lk(clip_mu_);
            clip_cv_.wait(lk, [&] { return pending_clip_.has_value() || !running_.load(); });
            if (!running_.load()) break;
            item = std::move(*pending_clip_);
            pending_clip_.reset();
        }
        if (!watching_.load() || vm_paused_.load()) continue;
        auto a = ssh_argv(ssh_port_);
        if (item.is_png) {
            a.push_back(R"(osascript -l JavaScript -e 'ObjC.import("AppKit"); var d=$.NSFileHandle.fileHandleWithStandardInput.readDataToEndOfFile; if(d.length>0){var pb=$.NSPasteboard.generalPasteboard; pb.clearContents; pb.setDataForType(d, $.NSPasteboardTypePNG);}')");
        } else {
            // Pipe raw UTF-8 directly to pbcopy over the multiplexed SSH ControlMaster:
            // handles arbitrary payloads up to 1 MB cleanly with no zsh ARG_MAX or sh_mu_ stall.
            a.push_back("LANG=en_US.UTF-8 pbcopy");
        }
        Proc p;
        if (!spawn(a, p)) continue;
        clip_pid_.store(p.pid);
        const bool ok = write_all_fd(p.in_w, item.data.data(), item.data.size());
        close_in(p);
        if (!ok) kill_proc(p);
        else wait_exit(p, 15000);
        clip_pid_.store(-1);
    }
}

void Streamer::set_guest_clipboard(const std::string& text) {
    if (text.empty() || text.size() > 1000000 || !watching_.load()) return;
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        ClipEntry next{ClipEntry::Kind::Text, text};
        if (next == last_clip_) return;   // came from the guest
        last_clip_ = std::move(next);
        pending_clip_ = PendingClip{false, text};
    }
    clip_cv_.notify_one();
}

void Streamer::set_guest_clipboard_png(const std::string& png) {
    if (png.empty() || png.size() > 16u * 1024u * 1024u || !watching_.load()) return;
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        ClipEntry next{ClipEntry::Kind::Png, png};
        if (next == last_clip_) return;   // came from the guest
        last_clip_ = std::move(next);
        pending_clip_ = PendingClip{true, png};
    }
    clip_cv_.notify_one();
}

// The apps opened last, newest first, one per line (at most 10).
static std::string recent_apps_path() { return lsm_root() + "/recent-apps"; }

static std::string bundle_key(std::string id) {
    for (auto& ch : id) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return id;
}

static std::vector<std::string> recent_apps() {
    std::vector<std::string> out;
    std::set<std::string> seen;
    std::istringstream in(read_file(recent_apps_path()));
    for (std::string line; std::getline(in, line) && out.size() < 10;)
        if (valid_bundle_id(line) && seen.insert(bundle_key(line)).second) out.push_back(line);
    return out;
}

static void remember_app(const std::string& app) {
    if (!valid_bundle_id(app)) return;
    std::string list = app + "\n";
    const auto key = bundle_key(app);
    for (const auto& other : recent_apps())
        if (bundle_key(other) != key) list += other + "\n";
    write_file(recent_apps_path(), list);
}

// Starts the apps opened last, hidden, so opening one later only has to show its window: about
// 0.4 s instead of the 2 s macOS takes to start Calculator in this VM. `preload-apps` says how
// many (3 unless set; 0 turns it off). Apps that already run are left alone.
void Streamer::preload_apps() {
    int count = 3;
    if (const auto v = setting("preload-apps"); !v.empty()) count = std::clamp(std::atoi(v.c_str()), 0, 9);
    auto apps = recent_apps();
    std::erase_if(apps, [&](const std::string& id) {
        return std::ranges::any_of(startup_apps_, [&](const std::string& app) {
            return bundle_key(id) == bundle_key(app);
        });
    });
    if (apps.size() > size_t(count)) apps.resize(count);
    if (apps.empty()) return;
    std::string cmd;
    for (const auto& id : apps) {
        const auto key = bundle_key(id);
        const auto running = [](const std::string& value) {
            return "[ -n \"$(lsappinfo find " + sh_quote("bundleid=" + value) + ")\" ] || ";
        };
        cmd += running(id);
        if (key != id) cmd += running(key);
        cmd += "open -g -j -b " + sh_quote(id) + " >/dev/null 2>&1; ";
    }
    std::string out;
    quick(cmd + "true", &out, 30000);
    log_line("stream", "preloaded in macOS: " + std::to_string(apps.size()) + " recent app(s)");
}

bool Streamer::launch_app(const std::string& app, std::string& err) {
    std::string cmd;
    if (app.find('/') != std::string::npos) cmd = "open " + sh_quote(app);
    else if (app.find('.') != std::string::npos) cmd = "open -b " + sh_quote(app);
    else cmd = "open -a " + sh_quote(app);
    std::string out;
    int rc = 1;
    const auto started = now_ms();
    for (int attempt = 0; attempt < 3 && running(); ++attempt) {
        out.clear();
        rc = quick(cmd, &out, 30000);
        // LaunchServices can time out while the login session is still starting.
        if (rc == 0 || out.find("with error -1712.") == std::string::npos || attempt == 2) break;
        sleep_ms(300 * (attempt + 1));
    }
    if (env("TRACE_STARTUP") == "1")
        log_line("stream", "open " + app + " returned " + std::to_string(rc) + " after " +
                 std::to_string(now_ms() - started) + " ms");
    if (rc != 0) { err = out.empty() ? "exit " + std::to_string(rc) : out; return false; }
    last_input_ms_.store(now_ms());
    remember_app(app);
    return true;
}

size_t Streamer::window_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return std::count_if(wins_.begin(), wins_.end(), [](const auto& entry) { return entry.second.presented(); });
}

static std::string json_string(const std::string& text) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += char(c);
    }
    return out + '"';
}

static const char* kind_name(WindowKind kind) {
    switch (kind) {
        case WindowKind::Dialog: return "dialog";
        case WindowKind::Menu: return "menu";
        case WindowKind::Suggestion: return "suggestion";
        case WindowKind::Tooltip: return "tooltip";
        case WindowKind::Overlay: return "overlay";
        default: return "window";
    }
}

std::string Streamer::debug_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "{\"screen\":[" << screen_w_ << "," << screen_h_ << "],\"scale\":" << scale_.load()
      << ",\"capture\":" << json_string(mode_ == CaptureMode::Independent ? "independent" : "desktop-crop")
      << ",\"capture_status\":" << json_string(capture_status_)
      << ",\"vnc\":" << (vnc_live_.load() ? "true" : "false") << ",\"protocol\":" << protocol_.load()
      << ",\"paused\":" << (vm_paused_.load() ? "true" : "false")
      << ",\"idle_pause_secs\":" << idle_pause_secs_.load()
      << ",\"awake_holds\":" << awake_holds()
      << ",\"focus\":" << focus_.load() << ",\"guest_events\":" << (guest_events_supported_.load() ? "true" : "false")
      << ",\"input_asked\":" << asked_.load() << ",\"input_direct\":" << direct_.load()
      << ",\"windows\":[";
    bool first = true;
    for (auto& [wid, g] : wins_) {
        if (!g.presented()) continue;
        o << (first ? "" : ",") << "{\"wid\":" << wid << ",\"pid\":" << g.pid << ",\"layer\":" << g.layer
          << ",\"owner\":" << json_string(g.owner) << ",\"bundle\":" << json_string(g.bundle)
          << ",\"title\":" << json_string(g.title) << ",\"x\":" << g.x << ",\"y\":" << g.y
          << ",\"w\":" << g.w << ",\"h\":" << g.h << ",\"parent\":" << g.parent
          << ",\"kind\":" << json_string(kind_name(g.kind)) << ",\"modal\":" << (g.modal ? "true" : "false")
          << ",\"frames\":" << g.captured_frames << "}";
        first = false;
    }
    o << "]}";
    return o.str();
}

// The host's keyboard layout (XKB name): $LSM_KEYBOARD, else /etc/vconsole.conf's XKBLAYOUT.
static std::string host_layout() {
    if (std::string e = env("KEYBOARD"); !e.empty()) return e;
    std::string conf = read_file("/etc/vconsole.conf");
    auto p = conf.find("XKBLAYOUT=");
    if (p == std::string::npos) return "us";
    std::string v = conf.substr(p + 10, conf.find('\n', p) - p - 10);
    v.erase(std::remove(v.begin(), v.end(), '"'), v.end());
    return v.substr(0, v.find(','));
}

// macOS's input source for an XKB layout name.
static std::string mac_layout(const std::string& xkb) {
    static const std::map<std::string, std::string> m = {
        {"us", "US"}, {"de", "German"}, {"gb", "British"}, {"fr", "French"}, {"es", "Spanish"},
        {"it", "Italian"}, {"dk", "Danish"}, {"se", "Swedish"}, {"no", "Norwegian"}, {"fi", "Finnish"},
        {"ch", "SwissGerman"}, {"at", "Austrian"}, {"nl", "Dutch"}, {"pl", "Polish"}, {"pt", "Portuguese"},
        {"br", "Brazilian"}, {"ru", "Russian"}, {"cz", "Czech"}, {"hu", "Hungarian"}, {"tr", "Turkish-QWERTY-PC"},
        {"be", "Belgian"}, {"ca", "Canadian"}, {"jp", "US"}};
    auto it = m.find(xkb);
    return "com.apple.keylayout." + (it == m.end() ? std::string("US") : it->second);
}

void Streamer::after_connect() {
    // Apply the runtime profile once per window session.
    if (profile_t_.joinable()) return;
    profile_t_ = std::thread([this] {
        // Requested apps get the first turn through LaunchServices and the SSH command channel.
        opening_apps_.wait(true);
        if (!running()) return;
        if (mode_ == CaptureMode::DesktopCrop) {
            quick("mkdir -p ~/Library/Caches/LSM/icons ~/Library/Caches/LSM/inbox", nullptr, 15000);
            // An account made offline has no SecureToken; Tahoe then starts its per-user Setup Assistant
            // (FileVault, Apple Account, ...) at every login until one is granted. The only user with
            // none yet may grant itself one.
            std::string pw = read_file(root_ + "/guest/password");
            while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r')) pw.pop_back();
            if (!pw.empty())
                quick("sysadminctl -secureTokenStatus wsm 2>&1 | grep -q ENABLED || sudo -n sysadminctl -secureTokenOn wsm -password " +
                      sh_quote(pw) + " -adminUser wsm -adminPassword " + sh_quote(pw) + " >/dev/null 2>&1", nullptr, 30000);
        }
        if (!running()) return;
        if (mode_ == CaptureMode::DesktopCrop && tiling_enabled())
            quick("defaults write -g NSUserKeyEquivalents -dict-add Fill '@~^f'", nullptr, 15000);
        // Keys go in as physical positions, so macOS has to use the host's layout.
        // Do not overwrite an active CJK / IME input source with com.apple.keylayout.US.
        const std::string host_kb = host_layout();
        const std::string id = mac_layout(host_kb);
        std::string out;
        const std::string js =
            "ObjC.import('Carbon');"
            "ObjC.bindFunction('TISCreateInputSourceList',['id',['id','bool']]);"
            "ObjC.bindFunction('TISEnableInputSource',['int',['id']]);"
            "ObjC.bindFunction('TISSelectInputSource',['int',['id']]);"
            "var l=$.TISCreateInputSourceList($.NSDictionary.dictionaryWithObjectForKey($('" + id + "'),$('TISPropertyInputSourceID')),true);"
            "if(!l||l.isNil()||l.count==0)throw 'no layout';var s=l.objectAtIndex(0);"
            "$.TISEnableInputSource(s);$.TISSelectInputSource(s);'ok'";
        const bool preserve_cjk = env("KEYBOARD").empty() && (host_kb == "us" || host_kb == "kr" || host_kb == "jp");
        const std::string cjk_guard = preserve_cjk
            ? "{ defaults read com.apple.HIToolbox AppleSelectedInputSources 2>/dev/null; defaults read com.apple.HIToolbox AppleCurrentKeyboardLayoutInputSourceID 2>/dev/null; } | grep -qE 'com\\.apple\\.inputmethod\\.|Korean|Hangul|2SetHangul|Kotoeri|SCIM|TCIM|TYIM' || "
            : "";
        // Starting osascript costs about half a second: skip it when macOS already uses the layout
        // or when a CJK IME is currently active.
        int rc = quick(cjk_guard + "[ \"$(defaults read com.apple.HIToolbox AppleCurrentKeyboardLayoutInputSourceID 2>/dev/null)\" = " +
                       sh_quote(id) + " ] || osascript -l JavaScript -e " + sh_quote(js), &out, 15000);
        log_line("stream", "macOS keyboard layout " + id + (rc == 0 ? "" : " not set: " + out));
        if (!running()) return;
        if (mode_ == CaptureMode::Independent) preload_apps();
        if (!running()) return;
        auto args = scp_argv(ssh_port_);
        args.push_back(guest_scripts_dir() + "/agent/lsm-trim.sh");
        args.push_back("wsm@127.0.0.1:Library/Caches/LSM/lsm-trim.sh");
        const int port = ssh_port_;
        std::thread([args = std::move(args), port] {
            if (run(args, nullptr, 60000) != 0) return;
            auto ssh = ssh_argv(port);
            ssh.emplace_back("zsh ~/Library/Caches/LSM/lsm-trim.sh");
            run(ssh, nullptr, 120000, [](const std::string& line) { log_line("trim", line); });
        }).detach();
    });
}

void Streamer::watch_loop() {
    while (running_.load()) {
        if (vm_paused_.load()) {
            std::unique_lock<std::mutex> lk(pause_mu_);
            pause_cv_.wait(lk, [&] { return !vm_paused_.load() || !running_.load(); });
            continue;
        }
        Proc p;
        auto a = ssh_argv(ssh_port_);
        a.push_back("osascript -l JavaScript -");
        if (!spawn(a, p)) {
            if (!vm_paused_.load()) sleep_ms(2000);
            continue;
        }
        watch_pid_.store(p.pid);
        ssize_t wr = ::write(p.in_w, kWindowScript, std::strlen(kWindowScript));
        (void)wr;
        close_in(p);
        std::string acc, last_list;
        int64_t last_line = now_ms();
        while (capture_active_.load()) {
            int n = read_some(p, acc, 500);
            if (!capture_active_.load()) break;
            if (n < 0) break;
            if (n == 0) {
                if (now_ms() - last_line > 15000) break;   // no keepalive: the session hangs
                continue;
            }
            size_t pos;
            while ((pos = acc.find('\n')) != std::string::npos) {
                std::string line = acc.substr(0, pos);
                acc.erase(0, pos + 1);
                last_line = now_ms();
                if (line.rfind("S ", 0) == 0) {
                    int w = 0, h = 0;
                    if (std::sscanf(line.c_str() + 2, "%d %d", &w, &h) == 2 && w > 0 && h > 0) {
                        std::lock_guard<std::mutex> lk(mu_);
                        screen_w_ = w; screen_h_ = h;
                    }
                    if (!watching_.exchange(true)) {
                        log_line("stream", "connected to macOS (screen " + std::to_string(w) + "x" + std::to_string(h) + ")");
                        after_connect();
                    }
                } else if (line.rfind("C ", 0) == 0) {
                    std::string text = b64_decode(line.substr(2));
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        ClipEntry next{ClipEntry::Kind::Text, text};
                        if (next == last_clip_) continue;
                        last_clip_ = std::move(next);
                    }
                    out_.guest_clipboard(text);
                } else if (line.rfind("W", 0) == 0) {
                    last_list = line.size() > 2 ? line.substr(2) : std::string();
                    apply_window_list(last_list);
                } else if (line == "N") {
                    break;   // no login screen yet (just booted): connect again shortly
                } else if (line == "K") {
                    apply_window_list(last_list);
                } else if (!line.empty()) {
                    log_line("guest", line);
                }
            }
        }
        const bool paused = vm_paused_.load();
        if (watching_.exchange(false) && !paused) log_line("stream", "lost the connection to macOS; retrying");
        watch_pid_.store(-1);
        kill_proc(p);
        apply_window_list(kDisconnected);
        if (paused) continue;
        for (int i = 0; i < 30 && running_.load() && !vm_paused_.load(); ++i) sleep_ms(100);
    }
}

void Streamer::apply_window_list(const std::string& list) {
    const bool disconnected = list == kDisconnected;
    std::map<uint32_t, Win> seen;
    std::vector<uint32_t> order;   // back to front
    if (!disconnected) {
        std::stringstream ss(list);
        std::string item;
        while (std::getline(ss, item, ';')) {
            std::vector<std::string> f;
            std::stringstream is(item);
            std::string part;
            while (std::getline(is, part, '|')) f.push_back(part);
            if (f.size() < 8) continue;
            if (f.size() == 8) f.emplace_back();
            Win g;
            try {
                g.wid = static_cast<uint32_t>(std::stoul(f[0]));
                g.pid = static_cast<uint32_t>(std::stoul(f[1]));
                g.layer = std::stoi(f[2]);
                g.x = std::stoi(f[3]); g.y = std::stoi(f[4]);
                g.w = std::stoi(f[5]); g.h = std::stoi(f[6]);
            } catch (...) { continue; }
            g.owner = f[7]; g.bundle = f[8];
            g.system_overlay = f.size() > 9 && f[9] == "1";
            if (mode_ == CaptureMode::Independent) {
                if (f.size() < 13 || !g.wid || !g.pid || g.w < 1 || g.h < 1 || g.w > 32768 || g.h > 32768) continue;
                try { g.parent = static_cast<uint32_t>(std::stoul(f[10])); } catch (...) { continue; }
                if (f[11] == "dialog") g.kind = WindowKind::Dialog;
                else if (f[11] == "menu") g.kind = WindowKind::Menu;
                else if (f[11] == "suggestion") g.kind = WindowKind::Suggestion;
                else if (f[11] == "tooltip") g.kind = WindowKind::Tooltip;
                else if (f[11] == "overlay") g.kind = WindowKind::Overlay;
                else if (f[11] != "window") continue;
                g.independent = true;
                g.modal = f[12] == "1";
                if (f.size() > 13) g.title = f[13];
                if (f.size() > 14) g.buttons = parse_buttons(f[14]);
            }
            if (seen.contains(g.wid)) continue;
            g.z = static_cast<int>(order.size());
            seen[g.wid] = g;
            order.push_back(g.wid);
        }
        // Anchor transient popovers and in-window Chromium status strips to the app's front window.
        // Strips first: one of them must not become a popover's parent.
        if (mode_ == CaptureMode::DesktopCrop) for (auto& [wid, g] : seen) {
            if (!g.is_toplevel() || g.h > 48 || !g.title.empty()) continue;
            for (const auto& [w2, p] : seen) {
                if (w2 != wid && p.is_toplevel() && p.pid == g.pid && p.z < g.z &&
                    p.h > 120 && contains_window(p, g)) {
                    g.parent = w2;
                    g.embedded = true;
                    break;
                }
            }
        }
        if (mode_ == CaptureMode::DesktopCrop) for (auto& [wid, g] : seen) {
            if (g.is_toplevel()) continue;
            int best = -1;
            const Win* best_p = nullptr;
            for (const auto& [w2, p] : seen)
                if (p.is_toplevel() && !p.embedded && p.pid == g.pid && p.z > best) { best = p.z; best_p = &p; }
            if (best_p) {
                g.parent = best_p->wid;
                if (contains_window(*best_p, g) && g.z > best_p->z) g.embedded = true;
            }
        }
    }

    const bool setup_visible = std::any_of(seen.begin(), seen.end(), [](const auto& entry) {
        return entry.second.layer == 0 && entry.second.is_setup_assistant();
    });
    std::vector<uint32_t> gone;
    std::vector<Win> changed;
    bool scene_changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // The assistant dims the entire guest desktop, so crops of apps behind it just show
        // the gray overlay. Show the assistant and its popups alone until it releases the desktop.
        if (setup_visible && mode_ == CaptureMode::DesktopCrop)
            std::erase_if(seen, [](const auto& entry) { return !entry.second.is_setup_assistant(); });
        std::string sig;
        for (auto& [wid, g] : seen)
            sig += std::to_string(wid) + ":" + std::to_string(g.z) + ":" + std::to_string(g.x) + "," + std::to_string(g.y) +
                   "," + std::to_string(g.w) + "," + std::to_string(g.h) + ";";
        scene_changed = !disconnected && sig != stack_sig_;
        if (scene_changed) { stack_sig_ = sig; stack_changed_ms_.store(now_ms()); }
        // The on-screen list can be empty during app switches or while an app is opening a
        // document. Reconcile the viewer's windows without terminating the guest app.
        for (auto it = wins_.begin(); it != wins_.end();) {
            auto& g = it->second;
            if (seen.contains(it->first)) {
                g.missing = 0;
            } else if (disconnected || mode_ == CaptureMode::Independent ||
                       (setup_visible && !g.is_setup_assistant()) || ++g.missing >= 3) {
                if (g.presented()) gone.push_back(it->first);
                it = wins_.erase(it);
                continue;
            }
            ++it;
        }
        for (auto& [wid, s] : seen) {
            auto it = wins_.find(wid);
            if (it == wins_.end()) {
                Win w = s;
                w.changed_ms = now_ms();
                wins_[wid] = w;
                if (w.presented()) changed.push_back(w);
            } else {
                Win& g = it->second;
                const bool was_presented = g.presented();
                bool moved = g.x != s.x || g.y != s.y || g.w != s.w || g.h != s.h ||
                             g.parent != s.parent || g.layer != s.layer ||
                             g.title != s.title || g.kind != s.kind || g.modal != s.modal;
                g.x = s.x; g.y = s.y; g.w = s.w; g.h = s.h; g.layer = s.layer; g.z = s.z;
                g.parent = s.parent; g.system_overlay = s.system_overlay; g.embedded = s.embedded;
                g.kind = s.kind; g.modal = s.modal; g.title = std::move(s.title); g.buttons = std::move(s.buttons);
                if (was_presented && !g.presented()) gone.push_back(wid);
                if (g.presented() && (moved || !was_presented)) { g.changed_ms = now_ms(); changed.push_back(g); }
            }
        }
    }
    for (uint32_t wid : gone) {
        if (mode_ == CaptureMode::Independent) {
            std::lock_guard<std::mutex> lk(frame_mu_);
            frames_.erase(wid);
        }
        out_.destroy(wid);
    }
    if (mode_ == CaptureMode::Independent) {
        // Refresh parent-relative placement whenever either endpoint changes.
        // Visit parents first, even when WindowServer reports the child behind it.
        std::set<uint32_t> mapped;
        const auto upsert = [&](auto&& self, uint32_t wid) -> void {
            if (!mapped.insert(wid).second) return;
            Win w;
            if (!lookup(wid, w) || !w.presented()) return;
            if (w.parent) self(self, w.parent);
            out_.upsert(w, 1.0);
        };
        for (uint32_t wid : order) upsert(upsert, wid);
    } else {
        for (auto& w : changed) out_.upsert(w, scale_.load());
    }
    if (scene_changed || disconnected) { cap_kick_.store(true); cap_cv_.notify_one(); }
}

// Tiling. Hyprland decides each window's size; macOS has to give the window the same frame so
// the crop fits the tile 1:1. Without Accessibility access (which SIP keeps us from granting
// over SSH) the only way is the user's: drag the window's corners, through the same QMP input
// as the host's pointer. Bottom-right out to cover both frames, top-left to the new origin,
// bottom-right to the new size: every step keeps the window at least as large as the target,
// so no step runs into a minimum size. A window that doesn't move at all can't be resized.
void Streamer::arrange(uint32_t wid, int x, int y, int w, int h) {
    {
        std::lock_guard<std::mutex> lk(ar_mu_);
        ar_q_[wid] = Rect{x, y, w, h};
    }
    ar_cv_.notify_one();
}

bool Streamer::resize_floating(uint32_t wid, int w, int h) {
    Win g;
    if (!lookup(wid, g) || g.layer != 0 || g.w < 200 || g.h < 200) return false;
    if (std::abs(g.w - w) <= 6 && std::abs(g.h - h) <= 6) return false;
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    if (sw < 200 || sh - kMenuBarPt < 200) return false;
    const int tw = std::clamp(w, 200, sw);
    const int th = std::clamp(h, 200, sh - kMenuBarPt);
    const int tx = std::clamp(g.x, 0, std::max(0, sw - tw));
    const int ty = std::clamp(g.y, kMenuBarPt, std::max(kMenuBarPt, sh - th));
    arrange(wid, tx, ty, tw, th);
    return true;
}

// macOS ignores short corner drags now and then (12 pt toward a screen edge, say). Swinging 40 pt
// the other way first, or past the target where the screen ends, makes every drag a long one;
// the corner still ends at (x1, y1).
void Streamer::set_layout(std::set<uint32_t> hidden, std::set<uint32_t> tiled) {
    std::lock_guard<std::mutex> lk(ar_mu_);
    hidden_ = std::move(hidden);
    tiled_ = std::move(tiled);
}

void Streamer::arrange_float(uint32_t wid) {
    {
        std::lock_guard<std::mutex> lk(ar_mu_);
        ar_q_[wid] = Rect{0, 0, -1, -1};
    }
    ar_cv_.notify_one();
}

// Another app's window from the set `over` on top of this one in the runtime: raise this app.
void Streamer::uncover(const Win& g, const std::set<uint32_t>& over) {
    {
        std::lock_guard<std::mutex> lk(ar_mu_);
        auto it = uncovered_ms_.find(g.wid);
        if (it != uncovered_ms_.end() && now_ms() - it->second < 2000) return;
    }
    bool covered = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [wid, o] : wins_)
            covered |= over.contains(wid) && o.z > g.z && o.pid != g.pid &&
                       o.x < g.x + g.w && g.x < o.x + o.w && o.y < g.y + g.h && g.y < o.y + o.h;
    }
    if (!covered || g.bundle.empty()) return;
    {
        std::lock_guard<std::mutex> lk(ar_mu_);
        uncovered_ms_[g.wid] = now_ms();
    }
    quick("open -b " + sh_quote(g.bundle), nullptr, 15000);
    last_raise_ms_.store(now_ms());
}

void Streamer::drag(int x0, int y0, int x1, int y1) {
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    auto away = [](int from, int to, int size) {
        if (from == to) return from;
        const int dir = to > from ? 1 : -1;
        const int back = from - 40 * dir;
        return back >= 0 && back < size ? back : std::clamp(to + 40 * dir, 0, size - 1);
    };
    const int ax = away(x0, x1, sw), ay = away(y0, y1, sh);
    queue_abs(x0, y0);
    sleep_ms(30);
    queue(btn_ev("left", true));
    sleep_ms(40);
    // In steps, so apps that resize live (Terminal) keep up before the button goes up.
    for (int i = 1; i <= 6; ++i) { queue_abs(x0 + (ax - x0) * i / 6, y0 + (ay - y0) * i / 6); sleep_ms(12); }
    for (int i = 1; i <= 8; ++i) { queue_abs(ax + (x1 - ax) * i / 8, ay + (y1 - ay) * i / 8); sleep_ms(12); }
    sleep_ms(50);
    queue(btn_ev("left", false));
}

// Waits for the window list to show the drag's result: no change for 300 ms (the list updates
// every 100 ms, and apps can go on resizing after the button is up), or first_ms of nothing at all.
bool Streamer::settle(uint32_t wid, const Win& before, Win& after, int first_ms) {
    auto same = [](const Win& a, const Win& b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; };
    const int64_t start = now_ms();
    int64_t last_change = 0;
    after = before;
    while (running_.load()) {
        sleep_ms(40);
        Win now;
        if (!lookup(wid, now)) return false;
        const int64_t t = now_ms();
        if (!same(now, after)) { after = now; last_change = t; }
        if (last_change ? t - last_change >= 300 : t - start >= first_ms) break;
        if (t - start >= 2500) break;
    }
    return lookup(wid, after);
}

// A grab point under another window would drag that one: bring this app forward first, and
// wait until the window list shows it on top there.
bool Streamer::raise_if_covered(const Win& g, int x, int y) {
    auto covered = [&] {
        std::lock_guard<std::mutex> lk(mu_);
        auto self = wins_.find(g.wid);
        if (self == wins_.end()) return false;
        for (auto& [wid, o] : wins_)
            if (wid != g.wid && o.z > self->second.z && x >= o.x && x < o.x + o.w && y >= o.y && y < o.y + o.h) return true;
        return false;
    };
    if (!covered()) return true;
    if (g.bundle.empty()) return false;
    quick("open -b " + sh_quote(g.bundle), nullptr, 15000);
    last_raise_ms_.store(now_ms());
    for (int64_t until = now_ms() + 1000; covered() && now_ms() < until && running_.load();) sleep_ms(40);
    sleep_ms(60);
    return !covered();
}

// A window partly off screen has a corner nobody can grab. macOS's Window > Fill brings it back
// on screen; LSM binds it to Control-Option-Command-F (after_connect), which apps started since
// then know. It acts on the app's front window, so the app comes forward first.
void Streamer::fill_screen(const Win& g) {
    if (g.bundle.empty()) return;
    quick("open -b " + sh_quote(g.bundle), nullptr, 15000);
    last_raise_ms_.store(now_ms());
    sleep_ms(250);
    for (const char* k : {"meta_l", "alt", "ctrl", "f"}) { queue(key_ev(k, true)); sleep_ms(20); }
    for (const char* k : {"f", "ctrl", "alt", "meta_l"}) { queue(key_ev(k, false)); sleep_ms(20); }
    Win after = g;
    settle(g.wid, g, after, 1500);   // Fill animates, after the app gets to the key
}

void Streamer::arrange_loop() {
    constexpr int kInset = 3;    // macOS's resize handle: just inside the corner
    constexpr int kSlack = 32;   // size increments (Terminal's character grid) still count as a fit
    std::map<uint32_t, int> misses;   // arrangements in a row that didn't reach the frame
    std::map<uint32_t, int64_t> wait_until;   // blocked: try again after this
    const bool trace = !env("TILE_DEBUG").empty();
    while (running_.load()) {
        if (vm_paused_.load()) {
            std::unique_lock<std::mutex> lk(pause_mu_);
            pause_cv_.wait(lk, [&] { return !vm_paused_.load() || !running_.load(); });
            continue;
        }
        uint32_t wid = 0;
        Rect t;
        {
            std::unique_lock<std::mutex> lk(ar_mu_);
            ar_cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !ar_q_.empty() || !running_.load() || vm_paused_.load(); });
            if (!running_.load() || vm_paused_.load()) continue;
            if (ar_q_.empty()) continue;
            wid = ar_q_.begin()->first;
            t = ar_q_.begin()->second;
            ar_q_.erase(ar_q_.begin());
        }
        Win g;
        if (!lookup(wid, g) || g.layer != 0) continue;
        std::set<uint32_t> hidden, tiled;
        {
            std::lock_guard<std::mutex> lk(ar_mu_);
            hidden = hidden_;
            tiled = tiled_;
        }
        if (t.w < 0) { uncover(g, tiled); continue; }   // floating on screen: above the tiles
        // A floating window being resized (resize_floating) still goes above the tiles.
        const bool floating = !tiled.contains(wid) && !hidden.contains(wid);
        const std::set<uint32_t>& below = floating ? tiled : hidden;
        int sw, sh;
        { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
        // macOS keeps windows below its menu bar and on screen.
        t.x = std::clamp(t.x, 0, std::max(0, sw - 64));
        t.y = std::clamp(t.y, kMenuBarPt, std::max(kMenuBarPt, sh - 64));
        t.w = std::clamp(t.w, 64, sw - t.x);
        t.h = std::clamp(t.h, 64, sh - t.y);
        auto is = [](const Win& a, const Rect& r) { return a.x == r.x && a.y == r.y && a.w == r.w && a.h == r.h; };
        auto near = [](const Win& a, const Rect& r, int d) {
            return std::abs(a.x - r.x) <= 2 && std::abs(a.y - r.y) <= 2 && std::abs(a.w - r.w) <= d && std::abs(a.h - r.h) <= d;
        };
        if (near(g, t, 2)) { misses.erase(wid); uncover(g, below); continue; }
        if (auto w = wait_until.find(wid); w != wait_until.end() && now_ms() < w->second) continue;
        {
            // Asked for this frame before and macOS made the window what it still is: done.
            std::unique_lock<std::mutex> lk(ar_mu_);
            auto it = ar_done_.find(wid);
            if (it != ar_done_.end()) {
                const Rect& a = it->second.first;
                if (a.x == t.x && a.y == t.y && a.w == t.w && a.h == t.h && is(g, it->second.second)) {
                    lk.unlock();
                    if (floating) uncover(g, tiled);
                    continue;
                }
            }
        }
        // Couldn't even start (off screen, a corner under its own app's window): try again at the
        // next sync, at most 3 s from now, and float the window after 3 such rounds.
        auto give_up = [&](const char* why) {
            if (trace) log_line("tile", g.owner + ": " + why);
            if (++misses[wid] < 3) { wait_until[wid] = now_ms() + 3000; return; }
            misses.erase(wid);
            wait_until.erase(wid);
            log_line("tile", g.owner + ": " + why + "; floating");
            out_.arranged(wid, false);
        };
        // Both grab points on screen? (Fill itself leaves a window 1 pt past the left edge.)
        auto off_screen = [&] { return g.x + kInset < 0 || g.y + kInset < 0 || g.x + g.w - kInset >= sw || g.y + g.h - kInset >= sh; };
        arranging_.store(true);
        if (off_screen()) {
            if (trace) log_line("tile", g.owner + " is partly off screen: Window > Fill");
            fill_screen(g);
            if (!lookup(wid, g) || off_screen()) {
                arranging_.store(false);
                if (lookup(wid, g)) give_up("partly off screen, and Window > Fill didn't bring it back");
                continue;
            }
        }
        bool stuck = false, blocked = false;
        auto step = [&](int x0, int y0, int x1, int y1) {
            if (stuck || blocked || (x0 == x1 && y0 == y1)) return;
            if (trace) log_line("tile", "drag " + g.owner + " (" + std::to_string(x0) + "," + std::to_string(y0) + ") -> (" +
                                         std::to_string(x1) + "," + std::to_string(y1) + ")");
            // Nothing moved: the grab may have hit another window (the list lags), so try once more.
            for (int attempt = 0; attempt < 2; ++attempt) {
                // Still under another window (one of the same app): dragging would move that one.
                if (!raise_if_covered(g, x0, y0)) { blocked = true; return; }
                drag(x0, y0, x1, y1);
                Win after = g;
                if (!settle(wid, g, after)) { stuck = true; return; }
                if (!is(after, Rect{g.x, g.y, g.w, g.h})) { g = after; return; }
            }
            stuck = true;
        };
        const int r = std::max(g.x + g.w, t.x + t.w), b = std::max(g.y + g.h, t.y + t.h);
        step(g.x + g.w - kInset, g.y + g.h - kInset, r - kInset, b - kInset);
        step(g.x + kInset, g.y + kInset, t.x + kInset, t.y + kInset);
        step(g.x + g.w - kInset, g.y + g.h - kInset, t.x + t.w - kInset, t.y + t.h - kInset);
        arranging_.store(false);
        if (!lookup(wid, g)) continue;
        const bool fits = near(g, t, kSlack);
        bool newer;
        {
            std::lock_guard<std::mutex> lk(ar_mu_);
            newer = ar_q_.contains(wid);
        }
        if (newer) continue;   // the layout moved on meanwhile; judge the next frame instead
        if (blocked) { give_up("a corner is under another of its windows"); continue; }
        wait_until.erase(wid);
        // A window that never moved has a fixed size. One that moved but isn't exact gets a second try:
        // the first drag of a window macOS itself tiled (Window > Fill) only restores its old size.
        // Then within kSlack fits; further off means a minimum or maximum size.
        if (!near(g, t, 2) && !stuck && ++misses[wid] < 2) {   // (shared with give_up's rounds)
            {
                std::lock_guard<std::mutex> lk(ar_mu_);
                ar_q_.emplace(wid, t);
            }
            continue;
        }
        misses.erase(wid);
        uncover(g, below);
        // A floating window that keeps its own size stays as it is: without this, every sync
        // (2 s) would drag its corners again.
        if (fits || floating) {
            std::lock_guard<std::mutex> lk(ar_mu_);
            ar_done_[wid] = {t, Rect{g.x, g.y, g.w, g.h}};
        }
        log_line("tile", g.owner + " " + std::to_string(g.w) + "x" + std::to_string(g.h) + "+" + std::to_string(g.x) + "+" +
                 std::to_string(g.y) + (fits ? "" : " (keeps its own size; floating)"));
        out_.arranged(wid, fits);
    }
}

bool Streamer::lookup(uint32_t wid, Win& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = wins_.find(wid);
    if (it == wins_.end()) return false;
    out = it->second;
    return true;
}

// Frames from QEMU's VNC server on 127.0.0.1. QEMU tracks which parts of the screen changed
// and sends only those. Pixels land in fb_ (BGRX).
void Streamer::vnc_loop() {
    while (running_.load()) {
        if (vm_paused_.load()) {
            vnc_live_.store(false);
            std::unique_lock<std::mutex> lk(pause_mu_);
            pause_cv_.wait(lk, [&] { return !vm_paused_.load() || !running_.load(); });
            continue;
        }
        if (!watching_.load()) { vnc_live_.store(false); sleep_ms(500); continue; }
        int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kVncPort);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (s < 0 || connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            if (s >= 0) ::close(s);
            vnc_live_.store(false);
            for (int i = 0; i < 30 && running_.load() && !vm_paused_.load(); ++i) sleep_ms(100);
            continue;
        }
        int one = 1, rcv = 8 << 20;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        vnc_sock_.store(s);

        bool ok = true;
        uint8_t b[64];
        // RFB 3.8, no authentication (localhost only).
        ok = ok && sock_read(s, b, 12) && std::memcmp(b, "RFB ", 4) == 0 && sock_write(s, "RFB 003.008\n", 12);
        uint8_t ntypes = 0;
        ok = ok && sock_read(s, &ntypes, 1) && ntypes > 0 && sock_read(s, b, ntypes);
        uint8_t none = 1;
        ok = ok && sock_write(s, &none, 1) && sock_read(s, b, 4) && be32(b) == 0;
        uint8_t shared = 1;
        ok = ok && sock_write(s, &shared, 1) && sock_read(s, b, 24);
        int w = ok ? be16(b) : 0, h = ok ? be16(b + 2) : 0;
        uint32_t name_len = ok ? be32(b + 20) : 0;
        std::vector<uint8_t> name(name_len);
        ok = ok && (name_len == 0 || sock_read(s, name.data(), name_len));
        // 32-bit little-endian true colour, red at bit 16: bytes arrive as B,G,R,X.
        const uint8_t setfmt[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
        ok = ok && sock_write(s, setfmt, sizeof(setfmt));
        const uint8_t setenc[12] = {2, 0, 0, 2, 0, 0, 0, 0 /*raw*/, 0xFF, 0xFF, 0xFF, 0x21 /*DesktopSize*/};
        ok = ok && sock_write(s, setenc, sizeof(setenc));
        auto request = [&](bool incremental) {
            uint8_t r[10] = {3, static_cast<uint8_t>(incremental ? 1 : 0), 0, 0, 0, 0,
                             static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
            std::lock_guard<std::mutex> lw(vnc_write_mu_);
            return sock_write(s, r, sizeof(r));
        };
        if (ok) {
            std::lock_guard<std::mutex> lk(fb_mu_);
            fb_w_ = w; fb_h_ = h;
            fb_.assign(static_cast<size_t>(w) * h * 4, 0);
        }
        ok = ok && request(false);
        if (ok) { vnc_live_.store(true); log_line("stream", "VNC frames live (" + std::to_string(w) + "x" + std::to_string(h) + ")"); }

        timeval tv{3, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int64_t last_full_req = now_ms();
        std::vector<uint8_t> row;
        while (ok && capture_active_.load() && watching_.load()) {
            uint8_t type = 0;
            bool to = false;
            if (!sock_read(s, &type, 1, &to)) {
                if (to) { last_full_req = now_ms(); ok = request(false); continue; }   // quiet: resync
                break;
            }
            if (type == 0) {   // FramebufferUpdate
                if (!sock_read(s, b, 3)) break;
                int n = be16(b + 1);
                int x0 = INT_MAX, y0 = INT_MAX, x1 = 0, y1 = 0;
                for (int i = 0; i < n && ok; ++i) {
                    if (!sock_read(s, b, 12)) { ok = false; break; }
                    int rx = be16(b), ry = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                    int32_t enc = static_cast<int32_t>(be32(b + 8));
                    if (enc == 0) {
                        row.resize(static_cast<size_t>(rw) * 4);
                        for (int y = 0; y < rh; ++y) {
                            if (!sock_read(s, row.data(), row.size())) { ok = false; break; }
                            std::lock_guard<std::mutex> lk(fb_mu_);
                            if (ry + y < fb_h_ && rx + rw <= fb_w_)
                                std::memcpy(&fb_[(static_cast<size_t>(ry + y) * fb_w_ + rx) * 4], row.data(), row.size());
                        }
                        x0 = std::min(x0, rx); y0 = std::min(y0, ry);
                        x1 = std::max(x1, rx + rw); y1 = std::max(y1, ry + rh);
                    } else if (enc == -223) {   // DesktopSize
                        w = rw; h = rh;
                        std::lock_guard<std::mutex> lk(fb_mu_);
                        fb_w_ = w; fb_h_ = h;
                        fb_.assign(static_cast<size_t>(w) * h * 4, 0);
                        x0 = 0; y0 = 0; x1 = w; y1 = h;
                    } else {
                        ok = false;
                    }
                }
                if (!ok) break;
                if (x1 > x0) {
                    std::lock_guard<std::mutex> lk(fb_mu_);
                    dx0_ = std::min(dx0_, x0); dy0_ = std::min(dy0_, y0);
                    dx1_ = std::max(dx1_, x1); dy1_ = std::max(dy1_, y1);
                }
                cap_kick_.store(true);
                cap_cv_.notify_one();
                // QEMU only sends areas it was told changed, and some GPU-drawn updates never are
                // (a button's hover state stayed stale for good). A full frame every 2 s resyncs.
                if (now_ms() - last_full_req > 2000) { last_full_req = now_ms(); ok = request(false); }
                else ok = request(true);
            } else if (type == 1) {   // SetColourMapEntries
                if (!sock_read(s, b, 5)) break;
                std::vector<uint8_t> skip(static_cast<size_t>(be16(b + 3)) * 6);
                if (!skip.empty() && !sock_read(s, skip.data(), skip.size())) break;
            } else if (type == 2) {   // Bell
            } else if (type == 3) {   // ServerCutText
                if (!sock_read(s, b, 7)) break;
                std::vector<uint8_t> skip(be32(b + 3));
                if (!skip.empty() && !sock_read(s, skip.data(), skip.size())) break;
            } else {
                break;
            }
        }
        vnc_live_.store(false);
        vnc_sock_.store(-1);
        ::close(s);
        if (vm_paused_.load()) continue;
        for (int i = 0; i < 10 && running_.load() && !vm_paused_.load(); ++i) sleep_ms(100);
    }
}

void Streamer::capture_loop() {
    QmpSession qmp(qmp_socket(vm_, "cap"), vm_dir_ + "/qmp.sock");
    const std::string ppm = runtime_dir() + "/" + vm_ + "-stream.ppm";
    std::vector<uint8_t> shot;
    std::map<uint32_t, std::vector<uint8_t>> prev, clean;
    std::map<uint32_t, std::tuple<int, int, int, int>> prev_geom;
    std::set<uint32_t> redo;
    uint8_t key[3] = {48, 18, 16};   // BGR of the backdrop colour
    int64_t last_full = 0, last_stack_change = 0;
    double last_scale = 0;
    while (running_.load()) {
        if (vm_paused_.load()) {
            std::unique_lock<std::mutex> lk(pause_mu_);
            pause_cv_.wait(lk, [&] { return !vm_paused_.load() || !running_.load(); });
            continue;
        }
        std::vector<Win> list;
        int64_t stack_changed;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [wid, g] : wins_) list.push_back(g);
            stack_changed = stack_changed_ms_.load();
        }
        auto is_alive = [&](uint32_t wid) { for (auto& g : list) if (g.wid == wid && g.presented()) return true; return false; };
        for (auto* m : {&prev, &clean})
            for (auto it = m->begin(); it != m->end();) it = is_alive(it->first) ? std::next(it) : m->erase(it);
        for (auto it = prev_geom.begin(); it != prev_geom.end();) it = is_alive(it->first) ? std::next(it) : prev_geom.erase(it);
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            for (auto it = frames_.begin(); it != frames_.end();) it = is_alive(it->first) ? std::next(it) : frames_.erase(it);
        }
        if (list.empty()) {
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(150));
            continue;
        }
        const bool settled = now_ms() - stack_changed > 250;
        int64_t t0 = now_ms();
        // Right after input, screendumps (always fresh); otherwise VNC's pushed changes.
        const bool typing = now_ms() - last_input_ms_.load() < 1500;
        const bool vnc = vnc_live_.load() && !typing;
        int bpp = 4;
        std::unique_lock<std::mutex> fb_lock(fb_mu_, std::defer_lock);
        const uint8_t* src = nullptr;
        int fw = 0, fh = 0, dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
        if (vnc) {
            fb_lock.lock();
            src = fb_.data(); fw = fb_w_; fh = fb_h_;
            dx0 = dx0_; dy0 = dy0_; dx1 = dx1_; dy1 = dy1_;
            dx0_ = dy0_ = INT_MAX; dx1_ = dy1_ = 0;
            if (fw <= 0 || fh <= 0) { fb_lock.unlock(); sleep_ms(50); continue; }
            if (now_ms() - last_full > 2000) { dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh; last_full = now_ms(); }
        } else {
            std::string r;
            if (!qmp.execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + ppm +
                             "\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}", r, 5000) ||
                !read_ppm(ppm, shot, fw, fh)) {
                sleep_ms(300);
                continue;
            }
            src = shot.data();
            bpp = 3;
            dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh;
        }
        const bool scene_changed = stack_changed != last_stack_change;
        last_stack_change = stack_changed;
        int sw, sh;
        { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
        double sx = static_cast<double>(fw) / sw, sy = static_cast<double>(fh) / sh;
        if (std::abs(sx - last_scale) > 0.01) {
            // Pixels per point changed (first frame, or a HiDPI runtime): re-size host windows.
            last_scale = sx;
            scale_.store(sx);
            for (auto& g : list) if (g.presented()) out_.upsert(g, sx);
        }
        // Desktop colour, read where no window is.
        {
            const int pts[4][2] = {{4, 40}, {sw - 5, 40}, {4, sh - 5}, {sw - 5, sh - 5}};
            for (auto& pt : pts) {
                bool covered = false;
                for (auto& g : list) covered |= pt[0] >= g.x && pt[0] < g.x + g.w && pt[1] >= g.y && pt[1] < g.y + g.h;
                if (covered) continue;
                size_t yy = std::min<size_t>(static_cast<size_t>(pt[1] * sy), fh - 1), xx = std::min<size_t>(static_cast<size_t>(pt[0] * sx), fw - 1);
                const uint8_t* s = src + (yy * fw + xx) * bpp;
                if (bpp == 4) { key[0] = s[0]; key[1] = s[1]; key[2] = s[2]; }
                else { key[0] = s[2]; key[1] = s[1]; key[2] = s[0]; }
                break;
            }
        }

        struct Out { uint32_t wid; int pw, ph; std::vector<uint8_t> px; int radius; int layer; };
        std::vector<Out> outs;
        for (const Win& g : list) {
            if (!g.presented()) continue;
            int px = static_cast<int>(g.x * sx), py = static_cast<int>(g.y * sy);
            int pw = static_cast<int>(g.w * sx), ph = static_cast<int>(g.h * sy);
            if (px < 0) { pw += px; px = 0; }
            if (py < 0) { ph += py; py = 0; }
            if (px + pw > fw) pw = fw - px;
            if (py + ph > fh) ph = fh - py;
            if (pw <= 0 || ph <= 0) continue;
            // While a window moves inside the runtime, its bounds trail the pixels.
            if (now_ms() - g.changed_ms < 120) continue;
            auto geom = std::make_tuple(px, py, pw, ph);
            bool geom_changed = prev_geom[g.wid] != geom;
            const bool must_redo = settled && redo.count(g.wid);
            if (!scene_changed && !must_redo && !geom_changed && prev.count(g.wid) && !(dx0 < px + pw && px < dx1 && dy0 < py + ph && py < dy1)) continue;
            if (settled) redo.erase(g.wid); else redo.insert(g.wid);
            // Mask other windows and notifications, but keep this app's inline popups live.
            struct Rc { int x0, y0, x1, y1; };
            std::vector<Rc> cover, inline_popups;
            for (const Win& w2 : list) {
                if (w2.z <= g.z) continue;
                const int side = w2.normal() ? 28 : 12, below = w2.normal() ? 44 : 16;
                int ox0 = static_cast<int>((w2.x - side) * sx) - px, oy0 = static_cast<int>((w2.y - side) * sy) - py;
                int ox1 = static_cast<int>((w2.x + w2.w + side) * sx) - px, oy1 = static_cast<int>((w2.y + w2.h + below) * sy) - py;
                ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                if (ox0 < ox1 && oy0 < oy1)
                    (covers_window(w2, g) ? cover : inline_popups).push_back({ox0, oy0, ox1, oy1});
            }
            Out o{g.wid, pw, ph, {}, g.radius, g.layer};
            o.px.resize(static_cast<size_t>(pw) * ph * 4);
            const size_t stride = static_cast<size_t>(pw) * 4;
            for (int r = 0; r < ph; ++r) {
                const uint8_t* s = src + (static_cast<size_t>(py + r) * fw + px) * bpp;
                uint8_t* d = &o.px[r * stride];
                if (bpp == 4) { std::memcpy(d, s, stride); continue; }
                for (int c = 0; c < pw; ++c, s += 3, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; }
            }
            auto restore = [&](std::vector<uint8_t>& pixels, const std::vector<Rc>& regions) {
                if (regions.empty()) return;
                auto pit = clean.find(g.wid);
                const bool have_prev = pit != clean.end() && pit->second.size() == o.px.size();
                uint8_t fill[4] = {236, 236, 236, 255};
                for (auto& rc : regions)
                    for (int r = rc.y0; r < rc.y1; ++r) {
                        uint8_t* d = &pixels[(static_cast<size_t>(r) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) std::memcpy(d, &pit->second[(static_cast<size_t>(r) * pw + rc.x0) * 4], n);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
            };
            restore(o.px, cover);
            if (settled) {
                auto base = o.px;
                restore(base, inline_popups);
                clean[g.wid] = std::move(base);
            } else if (auto ci = clean.find(g.wid); ci != clean.end() && ci->second.size() != o.px.size()) clean.erase(ci);
            prev_geom[g.wid] = geom;
            outs.push_back(std::move(o));
        }
        if (fb_lock.owns_lock()) fb_lock.unlock();

        for (Out& o : outs) {
            for (size_t i = 3; i < o.px.size(); i += 4) o.px[i] = 255;
            if (int r = measure_radius(o.px.data(), o.pw, o.ph, key); r && r != o.radius) {
                o.radius = r;
                std::lock_guard<std::mutex> lk(mu_);
                if (auto w = wins_.find(o.wid); w != wins_.end()) w->second.radius = r;
            }
            shape_corners(o.px.data(), o.pw, o.ph, o.radius ? o.radius : (o.layer == 0 ? 16 : 8), key);
            auto& last = prev[o.wid];
            if (last == o.px) continue;   // unchanged
            // The yellow (minimize) title-bar button, for hit tests.
            long yx = 0, yy = 0, yn = 0;
            for (int ry = 0; ry < std::min(o.ph, 56); ++ry)
                for (int rx = 0; rx < std::min(o.pw, 110); ++rx) {
                    const uint8_t* q = &o.px[(static_cast<size_t>(ry) * o.pw + rx) * 4];
                    if (q[3] >= 200 && q[2] > 220 && q[1] > 150 && q[1] < 215 && q[0] < 110) { yx += rx; yy += ry; ++yn; }
                }
            if (yn > 30) {
                std::lock_guard<std::mutex> lk(mu_);
                if (auto w = wins_.find(o.wid); w != wins_.end()) { w->second.min_x = static_cast<int>(yx / yn); w->second.min_y = static_cast<int>(yy / yn); }
            }
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                frames_[o.wid] = Frame{o.pw, o.ph, o.ph, o.px};
            }
            last = o.px;
            out_.present(o.wid, o.pw, o.ph, std::move(o.px));
        }

        if (vnc) {
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(250), [&] { return cap_kick_.exchange(false); });
        } else {
            int64_t budget = typing ? 8 : 160, spent = now_ms() - t0;
            if (spent < budget) {
                std::unique_lock<std::mutex> lk(cap_mu_);
                cap_cv_.wait_for(lk, std::chrono::milliseconds(budget - spent), [&] { return cap_kick_.exchange(false); });
            }
        }
    }
}

void Streamer::queue(const std::string& ev) {
    last_input_ms_.store(now_ms());
    cap_kick_.store(true);
    cap_cv_.notify_one();
    {
        std::lock_guard<std::mutex> lk(in_mu_);
        in_q_.push_back(ev);
    }
    in_cv_.notify_one();
}

std::string Streamer::absolute_events(int gx, int gy) const {
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    if (sw < 2 || sh < 2) return {};
    gx = std::clamp(gx, 0, sw - 1);
    gy = std::clamp(gy, 0, sh - 1);
    long ax = static_cast<long>(gx) * 32767 / (sw - 1), ay = static_cast<long>(gy) * 32767 / (sh - 1);
    return "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) +
          "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}";
}

void Streamer::queue_abs(int gx, int gy) {
    auto events = absolute_events(gx, gy);
    if (!events.empty()) queue("M" + events);
}

void Streamer::input_loop() {
    QmpSession qmp(qmp_socket(vm_, "in"), vm_dir_ + "/qmp.sock");
    while (running_.load()) {
        if (vm_paused_.load()) {
            std::unique_lock<std::mutex> lk(pause_mu_);
            pause_cv_.wait(lk, [&] { return !vm_paused_.load() || !running_.load(); });
            continue;
        }
        std::deque<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(in_mu_);
            in_cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !in_q_.empty() || !running_.load() || vm_paused_.load(); });
            if (!running_.load() || vm_paused_.load()) continue;
            batch.swap(in_q_);
        }
        if (batch.empty()) continue;
        for (const std::string& events : input_commands(std::vector<std::string>(batch.begin(), batch.end()))) {
            std::string r;
            qmp.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + events + "]}}", r, 1000);
        }
    }
}

bool Streamer::to_guest(uint32_t wid, double lx, double ly, int& gx, int& gy, Win* win) const {
    Win g;
    if (!lookup(wid, g)) return false;
    double s = scale_.load();
    gx = g.x + static_cast<int>(lx / s);
    gy = g.y + static_cast<int>(ly / s);
    if (win) *win = g;
    return true;
}

void Streamer::mouse_move(uint32_t wid, double lx, double ly) {
    if (arranging_.load()) return;
    int gx, gy;
    if (mode_ == CaptureMode::Independent) {
        target_input({Input::Move, wid, static_cast<int>(lx), static_cast<int>(ly)});
    } else if (to_guest(wid, lx, ly, gx, gy)) queue_abs(gx, gy);
}

bool Streamer::system_overlay_at(const Win& window, int x, int y) const {
    std::lock_guard<std::mutex> lk(mu_);
    return std::any_of(wins_.begin(), wins_.end(),
                       [&](const auto& entry) { return blocks_click(entry.second, window, x, y); });
}

void Streamer::mouse_button(uint32_t wid, double lx, double ly, int button, bool down) {
    if (mode_ == CaptureMode::Independent) {
        target_input({Input::Button, wid, static_cast<int>(lx), static_cast<int>(ly), button, down});
        return;
    }
    if (arranging_.load()) return;
    int gx, gy;
    Win window;
    if (!to_guest(wid, lx, ly, gx, gy, &window) || (down && system_overlay_at(window, gx, gy))) return;
    queue_abs(gx, gy);
    queue(btn_ev(button == 1 ? "right" : button == 2 ? "middle" : "left", down));
}

void Streamer::scroll(uint32_t wid, double lx, double ly, double dy, double dx) {
    if (mode_ == CaptureMode::Independent) {
        const int dx_px = scroll_delta_px(dx);
        const int dy_px = scroll_delta_px(dy);
        if (dx_px == 0 && dy_px == 0) return;
        bool vertical = std::abs(dy) >= std::abs(dx);
        double movement = vertical ? dy : dx;
        Input input{Input::Wheel, wid, static_cast<int>(lx), static_cast<int>(ly)};
        input.code = vertical ? (movement > 0 ? "wheel-up" : "wheel-down")
                              : (movement > 0 ? "wheel-right" : "wheel-left");
        input.count = static_cast<int>(std::clamp(std::abs(movement) * 3 + 0.5, 1., 30.));
        input.dx_px = dx_px;
        input.dy_px = dy_px;
        target_input(std::move(input));
        return;
    }
    if (arranging_.load()) return;
    int gx, gy;
    Win window;
    if (!to_guest(wid, lx, ly, gx, gy, &window) || system_overlay_at(window, gx, gy)) return;
    queue_abs(gx, gy);
    auto clicks = [](double d) { int n = static_cast<int>(std::abs(d) * 3 + 0.5); return n < 1 ? 1 : n; };
    if (std::abs(dy) >= std::abs(dx) && dy != 0) {
        const char* b = dy > 0 ? "wheel-up" : "wheel-down";
        for (int i = 0; i < clicks(dy); ++i) { queue(btn_ev(b, true)); queue(btn_ev(b, false)); }
    } else if (dx != 0) {
        const char* b = dx > 0 ? "wheel-right" : "wheel-left";
        for (int i = 0; i < clicks(dx); ++i) { queue(btn_ev(b, true)); queue(btn_ev(b, false)); }
    }
}

void Streamer::key(uint32_t wid, const std::string& qcode, bool down, bool repeat) {
    if (qcode.empty()) return;
    if (mode_ == CaptureMode::Independent) {
        Input in{Input::Key, wid, 0, 0, 0, down, qcode};
        in.repeat = repeat;
        target_input(std::move(in));
    } else if (!repeat) {
        queue(key_ev(qcode, down));
    }
}

void Streamer::release_input() {
    if (mode_ == CaptureMode::Independent) target_input({Input::Release});
    else for (const char* q : {"meta_l", "meta_r", "ctrl", "ctrl_r", "shift", "shift_r", "alt", "alt_r"}) key(0, q, false);
}

void Streamer::dismiss_popup(uint32_t wid) {
    if (mode_ == CaptureMode::Independent) target_input({Input::Dismiss, wid});
    else {
        key(wid, "esc", true);
        key(wid, "esc", false);
    }
}

void Streamer::focus(uint32_t wid) {
    if (mode_ == CaptureMode::Independent) { target_input({Input::Focus, wid}); return; }
    Win g;
    if (!lookup(wid, g) || !g.is_toplevel() || g.bundle.empty() || g.is_setup_assistant()) return;
    // Activate the existing app without sending a reopen event (which can replace its windows).
    int64_t t = now_ms();
    if (t - last_raise_ms_.load() < 300) return;
    last_raise_ms_.store(t);
    const std::string js = "ObjC.import('AppKit');var a=$.NSRunningApplication.runningApplicationWithProcessIdentifier(" +
                           std::to_string(g.pid) + ");if(a&&!a.isNil()&&!a.active)a.activateWithOptions(0);";
    std::thread([this, js] { quick("osascript -l JavaScript -e " + sh_quote(js), nullptr, 15000); }).detach();
}

void Streamer::close_window(uint32_t wid) {
    if (mode_ == CaptureMode::Independent) { target_input({Input::Close, wid}); return; }
    Win g;
    if (!lookup(wid, g)) return;
    // Focus the window in the runtime (click its title bar), then Command+W. Setup Assistant
    // already has the guest's focus and has no title bar.
    if (!g.is_setup_assistant()) {
        queue_abs(g.x + g.w / 2, g.y + 8);
        queue(btn_ev("left", true));
        queue(btn_ev("left", false));
    }
    queue(key_ev("meta_l", true));
    queue(key_ev("w", true));
    queue(key_ev("w", false));
    queue(key_ev("meta_l", false));
}

Streamer::Hit Streamer::hit_test(uint32_t wid, int x, int y) {
    Win g;
    if (!lookup(wid, g) || !(g.independent ? g.normal() : g.is_toplevel()) || g.is_setup_assistant()) return Hit::Content;
    if (g.independent && g.buttons.size() == 3) {
        // LSM's own traffic lights, where macOS has them (see GuestWindow::buttons).
        static constexpr Hit kinds[3] = {Hit::Close, Hit::Minimize, Hit::Zoom};
        for (int i = 0; i < 3; ++i) {
            const auto& b = g.buttons[i];
            if (x >= b.x - 2 && x < b.x + b.w + 2 && y >= b.y - 2 && y < b.y + b.h + 2)
                return b.enabled ? kinds[i] : Hit::Chrome;
        }
        const auto& a = g.buttons[0];
        const auto& z = g.buttons[2];
        if (x >= a.x - 12 && x < z.x + z.w + 12 && y >= a.y - 8 && y < z.y + z.h + 8) return Hit::Chrome;
    } else if ((x - g.min_x) * (x - g.min_x) + (y - g.min_y) * (y - g.min_y) <= 81) {
        return Hit::Minimize;
    }
    const double scale = g.independent ? 1.0 : scale_.load();
    if (x < 0 || y < 0 || y >= 52 * scale) return Hit::Content;
    if (x < 80 * scale) return Hit::Chrome;   // keep the traffic lights clickable
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_.find(wid);
    if (it == frames_.end()) return Hit::Chrome;
    const Frame& f = it->second;
    if (g.independent && g.w > 0 && g.h > 0) {
        x = static_cast<int>(x * double(f.w) / g.w);
        y = static_cast<int>(y * double(f.full_h) / g.h);
    }
    if (x >= f.w - 8 || y >= f.h) return Hit::Chrome;
    // Always give the compositor a grab area along the top edge, even on textured title bars.
    if (y < 10 * scale) return Hit::Drag;
    auto at = [&](int xx, int yy) { return &f.px[(static_cast<size_t>(yy) * f.w + xx) * 4]; };
    auto diff = [](const uint8_t* a, const uint8_t* b) {
        return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
    };
    // Like a real Mac app, only the empty bar is a grab handle: the compositor starts a move on
    // press, so a button or field taken for empty bar loses its click. Distances are in points.
    const double k = g.independent && g.w > 0 ? double(f.w) / g.w : scale;
    auto pt = [&](int v) { return std::max(1, static_cast<int>(v * k + 0.5)); };
    // 1. No icon, glyph or outline edge in a wide patch, else at most the window's title text.
    bool smooth = true;
    for (int dy = -pt(6); dy <= pt(6) && smooth; ++dy) {
        int yy = y + dy;
        if (yy < 0 || yy + 1 >= f.h) continue;
        for (int dx = -pt(14); dx <= pt(14); ++dx) {
            int xx = x + dx;
            if (xx < 0 || xx + 1 >= f.w) continue;
            if (diff(at(xx, yy), at(xx + 1, yy)) > 8 || diff(at(xx, yy), at(xx, yy + 1)) > 8) { smooth = false; break; }
        }
    }
    const uint8_t* c = at(x, y);
    if (!smooth) {
        // The window's title: grey anti-aliased text on a mostly plain bar.
        int plain = 0, total = 0;
        for (int dy = -pt(5); dy <= pt(5); ++dy) {
            int yy = y + dy;
            if (yy < 0 || yy >= f.h) continue;
            for (int dx = -pt(7); dx <= pt(7); ++dx) {
                int xx = x + dx;
                if (xx < 0 || xx >= f.w) continue;
                const uint8_t* q = at(xx, yy);
                ++total;
                if (diff(q, c) <= 6) { ++plain; continue; }
                if (!(std::abs(q[0] - q[1]) <= 10 && std::abs(q[1] - q[2]) <= 10)) return Hit::Chrome;
            }
        }
        if (!total || plain * 2 < total) return Hit::Chrome;
    }
    // 2. Not inside a closed shape: a field or pill (Safari's address bar, Freeform's search)
    // has a fill that differs from the bar both above and below the point within the band,
    // often behind an outline too faint for the edge test. Rows above 3 pt are the window's
    // rim. A sidebar's top differs only above (it runs on down), so it stays a grab handle.
    auto differs = [&](int y0, int y1) {
        for (int yy = std::max(pt(3), y0); yy < std::min(f.h, y1); ++yy)
            for (int xx = std::max(0, x - pt(2)); xx <= std::min(f.w - 1, x + pt(2)); ++xx)
                if (diff(at(xx, yy), c) > 6) return true;
        return false;
    };
    if (differs(0, y) && differs(y, pt(64))) return Hit::Chrome;
    return Hit::Drag;
}

} // namespace lsm::lnx
