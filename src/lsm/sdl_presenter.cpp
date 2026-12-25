#include "sdl_presenter.hpp"
#include "traffic_lights.hpp"
#include "util.hpp"

#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <filesystem>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

extern char** environ;

#ifdef LSM_HAVE_WAYLAND_SHM
#include <wayland-client.h>
#endif

namespace lsm::lnx {

namespace {
volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }
// Tiling mode: windows smaller than this (runtime points) start floating.
constexpr int kTileMinW = 480, kTileMinH = 320;
// Linux-side resizes: how often macOS gets the new size while an edge is dragged, and how long
// after the last change the drag counts as over.
constexpr int64_t kResizeEveryMs = 40, kResizeSettleMs = 250;
}

bool is_software_drm_vendor(const std::string& vendor) {
    size_t start = 0;
    while (start < vendor.size() && std::isspace(static_cast<unsigned char>(vendor[start]))) ++start;
    size_t end = vendor.size();
    while (end > start && std::isspace(static_cast<unsigned char>(vendor[end - 1]))) --end;
    std::string v = vendor.substr(start, end - start);
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v.empty() || v == "0x1af4" || v == "0x1234" || v == "0x1b36" || v == "0x15ad";
}

bool has_hardware_drm_render_node(const std::string& drm_dir) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(drm_dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("renderD")) continue;
        const std::string vendor = read_file((entry.path() / "device/vendor").string());
        if (!is_software_drm_vendor(vendor)) return true;
    }
    return false;
}

std::string preferred_sdl_renderer(const std::string& env_override, bool has_hw_drm, bool always_software_env) {
    if (!env_override.empty() && env_override != "auto") return env_override;
    if (always_software_env || !has_hw_drm) return "software";
    return {};
}

SDL_Renderer* create_best_renderer(SDL_Window* win, const std::string& preferred, std::string* chosen_name) {
    SDL_Renderer* ren = nullptr;
    if (!preferred.empty()) ren = SDL_CreateRenderer(win, preferred.c_str());
    if (!ren) ren = SDL_CreateRenderer(win, nullptr);
    if (ren && chosen_name) {
        const char* name = SDL_GetRendererName(ren);
        *chosen_name = name ? name : "";
    }
    return ren;
}

namespace {

// Fixed-point bilinear sample of a 4-byte BGRA pixel at (fx, fy) in [0, w-1] x [0, h-1].
inline void sample_bgra_bilinear(const uint8_t* src, int sw, int sh, float fx, float fy, uint8_t out[4]) {
    fx = std::clamp(fx, 0.0f, float(sw - 1));
    fy = std::clamp(fy, 0.0f, float(sh - 1));
    const int x0 = int(fx), y0 = int(fy);
    const int x1 = std::min(x0 + 1, sw - 1), y1 = std::min(y0 + 1, sh - 1);
    const float tx = fx - x0, ty = fy - y0;
    const float w00 = (1.0f - tx) * (1.0f - ty);
    const float w10 = tx * (1.0f - ty);
    const float w01 = (1.0f - tx) * ty;
    const float w11 = tx * ty;
    const uint8_t* p00 = src + (size_t(y0) * sw + x0) * 4;
    const uint8_t* p10 = src + (size_t(y0) * sw + x1) * 4;
    const uint8_t* p01 = src + (size_t(y1) * sw + x0) * 4;
    const uint8_t* p11 = src + (size_t(y1) * sw + x1) * 4;
    for (int c = 0; c < 4; ++c) {
        const float v = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        out[c] = static_cast<uint8_t>(std::clamp(int(v + 0.5f), 0, 255));
    }
}

} // namespace

void blit_bgra_copy(uint8_t* dst, int dst_w, int dst_h, const SDL_FRect& dst_rect,
                    const uint8_t* src, int src_w, int src_h) {
    if (!dst || !src || dst_w < 1 || dst_h < 1 || src_w < 1 || src_h < 1) return;
    const int rx = int(std::lround(dst_rect.x));
    const int ry = int(std::lround(dst_rect.y));
    const int rw = int(std::lround(dst_rect.w));
    const int rh = int(std::lround(dst_rect.h));
    if (rx == 0 && ry == 0 && rw == dst_w && rh == dst_h && src_w == dst_w && src_h == dst_h) {
        std::memcpy(dst, src, size_t(dst_w) * dst_h * 4);
        return;
    }
    std::memset(dst, 0, size_t(dst_w) * dst_h * 4);
    if (rw < 1 || rh < 1) return;
    const int x0 = std::max(0, rx), y0 = std::max(0, ry);
    const int x1 = std::min(dst_w, rx + rw), y1 = std::min(dst_h, ry + rh);
    if (x0 >= x1 || y0 >= y1) return;
    if (rw == src_w && rh == src_h) {
        const size_t row_bytes = size_t(x1 - x0) * 4;
        for (int y = y0; y < y1; ++y) {
            std::memcpy(dst + (size_t(y) * dst_w + x0) * 4,
                        src + (size_t(y - ry) * src_w + (x0 - rx)) * 4, row_bytes);
        }
        return;
    }
    const float sx = float(src_w) / float(rw), sy = float(src_h) / float(rh);
    for (int y = y0; y < y1; ++y) {
        const float fy = (float(y - ry) + 0.5f) * sy - 0.5f;
        uint8_t* drow = dst + (size_t(y) * dst_w + x0) * 4;
        for (int x = x0; x < x1; ++x, drow += 4) {
            const float fx = (float(x - rx) + 0.5f) * sx - 0.5f;
            sample_bgra_bilinear(src, src_w, src_h, fx, fy, drow);
        }
    }
}

void composite_bgra_straight(uint8_t* dst, int dst_w, int dst_h, int ox, int oy,
                             const uint32_t* src, int src_w, int src_h) {
    if (!dst || !src || dst_w < 1 || dst_h < 1 || src_w < 1 || src_h < 1) return;
    const int x0 = std::max(0, ox), y0 = std::max(0, oy);
    const int x1 = std::min(dst_w, ox + src_w), y1 = std::min(dst_h, oy + src_h);
    for (int y = y0; y < y1; ++y) {
        uint8_t* d = dst + (size_t(y) * dst_w + x0) * 4;
        const uint32_t* s = src + size_t(y - oy) * src_w + (x0 - ox);
        for (int x = x0; x < x1; ++x, d += 4, ++s) {
            const uint32_t px = *s;
            const uint32_t sa = (px >> 24) & 0xffu;
            if (sa == 0) continue;
            const uint32_t sr = (px >> 16) & 0xffu;
            const uint32_t sg = (px >> 8) & 0xffu;
            const uint32_t sb = px & 0xffu;
            if (sa == 255) {
                d[0] = static_cast<uint8_t>(sb);
                d[1] = static_cast<uint8_t>(sg);
                d[2] = static_cast<uint8_t>(sr);
                d[3] = 255;
            } else {
                const uint32_t inv = 255 - sa;
                d[0] = static_cast<uint8_t>((sb * sa + d[0] * inv + 127) / 255);
                d[1] = static_cast<uint8_t>((sg * sa + d[1] * inv + 127) / 255);
                d[2] = static_cast<uint8_t>((sr * sa + d[2] * inv + 127) / 255);
                d[3] = static_cast<uint8_t>(sa + (d[3] * inv + 127) / 255);
            }
        }
    }
}

void composite_bgra_premul(uint8_t* dst, int dst_w, int dst_h, const SDL_FRect& dst_rect,
                           const uint8_t* src, int src_w, int src_h) {
    if (!dst || !src || dst_w < 1 || dst_h < 1 || src_w < 1 || src_h < 1) return;
    const int rx = int(std::lround(dst_rect.x));
    const int ry = int(std::lround(dst_rect.y));
    const int rw = int(std::lround(dst_rect.w));
    const int rh = int(std::lround(dst_rect.h));
    if (rw < 1 || rh < 1) return;
    const int x0 = std::max(0, rx), y0 = std::max(0, ry);
    const int x1 = std::min(dst_w, rx + rw), y1 = std::min(dst_h, ry + rh);
    if (x0 >= x1 || y0 >= y1) return;
    const bool one_to_one = (rw == src_w && rh == src_h);
    const float sx = float(src_w) / float(rw), sy = float(src_h) / float(rh);
    for (int y = y0; y < y1; ++y) {
        const float fy = (float(y - ry) + 0.5f) * sy - 0.5f;
        uint8_t* d = dst + (size_t(y) * dst_w + x0) * 4;
        for (int x = x0; x < x1; ++x, d += 4) {
            uint8_t sp[4];
            if (one_to_one) {
                const uint8_t* p = src + (size_t(y - ry) * src_w + (x - rx)) * 4;
                std::memcpy(sp, p, 4);
            } else {
                const float fx = (float(x - rx) + 0.5f) * sx - 0.5f;
                sample_bgra_bilinear(src, src_w, src_h, fx, fy, sp);
            }
            const uint32_t sa = sp[3];
            if (sa == 0) continue;
            if (sa == 255) {
                std::memcpy(d, sp, 4);
            } else {
                const uint32_t inv = 255 - sa;
                for (int c = 0; c < 4; ++c) {
                    const uint32_t v = sp[c] + (d[c] * inv + 127) / 255;
                    d[c] = static_cast<uint8_t>(v > 255 ? 255 : v);
                }
            }
        }
    }
}

bool rects_intersect(const PixelRect& a, const PixelRect& b) {
    return a.w > 0 && a.h > 0 && b.w > 0 && b.h > 0 &&
           a.x < b.x + b.w && b.x < a.x + a.w &&
           a.y < b.y + b.h && b.y < a.y + a.h;
}

std::vector<PixelRect> union_dirty_rects(const std::vector<PixelRect>& a, const std::vector<PixelRect>& b,
                                         int max_w, int max_h) {
    std::vector<PixelRect> out;
    out.reserve(a.size() + b.size());
    auto add = [&](const PixelRect& r) {
        const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
        const int x1 = std::min(max_w, r.x + r.w), y1 = std::min(max_h, r.y + r.h);
        if (x0 >= x1 || y0 >= y1) return;
        const PixelRect c{x0, y0, x1 - x0, y1 - y0};
        for (const auto& existing : out) {
            if (c.x >= existing.x && c.y >= existing.y &&
                c.x + c.w <= existing.x + existing.w && c.y + c.h <= existing.y + existing.h)
                return;
        }
        out.push_back(c);
    };
    for (const auto& r : a) add(r);
    for (const auto& r : b) add(r);
    return out;
}

void blit_bgra_rects(uint8_t* dst, int dst_w, int dst_h, const uint8_t* src, int src_w, int src_h,
                     const std::vector<PixelRect>& rects) {
    if (!dst || !src || dst_w < 1 || dst_h < 1 || src_w != dst_w || src_h != dst_h) return;
    for (const auto& r : rects) {
        const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
        const int x1 = std::min(dst_w, r.x + r.w), y1 = std::min(dst_h, r.y + r.h);
        if (x0 >= x1 || y0 >= y1) continue;
        const size_t row_bytes = size_t(x1 - x0) * 4;
        for (int y = y0; y < y1; ++y) {
            const size_t off = (size_t(y) * dst_w + x0) * 4;
            std::memcpy(dst + off, src + off, row_bytes);
        }
    }
}

std::vector<size_t> restore_overlays(std::vector<PixelRect>& rects, const std::vector<PixelRect>& boxes,
                                     int max_w, int max_h) {
    std::vector<bool> touched(boxes.size(), false);
    for (bool grew = true; grew;) {
        grew = false;
        for (size_t i = 0; i < boxes.size(); ++i) {
            if (touched[i] || std::none_of(rects.begin(), rects.end(),
                                           [&](const PixelRect& r) { return rects_intersect(r, boxes[i]); })) continue;
            touched[i] = grew = true;
            rects = union_dirty_rects(rects, {boxes[i]}, max_w, max_h);
        }
    }
    std::vector<size_t> out;
    for (size_t i = 0; i < boxes.size(); ++i) if (touched[i]) out.push_back(i);
    return out;
}

bool rect_opaque(const uint8_t* bgra, int w, int h, const PixelRect& r) {
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
    const int x1 = std::min(w, r.x + r.w), y1 = std::min(h, r.y + r.h);
    for (int y = y0; y < y1; ++y) {
        const uint8_t* row = bgra + size_t(y) * size_t(w) * 4;
        uint8_t all = 255;
        for (int x = x0; x < x1; ++x) all &= row[size_t(x) * 4 + 3];
        if (all != 255) return false;
    }
    return true;
}

PixelRect compute_opaque_rect(bool is_normal, int win_w, int win_h, int pw, int ph,
                              const SDL_FRect& dst, const uint8_t* bgra_mem) {
    if (!is_normal || !bgra_mem || win_w <= 40 || win_h <= 40 || pw < 1 || ph < 1 ||
        dst.w <= 0.0f || dst.h <= 0.0f) return {};
    const float sx = float(pw) / float(win_w);
    const float sy = float(ph) / float(win_h);
    const int inset = 18;
    const int lx0 = std::max(0, int(std::ceil(dst.x / sx)) + inset);
    const int ly0 = std::max(0, int(std::ceil(dst.y / sy)) + inset);
    const int lx1 = std::min(win_w, int(std::floor((dst.x + dst.w) / sx)) - inset);
    const int ly1 = std::min(win_h, int(std::floor((dst.y + dst.h) / sy)) - inset);
    if (lx1 <= lx0 || ly1 <= ly0) return {};
    // Every pixel counts: a wrong hint makes the compositor skip what is behind a see-through part.
    const int px0 = int(std::floor(lx0 * sx)), py0 = int(std::floor(ly0 * sy));
    const PixelRect area{px0, py0, int(std::ceil(lx1 * sx)) - px0, int(std::ceil(ly1 * sy)) - py0};
    if (!rect_opaque(bgra_mem, pw, ph, area)) return {};
    return {lx0, ly0, lx1 - lx0, ly1 - ly0};
}

