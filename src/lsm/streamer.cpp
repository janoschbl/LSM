#include "streamer.hpp"
#include "provision.hpp"
#include "qmp.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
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
// app copies text. Entries are wid|pid|layer|x|y|w|h|owner|bundle, separated by ';'.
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
  "Finder":1,"KeyboardSetupAssistant":1,"Installer Progress":1,"Setup Assistant":1,"SetupAssistantSpringboard":1};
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
    if (L < 0 || L >= 500 || L == 20 || L == 24 || L == 25) continue;
    if (skip[o] || w.kCGWindowAlpha === 0) continue;
    var b = w.kCGWindowBounds;
    if (b.Width < 24 || b.Height < 16) continue;
    if (b.Width > 2 * f.size.width || b.Height > 2 * f.size.height) continue;
    r.push([w.kCGWindowNumber, w.kCGWindowOwnerPID, L, Math.round(b.X), Math.round(b.Y),
            Math.round(b.Width), Math.round(b.Height), o.replace(/[|;]/g, " "), bid(w.kCGWindowOwnerPID)].join("|"));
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

Streamer::Streamer(Presenter& out, std::string vm, int ssh_port)
    : out_(out), vm_(std::move(vm)), vm_dir_(vm_dir(vm_)), root_(lsm_root()), ssh_port_(ssh_port) {}

Streamer::~Streamer() { stop(); }

void Streamer::start() {
    if (running_.exchange(true)) return;
    fs::create_directories(root_ + "/tmp");
    watch_t_ = std::thread(&Streamer::watch_loop, this);
    capture_t_ = std::thread(&Streamer::capture_loop, this);
    vnc_t_ = std::thread(&Streamer::vnc_loop, this);
    input_t_ = std::thread(&Streamer::input_loop, this);
}

void Streamer::stop() {
    if (!running_.exchange(false)) return;
    if (int p = watch_pid_.load(); p > 0) ::kill(p, SIGTERM);
    if (int s = vnc_sock_.load(); s >= 0) shutdown(s, SHUT_RDWR);
    in_cv_.notify_all();
    cap_cv_.notify_all();
    for (auto* t : {&watch_t_, &capture_t_, &vnc_t_, &input_t_})
        if (t->joinable()) t->join();
    std::lock_guard<std::mutex> lk(sh_mu_);
    kill_proc(sh_);
}

int Streamer::guest_exec(const std::string& command, std::string* out, int64_t timeout_ms) const {
    auto a = ssh_argv(ssh_port_);
    a.push_back(command);
    return run(a, out, timeout_ms);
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
        if (::write(sh_.in_w, line.data(), line.size()) != static_cast<ssize_t>(line.size())) {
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

void Streamer::set_guest_clipboard(const std::string& text) {
    if (text.empty() || text.size() > 1000000 || !watching_.load()) return;
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        if (text == last_clip_) return;   // came from the guest
        last_clip_ = text;
    }
    std::thread([this, text] {
        quick("printf %s '" + b64_encode(text) + "' | base64 -D | LANG=en_US.UTF-8 pbcopy", nullptr, 15000);
    }).detach();
}

bool Streamer::launch_app(const std::string& app, std::string& err) {
    std::string cmd;
    if (app.find('/') != std::string::npos) cmd = "open " + sh_quote(app);
    else if (app.find('.') != std::string::npos) cmd = "open -b " + sh_quote(app);
    else cmd = "open -a " + sh_quote(app);
    std::string out;
    int rc = quick(cmd, &out, 30000);
    if (rc != 0) { err = out.empty() ? "exit " + std::to_string(rc) : out; return false; }
    last_input_ms_.store(now_ms());
    return true;
}

size_t Streamer::window_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return wins_.size();
}

static std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
        else o += static_cast<char>(c);
    }
    return o + "\"";
}

