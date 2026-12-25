#pragma once
// SDL3 windows for streamed macOS windows. Runs on the main thread (SDL's video thread);
// the streamer's threads hand it work through a queue.
#include "window_scene.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lsm::lnx {

class SdlPresenter : public Presenter {
public:
    SdlPresenter();
    ~SdlPresenter() override;
    bool init(std::string& err);
    void attach(Streamer* s) { streamer_ = s; }
    // Experimental (window-mode = tiled): Hyprland tiles the windows and macOS follows.
    void set_tiling(bool on) { tiling_ = on; }
    void set_inline_modals(bool on) { inline_modals_ = on; }
    // Wayland: sync text and PNG through wl-clipboard, also while no LSM window has the focus.
    void set_background_clipboard(bool on) { background_clipboard_ = on; }

    // Presenter (any thread)
    void upsert(const GuestWindow& g, double scale) override;
    void destroy(uint32_t wid) override;
    void present(uint32_t wid, int w, int h, std::vector<uint8_t>&& px) override;
    void present_rects(uint32_t wid, int w, int h, std::vector<PixelRect>&& rects, std::vector<uint8_t>&& px) override;
    void guest_clipboard(const std::string& text) override;
    void guest_clipboard_png(const std::string& png) override;
    void set_cursor(const std::string& shape) override;
    void arranged(uint32_t wid, bool fits) override;

    // Main thread: handles SDL events and queued work until quit() or a signal.
    void loop();
    void quit();

private:
    friend struct PresenterTestPeer;
    struct HostWin {
        SDL_Window* win = nullptr;
        SDL_Renderer* ren = nullptr;
        SDL_Texture* tex = nullptr;
        int64_t resize_at = 0;       // next size request to macOS (throttled while dragging)
        int64_t resized_ms = 0;      // last Linux resize: the frame lags it, so draw it 1:1
        SDL_HitTestResult edge = SDL_HITTEST_NORMAL;   // resize handle under the last press
        double density = 1;          // texture pixels per point
        uint8_t chrome_bg[3] = {236, 236, 236};   // title bar colour next to the traffic lights
        int requested_w = 0, requested_h = 0;
        int correct_w = 0, correct_h = 0;
        int correct_tries = 0;
        int64_t correct_ms = 0;
        int frame_w = 0, frame_h = 0;  // guest points represented by the last frame
        int tw = 0, th = 0;          // texture size
        GuestWindow g;
        int popup_x = 0, popup_y = 0;
        uint32_t parent = 0;
        uint32_t inline_root = 0;    // uses this window's renderer instead of its own SDL window
        bool popup = false;
        bool shown = false;
        SDL_Texture* lights_tex = nullptr;   // the traffic lights, drawn per pixel
        int lights_w = 0, lights_h = 0;
        bool lights_hot = false;     // pointer over the traffic lights: show their glyphs
        bool dismissed = false;
        int64_t dismissed_ms = 0;
        std::vector<uint8_t> last_px;   // non-normal windows: preserved across inline <-> popup flips
        std::vector<uint8_t> shm_px;    // wl_shm software path: latest premultiplied BGRA frame
        struct WlShmSurface;
        std::shared_ptr<WlShmSurface> shm;
        bool has_frame() const { return tex != nullptr || !shm_px.empty(); }
        std::string hypr_addr;       // Hyprland's address for it (resizes go through hyprctl)
        bool addr_pending = false;   // being looked up
        double scale = 1;            // pixels per runtime point
        bool tiled = false;          // tiling mode: Hyprland tiles it and macOS follows its size
        bool no_fit = false;         // tiling mode: macOS kept its own size once; don't float it again
    };
    struct Op {
        enum Kind { Upsert, Destroy, Present, Clip, ClipPng, Cursor, Addr, Fit, Floating } kind = Upsert;
        GuestWindow g;
        double scale = 1;
        uint32_t wid = 0;
        int w = 0, h = 0;
        std::vector<uint8_t> px;
        std::vector<PixelRect> rects;   // Present: empty for a whole frame, else px holds these regions
        std::string text;
    };

    void push(Op&& op);
    void apply(Op& op);
    void do_upsert(const GuestWindow& g, double scale);
    void attach_pending_children(uint32_t wid);
    void do_destroy(uint32_t wid);
    void do_present(uint32_t wid, int w, int h, std::vector<uint8_t>&& px);
    void do_present_rects(uint32_t wid, int w, int h, const std::vector<PixelRect>& rects, const std::vector<uint8_t>& px);
    void dismiss_outside(uint32_t wid);
    static SDL_FRect viewport(const HostWin& hw);
    bool logical_point(uint32_t wid, double& x, double& y) const;
    bool pointer_target(uint32_t& wid, double& x, double& y) const;
    uint32_t modal_target(uint32_t wid) const;
    InlineRect inline_rect(const HostWin& hw) const;
    std::pair<int, int> popup_position(const HostWin& parent, const GuestWindow& popup, double scale) const;
    void flush_resizes();
    void redraw(HostWin& hw, const std::vector<PixelRect>* dirty = nullptr);
    void draw_traffic_lights(HostWin& hw, const SDL_FRect& dst);
    void set_lights_hot(uint32_t wid, float x, float y);
    void resize(HostWin& hw, int w, int h);
    void find_addr(HostWin& hw);
    void float_window(HostWin& hw);
    void tile_rules();
    void hypr_events();
    void tile_sync();
    void kick_sync();
    void wl_clipboard_writer();
    void wl_clipboard_watcher();
    void stop_wl_watcher();
    void apply_cursor(const std::string& shape);
    void handle(const SDL_Event& e);
    uint32_t wid_of(SDL_WindowID id) const;
    static SDL_HitTestResult hit_cb(SDL_Window* win, const SDL_Point* pt, void* data);