bool guest_size_diverged(int win_w, int win_h, int guest_w, int guest_h, bool is_fullscreen) {
    if (win_w < 1 || win_h < 1 || guest_w < 1 || guest_h < 1) return false;
    if (std::abs(win_w - guest_w) > 16) return true;
    // In fullscreen, macOS clamps window height below its 30-31pt menu bar (e.g. 1053 vs 1080).
    if (is_fullscreen && guest_h <= win_h && win_h - guest_h <= kMenuBarPt + 6) return false;
    return std::abs(win_h - guest_h) > 16;
}

double infer_frame_density(int frame_w, int frame_h, int guest_w, int guest_h, double current_density) {
    if (frame_w < 1 || frame_h < 1 || guest_w < 1 || guest_h < 1) return current_density;
    const double dw = double(frame_w) / guest_w;
    const double dh = double(frame_h) / guest_h;
    const double r = std::round(dw);
    if (r >= 1.0 && std::abs(dw - r) < 0.02 && std::abs(dh - r) < 0.02) return r;
    return current_density;
}

#ifdef LSM_HAVE_WAYLAND_SHM
struct SdlPresenter::WlShmGlobals {
    wl_display* dpy = nullptr;
    wl_registry* reg = nullptr;
    wl_shm* shm = nullptr;
    wl_compositor* compositor = nullptr;
    ~WlShmGlobals() {
        if (compositor) wl_compositor_destroy(compositor);
        if (shm) wl_shm_destroy(shm);
        if (reg) wl_registry_destroy(reg);
    }
};

struct SdlPresenter::HostWin::WlShmSurface {
    struct Slot {
        wl_buffer* buf = nullptr;
        uint8_t* mem = nullptr;
        size_t size = 0;
        int w = 0, h = 0;
        bool busy = false;
        bool full_dirty = true;
        std::vector<PixelRect> last_dirty;
        void reset() {
            if (buf) { wl_buffer_destroy(buf); buf = nullptr; }
            if (mem && size) { munmap(mem, size); mem = nullptr; size = 0; }
            w = h = 0;
            busy = false;
            full_dirty = true;
            last_dirty.clear();
        }
        static void on_release(void* data, wl_buffer*) {
            static_cast<Slot*>(data)->busy = false;
        }
        bool alloc(wl_shm* shm, int nw, int nh) {
            static const wl_buffer_listener kListener = { on_release };
            reset();
            const size_t sz = size_t(nw) * size_t(nh) * 4;
            if (sz == 0) return false;
            int fd = memfd_create("lsm-wl-shm", MFD_CLOEXEC);
            if (fd < 0) return false;
            if (ftruncate(fd, static_cast<off_t>(sz)) != 0) { close(fd); return false; }
            void* m = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m == MAP_FAILED) { close(fd); return false; }
            wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(sz));
            close(fd);
            if (!pool) { munmap(m, sz); return false; }
            wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, nw, nh, nw * 4, WL_SHM_FORMAT_ARGB8888);
            wl_shm_pool_destroy(pool);
            if (!b) { munmap(m, sz); return false; }
            buf = b;
            mem = static_cast<uint8_t*>(m);
            size = sz;
            w = nw;
            h = nh;
            busy = false;
            full_dirty = true;
            last_dirty.clear();
            wl_buffer_add_listener(buf, &kListener, this);
            return true;
        }
    };
    wl_surface* surf = nullptr;
    Slot slots[2]{};
    PixelRect opaque_rect{};
    explicit WlShmSurface(wl_surface* s) : surf(s) {}
    void destroy() {
        slots[0].reset();
        slots[1].reset();
        surf = nullptr;
        opaque_rect = {};
    }
    ~WlShmSurface() { destroy(); }
};

namespace {
struct WlBindTargets {
    wl_shm* shm = nullptr;
    wl_compositor* compositor = nullptr;
};
void on_wl_reg_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
    auto* targets = static_cast<WlBindTargets*>(data);
    if (!targets->shm && std::strcmp(iface, wl_shm_interface.name) == 0)
        targets->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, ver < 1 ? ver : 1));
    else if (!targets->compositor && std::strcmp(iface, wl_compositor_interface.name) == 0)
        targets->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4));
}
void on_wl_reg_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kWlRegListener = { on_wl_reg_global, on_wl_reg_remove };
} // namespace
#else
struct SdlPresenter::WlShmGlobals {};
struct SdlPresenter::HostWin::WlShmSurface { void destroy() {} };
#endif

bool SdlPresenter::ensure_wl_shm(SDL_Window* win) {
#ifdef LSM_HAVE_WAYLAND_SHM
    if (wl_shm_ && wl_shm_->shm) return true;
    const SDL_PropertiesID props = SDL_GetWindowProperties(win);
    auto* dpy = static_cast<wl_display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    if (!dpy) return false;
    auto g = std::make_unique<WlShmGlobals>();
    g->dpy = dpy;
    g->reg = wl_display_get_registry(dpy);
    if (!g->reg) return false;
    WlBindTargets targets;
    wl_registry_add_listener(g->reg, &kWlRegListener, &targets);
    wl_display_roundtrip(dpy);
    // `targets` ends with this function; a later global (a monitor plugged in) must not reach it.
    wl_registry_destroy(g->reg);
    g->reg = nullptr;
    g->shm = targets.shm;
    g->compositor = targets.compositor;
    if (!g->shm) return false;
    wl_shm_ = std::move(g);
    return true;
#else
    (void)win;
    return false;
#endif
}

void SdlPresenter::redraw_wl_shm(HostWin& hw, const std::vector<PixelRect>* dirty) {
#ifdef LSM_HAVE_WAYLAND_SHM
    if (!hw.shm || !hw.win || !wl_shm_ || !wl_shm_->shm || hw.tw < 1 || hw.th < 1 ||
        hw.shm_px.size() < size_t(hw.tw) * size_t(hw.th) * 4) return;
    const SDL_PropertiesID props = SDL_GetWindowProperties(hw.win);
    auto* surf = static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    if (!surf) surf = hw.shm->surf;
    if (!surf) return;
    hw.shm->surf = surf;
    wl_display_dispatch_pending(wl_shm_->dpy);   // buffer releases; before reading the size it may change
    int w = 0, h = 0, pw = 0, ph = 0;
    if (!SDL_GetWindowSize(hw.win, &w, &h) || w < 1 || h < 1 ||
        !SDL_GetWindowSizeInPixels(hw.win, &pw, &ph) || pw < 1 || ph < 1) return;
    SDL_FRect dst{0, 0, static_cast<float>(hw.tw), static_cast<float>(hw.th)};
    if (hw.g.independent) {
        dst = viewport(hw);
        const float sx = float(pw) / w, sy = float(ph) / h;
        dst = {dst.x * sx, dst.y * sy, dst.w * sx, dst.h * sy};
    }
    const int idx = !hw.shm->slots[0].busy ? 0 : (!hw.shm->slots[1].busy ? 1 : 0);
    auto& slot = hw.shm->slots[idx];
    auto& other = hw.shm->slots[1 - idx];
    if (slot.busy || !slot.buf || slot.w != pw || slot.h != ph) {
        if (!slot.alloc(wl_shm_->shm, pw, ph)) {
            other.full_dirty = true;   // it never heard of these regions
            log_line("sdl", "no " + std::to_string(pw) + "x" + std::to_string(ph) + " wl_shm buffer: " + std::strerror(errno));
            return;
        }
    }

    const bool one_to_one = int(std::lround(dst.x)) == 0 && int(std::lround(dst.y)) == 0 &&
                            int(std::lround(dst.w)) == pw && int(std::lround(dst.h)) == ph &&
                            hw.tw == pw && hw.th == ph;
    const bool partial = dirty && !dirty->empty() && one_to_one && !slot.full_dirty;
    // What is blended over the frame, back to front: the traffic lights, then the inline windows.
    LightsImage lights;
    std::vector<const HostWin*> layers;
    std::vector<SDL_FRect> bounds;
    std::vector<PixelRect> boxes;
    if (hw.g.independent && hw.g.w > 0 && hw.g.h > 0) {
        const float sx = dst.w / hw.g.w, sy = dst.h / hw.g.h;
        if (hw.g.buttons.size() == 3 && hw.g.normal()) {
            const bool active = SDL_GetWindowFlags(hw.win) & SDL_WINDOW_INPUT_FOCUS;
            lights = render_lights(hw.g.buttons, dst, sx, sy, hw.chrome_bg, active, hw.lights_hot);
        }
        for (const auto& [id, layer] : wins_)
            if (layer.inline_root == hw.g.wid && !layer.dismissed && layer.tw > 0 && layer.th > 0 &&
                layer.shm_px.size() >= size_t(layer.tw) * size_t(layer.th) * 4 &&
                layer.g.w > 0 && layer.g.h > 0) layers.push_back(&layer);
        std::sort(layers.begin(), layers.end(), [](const HostWin* a, const HostWin* b) { return a->g.z < b->g.z; });
    }
    boxes.push_back({lights.ox, lights.oy, lights.W, lights.H});
    for (const HostWin* layer : layers) {
        const auto rect = inline_rect(*layer);
        const double sx = dst.w / hw.g.w, sy = dst.h / hw.g.h;
        const SDL_FRect b{float(dst.x + rect.x * sx), float(dst.y + rect.y * sy),
                          float(rect.w * sx), float(rect.h * sy)};
        bounds.push_back(b);
        boxes.push_back({int(std::lround(b.x)), int(std::lround(b.y)), int(std::lround(b.w)), int(std::lround(b.h))});
    }

    std::vector<size_t> blend;   // indices into boxes
    if (partial) {
        std::vector<PixelRect> copy_rects = union_dirty_rects(slot.last_dirty, *dirty, pw, ph);
        blend = restore_overlays(copy_rects, boxes, pw, ph);
        blit_bgra_rects(slot.mem, pw, ph, hw.shm_px.data(), hw.tw, hw.th, copy_rects);
        if (!other.full_dirty) {
            if (other.last_dirty.size() + dirty->size() > 32) {
                other.full_dirty = true;
                other.last_dirty.clear();
            } else {
                other.last_dirty.insert(other.last_dirty.end(), dirty->begin(), dirty->end());
            }
        }
    } else {
        blit_bgra_copy(slot.mem, pw, ph, dst, hw.shm_px.data(), hw.tw, hw.th);
        for (size_t i = 0; i < boxes.size(); ++i) blend.push_back(i);
        other.full_dirty = true;
        other.last_dirty.clear();
    }
    slot.full_dirty = false;
    slot.last_dirty.clear();

    for (size_t i : blend) {
        if (i == 0) {
            if (lights.W > 0 && lights.H > 0)
                composite_bgra_straight(slot.mem, pw, ph, lights.ox, lights.oy, lights.px.data(), lights.W, lights.H);
        } else {
            const HostWin& layer = *layers[i - 1];
            composite_bgra_premul(slot.mem, pw, ph, bounds[i - 1], layer.shm_px.data(), layer.tw, layer.th);
        }
    }

    // Update or clear the Wayland opaque region strictly from the actual rendered `dst` rect
    // (inset 18px to keep rounded corners transparent). Explicitly clears with nullptr whenever
    // the surface becomes transparent/pillarboxed so Hyprland never paints solid black margins.
    bool check_opaque = !partial;
    if (partial && hw.shm->opaque_rect.w > 0)
        for (const auto& r : *dirty) check_opaque |= !rect_opaque(slot.mem, pw, ph, r);
    if (wl_shm_->compositor && check_opaque) {
        const PixelRect want = compute_opaque_rect(hw.g.normal(), w, h, pw, ph, dst, slot.mem);
        const PixelRect& cur = hw.shm->opaque_rect;
        if (want.x != cur.x || want.y != cur.y || want.w != cur.w || want.h != cur.h) {
            if (want.w > 0 && want.h > 0) {
                if (wl_region* reg = wl_compositor_create_region(wl_shm_->compositor)) {
                    wl_region_add(reg, want.x, want.y, want.w, want.h);
                    wl_surface_set_opaque_region(surf, reg);
                    wl_region_destroy(reg);
                    hw.shm->opaque_rect = want;
                }
            } else {
                wl_surface_set_opaque_region(surf, nullptr);
                hw.shm->opaque_rect = {};
            }
        }
    }

    slot.busy = true;
    wl_surface_attach(surf, slot.buf, 0, 0);
    if (partial) {
        for (const auto& r : *dirty) {
            const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
            const int x1 = std::min(pw, r.x + r.w), y1 = std::min(ph, r.y + r.h);
            if (x0 < x1 && y0 < y1)
                wl_surface_damage_buffer(surf, x0, y0, x1 - x0, y1 - y0);
        }
    } else {
        wl_surface_damage_buffer(surf, 0, 0, pw, ph);
    }
    wl_surface_commit(surf);
    wl_display_flush(wl_shm_->dpy);
#else
    (void)hw; (void)dirty;
#endif
}

static void hypr_dispatch(const std::string& addr, const std::string& what);
static std::string hypr_resize(int w, int h);

