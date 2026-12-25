#pragma once
// Publishes guest windows through ScreenCaptureKit or the legacy QEMU desktop crop.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "independent_capture.hpp"
#include "util.hpp"

namespace lsm::lnx {

struct GuestWindow {
    uint32_t wid = 0;
    uint32_t pid = 0;
    int layer = 0;                  // WindowServer layer; app popups can also be on layer zero.
    int z = 0;                      // Back to front within the window list.
    int x = 0, y = 0, w = 0, h = 0; // runtime screen points
    std::string owner, bundle;
    uint32_t parent = 0;
    WindowKind kind = WindowKind::Window;
    bool independent = false;
    bool modal = false;
    std::string title;
    bool system_overlay = false;    // Track for occlusion, never show as a Linux window.
    bool embedded = false;          // Already displayed at the correct position inside its parent.
    // Independent capture: close, minimize, zoom, relative to the window (points). macOS draws a
    // sharing badge over them while the window is captured, so LSM draws its own there.
    struct Button { int x = 0, y = 0, w = 0, h = 0; bool enabled = false; };
    std::vector<Button> buttons;    // empty, or exactly three
    bool presented() const { return !system_overlay && !embedded; }
    bool normal() const { return kind == WindowKind::Window && layer == 0 && parent == 0 && !system_overlay; }
    bool is_modal_panel() const { return layer == 8; } // kCGModalPanelWindowLevel, e.g. Open dialogs
    bool is_toplevel() const { return layer == 0 || is_modal_panel(); }
    bool is_setup_assistant() const { return bundle == "com.apple.SetupAssistant" || owner == "Setup Assistant"; }
};

// LSMCapture's button field: "x,y,w,h,enabled/..." for close, minimize and zoom. Anything
// else (an older helper, a window without them) gives none.
inline std::vector<GuestWindow::Button> parse_buttons(const std::string& field) {
    std::vector<GuestWindow::Button> out;
    std::stringstream ss(field);
    for (std::string item; std::getline(ss, item, '/');) {
        GuestWindow::Button b;
        char c1 = 0, c2 = 0, c3 = 0, c4 = 0;
        int on = -1;
        std::stringstream is(item);
        if (!(is >> b.x >> c1 >> b.y >> c2 >> b.w >> c3 >> b.h >> c4 >> on) || c1 != ',' || c2 != ',' ||
            c3 != ',' || c4 != ',' || (on != 0 && on != 1) || b.w <= 0 || b.h <= 0 || b.w > 64 || b.h > 64 ||
            b.x < 0 || b.y < 0)
            return {};
        b.enabled = on == 1;
        out.push_back(b);
    }
    if (out.size() != 3) out.clear();
    return out;
}

// A changed region of a window's frame, in pixels.
struct PixelRect { int x = 0, y = 0, w = 0, h = 0; };

struct ClipEntry {
    enum class Kind { None, Text, Png };
    Kind kind = Kind::None;
    std::string data;
    bool operator==(const ClipEntry&) const = default;
};

// Tracks the single last-synced clipboard entry (text or PNG) and pending self-echoes so
// Text A -> PNG B -> Text A syncs cleanly in both directions without bouncing late echoes.
class ClipboardSync {
public:
    void set_from_guest(ClipEntry::Kind kind, const std::string& data, int64_t now_ms_val, bool track_sdl_echo) {
        ClipEntry next{kind, data};
        last_ = next;
        if (track_sdl_echo && kind == ClipEntry::Kind::Text) push_echo(sdl_echoes_, next, now_ms_val);
    }

    void note_wl_write(ClipEntry::Kind kind, const std::string& data, int64_t now_ms_val) {
        push_echo(wl_echoes_, ClipEntry{kind, data}, now_ms_val);
    }

    bool accept_from_host(ClipEntry::Kind kind, const std::string& data, int64_t now_ms_val,
                          bool from_wl_watcher, bool remember = true) {
        ClipEntry next{kind, data};
        auto& echoes = from_wl_watcher ? wl_echoes_ : sdl_echoes_;
        if (consume_echo(echoes, next, now_ms_val)) return false;
        if (next == last_) return false;
        if (remember) last_ = std::move(next);
        return true;
    }

    void clear_wl_echoes() { wl_echoes_.clear(); }

private:
    struct Echo { ClipEntry entry; int64_t at_ms = 0; };
    static constexpr int64_t kEchoTtlMs = 2000;
    static constexpr size_t kMaxEchoes = 8;

