// Unit tests for Linux host wl_shm presenter & Streamer invariants (no VM or display required).
#include "sdl_presenter.hpp"
#include "streamer.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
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

    std::cout << "host_invariants: all checks passed\n";
    return 0;
}