SDL_SystemCursor cursor_shape_to_sdl(const std::string& shape) {
    if (shape == "ibeam") return SDL_SYSTEM_CURSOR_TEXT;
    if (shape == "pointer") return SDL_SYSTEM_CURSOR_POINTER;
    if (shape == "ew") return SDL_SYSTEM_CURSOR_EW_RESIZE;
    if (shape == "ns") return SDL_SYSTEM_CURSOR_NS_RESIZE;
    if (shape == "nwse") return SDL_SYSTEM_CURSOR_NWSE_RESIZE;
    if (shape == "nesw") return SDL_SYSTEM_CURSOR_NESW_RESIZE;
    if (shape == "crosshair") return SDL_SYSTEM_CURSOR_CROSSHAIR;
    if (shape == "not-allowed") return SDL_SYSTEM_CURSOR_NOT_ALLOWED;
    if (shape == "grab") return SDL_SYSTEM_CURSOR_MOVE;
    return SDL_SYSTEM_CURSOR_DEFAULT;
}

static bool layout_has_korean(const std::string& spec) {
    std::istringstream ss(spec);
    for (std::string tok; std::getline(ss, tok, ',');) {
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t' || tok.front() == '"')) tok.erase(tok.begin());
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t' || tok.back() == '"' || tok.back() == '\r')) tok.pop_back();
        if (tok == "kr" || tok.rfind("kr(", 0) == 0 || tok.rfind("kr-", 0) == 0) return true;
    }
    return false;
}

static bool host_has_korean_layout() {
    static const bool cached = [] {
        if (std::string e = env("KEYBOARD"); !e.empty()) return layout_has_korean(e);
        if (const char* xkb = std::getenv("XKB_DEFAULT_LAYOUT"); xkb && *xkb) return layout_has_korean(xkb);
        const std::string conf = read_file("/etc/vconsole.conf");
        const auto p = conf.find("XKBLAYOUT=");
        if (p == std::string::npos) return false;
        const auto nl = conf.find('\n', p);
        return layout_has_korean(conf.substr(p + 10, nl == std::string::npos ? nl : nl - p - 10));
    }();
    return cached;
}

const char* scancode_to_qcode(SDL_Scancode sc, bool korean_layout) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        static const char* L[26] = {"a","b","c","d","e","f","g","h","i","j","k","l","m",
                                    "n","o","p","q","r","s","t","u","v","w","x","y","z"};
        return L[sc - SDL_SCANCODE_A];
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) {
        static const char* D[9] = {"1","2","3","4","5","6","7","8","9"};
        return D[sc - SDL_SCANCODE_1];
    }
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) {
        static const char* F[12] = {"f1","f2","f3","f4","f5","f6","f7","f8","f9","f10","f11","f12"};
        return F[sc - SDL_SCANCODE_F1];
    }
    if (sc >= SDL_SCANCODE_F13 && sc <= SDL_SCANCODE_F24) {
        static const char* F2[12] = {"f13","f14","f15","f16","f17","f18","f19","f20","f21","f22","f23","f24"};
        return F2[sc - SDL_SCANCODE_F13];
    }
    switch (sc) {
        case SDL_SCANCODE_0: return "0";
        case SDL_SCANCODE_RETURN: return "ret";
        case SDL_SCANCODE_ESCAPE: return "esc";
        case SDL_SCANCODE_BACKSPACE: return "backspace";
        case SDL_SCANCODE_TAB: return "tab";
        case SDL_SCANCODE_SPACE: return "spc";
        case SDL_SCANCODE_MINUS: return "minus";
        case SDL_SCANCODE_EQUALS: return "equal";
        case SDL_SCANCODE_LEFTBRACKET: return "bracket_left";
        case SDL_SCANCODE_RIGHTBRACKET: return "bracket_right";
        case SDL_SCANCODE_BACKSLASH: return "backslash";
        case SDL_SCANCODE_NONUSHASH: return "backslash";
        case SDL_SCANCODE_SEMICOLON: return "semicolon";
        case SDL_SCANCODE_APOSTROPHE: return "apostrophe";
        case SDL_SCANCODE_GRAVE: return "grave_accent";
        case SDL_SCANCODE_COMMA: return "comma";
        case SDL_SCANCODE_PERIOD: return "dot";
        case SDL_SCANCODE_SLASH: return "slash";
        case SDL_SCANCODE_NONUSBACKSLASH: return "less";
        case SDL_SCANCODE_CAPSLOCK: return "caps_lock";
        case SDL_SCANCODE_LANG1: return korean_layout ? "caps_lock" : "lang1";
        case SDL_SCANCODE_LANG2: return "lang2";
        case SDL_SCANCODE_INSERT: return "insert";
        case SDL_SCANCODE_HOME: return "home";
        case SDL_SCANCODE_PAGEUP: return "pgup";
        case SDL_SCANCODE_DELETE: return "delete";
        case SDL_SCANCODE_END: return "end";
        case SDL_SCANCODE_PAGEDOWN: return "pgdn";
        case SDL_SCANCODE_RIGHT: return "right";
        case SDL_SCANCODE_LEFT: return "left";
        case SDL_SCANCODE_DOWN: return "down";
        case SDL_SCANCODE_UP: return "up";
        case SDL_SCANCODE_KP_DIVIDE: return "kp_divide";
        case SDL_SCANCODE_KP_MULTIPLY: return "kp_multiply";
        case SDL_SCANCODE_KP_MINUS: return "kp_subtract";
        case SDL_SCANCODE_KP_PLUS: return "kp_add";
        case SDL_SCANCODE_KP_ENTER: return "kp_enter";
        case SDL_SCANCODE_KP_PERIOD: return "kp_decimal";
        case SDL_SCANCODE_KP_0: return "kp_0";
        case SDL_SCANCODE_KP_1: return "kp_1";
        case SDL_SCANCODE_KP_2: return "kp_2";
        case SDL_SCANCODE_KP_3: return "kp_3";
        case SDL_SCANCODE_KP_4: return "kp_4";
        case SDL_SCANCODE_KP_5: return "kp_5";
        case SDL_SCANCODE_KP_6: return "kp_6";
        case SDL_SCANCODE_KP_7: return "kp_7";
        case SDL_SCANCODE_KP_8: return "kp_8";
        case SDL_SCANCODE_KP_9: return "kp_9";
        // Linux Ctrl acts as Command and Super as Control, so Ctrl+C/V/S/Z do what a Linux user
        // expects. (Under Hyprland, Super is usually the compositor's own modifier.)
        case SDL_SCANCODE_LCTRL: return "meta_l";
        case SDL_SCANCODE_RCTRL: return "meta_r";
        case SDL_SCANCODE_LGUI: return "ctrl";
        case SDL_SCANCODE_RGUI: return "ctrl_r";
        case SDL_SCANCODE_LSHIFT: return "shift";
        case SDL_SCANCODE_RSHIFT: return "shift_r";
        case SDL_SCANCODE_LALT: return "alt";
        case SDL_SCANCODE_RALT: return "alt_r";
        default: return nullptr;
    }
}

const char* scancode_to_qcode(SDL_Scancode sc) {
    return scancode_to_qcode(sc, host_has_korean_layout());
}

static bool cmd_on_path(const char* name) {
    for (const char* dir : {"/usr/local/bin", "/usr/bin", "/bin"})
        if (access((std::string(dir) + "/" + name).c_str(), X_OK) == 0) return true;
    const char* path = std::getenv("PATH");
    if (!path) return false;
    std::istringstream ss(path);
    for (std::string dir; std::getline(ss, dir, ':');)
        if (!dir.empty() && access((dir + "/" + name).c_str(), X_OK) == 0) return true;
    return false;
}

static bool run_wl_copy(const std::string& text, const std::string& mime = "text/plain;charset=utf-8") {
    int in[2];
    if (pipe2(in, O_CLOEXEC) != 0) return false;
    const int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, 1);
        posix_spawn_file_actions_adddup2(&fa, devnull, 2);
    }
    char arg0[] = "wl-copy";
    char arg1[] = "--type";
    std::string mime_mut = mime;
    char* argv[] = {arg0, arg1, mime_mut.data(), nullptr};
    pid_t pid = -1;
    const int rc = posix_spawnp(&pid, "wl-copy", &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(in[0]);
    if (devnull >= 0) close(devnull);
    if (rc != 0) {
        close(in[1]);
        return false;
    }
    size_t pos = 0;
    bool ok = true;
    while (pos < text.size()) {
        const ssize_t n = ::write(in[1], text.data() + pos, text.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        pos += static_cast<size_t>(n);
    }
    close(in[1]);
    int st = 0;
    const int64_t deadline = now_ms() + 3000;
    for (;;) {
        const pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return ok && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (r < 0) return false;
        if (now_ms() > deadline) {
            ::kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            return false;
        }
        sleep_ms(10);
    }
}

SdlPresenter::SdlPresenter() : life_(std::make_shared<Life>()) {
    life_->self = this;
}

SdlPresenter::~SdlPresenter() {
    stop_wl_watcher();
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        wl_clip_stop_ = true;
    }
    wl_clip_cv_.notify_all();
    if (wl_clip_write_t_.joinable()) wl_clip_write_t_.join();
    {
        std::lock_guard<std::mutex> lk(life_->mu);
        life_->self = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(tile_mu_);
        tile_stop_ = true;
    }
    tile_cv_.notify_all();
    if (int fd = events_fd_.exchange(-1); fd >= 0) { shutdown(fd, SHUT_RDWR); close(fd); }
    for (auto* t : {&tile_t_, &events_t_}) if (t->joinable()) t->join();
    while (!wins_.empty()) do_destroy(wins_.begin()->first);
    for (auto& [k, c] : cursors_) if (c) SDL_DestroyCursor(c);
    cursors_.clear();
    wl_shm_.reset();
    SDL_Quit();
}

void SdlPresenter::wl_clipboard_writer() {
    for (;;) {
        std::pair<std::string, std::string> item;
        {
            std::unique_lock<std::mutex> lk(clip_mu_);
            wl_clip_cv_.wait(lk, [&] { return wl_clip_pending_.has_value() || wl_clip_stop_; });
            if (wl_clip_stop_) return;
            item = std::move(*wl_clip_pending_);
            wl_clip_pending_.reset();
            if (!has_wl_copy_.load()) continue;
            const auto kind = item.first == "image/png" ? ClipEntry::Kind::Png : ClipEntry::Kind::Text;
            clip_sync_.note_wl_write(kind, item.second, now_ms());
        }
        run_wl_copy(item.second, item.first);
    }
}

void SdlPresenter::stop_wl_watcher() {
    wl_watch_stop_.store(true);
    if (int pid = wl_watch_pid_.load(); pid > 0) ::kill(-pid, SIGTERM);
    if (wl_clip_watch_t_.joinable()) wl_clip_watch_t_.join();
}

void SdlPresenter::wl_clipboard_watcher() {
    bool ever_received = false;
    while (!wl_watch_stop_.load()) {
        Proc p;
        const int64_t started_ms = now_ms();
        // One base64 line per Wayland clipboard change; works even while LSM is unfocused via
        // zwlr_data_control_v1 / ext-data-control-v1. Entries a password manager marked as secret
        // are left alone here; they still sync once an LSM window has the keyboard focus.
        if (!spawn({"wl-paste", "--no-newline", "--watch", "sh", "-c",
                    R"SH(types=$(wl-paste --list-types 2>/dev/null); case "$types" in *x-kde-passwordManagerHint*) exit 0;; esac; if printf '%s
' "$types" | grep -qxE 'text/plain(;charset=utf-8)?'; then printf 'T:'; wl-paste --no-newline --type text/plain 2>/dev/null | head -c 1000001 | base64 -w0; echo; elif printf '%s
' "$types" | grep -qx 'image/png'; then printf 'I:'; wl-paste --type image/png 2>/dev/null | head -c 16777217 | base64 -w0; echo; fi)SH"}, p)) {
            has_wl_copy_.store(false);
            return;
        }
        close_in(p);
        wl_watch_pid_.store(p.pid);
        std::string buf;
        bool unsupported_data_control = false;
        while (!wl_watch_stop_.load()) {
            const int n = read_some(p, buf, 200);
            if (n < 0) break;
            if (n == 0) continue;
            for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
                std::string line = buf.substr(0, nl);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.find("data-control") != std::string::npos ||
                    line.find("Failed to connect") != std::string::npos) {
                    unsupported_data_control = true;
                    continue;
                }
                if (line.size() < 3) continue;
                const bool is_png = line.starts_with("I:");
                if (!is_png && !line.starts_with("T:")) continue;
                ever_received = true;
                std::string payload = b64_decode(line.substr(2));
                // Not connected: it isn't sent, so don't count it as synced.
                const bool connected = streamer_ && streamer_->watching();
                if (is_png) {
                    if (payload.empty() || payload.size() > 16u * 1024u * 1024u) continue;
                    bool changed = false;
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        changed = clip_sync_.accept_from_host(ClipEntry::Kind::Png, payload, now_ms(), true, connected);
                    }
                    if (changed && streamer_) streamer_->set_guest_clipboard_png(payload);
                } else {
                    if (payload.empty() || payload.size() > 1000000) continue;
                    bool changed = false;
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        changed = clip_sync_.accept_from_host(ClipEntry::Kind::Text, payload, now_ms(), true, connected);
                    }
                    if (changed && streamer_) streamer_->set_guest_clipboard(payload);
                }
            }
        }
        if (buf.find("data-control") != std::string::npos || buf.find("Failed to connect") != std::string::npos)
            unsupported_data_control = true;
        wl_watch_pid_.store(-1);
        if (p.pid > 0) ::kill(-p.pid, SIGTERM);
        kill_proc(p);
        if (!wl_watch_stop_.load() && (unsupported_data_control || (!ever_received && now_ms() - started_ms < 1500))) {
            has_wl_copy_.store(false);
            {
                std::lock_guard<std::mutex> lk(clip_mu_);
                wl_clip_pending_.reset();
                clip_sync_.clear_wl_echoes();
            }
            log_line("clipboard", "Wayland data-control protocol unavailable; falling back to SDL clipboard");
            return;
        }
        if (!wl_watch_stop_.load()) sleep_ms(500);
    }
}