std::string Streamer::debug_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "{\"screen\":[" << screen_w_ << "," << screen_h_ << "],\"scale\":" << scale_.load()
      << ",\"vnc\":" << (vnc_live_.load() ? "true" : "false") << ",\"windows\":[";
    bool first = true;
    for (auto& [wid, g] : wins_) {
        o << (first ? "" : ",") << "{\"wid\":" << wid << ",\"pid\":" << g.pid << ",\"layer\":" << g.layer
          << ",\"owner\":" << json_str(g.owner) << ",\"bundle\":" << json_str(g.bundle) << ",\"x\":" << g.x << ",\"y\":" << g.y
          << ",\"w\":" << g.w << ",\"h\":" << g.h << ",\"parent\":" << g.parent << "}";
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
    // Runtime profile (idle services off, etc.); best effort, once per connection.
    std::thread([this] {
        quick("mkdir -p ~/Library/Caches/LSM/icons ~/Library/Caches/LSM/inbox", nullptr, 15000);
        // An account made offline has no SecureToken; Tahoe then starts its per-user Setup Assistant
        // (FileVault, Apple Account, ...) at every login until one is granted. The only user with
        // none yet may grant itself one.
        std::string pw = read_file(root_ + "/guest/password");
        while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r')) pw.pop_back();
        if (!pw.empty())
            quick("sysadminctl -secureTokenStatus wsm 2>&1 | grep -q ENABLED || sudo -n sysadminctl -secureTokenOn wsm -password " +
                  sh_quote(pw) + " -adminUser wsm -adminPassword " + sh_quote(pw) + " >/dev/null 2>&1", nullptr, 30000);
        // Keys go in as physical positions, so macOS has to use the host's layout.
        const std::string id = mac_layout(host_layout());
        std::string out;
        const std::string js =
            "ObjC.import('Carbon');"
            "ObjC.bindFunction('TISCreateInputSourceList',['id',['id','bool']]);"
            "ObjC.bindFunction('TISEnableInputSource',['int',['id']]);"
            "ObjC.bindFunction('TISSelectInputSource',['int',['id']]);"
            "var l=$.TISCreateInputSourceList($.NSDictionary.dictionaryWithObjectForKey($('" + id + "'),$('TISPropertyInputSourceID')),true);"
            "if(!l||l.isNil()||l.count==0)throw 'no layout';var s=l.objectAtIndex(0);"
            "$.TISEnableInputSource(s);$.TISSelectInputSource(s);'ok'";
        int rc = quick("osascript -l JavaScript -e " + sh_quote(js), &out, 15000);
        log_line("stream", "macOS keyboard layout " + id + (rc == 0 ? "" : " not set: " + out));
        auto a = scp_argv(ssh_port_);
        a.push_back(guest_scripts_dir() + "/agent/lsm-trim.sh");
        a.push_back("wsm@127.0.0.1:Library/Caches/LSM/lsm-trim.sh");
        if (run(a, nullptr, 60000) == 0) guest_exec("zsh ~/Library/Caches/LSM/lsm-trim.sh", nullptr, 120000);
    }).detach();
}

