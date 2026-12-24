// Unit tests for Linux host wl_shm presenter & Streamer invariants (no VM or display required).
#include "sdl_presenter.hpp"
#include "streamer.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace lsm::lnx {

struct StreamerTestPeer {
    static void set_screen(Streamer& s, int w, int h) {
        std::lock_guard lock(s.mu_);
        s.screen_w_ = w;
        s.screen_h_ = h;
    }
    static void set_protocol_focus(Streamer& s, int proto, uint32_t focus) {
        s.protocol_.store(proto);
        s.focus_.store(focus);
    }
    static void put_win(Streamer& s, const GuestWindow& g) {
        std::lock_guard lock(s.mu_);
        Streamer::Win w;
        static_cast<GuestWindow&>(w) = g;
        s.wins_[g.wid] = std::move(w);
    }
    static void list(Streamer& s, const std::string& windows) { s.apply_window_list(windows); }
    static GuestWindow win(Streamer& s, uint32_t wid) {
        std::lock_guard lock(s.mu_);
        return s.wins_.at(wid);
    }
};

struct PresenterTestPeer {
    static void show(SdlPresenter& p, const GuestWindow& g, uint8_t value = 255) {
        p.do_upsert(g, 1);
        p.do_present(g.wid, g.w, g.h, std::vector<uint8_t>(size_t(g.w) * g.h * 4, value));
    }
    static uint32_t target(const SdlPresenter& p, uint32_t wid, double x, double y) {
        return p.pointer_target(wid, x, y) ? wid : 0;
    }
    static SDL_HitTestResult hit(SdlPresenter& p, uint32_t wid, int x, int y) {
        const SDL_Point at{x, y};
        return SdlPresenter::hit_cb(p.wins_.at(wid).win, &at, &p);
    }
    static void dismiss(SdlPresenter& p, uint32_t wid) { p.wins_.at(wid).dismissed = true; }
    static void patch(SdlPresenter& p, uint32_t wid, const PixelRect& r, uint8_t value) {
        const auto& g = p.wins_.at(wid).g;
        p.do_present_rects(wid, g.w, g.h, {r}, std::vector<uint8_t>(size_t(r.w) * r.h * 4, value));
    }
    static uint8_t kept(const SdlPresenter& p, uint32_t wid, int x, int y) {
        const auto& hw = p.wins_.at(wid);
        return hw.last_px[(size_t(y) * hw.tw + x) * 4];
    }
};

} // namespace lsm::lnx

namespace {

using namespace lsm::lnx;

class NullPresenter : public Presenter {
public:
    void upsert(const GuestWindow&, double) override {}
    void destroy(uint32_t) override {}
    void present(uint32_t, int, int, std::vector<uint8_t>&&) override {}
    void guest_clipboard(const std::string&) override {}
};

void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

} // namespace

