// Unit tests for direct CGEventPost input, smooth scroll, cursor shape sync, and PNG clipboard helpers.
#include "qmp.hpp"
#include "sdl_presenter.hpp"
#include "streamer.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace lsm::lnx;

void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

} // namespace

int main() {
    // 1. scancode_to_qcode() mappings including LANG1/LANG2 and F13..F24.
    check(std::string(scancode_to_qcode(SDL_SCANCODE_LANG1)) == "caps_lock",
          "LANG1 maps to caps_lock");
    check(std::string(scancode_to_qcode(SDL_SCANCODE_LANG2)) == "lang2",
          "LANG2 maps to lang2");
    check(std::string(scancode_to_qcode(SDL_SCANCODE_LCTRL)) == "meta_l",
          "LCTRL maps to macOS Command (meta_l)");
    check(std::string(scancode_to_qcode(SDL_SCANCODE_LGUI)) == "ctrl",
          "LGUI maps to macOS Control (ctrl)");
    for (int i = 0; i < 12; ++i) {
        const auto sc = static_cast<SDL_Scancode>(SDL_SCANCODE_F13 + i);
        const char* q = scancode_to_qcode(sc);
        const std::string want = "f" + std::to_string(13 + i);
        check(q && want == q, "F13..F24 map to f13..f24");
    }

    // 2. Wheel batching via input_commands() never puts wheel down+up in the same QMP command.
    std::vector<std::string> batch;
    batch.push_back("M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":100}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":200}}");
    for (int i = 0; i < 5; ++i) {
        batch.push_back("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"wheel-down\"}}");
        batch.push_back("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"wheel-down\"}}");
    }
    const auto cmds = input_commands(batch);
    check(cmds.size() == 10, "5 wheel ticks produce 10 separate QMP input-send-event commands");
    for (const auto& cmd : cmds) {
        const auto first = cmd.find("wheel-down");
        check(first != std::string::npos && cmd.find("wheel-down", first + 1) == std::string::npos,
              "No QMP command may contain two events for the same wheel button");
    }

    // 3. Smooth scroll pixel-delta conversion (scale 36 px/tick, clamp +/-1200, non-zero rounding).
    check(scroll_delta_px(0.0) == 0, "scroll_delta_px(0) == 0");
    check(scroll_delta_px(std::numeric_limits<double>::quiet_NaN()) == 0, "scroll_delta_px(NaN) == 0");
    check(scroll_delta_px(std::numeric_limits<double>::infinity()) == 0, "scroll_delta_px(Inf) == 0");
    check(scroll_delta_px(1.0) == 36 && scroll_delta_px(-1.0) == -36, "scroll_delta_px(+/-1) == +/-36");
    check(scroll_delta_px(0.25) == 9 && scroll_delta_px(-0.25) == -9, "scroll_delta_px(+/-0.25) == +/-9");
    check(scroll_delta_px(0.005) == 1 && scroll_delta_px(-0.005) == -1,
          "scroll_delta_px rounds tiny non-zero trackpad deltas to +/-1");
    check(scroll_delta_px(100.0) == 1200 && scroll_delta_px(-100.0) == -1200,
          "scroll_delta_px clamps extreme flings to +/-1200");

    // 4. CGEventPost INPUT 1 wire protocol, key-repeat, and QMP fallback classification.
    check(format_guest_scroll(67, 120, 340, -18, 36) == "scroll 67 120 340 -18 36",
          "format_guest_scroll wire syntax");
    check(format_guest_button(67, 120, 340, 0, true) == "btn 67 120 340 0 1" &&
          format_guest_button(67, 120, 340, 2, false) == "btn 67 120 340 2 0",
          "format_guest_button wire syntax");
    check(format_guest_move(67, 120, 340) == "move 67 120 340",
          "format_guest_move wire syntax");
    check(format_guest_key(67, "a", true) == "evkey 67 a 1" &&
          format_guest_key(67, "meta_l", false) == "evkey 67 meta_l 0",
          "format_guest_key wire syntax");
    check(format_guest_key(67, "backspace", true, true) == "evkey 67 backspace 1 1",
          "key-repeat appends 4th token 1 on down+repeat");
    check(format_guest_key(67, "backspace", false, true) == "evkey 67 backspace 0",
          "key-up never appends repeat token");
    check(should_use_guest_key("a", true, 2), "normal keys use guest CGEventPost on protocol 2");
    check(!should_use_guest_key("caps_lock", true, 2),
          "caps_lock must bypass guest CGEventPost so QMP HID handles Caps Lock");
    check(!should_use_guest_key("a", true, 1) && !should_use_guest_key("a", false, 2),
          "guest CGEventPost disabled on protocol < 2 or when unsupported");
    check(classify_guest_key_reply("OK") == GuestReplyAction::Done &&
          classify_guest_key_reply("SEC") == GuestReplyAction::FallbackQmp &&
          classify_guest_key_reply("") == GuestReplyAction::FallbackQmp &&
          classify_guest_key_reply("NO") == GuestReplyAction::Reject,
          "classify_guest_key_reply routes SEC/empty to QMP and NO to Reject");
    check(classify_guest_pointer_reply("OK") == GuestReplyAction::Done &&
          classify_guest_pointer_reply("SEC") == GuestReplyAction::FallbackQmp &&
          classify_guest_pointer_reply("NO") == GuestReplyAction::FallbackQmp &&
          classify_guest_pointer_reply("") == GuestReplyAction::FallbackQmp,
          "classify_guest_pointer_reply falls back to QMP on SEC/NO/empty");
    check(classify_guest_key_reply("LOST") == GuestReplyAction::Reject &&
          classify_guest_pointer_reply("LOST") == GuestReplyAction::Reject,
          "input the guest may still act on is not sent again over QMP");

    // 5. Cursor shape mapping & clipboard PNG header parsing.
    check(cursor_shape_to_sdl("arrow") == SDL_SYSTEM_CURSOR_DEFAULT &&
          cursor_shape_to_sdl("ibeam") == SDL_SYSTEM_CURSOR_TEXT &&
          cursor_shape_to_sdl("pointer") == SDL_SYSTEM_CURSOR_POINTER &&
          cursor_shape_to_sdl("ew") == SDL_SYSTEM_CURSOR_EW_RESIZE &&
          cursor_shape_to_sdl("ns") == SDL_SYSTEM_CURSOR_NS_RESIZE &&
          cursor_shape_to_sdl("nwse") == SDL_SYSTEM_CURSOR_NWSE_RESIZE &&
          cursor_shape_to_sdl("nesw") == SDL_SYSTEM_CURSOR_NESW_RESIZE &&
          cursor_shape_to_sdl("crosshair") == SDL_SYSTEM_CURSOR_CROSSHAIR &&
          cursor_shape_to_sdl("not-allowed") == SDL_SYSTEM_CURSOR_NOT_ALLOWED &&
          cursor_shape_to_sdl("grab") == SDL_SYSTEM_CURSOR_MOVE &&
          cursor_shape_to_sdl("unknown") == SDL_SYSTEM_CURSOR_DEFAULT,
          "cursor_shape_to_sdl maps all 10 macOS cursor shapes cleanly");

    size_t sz = 0;
    check(parse_clipboard_image_header("CI 4096", sz) && sz == 4096,
          "parse_clipboard_image_header parses valid CI header");
    check(!parse_clipboard_image_header("CI 0", sz) &&
          !parse_clipboard_image_header("CI 20000000", sz) &&
          !parse_clipboard_image_header("CI 100 extra", sz) &&
          !parse_clipboard_image_header("C 100", sz),
          "parse_clipboard_image_header rejects zero, >16MiB, or malformed headers");

    std::cout << "direct_input_clipboard: all checks passed\n";
    return 0;
}