void Streamer::watch_loop() {
    while (running_.load()) {
        Proc p;
        auto a = ssh_argv(ssh_port_);
        a.push_back("osascript -l JavaScript -");
        if (!spawn(a, p)) { sleep_ms(2000); continue; }
        watch_pid_.store(p.pid);
        ssize_t wr = ::write(p.in_w, kWindowScript, std::strlen(kWindowScript));
        (void)wr;
        close_in(p);
        std::string acc, last_list;
        int64_t last_line = now_ms();
        while (running_.load()) {
            int n = read_some(p, acc, 500);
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
                        if (text == last_clip_) continue;
                        last_clip_ = text;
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
        if (watching_.exchange(false)) log_line("stream", "lost the connection to macOS; retrying");
        watch_pid_.store(-1);
        kill_proc(p);
        apply_window_list(kDisconnected);
        for (int i = 0; i < 30 && running_.load(); ++i) sleep_ms(100);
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
            g.z = static_cast<int>(order.size());
            seen[g.wid] = g;
            order.push_back(g.wid);
        }
        // Menus, popovers and sheets belong to the app's front-most normal window.
        for (auto& [wid, g] : seen) {
            if (g.layer == 0) continue;
            int best = -1;
            for (auto& [w2, p] : seen)
                if (p.layer == 0 && p.pid == g.pid && p.z > best) { best = p.z; g.parent = w2; }
        }
    }

    std::vector<uint32_t> gone;
    std::vector<Win> changed;
    std::vector<uint32_t> quit_pids;
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::string sig;
        for (auto& [wid, g] : seen)
            sig += std::to_string(wid) + ":" + std::to_string(g.z) + ":" + std::to_string(g.x) + "," + std::to_string(g.y) +
                   "," + std::to_string(g.w) + "," + std::to_string(g.h) + ";";
        if (sig != stack_sig_ && !disconnected) { stack_sig_ = sig; stack_changed_ms_.store(now_ms()); }
        // Closing an app's last window quits the app (after a short grace), as on Windows/Linux.
        if (!disconnected) {
            std::map<uint32_t, int> count;
            for (auto& [wid, g] : seen) if (g.layer == 0) count[g.pid]++;
            int64_t t = now_ms();
            for (auto& [wid, g] : wins_)
                if (g.layer == 0 && !count.count(g.pid)) pid_empty_since_.emplace(g.pid, t);
            for (auto it = pid_empty_since_.begin(); it != pid_empty_since_.end();) {
                if (count.count(it->first)) { it = pid_empty_since_.erase(it); continue; }
                if (t - it->second > 2500) { quit_pids.push_back(it->first); it = pid_empty_since_.erase(it); continue; }
                ++it;
            }
        }
        // macOS can report no windows for ~100 ms while switching apps: a window is gone only
        // after 3 lists in a row without it, or on disconnect.
        for (auto& [wid, g] : wins_) {
            if (seen.count(wid)) { g.missing = 0; continue; }
            if (disconnected || ++g.missing >= 3) gone.push_back(wid);
        }
        for (uint32_t wid : gone) wins_.erase(wid);
        for (auto& [wid, s] : seen) {
            auto it = wins_.find(wid);
            if (it == wins_.end()) {
                Win w = s;
                w.changed_ms = now_ms();
                wins_[wid] = w;
                changed.push_back(w);
            } else {
                Win& g = it->second;
                bool moved = g.x != s.x || g.y != s.y || g.w != s.w || g.h != s.h || g.parent != s.parent;
                g.x = s.x; g.y = s.y; g.w = s.w; g.h = s.h; g.layer = s.layer; g.z = s.z; g.parent = s.parent;
                if (moved) { g.changed_ms = now_ms(); changed.push_back(g); }
            }
        }
    }
    for (uint32_t wid : gone) out_.destroy(wid);
    double sc = scale_.load();
    for (auto& w : changed) out_.upsert(w, sc);
    for (uint32_t pid : quit_pids)
        std::thread([this, pid] { quick("kill -TERM " + std::to_string(pid), nullptr, 15000); }).detach();
    if (!changed.empty() || !gone.empty()) { cap_kick_.store(true); cap_cv_.notify_one(); }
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
        if (!watching_.load()) { vnc_live_.store(false); sleep_ms(500); continue; }
        int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kVncPort);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (s < 0 || connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            if (s >= 0) ::close(s);
            vnc_live_.store(false);
            for (int i = 0; i < 30 && running_.load(); ++i) sleep_ms(100);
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
        while (ok && running_.load() && watching_.load()) {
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
        for (int i = 0; i < 10 && running_.load(); ++i) sleep_ms(100);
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
    int64_t last_full = 0;
    double last_scale = 0;
    while (running_.load()) {
        std::vector<Win> list;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [wid, g] : wins_) list.push_back(g);
        }
        auto is_alive = [&](uint32_t wid) { for (auto& g : list) if (g.wid == wid) return true; return false; };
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
        const bool settled = now_ms() - stack_changed_ms_.load() > 250;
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
        int sw, sh;
        { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
        double sx = static_cast<double>(fw) / sw, sy = static_cast<double>(fh) / sh;
        if (std::abs(sx - last_scale) > 0.01) {
            // Pixels per point changed (first frame, or a HiDPI runtime): re-size host windows.
            last_scale = sx;
            scale_.store(sx);
            for (auto& g : list) out_.upsert(g, sx);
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
            if (!must_redo && !geom_changed && prev.count(g.wid) && !(dx0 < px + pw && px < dx1 && dy0 < py + ph && py < dy1)) continue;
            if (settled) redo.erase(g.wid); else redo.insert(g.wid);
            // Parts covered by other apps' windows inside the runtime are masked.
            struct Rc { int x0, y0, x1, y1; };
            std::vector<Rc> cover;
            for (const Win& w2 : list) {
                if (w2.wid == g.wid || w2.z <= g.z || w2.pid == g.pid) continue;
                const int side = w2.layer == 0 ? 28 : 12, below = w2.layer == 0 ? 44 : 16;
                int ox0 = static_cast<int>((w2.x - side) * sx) - px, oy0 = static_cast<int>((w2.y - side) * sy) - py;
                int ox1 = static_cast<int>((w2.x + w2.w + side) * sx) - px, oy1 = static_cast<int>((w2.y + w2.h + below) * sy) - py;
                ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                if (ox0 < ox1 && oy0 < oy1) cover.push_back({ox0, oy0, ox1, oy1});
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
            if (!cover.empty()) {
                auto pit = clean.find(g.wid);
                const bool have_prev = pit != clean.end() && pit->second.size() == o.px.size();
                uint8_t fill[4] = {236, 236, 236, 255};
                for (auto& rc : cover)
                    for (int r = rc.y0; r < rc.y1; ++r) {
                        uint8_t* d = &o.px[(static_cast<size_t>(r) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) std::memcpy(d, &pit->second[(static_cast<size_t>(r) * pw + rc.x0) * 4], n);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
            }
            if (settled) clean[g.wid] = o.px;
            else if (auto ci = clean.find(g.wid); ci != clean.end() && ci->second.size() != o.px.size()) clean.erase(ci);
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
                frames_[o.wid] = Frame{o.pw, o.ph, o.px};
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

void Streamer::queue_abs(int gx, int gy) {
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    gx = std::clamp(gx, 0, sw - 1);
    gy = std::clamp(gy, 0, sh - 1);
    long ax = static_cast<long>(gx) * 32767 / (sw - 1), ay = static_cast<long>(gy) * 32767 / (sh - 1);
    queue("M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) +
          "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}");
}

void Streamer::input_loop() {
    QmpSession qmp(qmp_socket(vm_, "in"), vm_dir_ + "/qmp.sock");
    while (running_.load()) {
        std::deque<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(in_mu_);
            in_cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !in_q_.empty() || !running_.load(); });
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
    int gx, gy;
    if (to_guest(wid, lx, ly, gx, gy)) queue_abs(gx, gy);
}

void Streamer::mouse_button(uint32_t wid, double lx, double ly, int button, bool down) {
    int gx, gy;
    if (!to_guest(wid, lx, ly, gx, gy)) return;
    queue_abs(gx, gy);
    queue(btn_ev(button == 1 ? "right" : button == 2 ? "middle" : "left", down));
}

void Streamer::scroll(uint32_t wid, double lx, double ly, double dy, double dx) {
    int gx, gy;
    if (!to_guest(wid, lx, ly, gx, gy)) return;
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

void Streamer::key(const std::string& qcode, bool down) {
    if (!qcode.empty()) queue(key_ev(qcode, down));
}

void Streamer::focus(uint32_t wid) {
    Win g;
    if (!lookup(wid, g) || g.layer != 0 || g.bundle.empty()) return;
    // Bring the app to the front inside the runtime too, so its window is the live one.
    int64_t t = now_ms();
    if (t - last_raise_ms_.load() < 300) return;
    last_raise_ms_.store(t);
    std::string b = g.bundle;
    std::thread([this, b] { quick("open -b " + sh_quote(b), nullptr, 15000); }).detach();
}

void Streamer::close_window(uint32_t wid) {
    Win g;
    if (!lookup(wid, g)) return;
    // Focus the window in the runtime (click its title bar), then Command+W.
    queue_abs(g.x + g.w / 2, g.y + 8);
    queue(btn_ev("left", true));
    queue(btn_ev("left", false));
    queue(key_ev("meta_l", true));
    queue(key_ev("w", true));
    queue(key_ev("w", false));
    queue(key_ev("meta_l", false));
}

int Streamer::hit_test(uint32_t wid, int x, int y) {
    Win g;
    if (!lookup(wid, g) || g.layer != 0) return 0;
    if ((x - g.min_x) * (x - g.min_x) + (y - g.min_y) * (y - g.min_y) <= 81) return 2;
    if (y < 0 || y >= 52 || x < 80) return 0;   // title band; traffic lights excluded
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_.find(wid);
    if (it == frames_.end()) return 0;
    const Frame& f = it->second;
    if (x >= f.w - 8 || y >= f.h) return 0;
    auto at = [&](int xx, int yy) { return &f.px[(static_cast<size_t>(yy) * f.w + xx) * 4]; };
    auto diff = [](const uint8_t* a, const uint8_t* b) {
        return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
    };
    // Smooth around the point (no icon, glyph or outline edges): plain title bar.
    bool smooth = true;
    for (int dy = -5; dy <= 5 && smooth; ++dy) {
        int yy = y + dy;
        if (yy < 0 || yy + 1 >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = x + dx;
            if (xx < 0 || xx + 1 >= f.w) continue;
            if (diff(at(xx, yy), at(xx + 1, yy)) > 8 || diff(at(xx, yy), at(xx, yy + 1)) > 8) { smooth = false; break; }
        }
    }
    if (smooth) return 1;
    // The window's title: grey anti-aliased text on a mostly plain bar.
    const uint8_t* c = at(x, y);
    int plain = 0, total = 0;
    for (int dy = -5; dy <= 5; ++dy) {
        int yy = y + dy;
        if (yy < 0 || yy >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = x + dx;
            if (xx < 0 || xx >= f.w) continue;
            const uint8_t* q = at(xx, yy);
            ++total;
            if (diff(q, c) <= 6) { ++plain; continue; }
            if (!(std::abs(q[0] - q[1]) <= 10 && std::abs(q[1] - q[2]) <= 10)) return 0;
        }
    }
    return (total && plain * 2 >= total) ? 1 : 0;
}

} // namespace lsm::lnx
