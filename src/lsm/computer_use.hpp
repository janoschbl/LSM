#pragma once
// Computer Use: drive the macOS guest's screen and keyboard from the host (patch #1).
//
// The guest runs under QEMU, so the host reaches its screen and its input through QEMU's QMP
// socket: a screendump for what the guest shows, input-send-event for what the user does. That
// works headless, before the login screen and over macOS's own permission dialogs, which screen
// recording and accessibility APIs cannot.
#include <cstdint>
#include <string>
#include <vector>

namespace lsm::lnx {

// The guest's screen in pixels: the [display] resolution in the runtime's vm.toml, else 1920x1080.
struct ScreenSize {
    int w = 1920;
    int h = 1080;
};

// "1920x1080" -> 1920, 1080. False when the text isn't a size.
bool parse_screen_size(const std::string& text, int& w, int& h);
// The [display] resolution in a vm.toml, else 1920x1080.
ScreenSize screen_size_from_toml(const std::string& toml);
// The [display] resolution of the runtime in vm_dir, else 1920x1080.
ScreenSize screen_size_of_vm(const std::string& vm_dir);

// The PNG bytes of an RGB buffer (three bytes per pixel, top row first).
bool encode_png(const std::vector<uint8_t>& rgb, int w, int h, std::vector<uint8_t>& out);
// The same PNG written to path.
bool write_png(const std::string& path, const std::vector<uint8_t>& rgb, int w, int h);

// Runs one of lsm's Computer Use subcommands (screenshot, move, click, drag, scroll, key, type)
// and returns the exit code: 0 on success.
int computer_use_command(const std::string& cmd, const std::vector<std::string>& args);

} // namespace lsm::lnx