    Streamer* streamer_ = nullptr;
    std::mutex q_mu_;
    std::deque<Op> q_;
    uint32_t wake_event_ = 0;
    std::atomic<bool> quit_{false};
    bool focus_lost_ = false;
    std::map<uint32_t, HostWin> wins_;
    std::map<uint32_t, Op> pending_windows_, pending_frames_;            // by guest window id
    std::map<SDL_WindowID, uint32_t> by_sdl_;     // SDL window -> guest window id
    std::mutex clip_mu_;
    ClipboardSync clip_sync_;                      // unified last synced text/PNG + self-echo tracking
    std::condition_variable wl_clip_cv_;
    std::optional<std::pair<std::string, std::string>> wl_clip_pending_;  // {mime, data}
    bool wl_clip_stop_ = false;
    std::atomic<bool> has_wl_copy_{false};
    bool has_wl_paste_ = false;
    std::thread wl_clip_write_t_, wl_clip_watch_t_;
    std::atomic<bool> wl_watch_stop_{false};
    std::atomic<int> wl_watch_pid_{-1};
    std::map<SDL_SystemCursor, SDL_Cursor*> cursors_;
    SDL_SystemCursor current_cursor_ = SDL_SYSTEM_CURSOR_DEFAULT;
    uint32_t pointer_win_ = 0;                     // guest window under the pointer
    struct ChromePress {
        uint32_t wid;
        float x, y;
        bool moved = false;
        bool near(float px, float py) const {
            const float dx = px - x, dy = py - y;
            return dx * dx + dy * dy <= 16;
        }
    };
    std::optional<ChromePress> chrome_press_;

    bool tiling_ = false;
    bool inline_modals_ = true;
    bool background_clipboard_ = false;
    std::string renderer_name_;
    bool renderer_logged_ = false;
    bool use_wl_shm_ = false;
    struct WlShmGlobals;
    std::unique_ptr<WlShmGlobals> wl_shm_;
    bool ensure_wl_shm(SDL_Window* win);
    void redraw_wl_shm(HostWin& hw, const std::vector<PixelRect>* dirty = nullptr);
    std::mutex tile_mu_;
    std::condition_variable tile_cv_;
    bool tile_kick_ = false, tile_stop_ = false;
    std::map<std::string, std::pair<uint32_t, double>> tiled_addrs_;   // Hyprland address -> window, scale
    std::thread tile_t_, events_t_;
    std::atomic<int> events_fd_{-1};
    struct Life {
        std::mutex mu;
        SdlPresenter* self = nullptr;
    };
    std::shared_ptr<Life> life_;
};

// SDL scancode -> QEMU qcode (physical key). Ctrl acts as Command, like on Windows.
const char* scancode_to_qcode(SDL_Scancode sc, bool korean_layout);
const char* scancode_to_qcode(SDL_Scancode sc);
SDL_SystemCursor cursor_shape_to_sdl(const std::string& shape);

// 2D renderer auto-selection: avoids Mesa llvmpipe (150+ MB RSS, 12 idle threads) when no HW DRM GPU exists.
bool is_software_drm_vendor(const std::string& vendor);
bool has_hardware_drm_render_node(const std::string& drm_dir = "/sys/class/drm");
std::string preferred_sdl_renderer(const std::string& env_override, bool has_hw_drm,
                                   bool always_software_env = false);
SDL_Renderer* create_best_renderer(SDL_Window* win, const std::string& preferred,
                                   std::string* chosen_name = nullptr);

// Pure CPU BGRA blitting & Porter-Duff compositing used by the zero-EGL Wayland wl_shm path.
void blit_bgra_copy(uint8_t* dst, int dst_w, int dst_h, const SDL_FRect& dst_rect,
                    const uint8_t* src, int src_w, int src_h);
void composite_bgra_straight(uint8_t* dst, int dst_w, int dst_h, int ox, int oy,
                             const uint32_t* src, int src_w, int src_h);
void composite_bgra_premul(uint8_t* dst, int dst_w, int dst_h, const SDL_FRect& dst_rect,
                           const uint8_t* src, int src_w, int src_h);
bool rects_intersect(const PixelRect& a, const PixelRect& b);
std::vector<PixelRect> union_dirty_rects(const std::vector<PixelRect>& a, const std::vector<PixelRect>& b,
                                         int max_w, int max_h);
void blit_bgra_rects(uint8_t* dst, int dst_w, int dst_h, const uint8_t* src, int src_w, int src_h,
                     const std::vector<PixelRect>& rects);
// The overlays (boxes) that a partial update touches. rects grows to cover each of them, so that
// they are blended onto restored pixels, never onto their own last result.
std::vector<size_t> restore_overlays(std::vector<PixelRect>& rects, const std::vector<PixelRect>& boxes,
                                     int max_w, int max_h);
bool rect_opaque(const uint8_t* bgra, int w, int h, const PixelRect& r);
PixelRect compute_opaque_rect(bool is_normal, int win_w, int win_h, int pw, int ph,
                              const SDL_FRect& dst, const uint8_t* bgra_mem);
bool guest_size_diverged(int win_w, int win_h, int guest_w, int guest_h, bool is_fullscreen);
double infer_frame_density(int frame_w, int frame_h, int guest_w, int guest_h, double current_density);

} // namespace lsm::lnx