    static void prune(std::deque<Echo>& q, int64_t now_ms_val) {
        while (!q.empty() && now_ms_val - q.front().at_ms > kEchoTtlMs) q.pop_front();
    }

    static void push_echo(std::deque<Echo>& q, const ClipEntry& e, int64_t now_ms_val) {
        prune(q, now_ms_val);
        if (q.size() >= kMaxEchoes) q.pop_front();
        q.push_back({e, now_ms_val});
    }

    static bool consume_echo(std::deque<Echo>& q, const ClipEntry& e, int64_t now_ms_val) {
        prune(q, now_ms_val);
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (it->entry == e) {
                q.erase(q.begin(), std::next(it));
                return true;
            }
        }
        return false;
    }

    ClipEntry last_;
    std::deque<Echo> wl_echoes_;
    std::deque<Echo> sdl_echoes_;
};

// Where windows end up. Called from the streamer's threads; implementations must be thread-safe.
class Presenter {
public:
    virtual ~Presenter() = default;
    virtual void upsert(const GuestWindow& g, double scale) = 0;   // scale: pixels per point
    virtual void destroy(uint32_t wid) = 0;
    // Premultiplied BGRA, w*4 stride.
    virtual void present(uint32_t wid, int w, int h, std::vector<uint8_t>&& px) = 0;
    // Changed regions of the last frame (same w and h): px holds each rect's rows (rect.w*4
    // bytes each), one rect after the other. A presenter without the last frame skips them.
    virtual void present_rects(uint32_t wid, int w, int h, std::vector<PixelRect>&& rects, std::vector<uint8_t>&& px) {
        (void)wid; (void)w; (void)h; (void)rects; (void)px;
    }
    virtual void guest_clipboard(const std::string& text) = 0;
    virtual void guest_clipboard_png(const std::string& png) { (void)png; }
    virtual void set_cursor(const std::string& shape) { (void)shape; }
    // Tiling: Streamer::arrange finished. fits is false when the window kept a size of its own
    // (fixed-size windows like Calculator, or a minimum size larger than the tile).
    virtual void arranged(uint32_t wid, bool fits) { (void)wid; (void)fits; }
};

// Returns true if /proc/mounts (or the provided mounts text) has an active sshfs mount to the guest.
bool has_active_guest_mount(const std::string& mounts_content = {});

// Pure predicate for idle auto-pause: returns true once zero visible Mac windows have been shown
// for at least idle_pause_secs while connected, not opening startup apps, with no active awake holds
// (lsm shell / lsm install) and no active guest sshfs mount.
bool should_idle_pause(int idle_pause_secs, bool vm_paused, bool watching, bool opening_apps,
                       size_t window_count, int64_t now_ms, int64_t idle_since_ms,
                       int awake_holds = 0, bool active_mount = false);

class Streamer {
public:
    enum class Hit { Content, Chrome, Drag, Close, Minimize, Zoom };

    Streamer(Presenter& out, std::string vm, int ssh_port, CaptureMode mode = CaptureMode::DesktopCrop);
    ~Streamer();

    void start(const std::vector<std::string>& apps = {});
    void initial_launch_complete();
    void stop();
    // Auto-pause the VM via QMP stop after secs with 0 visible windows (0 disables).
    void set_idle_pause_secs(int secs);
    bool vm_paused() const { return vm_paused_.load(); }
    bool wake_vm();
    // Hold the VM awake while headless operations (lsm shell, lsm install) run.
    void add_awake_hold();
    void release_awake_hold();
    int awake_holds() const;

    // Input from a host window, in its own pixel coordinates.
    void mouse_move(uint32_t wid, double lx, double ly);
    void mouse_button(uint32_t wid, double lx, double ly, int button, bool down);   // 0 left 1 right 2 middle
    void scroll(uint32_t wid, double lx, double ly, double dy, double dx);
    void key(uint32_t wid, const std::string& qcode, bool down, bool repeat = false);
    void release_input();
    void dismiss_popup(uint32_t wid);
    void focus(uint32_t wid);
    void close_window(uint32_t wid);
    void resize_window(uint32_t wid, int w, int h);
    Hit hit_test(uint32_t wid, int lx, int ly);