int main() {
    NullPresenter out;
    Streamer st(out, "lsm-test", 2222, CaptureMode::Independent);
    StreamerTestPeer::set_screen(st, 1920, 1080);
    StreamerTestPeer::set_protocol_focus(st, 2, 67);

    // 1. Primary browser window (normal) with traffic lights.
    GuestWindow browser{.wid=67, .pid=1919, .layer=0, .z=0, .x=0, .y=31, .w=945, .h=1034,
                        .owner="Chromium", .bundle="org.chromium.Chromium", .kind=WindowKind::Window,
                        .independent=true};
    browser.buttons = parse_buttons("9,9,14,16,1/29,9,14,16,1/49,9,14,16,1");
    StreamerTestPeer::put_win(st, browser);

    check(st.hit_test(67, 15, 16) == Streamer::Hit::Close, "Close traffic light hits Hit::Close");
    check(st.hit_test(67, 35, 16) == Streamer::Hit::Minimize, "Minimize traffic light hits Hit::Minimize");
    check(st.hit_test(67, 55, 16) == Streamer::Hit::Zoom, "Zoom traffic light hits Hit::Zoom");
    check(st.hit_test(67, 100, 100) == Streamer::Hit::Content, "Below titlebar hits Hit::Content");

    // 2. Layer-0 inline menu & nested submenu: top 52px MUST be Hit::Content.
    GuestWindow menu{.wid=1232, .pid=1919, .layer=0, .z=1, .x=6, .y=557, .w=240, .h=469,
                     .parent=67, .kind=WindowKind::Menu, .independent=true};
    GuestWindow submenu{.wid=1233, .pid=1919, .layer=0, .z=2, .x=248, .y=726, .w=300, .h=72,
                        .parent=1232, .kind=WindowKind::Menu, .independent=true};
    GuestWindow sheet{.wid=1374, .pid=1919, .layer=0, .z=3, .x=100, .y=80, .w=600, .h=400,
                      .parent=67, .kind=WindowKind::Dialog, .independent=true, .modal=true};
    GuestWindow setup{.wid=2000, .pid=200, .layer=0, .z=0, .x=0, .y=31, .w=800, .h=600,
                      .owner="Setup Assistant", .bundle="com.apple.SetupAssistant",
                      .kind=WindowKind::Window, .independent=true};
    StreamerTestPeer::put_win(st, menu);
    StreamerTestPeer::put_win(st, submenu);
    StreamerTestPeer::put_win(st, sheet);
    StreamerTestPeer::put_win(st, setup);

    for (uint32_t wid : {uint32_t(1232), uint32_t(1233), uint32_t(1374), uint32_t(2000)}) {
        check(st.hit_test(wid, 49, 26) == Streamer::Hit::Content,
              "Layer-0 menu/submenu/sheet/SetupAssistant at (49,26) must return Hit::Content (not Minimize)");
        check(st.hit_test(wid, 10, 10) == Streamer::Hit::Content,
              "Layer-0 menu/submenu/sheet/SetupAssistant at (10,10) must return Hit::Content (not Chrome)");
        check(st.hit_test(wid, 150, 20) == Streamer::Hit::Content,
              "Layer-0 menu/submenu/sheet/SetupAssistant at (150,20) must return Hit::Content (not Chrome)");
    }

    // 3. Software 2D renderer auto-selection & SDL3 "software" blend mode verification.
    check(is_software_drm_vendor("0x1af4\n") && is_software_drm_vendor("0x1234") &&
          is_software_drm_vendor("0x1b36") && is_software_drm_vendor("0x15ad") &&
          is_software_drm_vendor(""),
          "VirtIO/QEMU/QXL/VMware/empty DRM vendors classify as software");
    check(!is_software_drm_vendor("0x8086\n") && !is_software_drm_vendor("0x1002\n") &&
          !is_software_drm_vendor("0x10de\n"),
          "Intel/AMD/NVIDIA DRM vendors classify as hardware");
    check(preferred_sdl_renderer("", false) == "software",
          "No HW DRM render node defaults to SDL software renderer");
    check(preferred_sdl_renderer("auto", false) == "software",
          "LSM_RENDERER=auto without HW DRM defaults to software");
    check(preferred_sdl_renderer("", true).empty(),
          "HW DRM render node leaves renderer auto (nullptr)");
    check(preferred_sdl_renderer("", true, true) == "software",
          "LIBGL_ALWAYS_SOFTWARE forces software renderer");
    check(preferred_sdl_renderer("opengl", false) == "opengl" &&
          preferred_sdl_renderer("software", true) == "software",
          "Explicit LSM_RENDERER override always wins");

    // Test has_hardware_drm_render_node() against synthetic sysfs directories.
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() / ("lsm-drm-test-" + std::to_string(getpid()));
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base / "renderD128/device");
        std::ofstream(base / "renderD128/device/vendor") << "0x1af4\n";
        check(!has_hardware_drm_render_node(base.string()),
              "VirtIO-only renderD128 reports no hardware DRM render node");
        fs::create_directories(base / "renderD129/device");
        std::ofstream(base / "renderD129/device/vendor") << "0x1002\n";
        check(has_hardware_drm_render_node(base.string()),
              "Adding AMD renderD129 reports hardware DRM render node");
        fs::remove_all(base, ec);
    }

    // Verify SDL3 "software" renderer supports ARGB8888 + BLEND_PREMULTIPLIED cleanly headless.
    {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
        check(SDL_Init(SDL_INIT_VIDEO), "SDL_Init(dummy) succeeds for software renderer check");
        SDL_Window* win = SDL_CreateWindow("lsm-sw-test", 32, 32, SDL_WINDOW_HIDDEN);
        check(win != nullptr, "SDL_CreateWindow succeeds");
        std::string chosen;
        SDL_Renderer* ren = create_best_renderer(win, "software", &chosen);
        check(ren != nullptr && chosen == "software",
              "create_best_renderer selects SDL3 software renderer");
        SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 32, 32);
        check(tex != nullptr, "SDL3 software renderer creates ARGB8888 streaming texture");
        check(SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE), "software renderer supports BLENDMODE_NONE");
        check(SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND), "software renderer supports BLENDMODE_BLEND");
        check(SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND_PREMULTIPLIED),
              "software renderer supports BLENDMODE_BLEND_PREMULTIPLIED");
        SDL_BlendMode bm = SDL_BLENDMODE_NONE;
        check(SDL_GetTextureBlendMode(tex, &bm) && bm == SDL_BLENDMODE_BLEND_PREMULTIPLIED,
              "BLENDMODE_BLEND_PREMULTIPLIED sticks on software texture");
        check(SDL_RenderClear(ren) && SDL_RenderTexture(ren, tex, nullptr, nullptr),
              "software renderer blits premultiplied ARGB8888 texture cleanly");
        SDL_DestroyTexture(tex);
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
    }

    // 4. Zero-EGL Wayland wl_shm CPU BGRA blit & Porter-Duff compositing invariants.
    {
        std::vector<uint8_t> src = {10, 20, 30, 255,  40, 50, 60, 255,
                                    70, 80, 90, 255,  100, 110, 120, 255};
        std::vector<uint8_t> dst(16, 0);
        blit_bgra_copy(dst.data(), 2, 2, SDL_FRect{0, 0, 2, 2}, src.data(), 2, 2);
        check(dst == src, "blit_bgra_copy 1:1 fast path copies exact BGRA pixels");

        // Premultiplied SrcOver: 50% opaque red premul (B=0, G=0, R=128, A=128) over opaque blue (B=200, G=0, R=0, A=255)
        std::vector<uint8_t> base = {200, 0, 0, 255};
        std::vector<uint8_t> over = {0, 0, 128, 128};
        composite_bgra_premul(base.data(), 1, 1, SDL_FRect{0, 0, 1, 1}, over.data(), 1, 1);
        check(base[0] == 100 && base[1] == 0 && base[2] == 128 && base[3] == 255,
              "composite_bgra_premul matches exact Porter-Duff SrcOver");

        // Straight-alpha traffic-light overlay over premultiplied base
        std::vector<uint8_t> base2 = {0, 0, 0, 255};
        const uint32_t straight_red = (128u << 24) | (255u << 16);
        composite_bgra_straight(base2.data(), 1, 1, 0, 0, &straight_red, 1, 1);
        check(base2[0] == 0 && base2[1] == 0 && base2[2] == 128 && base2[3] == 255,
              "composite_bgra_straight premultiplies straight-alpha ARGB over BGRA");
    }

    // 5. Partial wl_shm dirty-rect blit, union, and intersection helpers.
    {
        check(rects_intersect({0, 0, 10, 10}, {9, 9, 5, 5}), "overlapping rects intersect");
        check(!rects_intersect({0, 0, 10, 10}, {10, 0, 5, 5}), "touching edges do not intersect");

        const auto merged = union_dirty_rects({{-5, -5, 20, 20}}, {{2, 2, 5, 5}, {30, 30, 50, 50}}, 40, 40);
        check(merged.size() == 2 &&
              merged[0].x == 0 && merged[0].y == 0 && merged[0].w == 15 && merged[0].h == 15 &&
              merged[1].x == 30 && merged[1].y == 30 && merged[1].w == 10 && merged[1].h == 10,
              "union_dirty_rects clips to bounds and deduplicates contained rects");

        std::vector<uint8_t> src(4 * 4 * 4, 0xAA);
        std::vector<uint8_t> dst(4 * 4 * 4, 0x11);
        blit_bgra_rects(dst.data(), 4, 4, src.data(), 4, 4, {{1, 1, 2, 2}});
        bool ok_partial = true;
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                const bool inside = x >= 1 && x < 3 && y >= 1 && y < 3;
                const uint8_t want = inside ? 0xAA : 0x11;
                if (dst[(size_t(y) * 4 + x) * 4] != want) ok_partial = false;
            }
        }
        check(ok_partial, "blit_bgra_rects copies strictly the dirty rects without touching outside pixels");
    }

    // 6. Wayland wl_shm opaque-region computation: shrinks on pillarbox and clears when transparent.
    {
        std::vector<uint8_t> full_buf(size_t(945) * 1034 * 4, 255);
        const PixelRect r1 = compute_opaque_rect(true, 945, 1034, 945, 1034, SDL_FRect{0, 0, 945, 1034}, full_buf.data());
        check(r1.x == 18 && r1.y == 18 && r1.w == 909 && r1.h == 998,
              "1:1 opaque normal window sets 18px-inset opaque rect");

        std::vector<uint8_t> pbox(size_t(946) * 1034 * 4, 0);
        for (int y = 0; y < 1034; ++y)
            for (int x = 30; x < 915; ++x)
                pbox[(size_t(y) * 946 + size_t(x)) * 4 + 3] = 255;
        const PixelRect r2 = compute_opaque_rect(true, 946, 1034, 946, 1034, SDL_FRect{30, 0, 885, 1034}, pbox.data());
        check(r2.x == 48 && r2.y == 18 && r2.w == 849 && r2.h == 998,
              "pillarboxed window shrinks opaque rect strictly inside dst so sidebars stay transparent");

        std::vector<uint8_t> empty_buf(size_t(200) * 200 * 4, 0);
        const PixelRect r3 = compute_opaque_rect(true, 200, 200, 200, 200, SDL_FRect{0, 0, 200, 200}, empty_buf.data());
        check(r3.w == 0 && r3.h == 0, "transparent buffer returns empty opaque rect");

        const PixelRect r4 = compute_opaque_rect(false, 945, 1034, 945, 1034, SDL_FRect{0, 0, 945, 1034}, full_buf.data());
        check(r4.w == 0 && r4.h == 0, "popup/menu windows return empty opaque rect");
    }

    // Any see-through pixel clears the hint, not only one at the edge.
    {
        std::vector<uint8_t> hole(size_t(200) * 200 * 4, 255);
        hole[(size_t(90) * 200 + 70) * 4 + 3] = 254;
        check(compute_opaque_rect(true, 200, 200, 200, 200, SDL_FRect{0, 0, 200, 200}, hole.data()).w == 0,
              "one transparent pixel inside clears the opaque rect");
        check(rect_opaque(hole.data(), 200, 200, {0, 0, 70, 200}) && !rect_opaque(hole.data(), 200, 200, {60, 80, 20, 20}),
              "rect_opaque looks at its own rect only");
    }

    // A partial update under translucent overlays gives the same pixels as a full one.
    {
        constexpr int W = 40, H = 30;
        std::vector<uint8_t> frame(size_t(W) * H * 4);
        for (size_t i = 0; i < frame.size(); ++i) frame[i] = i % 4 == 3 ? 255 : uint8_t(i * 7);
        const std::vector<PixelRect> boxes{{2, 2, 12, 12}, {10, 10, 12, 12}, {30, 20, 8, 8}};
        const std::vector<uint8_t> glass(size_t(12) * 12 * 4, 100);   // premultiplied, alpha 100
        auto blend = [&](std::vector<uint8_t>& dst, size_t i) {
            const auto& b = boxes[i];
            composite_bgra_premul(dst.data(), W, H, SDL_FRect{float(b.x), float(b.y), float(b.w), float(b.h)},
                                  glass.data(), b.w, b.h);
        };
        std::vector<uint8_t> full = frame;
        for (size_t i = 0; i < boxes.size(); ++i) blend(full, i);
        std::vector<uint8_t> part = full;
        for (int round = 0; round < 20; ++round) {
            std::vector<PixelRect> rects{{3, 3, 2, 2}};
            const auto touched = restore_overlays(rects, boxes, W, H);
            check(touched == std::vector<size_t>({0, 1}), "a touched overlay takes the ones it overlaps along");
            blit_bgra_rects(part.data(), W, H, frame.data(), W, H, rects);
            for (size_t i : touched) blend(part, i);
        }
        check(part == full, "20 partial updates under overlays equal one full redraw");
    }

    // 7. Fullscreen & async resize race invariants.
    check(!resize_rejected_by_app(1920, 1080, 1920, 1053, 1920, 1084),
          "fullscreen height clamped by macOS menu bar (1053 vs 1080) must NOT float window");
    check(resize_rejected_by_app(945, 1034, 240, 360, 1920, 1084),
          "fixed-size app (Calculator 240x360 in 945x1034 tile) still registers as rejected");
    check(!guest_size_diverged(1920, 1080, 1920, 1053, true),
          "fullscreen 1920x1053 inside 1920x1080 is converged (menu bar clamped)");
    check(guest_size_diverged(945, 1034, 1920, 1053, false),
          "stale 1920x1053 guest inside 945x1034 restored tile triggers corrective resize");
    check(guest_size_diverged(945, 1034, 1900, 1034, false),
          "stale 1900x1034 guest inside 945x1034 tile triggers corrective resize");

    // 8. Frame HiDPI density inference: half-screen 945x1034 -> fullscreen 1900x1034 must NOT flip to 2x.
    check(infer_frame_density(1900, 1034, 945, 1034, 1.0) == 1.0,
          "1900x1034 frame against stale 945x1034 guest must keep density 1.0 (not 2.0)");
    check(infer_frame_density(1920, 1053, 945, 1034, 1.0) == 1.0,
          "1920x1053 fullscreen frame against stale 945x1034 guest must keep density 1.0");
    check(infer_frame_density(1890, 2068, 945, 1034, 1.0) == 2.0,
          "true 2x Retina frame (1890x2068 for 945x1034) infers density 2.0");
    check(infer_frame_density(945, 1034, 945, 1034, 2.0) == 1.0,
          "true 1x frame (945x1034 for 945x1034) infers density 1.0");

    // 9. Pointer routing with inline menus and sheets.
    {
        setenv("SDL_VIDEO_DRIVER", "dummy", 1);
        setenv("LSM_RENDERER", "software", 1);
        SdlPresenter p;
        std::string err;
        check(p.init(err), "presenter starts on SDL's dummy driver");
        p.attach(&st);
        GuestWindow doc{.wid=1, .pid=7, .z=0, .x=0, .y=40, .w=600, .h=400, .independent=true};
        GuestWindow bar_menu{.wid=2, .pid=7, .z=1, .x=200, .y=42, .w=100, .h=120, .parent=1, .kind=WindowKind::Menu, .independent=true};
        StreamerTestPeer::put_win(st, doc);
        PresenterTestPeer::show(p, doc);
        PresenterTestPeer::show(p, bar_menu);
        check(PresenterTestPeer::target(p, 1, 250, 20) == 2 && PresenterTestPeer::target(p, 1, 400, 20) == 1,
              "an inline menu takes the pointer, the window beside it keeps it");
        check(PresenterTestPeer::hit(p, 1, 250, 3) == SDL_HITTEST_NORMAL &&
              PresenterTestPeer::hit(p, 1, 400, 3) == SDL_HITTEST_RESIZE_TOP,
              "a menu over the window's edge is clicked, not resized");
        PresenterTestPeer::dismiss(p, 2);
        PresenterTestPeer::patch(p, 2, {5, 5, 1, 1}, 9);
        check(PresenterTestPeer::kept(p, 2, 5, 5) == 9, "a dismissed menu keeps its frame current");
        p.destroy(2);

        GuestWindow save{.wid=3, .pid=7, .z=2, .x=100, .y=100, .w=300, .h=200, .parent=1, .kind=WindowKind::Dialog, .independent=true, .modal=true};
        GuestWindow format{.wid=4, .pid=7, .z=3, .x=350, .y=200, .w=100, .h=80, .parent=3, .kind=WindowKind::Menu, .independent=true};
        GuestWindow behind{.wid=5, .pid=7, .z=1, .x=450, .y=300, .w=80, .h=80, .parent=1, .kind=WindowKind::Menu, .independent=true};
        for (const auto& g : {save, format, behind}) PresenterTestPeer::show(p, g);
        check(PresenterTestPeer::target(p, 1, 360, 170) == 4 && PresenterTestPeer::target(p, 1, 430, 170) == 4,
              "a sheet's own menu gets clicks, over the sheet and beside it");
        check(PresenterTestPeer::target(p, 1, 150, 100) == 3, "the sheet gets its own clicks");
        check(PresenterTestPeer::target(p, 1, 20, 300) == 0 && PresenterTestPeer::target(p, 1, 470, 290) == 0,
              "the window behind a sheet, and its menus, stay blocked");
    }

    // 10. Desktop crop: panels keep their title bar, strips are no parents, odd screens don't crash.
    {
        Streamer crop(out, "lsm-test", 2222, CaptureMode::DesktopCrop);
        StreamerTestPeer::list(crop, "1|7|0|0|40|900|700|B|b;2|7|0|0|715|631|25|B|b;3|7|3|300|300|80|80|B|b;4|7|8|100|100|400|300|B|b");
        check(StreamerTestPeer::win(crop, 2).embedded, "status strip is embedded");
        check(crop.hit_test(4, 200, 20) == Streamer::Hit::Chrome, "an Open panel keeps its title bar");
        StreamerTestPeer::list(crop, "1|7|0|0|40|900|700|B|b;2|7|0|0|715|631|25|B|b;3|7|3|300|300|80|80|B|b");
        check(StreamerTestPeer::win(crop, 3).parent == 1 && StreamerTestPeer::win(crop, 3).embedded,
              "a badge belongs to the browser, not to its status strip");
        StreamerTestPeer::set_screen(crop, 150, 1080);
        check(!crop.resize_floating(1, 500, 500), "a screen narrower than the smallest window resizes nothing");
    }

    // 11. Hyprland discovery: a live instance counts, but not from inside another desktop.
    {
        namespace fs = std::filesystem;
        const fs::path rt = fs::temp_directory_path() / ("lsm-hypr-" + std::to_string(getpid()));
        fs::create_directories(rt / "hypr/live");
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        const std::string path = (rt / "hypr/live/.socket2.sock").string();
        check(path.size() < sizeof(a.sun_path), "socket path fits");
        std::copy(path.begin(), path.end(), a.sun_path);
        check(fd >= 0 && bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(fd, 0) == 0, "listener");
        setenv("XDG_RUNTIME_DIR", rt.c_str(), 1);
        unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
        setenv("XDG_CURRENT_DESKTOP", "KDE", 1);
        check(hyprland_signature().empty(), "KDE does not adopt a nested Hyprland");
        setenv("XDG_CURRENT_DESKTOP", "Hyprland", 1);
        // Nobody accepts: from the second call on the queue is full and connect says EAGAIN.
        for (int i = 0; i < 4; ++i) check(hyprland_signature() == "live", "a busy instance is still alive");
        close(fd);
        unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
        check(hyprland_signature().empty(), "a dead socket is no instance");
        std::error_code ec;
        fs::remove_all(rt, ec);
    }

    std::cout << "host_invariants: all checks passed\n";
    return 0;
}