bool SdlPresenter::init(std::string& err) {
    // One app id for every window, so compositor rules (float, no border) can match them.
    // Tiling mode has its own, so the documented float rule for lsm-mac doesn't catch it.
    SDL_SetHint(SDL_HINT_APP_ID, tiling_ ? "lsm-mac-tiled" : "lsm-mac");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    const char* sw_env = std::getenv("LIBGL_ALWAYS_SOFTWARE");
    const bool always_sw = sw_env && sw_env[0] != '\0' && std::string(sw_env) != "0";
    renderer_name_ = preferred_sdl_renderer(env("RENDERER"), has_hardware_drm_render_node(), always_sw);
    if (renderer_name_ == "software" || renderer_name_ == "wl_shm") {
        // Safety net if wl_shm is unavailable and SDL falls back to Mesa llvmpipe:
        // avoid 12 idle llvmpipe threads, shader disk thread, and DRI2 stderr spam.
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 0);
        setenv("LP_NUM_THREADS", "1", 0);
        setenv("MESA_SHADER_CACHE_DISABLE", "1", 0);
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) { err = SDL_GetError(); return false; }
#ifdef LSM_HAVE_WAYLAND_SHM
    if (const char* drv = SDL_GetCurrentVideoDriver();
        drv && std::string(drv) == "wayland" && (renderer_name_ == "software" || renderer_name_ == "wl_shm")) {
        use_wl_shm_ = true;
    }
#endif
    wake_event_ = SDL_RegisterEvents(1);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    const char* drv = SDL_GetCurrentVideoDriver();
    const bool wayland = (drv && std::strcmp(drv, "wayland") == 0) || std::getenv("WAYLAND_DISPLAY");
    if (wayland && background_clipboard_) {
        has_wl_paste_ = cmd_on_path("wl-paste");
        const bool can_wl = has_wl_paste_ && cmd_on_path("wl-copy");
        has_wl_copy_.store(can_wl);
        if (can_wl) wl_clip_write_t_ = std::thread(&SdlPresenter::wl_clipboard_writer, this);
    }
    if (tiling_ && !hyprland_signature().empty()) {
        tile_rules();
        events_t_ = std::thread(&SdlPresenter::hypr_events, this);
        tile_t_ = std::thread(&SdlPresenter::tile_sync, this);
    } else if (tiling_) {
        log_line("tile", "window-mode = tiled needs Hyprland; windows float");
        tiling_ = false;
    }
    return true;
}

namespace {
// Copies regions (rows of rect.w*4 bytes, one rect after the other) into a whole frame w wide.
void patch(std::vector<uint8_t>& frame, int w, const std::vector<PixelRect>& rects, const std::vector<uint8_t>& px) {
    size_t at = 0;
    for (const auto& r : rects) {
        for (int y = 0; y < r.h; ++y)
            std::memcpy(&frame[(size_t(r.y + y) * w + r.x) * 4], &px[at + size_t(y) * r.w * 4], size_t(r.w) * 4);
        at += size_t(r.w) * r.h * 4;
    }
}
}

void SdlPresenter::push(Op&& op) {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        // A newer frame for the same window replaces one not shown yet. Regions go into it.
        if (op.kind == Op::Present) {
            for (auto it = q_.rbegin(); it != q_.rend(); ++it) {
                if ((it->kind == Op::Destroy && it->wid == op.wid) ||
                    (it->kind == Op::Upsert && it->g.wid == op.wid)) break;
                if (it->kind != Op::Present || it->wid != op.wid) continue;
                if (op.rects.empty()) { *it = std::move(op); goto wake; }
                if (it->w != op.w || it->h != op.h) break;
                if (it->rects.empty()) {
                    patch(it->px, it->w, op.rects, op.px);
                } else {
                    it->rects.insert(it->rects.end(), op.rects.begin(), op.rects.end());
                    it->px.insert(it->px.end(), op.px.begin(), op.px.end());
                }
                goto wake;
            }
        }
        q_.push_back(std::move(op));
    }
wake:
    SDL_Event e{};
    e.type = wake_event_;
    SDL_PushEvent(&e);
}

void SdlPresenter::upsert(const GuestWindow& g, double scale) { Op o; o.kind = Op::Upsert; o.g = g; o.scale = scale; push(std::move(o)); }
void SdlPresenter::destroy(uint32_t wid) { Op o; o.kind = Op::Destroy; o.wid = wid; push(std::move(o)); }
void SdlPresenter::present(uint32_t wid, int w, int h, std::vector<uint8_t>&& px) {
    Op o; o.kind = Op::Present; o.wid = wid; o.w = w; o.h = h; o.px = std::move(px); push(std::move(o));
}
void SdlPresenter::present_rects(uint32_t wid, int w, int h, std::vector<PixelRect>&& rects, std::vector<uint8_t>&& px) {
    Op o; o.kind = Op::Present; o.wid = wid; o.w = w; o.h = h; o.rects = std::move(rects); o.px = std::move(px); push(std::move(o));
}
void SdlPresenter::guest_clipboard(const std::string& text) { Op o; o.kind = Op::Clip; o.text = text; push(std::move(o)); }
void SdlPresenter::guest_clipboard_png(const std::string& png) { Op o; o.kind = Op::ClipPng; o.text = png; push(std::move(o)); }
void SdlPresenter::set_cursor(const std::string& shape) { Op o; o.kind = Op::Cursor; o.text = shape; push(std::move(o)); }
void SdlPresenter::arranged(uint32_t wid, bool fits) { Op o; o.kind = Op::Fit; o.wid = wid; o.w = fits; push(std::move(o)); }

void SdlPresenter::quit() { quit_ = true; SDL_Event e{}; e.type = wake_event_; SDL_PushEvent(&e); }

void SdlPresenter::apply(Op& op) {
    switch (op.kind) {
        case Op::Upsert: do_upsert(op.g, op.scale); break;
        case Op::Destroy: do_destroy(op.wid); break;
        case Op::Present:
            if (op.rects.empty()) do_present(op.wid, op.w, op.h, std::move(op.px));
            else do_present_rects(op.wid, op.w, op.h, op.rects, op.px);
            break;
        case Op::Addr:
            if (auto it = wins_.find(op.wid); it != wins_.end()) {
                it->second.hypr_addr = op.text;
                it->second.addr_pending = false;
                const auto& g = it->second.g;
                SDL_SetWindowTitle(it->second.win, !g.title.empty() ? g.title.c_str() :
                                   (g.owner.empty() ? "macOS" : g.owner.c_str()));
                if (!it->second.tiled && !op.text.empty() && g.w > 0 && g.h > 0 &&
                    (!g.normal() || g.w < kTileMinW || g.h < kTileMinH)) {
                    const std::string addr = op.text;
                    const int rw = std::max(1, static_cast<int>(std::lround(g.w * it->second.scale)));
                    const int rh = std::max(1, static_cast<int>(std::lround(g.h * it->second.scale)));
                    std::thread([addr, rw, rh] {
                        hypr_dispatch(addr, hypr_resize(rw, rh));
                        run({"hyprctl", "dispatch", "hl.dsp.window.center({ window = \"address:" + addr + "\" })"}, nullptr, 5000);
                    }).detach();
                }
                if (tiling_ && !op.text.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(tile_mu_);
                        tiled_addrs_[op.text] = {op.wid, it->second.scale};
                    }
                    kick_sync();
                }
            }
            break;
        case Op::Fit:
            // macOS kept its own size (Calculator, Settings, a minimum larger than the tile): float it.
            // Never float a fullscreen window (macOS's menu bar can clamp fullscreen height below monitor height).
            if (auto it = wins_.find(op.wid); it != wins_.end() && it->second.tiled && !op.w && !it->second.no_fit) {
                if (it->second.win && (SDL_GetWindowFlags(it->second.win) & SDL_WINDOW_FULLSCREEN)) break;
                it->second.no_fit = true;
                float_window(it->second);
            }
            break;
        case Op::Floating:
            // Hyprland's own state wins: the user can float (Super+T) or tile any window.
            if (auto it = wins_.find(op.wid); it != wins_.end() && it->second.tiled == static_cast<bool>(op.w)) {
                HostWin& hw = it->second;
                hw.tiled = !op.w;
                if (!hw.g.independent && !hw.tiled && (hw.g.w > 0 || hw.tw) && (hw.g.h > 0 || hw.th)) {
                    std::string addr = hw.hypr_addr;
                    const int w = hw.g.w > 0 ? std::max(1, static_cast<int>(std::lround(hw.g.w * hw.scale)))
                                             : std::max(1, static_cast<int>(std::lround(hw.tw / std::max(1.0, hw.density))));
                    const int h = hw.g.h > 0 ? std::max(1, static_cast<int>(std::lround(hw.g.h * hw.scale)))
                                             : std::max(1, static_cast<int>(std::lround(hw.th / std::max(1.0, hw.density))));
                    std::thread([addr, w, h] { hypr_dispatch(addr, hypr_resize(w, h)); }).detach();
                }
            }
            break;
        case Op::Clip: {
            const bool use_wl = has_wl_copy_.load();
            {
                std::lock_guard<std::mutex> lk(clip_mu_);
                clip_sync_.set_from_guest(ClipEntry::Kind::Text, op.text, now_ms(), true);
                if (use_wl) wl_clip_pending_ = {"text/plain;charset=utf-8", op.text};
            }
            if (use_wl) wl_clip_cv_.notify_one();
            else SDL_SetClipboardText(op.text.c_str());
            break;
        }
        case Op::ClipPng: {
            if (!has_wl_copy_.load() || op.text.empty()) break;
            {
                std::lock_guard<std::mutex> lk(clip_mu_);
                clip_sync_.set_from_guest(ClipEntry::Kind::Png, op.text, now_ms(), false);
                wl_clip_pending_ = {"image/png", op.text};
            }
            wl_clip_cv_.notify_one();
            break;
        }
        case Op::Cursor:
            apply_cursor(op.text);
            break;
    }
}

void SdlPresenter::apply_cursor(const std::string& shape) {
    const SDL_SystemCursor want = cursor_shape_to_sdl(shape);
    if (want == current_cursor_) return;
    SDL_Cursor*& cur = cursors_[want];
    if (!cur) cur = SDL_CreateSystemCursor(want);
    if (cur) {
        SDL_SetCursor(cur);
        current_cursor_ = want;
    }
}

SDL_HitTestResult SdlPresenter::hit_cb(SDL_Window* win, const SDL_Point* pt, void* data) {
    auto* self = static_cast<SdlPresenter*>(data);
    if (!self->streamer_) return SDL_HITTEST_NORMAL;
    uint32_t wid = self->wid_of(SDL_GetWindowID(win));
    if (self->modal_target(wid) != wid || (self->chrome_press_ && self->chrome_press_->wid == wid))
        return SDL_HITTEST_NORMAL;
    // An inline menu over the title bar or an edge takes the click; SDL would start a move there.
    uint32_t top = wid;
    double tx = pt->x, ty = pt->y;
    if (self->pointer_target(top, tx, ty) && top != wid) return SDL_HITTEST_NORMAL;
    const auto it = self->wins_.find(wid);
    if (it != self->wins_.end() && it->second.g.independent && it->second.g.normal() && !it->second.tiled &&
        !it->second.g.is_setup_assistant()) {
        // These are Linux resize handles. The resulting configure, not this drag, goes to macOS.
        int w = 0, h = 0;
        auto& edge = it->second.edge;
        edge = SDL_HITTEST_NORMAL;
        if (SDL_GetWindowSize(win, &w, &h) && w > 12 && h > 12) {
            const bool left = pt->x < 6, right = pt->x >= w - 6;
            const bool top = pt->y < 6, bottom = pt->y >= h - 6;
            if (top) return edge = left ? SDL_HITTEST_RESIZE_TOPLEFT : right ? SDL_HITTEST_RESIZE_TOPRIGHT : SDL_HITTEST_RESIZE_TOP;
            if (bottom) return edge = left ? SDL_HITTEST_RESIZE_BOTTOMLEFT : right ? SDL_HITTEST_RESIZE_BOTTOMRIGHT : SDL_HITTEST_RESIZE_BOTTOM;
            if (left) return edge = SDL_HITTEST_RESIZE_LEFT;
            if (right) return edge = SDL_HITTEST_RESIZE_RIGHT;
        }
    }
    double x = pt->x, y = pt->y;
    if (!self->logical_point(wid, x, y)) return SDL_HITTEST_NORMAL;
    return self->streamer_->hit_test(wid, static_cast<int>(x), static_cast<int>(y)) == Streamer::Hit::Drag
        ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
}