    // Tiling: moves and resizes a runtime window to this frame (runtime points) by dragging its
    // corners, which needs no macOS permission. Thread-safe; the newest frame per window wins.
    void arrange(uint32_t wid, int x, int y, int w, int h);
    bool resize_floating(uint32_t wid, int w, int h);
    // Tiling: what's where on the host. The crop shows whatever is on top in the runtime, so a
    // tiled window on screen goes above windows from hidden workspaces, and a floating one on
    // screen above the tiled ones (as Hyprland draws them). arrange_float queues the latter.
    void set_layout(std::set<uint32_t> hidden, std::set<uint32_t> tiled);
    void arrange_float(uint32_t wid);

    bool launch_app(const std::string& bundle_or_path, std::string& err);
    void set_guest_clipboard(const std::string& text);
    void set_guest_clipboard_png(const std::string& png);
    bool guest_events_active() const { return mode_ == CaptureMode::Independent && protocol_.load() >= 3 && guest_events_supported_.load(); }
    // Runs a command in the runtime (as wsm) over a fresh SSH connection.
    int guest_exec(const std::string& command, std::string* out = nullptr, int64_t timeout_ms = 60000) const;
    // Fast path: the persistent shell session.
    int quick(const std::string& command, std::string* out = nullptr, int64_t timeout_ms = 15000);

    bool watching() const { return watching_.load(); }
    bool vnc_live() const { return vnc_live_.load(); }
    size_t window_count() const;
    CaptureMode mode() const { return mode_; }
    bool running() const { return running_.load(); }
    std::string debug_json() const;
    std::string capture_error() const;

    static constexpr uint16_t kVncPort = 5915;

private:
    friend struct StreamerTestPeer;
    struct Win : GuestWindow {
        int64_t changed_ms = 0;
        int missing = 0;
        int min_x = 49, min_y = 26;   // macOS minimize button centre, window px
        int radius = 0;               // corner radius (px), measured where a corner shows the desktop
        bool created = false;
        uint64_t captured_frames = 0;
    };
    // The top rows of the last frame (hit tests need the title bar only); full_h is the frame's height.
    struct Frame { int w = 0, h = 0, full_h = 0; std::vector<uint8_t> px; };

    struct Input {
        enum Kind { Focus, Move, Button, Wheel, Key, Release, Dismiss, Close, Resize };
        Kind kind;
        uint32_t wid = 0;
        int x = 0, y = 0, button = 0;
        bool down = false;
        std::string code{};
        int count = 0;
        int dx_px = 0, dy_px = 0;
        bool repeat = false;
    };

    void watch_loop();
    void independent_watch();
    void independent_input();
    void target_input(Input input);
    void capture_status(const std::string& message, bool rejected = false);
    void capture_loop();
    void vnc_loop();
    void input_loop();
    void idle_loop();
    void clip_loop();
    void apply_window_list(const std::string& list);
    void arrange_loop();
    void drag(int x0, int y0, int x1, int y1);
    bool settle(uint32_t wid, const Win& before, Win& after, int first_ms = 500);
    void uncover(const Win& g, const std::set<uint32_t>& over);
    bool raise_if_covered(const Win& g, int x, int y);
    void fill_screen(const Win& g);
    bool lookup(uint32_t wid, Win& out) const;
    bool system_overlay_at(const Win& window, int x, int y) const;
    void queue(const std::string& ev);
    void queue_abs(int gx, int gy);
    std::string absolute_events(int gx, int gy) const;
    bool to_guest(uint32_t wid, double lx, double ly, int& gx, int& gy, Win* win = nullptr) const;
    void after_connect();
    void preload_apps();
    // Protocol 2: the guest's keyboard focus, checked here instead of asking the guest.
    bool keyboard_target(uint32_t wid) const;
    bool direct_point(uint32_t wid, int x, int y, int& gx, int& gy) const;
    void keep_title_rows(uint32_t wid, int w, int h, const uint8_t* px, int x0, int y0, int rw, int rh);

    Presenter& out_;
    std::string vm_, vm_dir_, root_;
    int ssh_port_;
    const CaptureMode mode_;
    std::vector<std::string> startup_apps_;

