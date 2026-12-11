// Computer Use: the pixel mapping, the PNG encoding and the QMP commands the
// pointer and wheel actions send.
#include "computer_use.hpp"
#include "qmp.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using lsm::lnx::QmpClient;
using lsm::lnx::abs_move_cmd;
using lsm::lnx::btn_cmd;
using lsm::lnx::drag_path;
using lsm::lnx::encode_png;
using lsm::lnx::key_event_cmd;
using lsm::lnx::parse_screen_size;
using lsm::lnx::screen_size_from_toml;
using lsm::lnx::wheel_cmd;
using lsm::lnx::write_png;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

void check_eq(long long got, long long want, const std::string& what) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s\n  got:  %lld\n  want: %lld\n", what.c_str(), got, want);
        ++failures;
    }
}

void check_eq(const std::string& got, const std::string& want, const std::string& what) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s\n  got:  %s\n  want: %s\n", what.c_str(), got.c_str(), want.c_str());
        ++failures;
    }
}

bool has(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

uint32_t be32(const std::vector<uint8_t>& b, size_t at) {
    if (at + 4 > b.size()) return 0;
    return (static_cast<uint32_t>(b[at]) << 24) | (static_cast<uint32_t>(b[at + 1]) << 16) |
           (static_cast<uint32_t>(b[at + 2]) << 8) | static_cast<uint32_t>(b[at + 3]);
}

bool starts_with(const std::vector<uint8_t>& b, const char* magic, size_t n) {
    if (b.size() < n) return false;
    return std::memcmp(b.data(), magic, n) == 0;
}

std::vector<uint8_t> read_file_bytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// The pixel mapping: QEMU's absolute axes run from 0 to 32767 over the guest's screen.
void test_px_to_qmp() {
    check_eq(QmpClient::px_to_qmp(0, 1920), 0, "the left edge is 0");
    check_eq(QmpClient::px_to_qmp(1919, 1920), 32767, "the right edge is 32767");
    check_eq(QmpClient::px_to_qmp(1, 1920), 17, "one pixel in");
    check_eq(QmpClient::px_to_qmp(959, 1920), 16375, "just left of the middle");
    check_eq(QmpClient::px_to_qmp(960, 1920), 16392, "just right of the middle");
    check_eq(QmpClient::px_to_qmp(1918, 1920), 32750, "one pixel before the right edge");
    check_eq(QmpClient::px_to_qmp(1920, 1920), 32767, "past the right edge stays 32767");
    check_eq(QmpClient::px_to_qmp(-10, 1920), 0, "before the left edge stays 0");
    check_eq(QmpClient::px_to_qmp(5000, 1920), 32767, "far past the right edge stays 32767");
    check_eq(QmpClient::px_to_qmp(0, 800), 0, "another screen starts at 0");
    check_eq(QmpClient::px_to_qmp(799, 800), 32767, "another screen ends at 32767");
    check_eq(QmpClient::px_to_qmp(400, 800), 16404, "the middle of another screen");
    check_eq(QmpClient::px_to_qmp(0, 1), 0, "a one pixel wide screen");
    check_eq(QmpClient::px_to_qmp(0, 0), 0, "a screen of no size");
}

// The PNG bytes: a signature, an IHDR with the size, and the image data.
void test_png() {
    const int w = 3, h = 2;
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
    for (size_t i = 0; i < rgb.size(); ++i) rgb[i] = static_cast<uint8_t>(i * 37);
    std::vector<uint8_t> png;
    check(encode_png(rgb, w, h, png), "the screenshot encodes as PNG");
    check(!png.empty(), "the PNG has bytes");
    check(starts_with(png, "\x89PNG\r\n\x1a\n", 8), "the PNG starts with its signature");
    check(png.size() > 33, "the PNG holds more than its header");
    check_eq(std::string(png.begin() + 12, png.begin() + 16), std::string("IHDR"), "the first chunk is IHDR");
    check_eq(be32(png, 16), w, "the PNG header holds the width");
    check_eq(be32(png, 20), h, "the PNG header holds the height");
    check_eq(png[24], 8, "the PNG header holds the bit depth");
    check(png[25] == 2 || png[25] == 6, "the PNG header holds the colour type (truecolour or RGBA)");
    bool idat = false, iend = false;
    for (size_t i = 0; i + 4 <= png.size(); ++i) {
        const std::string name(png.begin() + i, png.begin() + i + 4);
        if (name == "IDAT") idat = true;
        if (name == "IEND") iend = true;
    }
    check(idat, "the PNG holds image data");
    check(iend, "the PNG ends with IEND");
    check(starts_with(png, "\x89PNG\r\n\x1a\n", 8), "the PNG keeps its signature");

    // The same PNG written to a file.
    const std::string path = "/tmp/lsm-computer-use-test-" + std::to_string(getpid()) + ".png";
    check(write_png(path, rgb, w, h), "the PNG is written to a file");
    const std::vector<uint8_t> on_disk = read_file_bytes(path);
    check(on_disk == png, "the file holds the same PNG");
    std::remove(path.c_str());

    // A buffer that isn't a picture is refused.
    const std::vector<uint8_t> empty;
    std::vector<uint8_t> none;
    check(!encode_png(empty, w, h, none), "an empty buffer is refused");
    check(none.empty(), "a refused encoding leaves no bytes");
    check(!encode_png(rgb, 0, h, none), "a picture of no width is refused");
    check(!encode_png(rgb, w, 0, none), "a picture of no height is refused");
    check(!encode_png(rgb, w + 1, h, none), "a picture bigger than its buffer is refused");
}

// The QMP commands the pointer and wheel actions send.
void test_qmp_commands() {
    const std::string move = abs_move_cmd(100, 200);
    check(has(move, "input-send-event"), "a move is an input-send-event");
    check(has(move, "\"axis\":\"x\",\"value\":100"), "the move carries the x value");
    check(has(move, "\"axis\":\"y\",\"value\":200"), "the move carries the y value");

    const std::string down = btn_cmd("left", true);
    const std::string up = btn_cmd("left", false);
    check(has(down, "\"down\":true"), "a press goes down");
    check(has(down, "\"button\":\"left\""), "the press names the button");
    check(has(up, "\"down\":false"), "a release goes up");
    check(has(btn_cmd("right", true), "\"button\":\"right\""), "the right button is named");

    check(has(wheel_cmd(true), "wheel-up"), "scrolling up is a wheel-up");
    check(has(wheel_cmd(false), "wheel-down"), "scrolling down is a wheel-down");
    check(has(wheel_cmd(true), "\"down\":true"), "a wheel step goes down");

    // A drag walks from its start to its end in steps.
    const std::vector<std::pair<int, int>> path = drag_path(0, 0, 100, 100, 4);
    check_eq(static_cast<long long>(path.size()), 5, "a drag in four steps has five positions");
    if (path.size() == 5) {
        check_eq(path.front().first, 0, "the drag starts at x");
        check_eq(path.front().second, 0, "the drag starts at y");
        check_eq(path.back().first, 100, "the drag ends at x");
        check_eq(path.back().second, 100, "the drag ends at y");
        check_eq(path[2].first, 50, "the drag passes the middle");
    }
    check_eq(static_cast<long long>(drag_path(0, 0, 10, 10, 0).size()), 2, "a drag always moves");
    const std::vector<std::pair<int, int>> back = drag_path(100, 100, 0, 0, 2);
    check_eq(back.size(), 3, "a drag backwards has the same positions");
    if (back.size() == 3) check_eq(back[1].first, 50, "a drag backwards halves");

    // The keys the CLI presses go out as QMP key events.
    const std::string key = key_event_cmd({{"ret", true}});
    check(has(key, "\"type\":\"key\""), "a key is a key event");
    check(has(key, "\"down\":true"), "a key press goes down");
    check(has(key, "\"ret\""), "the key names its qcode");
    check(has(key_event_cmd({{"ret", false}}), "\"down\":false"), "a key release goes up");
}

// The screen size the pointer actions map pixels against.
void test_screen_size() {
    int w = 0, h = 0;
    check(parse_screen_size("1920x1080", w, h) && w == 1920 && h == 1080, "a size parses");
    check(parse_screen_size("800X600", w, h) && w == 800 && h == 600, "a size parses with a capital X");
    check(!parse_screen_size("1920", w, h), "a size needs both numbers");
    check(!parse_screen_size("axb", w, h), "letters aren't a size");
    check(!parse_screen_size("0x0", w, h), "a size of no pixels isn't a size");

    const std::string toml =
        "name = \"lsm-default\"\n"
        "cpus = 6\n"
        "\n"
        "[display]\n"
        "resolution = \"1280x800\"\n"
        "borderless = false\n"
        "\n"
        "[network]\n"
        "enabled = true\n";
    const lsm::lnx::ScreenSize s = screen_size_from_toml(toml);
    check_eq(s.w, 1280, "the display resolution's width");
    check_eq(s.h, 800, "the display resolution's height");
    const lsm::lnx::ScreenSize none = screen_size_from_toml("name = \"lsm-default\"\n");
    check_eq(none.w, 1920, "without a resolution the width is 1920");
    check_eq(none.h, 1080, "without a resolution the height is 1080");
}

} // namespace

int main() {
    test_px_to_qmp();
    test_png();
    test_qmp_commands();
    test_screen_size();

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("computer_use: all checks passed (pixel mapping, PNG encoding, QMP commands, screen size)");
    return 0;
}