void SdlPresenter::do_upsert(const GuestWindow& g, double scale) {
    int w = std::max(1, static_cast<int>(g.w * scale)), h = std::max(1, static_cast<int>(g.h * scale));
    auto it = wins_.find(g.wid);
    auto par = g.parent ? wins_.find(g.parent) : wins_.end();
    const bool ready = par != wins_.end() && par->second.shown;
    const GuestWindow* root_g = ready
        ? &(par->second.inline_root ? wins_.at(par->second.inline_root).g : par->second.g) : nullptr;
    const uint32_t inline_root = ready && show_inline(g, par->second.g, inline_modals_, root_g)
        ? (par->second.inline_root ? par->second.inline_root : g.parent) : 0;
    const bool want_popup = !inline_root && (g.independent
        ? g.kind == WindowKind::Menu || g.kind == WindowKind::Suggestion || g.kind == WindowKind::Tooltip
        : !g.is_toplevel() && ready && !par->second.popup);
    if (g.independent && (g.parent || want_popup) && !ready) {
        Op next;
        next.g = g;
        next.scale = scale;
        pending_windows_[g.wid] = std::move(next);
        return;
    }
    const uint32_t parent = g.independent || want_popup ? g.parent : 0;
    std::vector<uint8_t> saved_px;
    int saved_w = 0, saved_h = 0;
    if (it != wins_.end() && (it->second.popup != want_popup || it->second.parent != parent ||
                            it->second.inline_root != inline_root || it->second.g.kind != g.kind ||
                            it->second.g.modal != g.modal)) {
        if ((!it->second.shm_px.empty() || !it->second.last_px.empty()) && it->second.tw > 0 && it->second.th > 0) {
            saved_px = !it->second.shm_px.empty() ? std::move(it->second.shm_px) : std::move(it->second.last_px);
            saved_w = it->second.tw;
            saved_h = it->second.th;
        }
        do_destroy(g.wid);
        it = wins_.end();
    }
    pending_windows_.erase(g.wid);
    auto title = !g.title.empty() ? g.title : (g.owner.empty() ? "macOS" : g.owner);
    if (it != wins_.end()) {
        HostWin& hw = it->second;
        const bool geom_changed = hw.g.x != g.x || hw.g.y != g.y || hw.g.w != g.w || hw.g.h != g.h;
        bool undismissed = false;
        if (hw.dismissed && (geom_changed || now_ms() - hw.dismissed_ms > 500)) {
            hw.dismissed = false;
            hw.dismissed_ms = 0;
            undismissed = true;
        }
        if (inline_root) {
            const bool dirty = geom_changed || hw.g.z != g.z || undismissed;
            hw.g = g;
            if (dirty) redraw(wins_.at(inline_root));
            return;
        }
        // Tiled mode: Hyprland's rules need the lsm- title until the window is mapped.
        if (hw.g.title != g.title && (hw.shown || !tiling_) && !hw.addr_pending) SDL_SetWindowTitle(hw.win, title.c_str());
        hw.scale = scale;
        if ((!g.independent && !hw.tiled) || (g.independent && !g.normal() && (hw.g.w != g.w || hw.g.h != g.h))) resize(hw, w, h);
        if (hw.popup) {
            auto anc = par;
            while (anc->second.popup && anc->second.parent && wins_.contains(anc->second.parent))
                anc = wins_.find(anc->second.parent);
            const auto [x, y] = popup_position(anc->second, g, scale);
            if (hw.popup_x != x || hw.popup_y != y) SDL_SetWindowPosition(hw.win, x, y);
            hw.popup_x = x;
            hw.popup_y = y;
        }
        hw.g = g;
        if (geom_changed && hw.g.independent && hw.g.normal() && !hw.g.is_setup_assistant() &&
            hw.shown && hw.win) {
            int cw = 0, ch = 0;
            const bool is_fs = (SDL_GetWindowFlags(hw.win) & SDL_WINDOW_FULLSCREEN) != 0;
            if (SDL_GetWindowSize(hw.win, &cw, &ch) && cw > 0 && ch > 0 &&
                guest_size_diverged(cw, ch, g.w, g.h, is_fs)) {
                const bool should_track = hw.tiled || is_fs;
                if (should_track && !hw.resized_ms && !hw.resize_at) {
                    if (cw != hw.correct_w || ch != hw.correct_h) {
                        hw.correct_w = cw;
                        hw.correct_h = ch;
                        hw.correct_tries = 0;
                    }
                    const int64_t now = now_ms();
                    if (hw.correct_tries < 2 && now - hw.correct_ms >= 150) {
                        ++hw.correct_tries;
                        hw.correct_ms = now;
                        hw.requested_w = cw;
                        hw.requested_h = ch;
                        streamer_->resize_window(g.wid, cw, ch);
                    }
                }
            }
            redraw(hw);
        }
        if (undismissed && hw.win && hw.shown) {
            if (!SDL_ShowWindow(hw.win)) {
                log_line("sdl", std::string("show window: ") + SDL_GetError());
                hw.dismissed = true;   // try again with a later update
                hw.dismissed_ms = now_ms();
                return;
            }
#ifdef LSM_HAVE_WAYLAND_SHM
            if (hw.shm && wl_shm_ && wl_shm_->dpy) wl_display_roundtrip(wl_shm_->dpy);
#endif
            redraw(hw);
        }
        return;
    }
    HostWin hw;
    hw.g = g;
    hw.parent = parent;
    hw.inline_root = inline_root;
    hw.popup = want_popup;
    hw.scale = scale;
    if (inline_root) {
        hw.shown = true;
        wins_[g.wid] = hw;
        if (!saved_px.empty()) do_present(g.wid, saved_w, saved_h, std::move(saved_px));
        attach_pending_children(g.wid);
        return;
    }
    if (tiling_ && !want_popup) {
        // Hyprland's rules see the first title only: small windows (Calculator, About boxes,
        // alerts), modal panels and the system setup dialog start floating.
        hw.tiled = g.normal() && !g.is_setup_assistant() && g.w >= kTileMinW && g.h >= kTileMinH;
        title = std::string(hw.tiled ? "lsm-tile-" : "lsm-float-") + std::to_string(g.wid) + "-" + std::to_string(getpid());
    }
    if (want_popup) {
        auto anc = par;
        while (anc->second.popup && anc->second.parent && wins_.contains(anc->second.parent))
            anc = wins_.find(anc->second.parent);
        std::tie(hw.popup_x, hw.popup_y) = popup_position(anc->second, g, scale);
        auto flags = SDL_WINDOW_TRANSPARENT | SDL_WINDOW_HIDDEN;
        if (g.independent) flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        // Tooltips use passive SDL_WINDOW_TOOLTIP | SDL_WINDOW_NOT_FOCUSABLE (empty Wayland
        // input region, never steals focus or fires synthetic Esc).
        // Suggestions (completion lists, popovers) take clicks, so like menus/submenus they use
        // SDL_WINDOW_POPUP_MENU | SDL_WINDOW_NOT_FOCUSABLE:
        // SDL3 Wayland creates a non-grabbing xdg_popup with an active mouse input region
        // while avoiding SetKeyboardFocus/FOCUS_LOST churn on the parent window.
        if (g.kind == WindowKind::Tooltip) {
            flags |= SDL_WINDOW_TOOLTIP | SDL_WINDOW_NOT_FOCUSABLE;
        } else {
            flags |= SDL_WINDOW_POPUP_MENU;
            if (g.independent || par->second.popup) flags |= SDL_WINDOW_NOT_FOCUSABLE;
        }
        SDL_Window* anchor = anc->second.inline_root ? wins_.at(anc->second.inline_root).win : anc->second.win;
        hw.win = SDL_CreatePopupWindow(anchor, hw.popup_x, hw.popup_y, w, h, flags);
    } else {
        auto flags = SDL_WINDOW_BORDERLESS | SDL_WINDOW_TRANSPARENT | SDL_WINDOW_HIDDEN;
        if (g.independent) flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (g.kind == WindowKind::Window) flags |= SDL_WINDOW_RESIZABLE;
        hw.win = SDL_CreateWindow(title.c_str(), w, h, flags);
        if (hw.win && parent && (!SDL_SetWindowParent(hw.win, par->second.inline_root
                                                     ? wins_.at(par->second.inline_root).win : par->second.win) ||
                                 (g.modal && !SDL_SetWindowModal(hw.win, true)))) {
            // Some compositors do not support native modality. The guest still
            // blocks the parent, so keep the separate dialog usable.
            log_line("sdl", std::string("attach dialog: ") + SDL_GetError());
        }
    }
    if (!hw.win) { log_line("sdl", std::string("window: ") + SDL_GetError()); return; }
#ifdef LSM_HAVE_WAYLAND_SHM
    if (use_wl_shm_ && ensure_wl_shm(hw.win)) {
        const SDL_PropertiesID props = SDL_GetWindowProperties(hw.win);
        if (auto* surf = static_cast<wl_surface*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr))) {
            hw.shm = std::make_shared<HostWin::WlShmSurface>(surf);
            if (!renderer_logged_) {
                renderer_logged_ = true;
                log_line("sdl", "2D renderer: wl_shm (zero-EGL Wayland software)");
            }
        }
    }
#endif
    if (!hw.shm) {
        std::string chosen_renderer;
        // "wl_shm" is LSM's own path, not an SDL renderer.
        hw.ren = create_best_renderer(hw.win, renderer_name_ == "wl_shm" ? "software" : renderer_name_, &chosen_renderer);
        if (!hw.ren) { log_line("sdl", std::string("renderer: ") + SDL_GetError()); SDL_DestroyWindow(hw.win); return; }
        if (!renderer_logged_) {
            renderer_logged_ = true;
            log_line("sdl", "2D renderer: " + (chosen_renderer.empty() ? std::string("unknown") : chosen_renderer));
        }
        SDL_SetRenderVSync(hw.ren, 0);
    }
    if (!hw.popup && g.kind == WindowKind::Window) SDL_SetWindowHitTest(hw.win, &SdlPresenter::hit_cb, this);
    by_sdl_[SDL_GetWindowID(hw.win)] = g.wid;
    wins_[g.wid] = hw;
    if (!saved_px.empty()) do_present(g.wid, saved_w, saved_h, std::move(saved_px));
}

void SdlPresenter::attach_pending_children(uint32_t wid) {
    std::vector<uint32_t> ready;
    for (auto& [id, op] : pending_windows_) if (op.g.parent == wid) ready.push_back(id);
    for (uint32_t id : ready) {
        auto next = pending_windows_.extract(id);
        if (next.empty()) continue;
        do_upsert(next.mapped().g, next.mapped().scale);
        auto frame = pending_frames_.extract(id);
        if (!frame.empty()) do_present(id, frame.mapped().w, frame.mapped().h, std::move(frame.mapped().px));
    }
}

void SdlPresenter::do_destroy(uint32_t wid) {
    pending_windows_.erase(wid);
    pending_frames_.erase(wid);
    // SDL destroys attached windows with their parent. Drop our references first.
    std::vector<uint32_t> kids;
    for (auto& [k, h] : wins_) if (h.parent == wid) kids.push_back(k);
    for (auto& [k, op] : pending_windows_) if (op.g.parent == wid) kids.push_back(k);
    for (uint32_t k : kids) do_destroy(k);
    auto it = wins_.find(wid);
    if (it == wins_.end()) return;
    HostWin& h = it->second;
    const auto inline_root = h.inline_root;
    if (tiling_ && !h.hypr_addr.empty()) {
        std::lock_guard<std::mutex> lk(tile_mu_);
        tiled_addrs_.erase(h.hypr_addr);
    }
    if (h.win) by_sdl_.erase(SDL_GetWindowID(h.win));
    if (h.tex) SDL_DestroyTexture(h.tex);
    if (h.lights_tex) SDL_DestroyTexture(h.lights_tex);
    if (h.ren) SDL_DestroyRenderer(h.ren);
    if (h.shm) { h.shm->destroy(); h.shm.reset(); }
    if (h.win) SDL_DestroyWindow(h.win);
    if (pointer_win_ == wid) pointer_win_ = 0;
    if (chrome_press_ && chrome_press_->wid == wid) chrome_press_.reset();
    wins_.erase(it);
    if (auto root = wins_.find(inline_root); root != wins_.end()) redraw(root->second);
}

void SdlPresenter::redraw(HostWin& hw, const std::vector<PixelRect>* dirty) {
    if (!hw.has_frame()) return;
    if (hw.shm) { redraw_wl_shm(hw, dirty); return; }
    if (!hw.ren || !hw.tex) return;
    SDL_SetRenderDrawColor(hw.ren, 0, 0, 0, 0);
    SDL_RenderClear(hw.ren);
    SDL_FRect dst{0, 0, static_cast<float>(hw.tw), static_cast<float>(hw.th)};
    if (hw.g.independent) {
        dst = viewport(hw);
        int w = 0, h = 0, pw = 0, ph = 0;
        if (!SDL_GetWindowSize(hw.win, &w, &h) || w < 1 || h < 1 ||
            !SDL_GetRenderOutputSize(hw.ren, &pw, &ph)) return;
        const float sx = float(pw) / w, sy = float(ph) / h;
        dst = {dst.x * sx, dst.y * sy, dst.w * sx, dst.h * sy};
    }
    SDL_RenderTexture(hw.ren, hw.tex, nullptr, &dst);
    if (hw.g.independent) {
        draw_traffic_lights(hw, dst);
        std::vector<const HostWin*> layers;
        for (const auto& [id, layer] : wins_)
            if (layer.inline_root == hw.g.wid && !layer.dismissed && layer.tex &&
                layer.g.w > 0 && layer.g.h > 0) layers.push_back(&layer);
        std::sort(layers.begin(), layers.end(), [](const HostWin* a, const HostWin* b) { return a->g.z < b->g.z; });
        const double sx = dst.w / hw.g.w, sy = dst.h / hw.g.h;
        for (const HostWin* layer : layers) {
            const auto rect = inline_rect(*layer);
            const SDL_FRect bounds{float(dst.x + rect.x * sx), float(dst.y + rect.y * sy),
                                   float(rect.w * sx), float(rect.h * sy)};
            SDL_RenderTexture(hw.ren, layer->tex, nullptr, &bounds);
        }
    }
    SDL_RenderPresent(hw.ren);
}