    std::atomic<bool> running_{false}, watching_{false}, vnc_live_{false};
    std::atomic<bool> opening_apps_{false};
    std::atomic<int> idle_pause_secs_{0};
    std::atomic<int> awake_holds_{0};
    std::atomic<bool> vm_paused_{false};
    std::atomic<bool> capture_active_{false};
    std::atomic<uint64_t> wake_gen_{0};
    std::atomic<int64_t> idle_since_ms_{0};
    mutable std::mutex pause_mu_;
    std::condition_variable pause_cv_;
    std::atomic<int64_t> last_input_ms_{0}, stack_changed_ms_{0};
    std::atomic<double> scale_{1.0};
    std::atomic<uint32_t> focus_{0};          // protocol 2: the window macOS sends keys to
    std::atomic<int> protocol_{0};             // of the video connection, 0 while none
    std::atomic<bool> guest_events_supported_{true};   // INPUT 1 CGEventPost (scroll/btn/move/evkey/evrel)
    std::atomic<uint64_t> asked_{0}, direct_{0};   // input checked by LSMCapture, and here

    mutable std::mutex mu_;
    std::map<uint32_t, Win> wins_;
    std::string stack_sig_, capture_status_, capture_error_;
    int screen_w_ = 1920, screen_h_ = 1080;   // runtime screen, points

    std::mutex frame_mu_;
    std::map<uint32_t, Frame> frames_;        // last presented pixels per window (hit tests)

    std::mutex fb_mu_;
    std::vector<uint8_t> fb_;                 // VNC framebuffer, BGRX
    int fb_w_ = 0, fb_h_ = 0;
    int dx0_ = 0x7fffffff, dy0_ = 0x7fffffff, dx1_ = 0, dy1_ = 0;
    std::atomic<int> vnc_sock_{-1};
    std::mutex vnc_write_mu_;

    std::mutex cap_mu_;
    std::condition_variable cap_cv_;
    std::atomic<bool> cap_kick_{false};

    std::mutex in_mu_;
    std::condition_variable in_cv_;
    std::deque<std::string> in_q_;
    std::deque<Input> target_q_;

    std::mutex sh_mu_;
    Proc sh_;                                 // persistent ssh + zsh -s
    std::mutex clip_mu_;
    std::condition_variable clip_cv_;
    struct PendingClip { bool is_png = false; std::string data; };
    ClipEntry last_clip_;
    std::optional<PendingClip> pending_clip_;
    std::atomic<int> clip_pid_{-1};
    std::atomic<int> watch_pid_{-1};
    std::atomic<int64_t> last_raise_ms_{0};

    struct Rect { int x = 0, y = 0, w = 0, h = 0; };
    std::mutex ar_mu_;
    std::condition_variable ar_cv_;
    std::map<uint32_t, Rect> ar_q_;           // frames to apply, by window
    std::map<uint32_t, std::pair<Rect, Rect>> ar_done_;   // last frame asked for, and what macOS made of it
    std::set<uint32_t> hidden_, tiled_;       // tiling: windows on hidden workspaces, tiled ones on screen
    std::map<uint32_t, int64_t> uncovered_ms_; // tiling: last raise per window
    std::atomic<bool> arranging_{false};      // a corner drag is running: host pointer input waits

    std::thread watch_t_, capture_t_, vnc_t_, input_t_, arrange_t_, profile_t_, clip_t_, idle_t_;
};

// Converts an SDL float wheel delta into pixel scroll delta for guest CGEventPost smooth scrolling.
int scroll_delta_px(double delta);

// INPUT 1 wire commands and fallback classification for guest CGEventPost vs QMP HID.
enum class GuestReplyAction { Done, FallbackQmp, Reject };
std::string format_guest_scroll(uint32_t wid, int x, int y, int dx_px, int dy_px);
std::string format_guest_button(uint32_t wid, int x, int y, int button, bool down);
std::string format_guest_move(uint32_t wid, int x, int y);
std::string format_guest_key(uint32_t wid, const std::string& qcode, bool down, bool repeat = false);
bool should_use_guest_key(const std::string& qcode, bool guest_events_supported, int protocol);
GuestReplyAction classify_guest_key_reply(const std::string& reply);
GuestReplyAction classify_guest_pointer_reply(const std::string& reply);
bool parse_clipboard_image_header(const std::string& line, size_t& size_out);
int next_protocol_version(int current, const std::string& reply);

bool resize_rejected_by_app(int req_w, int req_h, int actual_w, int actual_h, int screen_w, int screen_h);

} // namespace lsm::lnx
