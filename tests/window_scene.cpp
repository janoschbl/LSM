#include "window_scene.hpp"

#include <cstdlib>
#include <iostream>

using namespace lsm::lnx;

static void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

int main() {
    const GuestWindow chess{.wid=303, .pid=3547, .x=1408, .y=552, .w=500, .h=532,
                            .independent=true};
    const GuestWindow sheet{.wid=310, .pid=3547, .x=1463, .y=652, .w=390, .h=332,
                            .parent=303, .kind=WindowKind::Dialog, .independent=true, .modal=true};
    check(show_inline(sheet, chess, true) && !show_inline(sheet, chess, false),
          "The Chess save sheet is inline by default and has a separate window with the setting off");
    GuestWindow finder{.wid=311, .pid=100, .x=1463, .y=652, .w=390, .h=332, .independent=true};
    check(!show_inline(finder, chess, true), "A Finder window stays independent even if it overlaps Chess");
    finder.parent = chess.wid;
    finder.kind = WindowKind::Dialog;
    finder.modal = true;
    check(!show_inline(finder, chess, true), "An unrelated process cannot attach a sheet to Chess");
    const InlineRect chess_rect{0, 0, double(chess.w), double(chess.h)};
    const auto placed = inline_bounds(chess, chess, chess_rect, sheet);
    double x = 110, y = 400;
    check(placed.to_local(sheet, x, y) && x == 55 && y == 300,
          "A click on Delete maps from Chess to the save sheet's own coordinates");
    x = 20; y = 40;
    check(!placed.to_local(sheet, x, y), "A click behind the sheet cannot reach the dialog");
    GuestWindow expanded = sheet;
    expanded.h = 800;
    const auto fitted = inline_bounds(chess, chess, chess_rect, expanded);
    x = fitted.x + fitted.w / 2; y = fitted.y + fitted.h * 0.9;
    check(fitted.y == 0 && fitted.h <= chess.h && fitted.to_local(expanded, x, y) && x == 195 && y > 719 && y < 721,
          "An expanded sheet fits inside the app and still maps clicks to guest coordinates");

    // Guest bounds from the reported Safari + address suggestion duplicate.
    const GuestWindow safari{.wid=51, .pid=1458, .z=0, .x=298, .y=88, .w=1324, .h=940,
                             .bundle="com.apple.Safari"};
    GuestWindow suggestion{.wid=73, .pid=1458, .z=3, .x=611, .y=140, .w=699, .h=373,
                           .bundle=safari.bundle};
    attach_popup(suggestion, safari);
    check(suggestion.parent == safari.wid && !suggestion.presented() && !suggestion.normal(),
          "Safari suggestions should be drawn once in the parent");
    check(!covers_window(suggestion, safari), "Safari suggestions must stay visible inside Safari");

    // A real, smaller Safari window inside the first must still get its own surface.
    GuestWindow browser{.wid=52, .pid=1458, .z=1, .x=400, .y=270, .w=850, .h=570,
                        .bundle=safari.bundle};
    attach_popup(browser, safari);
    check(browser.normal() && browser.presented() && covers_window(browser, safari),
          "An overlapping window from the same app is independent and masks the covered pixels");
    check(covers_window(suggestion, browser), "Safari's inline popup must not leak into another window");
    check(!covers_window(safari, browser), "A window behind must not mask a window in front");

    GuestWindow menu{.wid=74, .pid=1458, .layer=101, .z=4, .x=1530, .y=110, .w=300, .h=220};
    attach_popup(menu, safari);
    check(menu.parent == safari.wid && menu.presented() && covers_window(menu, safari),
          "A menu that extends outside Safari must be presented separately and not copied into Safari");

    GuestWindow notification{.wid=75, .pid=1590, .layer=25, .z=5, .x=1500, .y=100,
                             .w=360, .h=100, .system_overlay=true};
    check(!notification.presented() && covers_window(notification, safari),
          "A notification must be masked without creating a Linux window");
    check(blocks_click(notification, safari, 1550, 130) && !blocks_click(notification, safari, 1499, 130),
          "Clicks must not land on a hidden system notification");

    const auto lights = parse_buttons("9,9,14,16,1/29,9,14,16,1/49,9,14,16,0");
    check(lights.size() == 3 && lights[0].x == 9 && lights[1].x == 29 && lights[2].h == 16 &&
          lights[0].enabled && !lights[2].enabled, "Three traffic lights parse, with a disabled zoom button");
    check(parse_buttons("").empty() && parse_buttons("9,9,14,16,1/29,9,14,16,1").empty() &&
          parse_buttons("9,9,14,16,1/29,9,14,16,1/49,9,14,16,1/69,9,14,16,1").empty(),
          "Anything but three buttons gives none");
    check(parse_buttons("9,9,0,16,1/29,9,14,16,1/49,9,14,16,1").empty() &&
          parse_buttons("9,9,14,16,2/29,9,14,16,1/49,9,14,16,1").empty() &&
          parse_buttons("a,9,14,16,1/29,9,14,16,1/49,9,14,16,1").empty(), "Malformed buttons give none");

    // Chromium/Electron link-hover status strip (layer 0, 631x25) & Caps Lock badge (layer 3, 84x77)
    const GuestWindow chromium{.wid=67, .pid=1919, .z=0, .x=10, .y=40, .w=1900, .h=1034,
                               .bundle="org.chromium.Chromium"};
    GuestWindow status_strip{.wid=76, .pid=1919, .layer=0, .z=1, .x=32, .y=1043, .w=631, .h=25,
                             .bundle=chromium.bundle};
    attach_popup(status_strip, chromium);
    check(status_strip.parent == chromium.wid && status_strip.embedded && !status_strip.presented(),
          "Chromium link-hover status strip embeds inside parent window instead of spawning a floating window");
    check(!covers_window(status_strip, chromium), "Embedded status strip must not mask parent pixels");

    GuestWindow caps_badge{.wid=50, .pid=1919, .layer=3, .z=2, .x=230, .y=357, .w=84, .h=77,
                           .bundle=chromium.bundle};
    attach_popup(caps_badge, chromium);
    check(caps_badge.parent == chromium.wid && caps_badge.embedded && !caps_badge.presented(),
          "macOS layer-3 Caps Lock badge embeds inside parent window without white popup box");
    check(!covers_window(caps_badge, chromium), "Embedded Caps Lock badge must not be filled with #ECECEC");

    GuestWindow chromium_win2{.wid=99, .pid=1919, .layer=0, .z=3, .x=100, .y=100, .w=900, .h=650,
                              .bundle=chromium.bundle};
    attach_popup(chromium_win2, chromium);
    check(chromium_win2.normal() && chromium_win2.presented() && !chromium_win2.embedded,
          "A real second browser window stays independent");

    // Chromium/Electron in-bounds menu and nested submenu composite inline inside the root window.
    const GuestWindow browser_ind{.wid=67, .pid=1919, .z=0, .x=0, .y=31, .w=945, .h=1034, .independent=true};
    const GuestWindow profiles_menu{.wid=1232, .pid=1919, .z=1, .x=6, .y=557, .w=240, .h=469,
                                    .parent=67, .kind=WindowKind::Menu, .independent=true};
    const GuestWindow bookmarks_sub{.wid=1233, .pid=1919, .z=2, .x=248, .y=726, .w=300, .h=72,
                                    .parent=1232, .kind=WindowKind::Menu, .independent=true};
    const GuestWindow overflow_menu{.wid=1234, .pid=1919, .z=3, .x=850, .y=557, .w=240, .h=469,
                                    .parent=67, .kind=WindowKind::Menu, .independent=true};
    check(show_inline(profiles_menu, browser_ind, true, &browser_ind),
          "In-bounds profile menu composites inline inside its parent window");
    check(show_inline(bookmarks_sub, profiles_menu, true, &browser_ind),
          "In-bounds nested Bookmarks submenu composites inline inside the root window");
    check(!show_inline(overflow_menu, browser_ind, true, &browser_ind),
          "A menu extending past the parent window falls back to a Wayland popup");

    // Inline menu and nested submenu bounds map clicks in the top 52px accurately to menu-local coords.
    const InlineRect browser_rect{0, 0, double(browser_ind.w), double(browser_ind.h)};
    const auto menu_rect = inline_bounds(browser_ind, browser_ind, browser_rect, profiles_menu);
    const auto sub_rect = inline_bounds(browser_ind, profiles_menu, menu_rect, bookmarks_sub);
    double mx = sub_rect.x + 49, my = sub_rect.y + 26;
    check(sub_rect.to_local(bookmarks_sub, mx, my) && mx == 49 && my == 26,
          "Top 52px of a 300x72 nested Bookmarks submenu maps accurately to submenu coordinates");

    // Layer-0 menus, submenus, modal sheets, and suggestions are never normal() toplevel windows.
    check(browser_ind.normal(), "Primary browser window is normal()");
    check(!profiles_menu.normal() && !bookmarks_sub.normal() && !sheet.normal(),
          "Layer-0 menus, submenus, and sheets must not satisfy normal()");
    const GuestWindow suggestion_ind{.wid=1279, .pid=1919, .layer=0, .z=4, .x=11, .y=42, .w=66, .h=20,
                                     .parent=67, .kind=WindowKind::Suggestion, .independent=true};
    check(!suggestion_ind.normal() && !show_inline(suggestion_ind, browser_ind, true, &browser_ind),
          "Suggestion overlays are non-normal and not inlined");
}