// macOS replaces a captured window's traffic lights with a sharing badge. Paint the title bar
// over the badge and draw the buttons where macOS has them; hit_test gives them their Linux
// actions (close in macOS, minimize and maximize here).
void SdlPresenter::draw_traffic_lights(HostWin& hw, const SDL_FRect& dst) {
    const auto& b = hw.g.buttons;
    if (b.size() != 3 || !hw.g.normal() || hw.g.w <= 0 || hw.g.h <= 0) return;
    const float sx = dst.w / hw.g.w, sy = dst.h / hw.g.h;
    const bool active = SDL_GetWindowFlags(hw.win) & SDL_WINDOW_INPUT_FOCUS;
    const LightsImage img = render_lights(b, dst, sx, sy, hw.chrome_bg, active, hw.lights_hot);
    if (img.W < 1 || img.H < 1) return;
    if (!hw.lights_tex || hw.lights_w != img.W || hw.lights_h != img.H) {
        if (hw.lights_tex) SDL_DestroyTexture(hw.lights_tex);
        hw.lights_tex = SDL_CreateTexture(hw.ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, img.W, img.H);
        if (!hw.lights_tex) return;
        SDL_SetTextureBlendMode(hw.lights_tex, SDL_BLENDMODE_BLEND);
        hw.lights_w = img.W; hw.lights_h = img.H;
    }
    SDL_UpdateTexture(hw.lights_tex, nullptr, img.px.data(), img.W * 4);
    const SDL_FRect at{float(img.ox), float(img.oy), float(img.W), float(img.H)};
    SDL_RenderTexture(hw.ren, hw.lights_tex, nullptr, &at);
}

void SdlPresenter::do_present_rects(uint32_t wid, int w, int h, const std::vector<PixelRect>& rects,
                                    const std::vector<uint8_t>& px) {
    auto it = wins_.find(wid);
    if (it == wins_.end()) {
        // The window waits for its parent: keep its waiting frame current.
        if (auto p = pending_frames_.find(wid); p != pending_frames_.end() && p->second.w == w && p->second.h == h)
            patch(p->second.px, w, rects, px);
        return;
    }
    HostWin& hw = it->second;
    // Without the frame these regions change, wait for the next whole one.
    if (!hw.has_frame() || hw.tw != w || hw.th != h) return;
    if (!hw.shm_px.empty()) {
        patch(hw.shm_px, w, rects, px);
    } else {
        size_t at = 0;
        for (const auto& r : rects) {
            const SDL_Rect area{r.x, r.y, r.w, r.h};
            SDL_UpdateTexture(hw.tex, &area, px.data() + at, r.w * 4);
            at += size_t(r.w) * r.h * 4;
        }
    }
    if (!hw.last_px.empty() && hw.last_px.size() == size_t(w) * h * 4) patch(hw.last_px, w, rects, px);
    if (hw.g.w > 0 && hw.g.h > 0) {
        const double sx = double(w) / hw.g.w, sy = double(h) / hw.g.h;
        if (std::abs(sx - sy) < 0.05) {
            hw.frame_w = hw.g.w;
            hw.frame_h = hw.g.h;
        }
    }
    if (hw.shown && !hw.dismissed) {
        if (!hw.inline_root) {
            redraw(hw, &rects);
        } else {
            HostWin& root = wins_.at(hw.inline_root);
            if (root.shm && root.g.w > 0 && root.g.h > 0 && hw.g.w > 0 && hw.g.h > 0 &&
                hw.tw == hw.g.w && hw.th == hw.g.h && root.tw == root.g.w && root.th == root.g.h) {
                const auto ir = inline_rect(hw);
                if (int(std::lround(ir.w)) == hw.tw && int(std::lround(ir.h)) == hw.th) {
                    const int ox = int(std::lround(ir.x)), oy = int(std::lround(ir.y));
                    std::vector<PixelRect> mapped;
                    mapped.reserve(rects.size());
                    for (const auto& r : rects) mapped.push_back({r.x + ox, r.y + oy, r.w, r.h});
                    redraw(root, &mapped);
                } else {
                    redraw(root);
                }
            } else {
                redraw(root);
            }
        }
    }
}

void SdlPresenter::do_present(uint32_t wid, int w, int h, std::vector<uint8_t>&& px) {
    auto it = wins_.find(wid);
    if (it == wins_.end()) {
        if (pending_windows_.contains(wid)) {
            Op frame;
            frame.w = w; frame.h = h; frame.px = std::move(px);
            pending_frames_[wid] = std::move(frame);
        }
        return;
    }
    HostWin& hw = it->second;
    HostWin& root = hw.inline_root ? wins_.at(hw.inline_root) : hw;
    if (root.shm) {
        const bool resized = hw.tw != w || hw.th != h;
        hw.shm_px = std::move(px);
        hw.tw = w; hw.th = h;
        if (resized && !hw.g.independent && !hw.tiled) resize(hw, w, h);
    } else {
        if (!hw.tex || hw.tw != w || hw.th != h) {
            if (hw.tex) SDL_DestroyTexture(hw.tex);
            // BGRA bytes in memory = ARGB8888 on little-endian.
            hw.tex = SDL_CreateTexture(root.ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
            if (!hw.tex) return;
            if (hw.inline_root) {
                if (!SDL_SetTextureBlendMode(hw.tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED))
                    SDL_SetTextureBlendMode(hw.tex, SDL_BLENDMODE_BLEND);
            } else {
                SDL_SetTextureBlendMode(hw.tex, SDL_BLENDMODE_NONE);
            }
            hw.tw = w; hw.th = h;
            if (!hw.g.independent && !hw.tiled) resize(hw, w, h);
        }
        SDL_UpdateTexture(hw.tex, nullptr, px.data(), w * 4);
        if (!hw.g.normal()) hw.last_px = px;
    }
    const std::vector<uint8_t>& frame_px = root.shm ? hw.shm_px : px;
    if (hw.g.w > 0 && hw.g.h > 0) {
        // A frame that fits the window in BOTH axes gives its pixels per point (1, or 2 on HiDPI).
        // Checking width alone misclassifies a 1900x1034 fullscreen frame arriving against a stale
        // 945x1034 tiled guest size (1900/945 = 2.011) as 2x HiDPI!
        hw.density = infer_frame_density(w, h, hw.g.w, hw.g.h, hw.density);
        const double d = double(w) / hw.g.w;
        // The title bar's colour just right of the traffic lights, to paint over macOS's badge.
        if (hw.g.buttons.size() == 3 && std::abs(double(h) / hw.g.h - d) < 0.05) {
            const auto& z = hw.g.buttons[2];
            const int px_x = int((z.x + z.w + 14) * d), px_y = int((z.y + z.h / 2.0) * d);
            if (px_x >= 0 && px_x < w && px_y >= 0 && px_y < h) {
                const uint8_t* q = &frame_px[(size_t(px_y) * w + px_x) * 4];
                if (q[3] > 200) std::copy(q, q + 3, hw.chrome_bg);
            }
        }
    }
    hw.frame_w = hw.g.w;
    hw.frame_h = hw.g.h;
    if (hw.resized_ms && !hw.resize_at && hw.win && hw.g.w > 0 && hw.g.h > 0) {
        int cur_w = 0, cur_h = 0;
        const bool is_fs = (SDL_GetWindowFlags(hw.win) & SDL_WINDOW_FULLSCREEN) != 0;
        if (SDL_GetWindowSize(hw.win, &cur_w, &cur_h) &&
            hw.requested_w == cur_w && hw.requested_h == cur_h &&
            !guest_size_diverged(cur_w, cur_h, hw.g.w, hw.g.h, is_fs)) {
            hw.resized_ms = 0;
            hw.edge = SDL_HITTEST_NORMAL;
        }
    }
    // The guest only sends changes from here on, so a hidden menu keeps its frame current too.
    if (hw.dismissed) return;
    if (hw.inline_root) {
        hw.shown = true;
        redraw(root);
        return;
    }
    if (!hw.shown) {
        // Wayland won't map an xdg_surface until a buffer is committed after show/configure,
        // so show first, wait for configure on wl_shm, present immediately, and re-present on EXPOSED.
        if (!SDL_ShowWindow(hw.win)) {
            log_line("sdl", std::string("show window: ") + SDL_GetError());
            return;
        }
#ifdef LSM_HAVE_WAYLAND_SHM
        if (hw.shm && wl_shm_ && wl_shm_->dpy) wl_display_roundtrip(wl_shm_->dpy);
#endif
        hw.shown = true;
        redraw(hw);
        if (!hw.popup) {
            if (!hw.g.independent) SDL_RaiseWindow(hw.win);
            if (!hw.g.independent || tiling_ || !hw.g.normal()) find_addr(hw);
        }
        attach_pending_children(wid);
    } else {
        redraw(root);
    }
}

// Hyprland ignores a client's own resize of a floating window, so sizing goes through hyprctl,
// by the window's address. The address is found once, by giving the
// window a unique title for a moment; the lookup runs off the main thread, which has to keep
// handling Wayland events for the window to map at all.
static void hypr_dispatch(const std::string& addr, const std::string& what) {
    run({"hyprctl", "dispatch", what.substr(0, what.size() - 2) + ", window = \"address:" + addr + "\" })"}, nullptr, 5000);
}

static std::string hypr_resize(int w, int h) {
    return "hl.dsp.window.resize({ x = " + std::to_string(w) + ", y = " + std::to_string(h) + ", relative = false })";
}

// The window's Hyprland address, found by a unique title (the lookup runs off the main thread,
// which has to keep handling Wayland events for the window to map at all). Hyprland places
// each window on its own workspace regardless of where the source sits in macOS.
void SdlPresenter::find_addr(HostWin& hw) {
    if (hw.addr_pending || !hw.hypr_addr.empty() || hyprland_signature().empty()) return;
    hw.addr_pending = true;
    const uint32_t wid = hw.g.wid;
    std::string token = SDL_GetWindowTitle(hw.win);
    if (token.rfind("lsm-", 0) != 0) {
        token = "lsm-window-" + std::to_string(wid) + "-" + std::to_string(getpid());
        SDL_SetWindowTitle(hw.win, token.c_str());
    }
    auto life = life_;
    std::thread([life, wid, token] {
        std::string addr;
        for (int i = 0; i < 60 && addr.empty(); ++i) {
            {
                std::lock_guard<std::mutex> lk(life->mu);
                if (!life->self) return;
            }
            std::string out;
            if (run({"hyprctl", "clients", "-j"}, &out, 3000) == 0) {
                auto t = out.find("\"title\": \"" + token + "\"");
                auto a = t == std::string::npos ? t : out.rfind("\"address\": \"0x", t);
                if (a != std::string::npos) { a += 12; addr = out.substr(a, out.find('"', a) - a); }
            }
            if (addr.empty()) sleep_ms(50);
        }
        if (addr.empty()) {
            log_line("sdl", "Hyprland didn't list window " + std::to_string(wid) + "; it stays where Hyprland put it");
        }
        Op o;
        o.kind = Op::Addr;
        o.wid = wid;
        o.text = addr;
        std::lock_guard<std::mutex> lk(life->mu);
        if (life->self) life->self->push(std::move(o));
    }).detach();
}

void SdlPresenter::resize(HostWin& hw, int w, int h) {
    if (!hw.win || (SDL_GetWindowFlags(hw.win) & SDL_WINDOW_FULLSCREEN)) return;
    int cw = 0, ch = 0;
    SDL_GetWindowSize(hw.win, &cw, &ch);
    if (cw == w && ch == h) return;
    SDL_SetWindowSize(hw.win, w, h);   // compositors that honour it
    if (hw.popup || hw.hypr_addr.empty()) return;
    std::string addr = hw.hypr_addr;
    std::thread([addr, w, h] { hypr_dispatch(addr, hypr_resize(w, h)); }).detach();
}

// Tiling mode. Hyprland lays the windows out; LSM reads the layout (on Hyprland's events and on
// SDL resizes) and gives each macOS window its tile's frame, at the same spot on macOS's screen,
// so windows shown side by side here don't overlap in the runtime and their crops stay clean.

// Rules of LSM's own, added at runtime (and again after a config reload), so tiling needs no
// edits to hyprland.lua. Patterns must match the whole class or title.
void SdlPresenter::tile_rules() {
    run({"hyprctl", "eval",
         "hl.window_rule({ match = { class = \"lsm-mac-tiled\" }, tag = \"-default-opacity\", opacity = \"1 1\" })\n"
         "hl.window_rule({ match = { class = \"lsm-mac-tiled\", initial_title = \"lsm-float-.*\" }, "
         "float = true, border_size = 0, rounding = 0 })"},
        nullptr, 5000);
}

void SdlPresenter::kick_sync() {
    {
        std::lock_guard<std::mutex> lk(tile_mu_);
        tile_kick_ = true;
    }
    tile_cv_.notify_one();
}

void SdlPresenter::float_window(HostWin& hw) {
    hw.tiled = false;
    if (hw.hypr_addr.empty()) return;
    const int w = hw.g.w > 0 ? std::max(1, static_cast<int>(std::lround(hw.g.w * hw.scale)))
                             : std::max(1, static_cast<int>(std::lround(hw.tw / std::max(1.0, hw.density))));
    const int h = hw.g.h > 0 ? std::max(1, static_cast<int>(std::lround(hw.g.h * hw.scale)))
                             : std::max(1, static_cast<int>(std::lround(hw.th / std::max(1.0, hw.density))));
    SDL_SetWindowSize(hw.win, w, h);
    std::string addr = hw.hypr_addr;
    std::thread([addr, w, h] {
        run({"hyprctl", "dispatch", "hl.dsp.window.float({ action = \"on\", window = \"address:" + addr + "\" })"}, nullptr, 5000);
        hypr_dispatch(addr, hypr_resize(w, h));
        run({"hyprctl", "dispatch", "hl.dsp.window.center({ window = \"address:" + addr + "\" })"}, nullptr, 5000);
    }).detach();
}

// Hyprland's event socket: any layout change (a window opened, closed, moved, floated, a
// workspace switched) triggers a sync.
void SdlPresenter::hypr_events() {
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    const std::string sig = hyprland_signature();
    if (!rt || sig.empty()) return;
    const std::string path = std::string(rt) + "/hypr/" + sig + "/.socket2.sock";
    static const char* kEvents[] = {"openwindow>>", "closewindow>>", "movewindow", "changefloatingmode>>",
                                    "workspace>>", "workspacev2>>", "focusedmon>>", "fullscreen>>",
                                    "moveworkspace", "monitoradded", "monitorremoved", "activewindowv2>>",
                                    "togglegroup>>", "moveintogroup>>", "moveoutofgroup>>", "configreloaded"};
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(tile_mu_);
            if (tile_stop_) return;
        }
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
        if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            if (fd >= 0) close(fd);
            sleep_ms(1000);
            continue;
        }
        events_fd_.store(fd);
        std::string buf;
        char chunk[4096];
        ssize_t n;
        while ((n = read(fd, chunk, sizeof(chunk))) > 0) {
            buf.append(chunk, static_cast<size_t>(n));
            bool kick = false;
            for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
                const std::string line = buf.substr(0, nl);
                if (line.rfind("configreloaded", 0) == 0) tile_rules();
                for (const char* e : kEvents) kick |= line.rfind(e, 0) == 0;
            }
            if (kick) kick_sync();
        }
        if (int old = events_fd_.exchange(-1); old >= 0) close(old);
    }
}

namespace {
// hyprctl's JSON: one top-level object per entry. Nested objects end in "},\n", entries in "\n},{".
std::vector<std::string> json_entries(const std::string& out) {
    std::vector<std::string> v;
    for (size_t pos = 0;;) {
        size_t next = out.find("\n},{", pos);
        v.push_back(out.substr(pos, next == std::string::npos ? std::string::npos : next - pos));
        if (next == std::string::npos) break;
        pos = next + 4;
    }
    return v;
}
bool json_pair(const std::string& o, const char* key, int& a, int& b) {
    std::smatch m;
    if (!std::regex_search(o, m, std::regex(std::string("\"") + key + "\": \\[(-?\\d+), ?(-?\\d+)"))) return false;
    a = std::stoi(m[1]); b = std::stoi(m[2]);
    return true;
}
bool json_int(const std::string& o, const char* key, int& v) {
    std::smatch m;
    if (!std::regex_search(o, m, std::regex(std::string("\"") + key + "\": (-?\\d+)"))) return false;
    v = std::stoi(m[1]);
    return true;
}
std::string json_str(const std::string& o, const char* key) {
    std::smatch m;
    return std::regex_search(o, m, std::regex(std::string("\"") + key + "\": \"([^\"]*)\"")) ? std::string(m[1]) : std::string();
}
}

void SdlPresenter::tile_sync() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(tile_mu_);
            // Events, or every 2 s for what has none (dragging a split between two windows).
            tile_cv_.wait_for(lk, std::chrono::seconds(2), [&] { return tile_kick_ || tile_stop_; });
            if (tile_stop_) return;
        }
        sleep_ms(60);   // a burst of events, one sync
        std::map<std::string, std::pair<uint32_t, double>> ours;
        {
            std::lock_guard<std::mutex> lk(tile_mu_);
            tile_kick_ = false;
            ours = tiled_addrs_;
        }
        if (ours.empty()) continue;
        std::string cl, mo;
        if (run({"hyprctl", "clients", "-j"}, &cl, 3000) != 0 || run({"hyprctl", "monitors", "-j"}, &mo, 3000) != 0) continue;
        // Each monitor's usable area starts where macOS's screen does (below its menu bar).
        // Hyprland's "visible" is true for windows on hidden workspaces too: what's on screen is
        // each monitor's active (and special) workspace.
        std::map<int, std::pair<int, int>> origin;
        std::set<int> shown_ws;
        const std::regex active_ws("\"(?:activeWorkspace|specialWorkspace)\": \\{[^}]*\"id\": (-?\\d+)");
        for (const std::string& m : json_entries(mo)) {
            for (auto r = std::sregex_iterator(m.begin(), m.end(), active_ws); r != std::sregex_iterator(); ++r)
                if (int id = std::stoi((*r)[1]); id != 0) shown_ws.insert(id);
            int id = 0, x = 0, y = 0;
            if (!json_int(m, "id", id) || !json_int(m, "x", x) || !json_int(m, "y", y)) continue;
            std::smatch r;
            if (std::regex_search(m, r, std::regex("\"reserved\": \\[(\\d+), (\\d+)"))) {
                x += std::stoi(r[1]);
                y += std::stoi(r[2]);
            }
            origin[id] = {x, y};
        }
        struct Tile { uint32_t wid; int x, y, w, h; };
        std::vector<Tile> tiles;
        std::set<uint32_t> hidden, tiled, floats;
        for (const std::string& c : json_entries(cl)) {
            auto it = ours.find(json_str(c, "address"));
            if (it == ours.end()) continue;
            const uint32_t wid = it->second.first;
            const double sc = it->second.second > 0 ? it->second.second : 1;
            const bool floating = c.find("\"floating\": true") != std::string::npos;
            Op o;
            o.kind = Op::Floating;
            o.wid = wid;
            o.w = floating;
            push(std::move(o));
            // Windows on hidden workspaces keep their last frame; the ones on screen get theirs.
            int ws = 0, x, y, w, h, mon = 0;
            std::smatch wsm;
            const bool has_ws = std::regex_search(c, wsm, std::regex("\"workspace\": \\{[^}]*\"id\": (-?\\d+)"))
                                ? (ws = std::stoi(wsm[1]), true)
                                : json_int(c, "id", ws);
            if (!has_ws || !shown_ws.contains(ws)) { hidden.insert(wid); continue; }
            if (floating) {
                int fw = 0, fh = 0;
                if (streamer_->mode() != CaptureMode::Independent && json_pair(c, "size", fw, fh) && fw >= 200 && fh >= 200) {
                    if (!streamer_->resize_floating(wid, static_cast<int>(fw / sc), static_cast<int>(fh / sc)))
                        floats.insert(wid);
                } else {
                    floats.insert(wid);
                }
                continue;
            }
            tiled.insert(wid);
            if (!json_pair(c, "at", x, y) || !json_pair(c, "size", w, h) || !json_int(c, "monitor", mon) ||
                !origin.contains(mon))
                continue;
            const auto [ox, oy] = origin[mon];
            tiles.push_back({wid, static_cast<int>((x - ox) / sc), static_cast<int>((y - oy) / sc) + kMenuBarPt,
                             static_cast<int>(w / sc), static_cast<int>(h / sc)});
        }
        if (streamer_->mode() == CaptureMode::Independent) continue;
        streamer_->set_layout(std::move(hidden), std::move(tiled));
        for (const Tile& t : tiles) streamer_->arrange(t.wid, t.x, t.y, t.w, t.h);
        for (uint32_t wid : floats) streamer_->arrange_float(wid);
    }
}

uint32_t SdlPresenter::wid_of(SDL_WindowID id) const {
    auto it = by_sdl_.find(id);
    return it == by_sdl_.end() ? 0 : it->second;
}

SDL_FRect SdlPresenter::viewport(const HostWin& hw) {
    int w = 0, h = 0;
    SDL_GetWindowSize(hw.win, &w, &h);
    if (hw.tw <= 0 || hw.th <= 0 || w <= 0 || h <= 0) return {};
    if (hw.resized_ms && (!hw.tiled || hw.edge != SDL_HITTEST_NORMAL)) {
        // The user is dragging a Linux edge and macOS follows a few frames behind. Keep the last
        // frame at its own size, against the edges that stay put, like a native window that
        // hasn't redrawn yet. Centring or scaling it would make the content slide and pulse.
        const float dw = float(hw.tw / hw.density), dh = float(hw.th / hw.density);
        const bool left = hw.edge == SDL_HITTEST_RESIZE_LEFT || hw.edge == SDL_HITTEST_RESIZE_TOPLEFT ||
                          hw.edge == SDL_HITTEST_RESIZE_BOTTOMLEFT;
        const bool top = hw.edge == SDL_HITTEST_RESIZE_TOP || hw.edge == SDL_HITTEST_RESIZE_TOPLEFT ||
                         hw.edge == SDL_HITTEST_RESIZE_TOPRIGHT;
        return {left ? w - dw : 0, top ? h - dh : 0, dw, dh};
    }
    // Keep an undistorted image while the guest catches up, or if macOS enforces a minimum.
    const float scale = std::min(float(w) / hw.tw, float(h) / hw.th);
    const float dw = hw.tw * scale, dh = hw.th * scale;
    return {(w - dw) / 2, (h - dh) / 2, dw, dh};
}

bool SdlPresenter::logical_point(uint32_t wid, double& x, double& y) const {
    const auto it = wins_.find(wid);
    if (it == wins_.end()) return false;
    const auto& hw = it->second;
    if (!hw.g.independent) return true;
    if (hw.g.w <= 0 || hw.g.h <= 0) return false;
    const SDL_FRect dst = viewport(hw);
    if (dst.w <= 0 || dst.h <= 0) return false;
    const bool inside = x >= dst.x && y >= dst.y && x < dst.x + dst.w && y < dst.y + dst.h;
    x = (x - dst.x) * hw.g.w / dst.w;
    y = (y - dst.y) * hw.g.h / dst.h;
    return inside;
}

InlineRect SdlPresenter::inline_rect(const HostWin& hw) const {
    if (!hw.inline_root) return {0, 0, double(hw.g.w), double(hw.g.h)};
    const auto& parent = wins_.at(hw.parent);
    return inline_bounds(wins_.at(hw.inline_root).g, parent.g, inline_rect(parent), hw.g);
}

std::pair<int, int> SdlPresenter::popup_position(const HostWin& parent, const GuestWindow& popup, double scale) const {
    double x = popup.x - parent.g.x, y = popup.y - parent.g.y;
    if (parent.inline_root) {
        const auto& root = wins_.at(parent.inline_root);
        const auto anchor = inline_rect(parent);
        const auto dst = viewport(root);
        if (parent.g.w > 0 && parent.g.h > 0 && root.g.w > 0 && root.g.h > 0 && dst.w > 0 && dst.h > 0) {
            x = dst.x + (anchor.x + x * anchor.w / parent.g.w) * dst.w / root.g.w;
            y = dst.y + (anchor.y + y * anchor.h / parent.g.h) * dst.h / root.g.h;
        }
    } else if (parent.g.independent && parent.g.w > 0 && parent.g.h > 0) {
        const auto dst = viewport(parent);
        if (dst.w > 0 && dst.h > 0) {
            x = dst.x + x * dst.w / parent.g.w;
            y = dst.y + y * dst.h / parent.g.h;
        } else {
            x *= scale;
            y *= scale;
        }
    } else {
        x *= scale;
        y *= scale;
    }
    return {static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))};
}

uint32_t SdlPresenter::modal_target(uint32_t wid) const {
    if (!wid) return 0;
    uint32_t target = wid;
    int front = -1;
    for (const auto& [id, hw] : wins_) {
        if (hw.inline_root != wid || !hw.g.modal || hw.g.z < front) continue;
        front = hw.g.z;
        target = id;
    }
    return target;
}

bool SdlPresenter::pointer_target(uint32_t& wid, double& x, double& y) const {
    const bool inside = logical_point(wid, x, y);
    const auto modal = modal_target(wid);
    // A modal sheet blocks the window behind it, but not the menus the sheet itself opened.
    auto reachable = [&](const HostWin& layer) {
        if (modal == wid) return true;
        for (auto up = wins_.find(layer.parent); up != wins_.end(); up = wins_.find(up->second.parent))
            if (up->first == modal) return true;
        return false;
    };
    // Hit-test inline menus / nested submenus front-to-back so hover and clicks land
    // on the topmost menu layer while clicks outside pass straight through to the parent.
    uint32_t hit_id = 0;
    int hit_z = -1;
    double hit_x = x, hit_y = y;
    if (inside) for (const auto& [id, layer] : wins_) {
        if (layer.inline_root != wid || layer.dismissed || !layer.has_frame() || layer.g.z < hit_z ||
            layer.g.kind == WindowKind::Tooltip || layer.g.kind == WindowKind::Overlay ||
            layer.g.w <= 0 || layer.g.h <= 0 || !reachable(layer)) continue;
        double lx = x, ly = y;
        if (inline_rect(layer).to_local(layer.g, lx, ly)) {
            hit_id = id;
            hit_z = layer.g.z;
            hit_x = lx;
            hit_y = ly;
        }
    }
    if (hit_id) {
        wid = hit_id;
        x = hit_x;
        y = hit_y;
        return true;
    }
    if (modal == wid) return inside;
    wid = modal;
    const auto& layer = wins_.at(wid);
    if (inside && layer.has_frame() && layer.g.w > 0 && layer.g.h > 0 &&
        inline_rect(layer).to_local(layer.g, x, y)) return true;
    x = y = -1;
    return false;
}

void SdlPresenter::flush_resizes() {
    const auto now = now_ms();
    for (auto& [wid, hw] : wins_) {
        if (hw.resized_ms && now - hw.resized_ms > kResizeSettleMs) {
            // Done dragging/transitioning: always verify macOS converged to the settled Linux
            // window size (handles dropped or out-of-order async AXSize resizes), then refit/redraw.
            hw.resized_ms = 0;
            hw.edge = SDL_HITTEST_NORMAL;
            hw.resize_at = 0;
            int w = 0, h = 0;
            const bool is_fs = hw.win && (SDL_GetWindowFlags(hw.win) & SDL_WINDOW_FULLSCREEN) != 0;
            if (hw.g.independent && hw.g.normal() && !hw.g.is_setup_assistant() &&
                hw.win && SDL_GetWindowSize(hw.win, &w, &h) && w > 0 && h > 0) {
                const bool need_sync = hw.requested_w != w || hw.requested_h != h ||
                                       guest_size_diverged(w, h, hw.g.w, hw.g.h, is_fs) ||
                                       (!is_fs && (std::abs(w - hw.g.w) > 2 || std::abs(h - hw.g.h) > 2));
                if (need_sync) {
                    hw.requested_w = w;
                    hw.requested_h = h;
                    streamer_->resize_window(wid, w, h);
                }
            }
            redraw(hw);
        }
        if (!hw.resize_at || hw.resize_at > now) continue;
        hw.resize_at = 0;
        int w = 0, h = 0;
        if (!hw.win || !SDL_GetWindowSize(hw.win, &w, &h) || w < 1 || h < 1 ||
            (hw.requested_w == w && hw.requested_h == h)) continue;
        hw.requested_w = w;
        hw.requested_h = h;
        // Always send whenever requested size changed, even if stale hw.g still equals (w, h):
        // an earlier resize to another size may still be in-flight on macOS.
        streamer_->resize_window(wid, w, h);
    }
}

void SdlPresenter::dismiss_outside(uint32_t wid) {
    if (streamer_->mode() != CaptureMode::Independent) return;
    std::set<uint32_t> redraw_roots;
    for (auto& [id, hw] : wins_) {
        const bool is_menu = hw.g.kind == WindowKind::Menu;
        if (!hw.shown || hw.dismissed || (!hw.popup && !(hw.inline_root && is_menu)) ||
            hw.g.kind == WindowKind::Tooltip || hw.g.kind == WindowKind::Suggestion) continue;
        auto target = wins_.find(wid);
        while (target != wins_.end() && target->first != id && target->second.parent)
            target = wins_.find(target->second.parent);
        if (target != wins_.end() && target->first == id) continue;
        // Also keep parent menu alive when clicking its descendant menu (already covered by walk above)
        // or when clicking a sibling/ancestor menu in the same stack.
        if (auto t = wins_.find(wid); t != wins_.end() && t->second.g.kind == WindowKind::Menu) {
            auto up = wins_.find(id);
            while (up != wins_.end() && up->first != wid && up->second.parent)
                up = wins_.find(up->second.parent);
            if (up != wins_.end() && up->first == wid) continue;
        }
        hw.dismissed = true;
        hw.dismissed_ms = now_ms();
        streamer_->dismiss_popup(id);
        if (hw.win) {
            SDL_HideWindow(hw.win);
#ifdef LSM_HAVE_WAYLAND_SHM
            if (hw.shm) { hw.shm->slots[0].reset(); hw.shm->slots[1].reset(); }
#endif
        }
        else if (hw.inline_root) redraw_roots.insert(hw.inline_root);
    }
    for (uint32_t r : redraw_roots)
        if (auto it = wins_.find(r); it != wins_.end()) redraw(it->second);
}

// The pointer over the traffic lights' pill shows their glyphs; leaving it hides them again.
void SdlPresenter::set_lights_hot(uint32_t wid, float x, float y) {
    const auto it = wins_.find(wid);
    if (it == wins_.end()) return;
    HostWin& hw = it->second;
    const auto& b = hw.g.buttons;
    bool hot = false;
    if (b.size() == 3 && hw.g.independent && hw.g.normal() && hw.g.w > 0 && hw.g.h > 0 && x >= 0) {
        const SDL_FRect dst = viewport(hw);
        if (dst.w > 0 && dst.h > 0) {
            const float lx = (x - dst.x) * hw.g.w / dst.w, ly = (y - dst.y) * hw.g.h / dst.h;
            const float cy = b[0].y + b[0].h / 2.0f;
            hot = lx >= b[0].x - 10 && lx <= b[2].x + b[2].w + 10 && ly >= cy - 11 && ly <= cy + 11;
        }
    }
    if (hot == hw.lights_hot) return;
    hw.lights_hot = hot;
    if (hw.shown) redraw(hw);
}

void SdlPresenter::handle(const SDL_Event& e) {
    if (!streamer_) return;
    switch (e.type) {
        case SDL_EVENT_MOUSE_MOTION: {
            uint32_t wid = wid_of(e.motion.windowID);
            set_lights_hot(wid, e.motion.x, e.motion.y);
            if (chrome_press_) {
                if (e.motion.state & SDL_BUTTON_LMASK) {
                    if (wid != chrome_press_->wid || !chrome_press_->near(e.motion.x, e.motion.y))
                        chrome_press_->moved = true;
                    break;
                }
                chrome_press_.reset();
            }
            if (wid) {
                double x = e.motion.x, y = e.motion.y;
                if (!pointer_target(wid, x, y)) break;
                pointer_win_ = wid;
                streamer_->mouse_move(wid, x, y);
            }
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            const uint32_t sdl_wid = wid_of(e.button.windowID);
            uint32_t wid = sdl_wid;
            int b = e.button.button == SDL_BUTTON_RIGHT ? 1 : e.button.button == SDL_BUTTON_MIDDLE ? 2 : 0;
            bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            if (b == 0 && !down && chrome_press_) {
                const auto press = *chrome_press_;
                chrome_press_.reset();
                if (sdl_wid == press.wid && !press.moved && press.near(e.button.x, e.button.y)) {
                    double x = press.x, y = press.y;
                    if (!pointer_target(wid, x, y)) break;
                    streamer_->mouse_button(wid, x, y, b, true);
                    streamer_->mouse_button(wid, x, y, b, false);
                }
                break;
            }
            if (!wid) break;
            double x = e.button.x, y = e.button.y;
            const bool inside = pointer_target(wid, x, y);
            if (down) {
                dismiss_outside(wid);
                if (!inside) break;
            }
            const auto target_it = wins_.find(wid);
            const bool can_chrome = target_it != wins_.end() && !target_it->second.inline_root &&
                                    !target_it->second.popup && target_it->second.win != nullptr;
            if (b == 0 && down && can_chrome) {
                chrome_press_.reset();
                const auto hit = streamer_->hit_test(wid, static_cast<int>(x), static_cast<int>(y));
                if (hit == Streamer::Hit::Minimize) {
                    // Minimize on the host instead of hiding the window in the guest's Dock.
                    SDL_MinimizeWindow(target_it->second.win);
                    break;
                }
                if (hit == Streamer::Hit::Close) {
                    streamer_->close_window(wid);
                    break;
                }
                if (hit == Streamer::Hit::Zoom) {
                    // Green maximizes the Linux window, as the desktop's own button would; macOS
                    // follows the new size. In macOS it would go full screen in a Space nobody sees.
                    if (SDL_GetWindowFlags(target_it->second.win) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(target_it->second.win);
                    else SDL_MaximizeWindow(target_it->second.win);
                    break;
                }
                if (hit != Streamer::Hit::Content) {
                    // SDL already intercepts native moves. If a press reaches us in the
                    // title bar, forward only a click so it cannot start a second move in macOS.
                    chrome_press_ = ChromePress{sdl_wid, e.button.x, e.button.y};
                    break;
                }
            }
            if (b == 1 && down && can_chrome && target_it->second.g.independent &&
                streamer_->hit_test(wid, static_cast<int>(x), static_cast<int>(y)) == Streamer::Hit::Drag) {
                // Right-click on the empty title bar: the desktop's window menu (GNOME, KDE).
                SDL_ShowWindowSystemMenu(target_it->second.win, static_cast<int>(e.button.x), static_cast<int>(e.button.y));
                break;
            }
            streamer_->mouse_button(wid, x, y, b, down);
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            uint32_t wid = wid_of(e.wheel.windowID);
            if (!wid || chrome_press_) break;
            float dy = e.wheel.y, dx = e.wheel.x;
            if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) { dy = -dy; dx = -dx; }
            double x = e.wheel.mouse_x, y = e.wheel.mouse_y;
            if (!pointer_target(wid, x, y)) break;
            streamer_->scroll(wid, x, y, dy, -dx);
            break;
        }
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            const bool repeat = e.type == SDL_EVENT_KEY_DOWN && e.key.repeat;
            if (repeat && !streamer_->guest_events_active()) break;
            const auto wid = wid_of(e.key.windowID);
            if (!wid) break;
            if (const char* q = scancode_to_qcode(e.key.scancode))
                streamer_->key(modal_target(wid), q, e.type == SDL_EVENT_KEY_DOWN, repeat);
            break;
        }
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        case SDL_EVENT_WINDOW_EXPOSED: {
            auto it = wins_.find(wid_of(e.window.windowID));
            if (it != wins_.end() && it->second.shown) {
                auto& hw = it->second;
                const bool size_event = e.type == SDL_EVENT_WINDOW_RESIZED ||
                                        e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
                                        e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN ||
                                        e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
                if (size_event && hw.g.independent && hw.g.normal() && !hw.g.is_setup_assistant()) {
                    int cw = 0, ch = 0;
                    const bool changed = e.type != SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                        (SDL_GetWindowSize(hw.win, &cw, &ch) &&
                         (cw != hw.requested_w || ch != hw.requested_h ||
                          std::abs(cw - hw.g.w) > 2 || std::abs(ch - hw.g.h) > 2));
                    if (changed) {
                        // Throttled, not debounced: macOS resizes along while the edge is still held.
                        hw.resized_ms = now_ms();
                        if (!hw.resize_at) hw.resize_at = hw.resized_ms + kResizeEveryMs;
                        hw.correct_tries = 0;
                    }
                }
                redraw(hw);
            }
            if (tiling_ && (e.type == SDL_EVENT_WINDOW_RESIZED ||
                            e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
                            e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN)) kick_sync();
            break;
        }
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            set_lights_hot(wid_of(e.window.windowID), -1, -1);
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED: {
            uint32_t wid = wid_of(e.window.windowID);
            if (auto it = wins_.find(wid); it != wins_.end() && it->second.shown) redraw(it->second);   // traffic lights
            if (wid) streamer_->focus(modal_target(wid));
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_LOST: {
            if (auto it = wins_.find(wid_of(e.window.windowID)); it != wins_.end() && it->second.shown) redraw(it->second);
            if (chrome_press_ && chrome_press_->wid == wid_of(e.window.windowID)) chrome_press_.reset();
            focus_lost_ = true;
            break;
        }
        case SDL_EVENT_WINDOW_HIDDEN: {
            // The compositor dismissed a menu popup (a click elsewhere): close it in macOS too.
            uint32_t wid = wid_of(e.window.windowID);
            auto it = wins_.find(wid);
            if (it != wins_.end() && it->second.popup && it->second.shown) {
                if (!it->second.dismissed && it->second.g.kind != WindowKind::Tooltip &&
                    it->second.g.kind != WindowKind::Suggestion) {
                    it->second.dismissed = it->second.g.independent;
                    if (it->second.dismissed) it->second.dismissed_ms = now_ms();
                    streamer_->dismiss_popup(wid);
                }
            }
            break;
        }
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: {
            uint32_t wid = wid_of(e.window.windowID);
            if (wid) {
                if (wins_.at(wid).popup && wins_.at(wid).g.independent) streamer_->dismiss_popup(wid);
                else streamer_->close_window(wid);
            }
            break;
        }
        case SDL_EVENT_CLIPBOARD_UPDATE: {
            if (char* t = SDL_GetClipboardText()) {
                std::string s = t;
                SDL_free(t);
                if (!s.empty()) {
                    bool changed = false;
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        // Not connected: it isn't sent, so offer it again at the next focus.
                        changed = clip_sync_.accept_from_host(ClipEntry::Kind::Text, s, now_ms(), false,
                                                              streamer_->watching());
                    }
                    if (changed) streamer_->set_guest_clipboard(s);
                }
            }
            break;
        }
        default: break;
    }
}

void SdlPresenter::loop() {
    if (has_wl_paste_ && !wl_clip_watch_t_.joinable()) {
        wl_watch_stop_.store(false);
        wl_clip_watch_t_ = std::thread(&SdlPresenter::wl_clipboard_watcher, this);
    }
    while (!quit_ && !g_stop) {
        SDL_Event e;
        const bool resizing = std::any_of(wins_.begin(), wins_.end(),
                                          [](const auto& entry) { return entry.second.resize_at || entry.second.resized_ms; });
        if (SDL_WaitEventTimeout(&e, resizing ? 25 : 200)) {
            do {
                if (e.type == SDL_EVENT_QUIT) quit_ = true;
                else if (e.type != wake_event_) handle(e);
            } while (SDL_PollEvent(&e));
        }
        if (focus_lost_) {
            focus_lost_ = false;
            if (!SDL_GetKeyboardFocus()) {
                if (streamer_) streamer_->release_input();
                dismiss_outside(0);
            }
        }
        std::deque<Op> ops;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            ops.swap(q_);
        }
        for (auto& op : ops) apply(op);
        flush_resizes();
    }
    stop_wl_watcher();
}

} // namespace lsm::lnx
