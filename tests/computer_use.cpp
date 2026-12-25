// Computer Use: the pixel mapping, the PNG encoding and the QMP commands the
// pointer and wheel actions send.
#include "computer_use.hpp"
#include "qmp.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using lsm::lnx::QmpClient;
using lsm::lnx::abs_move_cmd;
using lsm::lnx::btn_cmd;
using lsm::lnx::drag_path;
using lsm::lnx::encode_png;
using lsm::lnx::key_event_cmd;
using lsm::lnx::parse_screen_size;
using lsm::lnx::read_ppm_size;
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

    // Writing to /dev/full fails cleanly on flush/close.
    if (std::filesystem::exists("/dev/full"))
        check(!write_png("/dev/full", rgb, w, h), "writing a PNG to /dev/full fails");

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
    check(has(btn_cmd("wheel-up", true), "wheel-up"), "scrolling up is a wheel-up");
    check(has(btn_cmd("wheel-down", true), "wheel-down"), "scrolling down is a wheel-down");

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

    const std::string ppm = "/tmp/lsm-ppm-size-" + std::to_string(getpid()) + ".ppm";
    { std::ofstream(ppm, std::ios::binary) << "P6\n640 480\n255\n"; }
    check(read_ppm_size(ppm, w, h) && w == 640 && h == 480, "read_ppm_size reads a P6 header without pixels");
    { std::ofstream(ppm, std::ios::binary) << "P3\n640 480\n255\n"; }
    check(!read_ppm_size(ppm, w, h), "read_ppm_size rejects P3");
    { std::ofstream(ppm, std::ios::binary) << "P6\n0 480\n255\n"; }
    check(!read_ppm_size(ppm, w, h), "read_ppm_size rejects zero width");
    { std::ofstream(ppm, std::ios::binary) << "P6\n640 480\n0\n"; }
    check(!read_ppm_size(ppm, w, h), "read_ppm_size rejects zero maxv");
    std::remove(ppm.c_str());
}

struct StreamCapture {
    std::ostringstream out, err;
    std::streambuf* old_out;
    std::streambuf* old_err;
    StreamCapture() : old_out(std::cout.rdbuf(out.rdbuf())), old_err(std::cerr.rdbuf(err.rdbuf())) {}
    ~StreamCapture() {
        std::cout.rdbuf(old_out);
        std::cerr.rdbuf(old_err);
    }
};

// A stand-in for QEMU's QMP socket: it refuses input command number `fail`, tracks held buttons
// and keys, serves P6 PPM screendumps, and can emulate a busy socket or custom QMP errors.
struct FakeQemu {
    int fail, srv = -1, count = 0;
    int screen_w = 1280;
    int screen_h = 800;
    bool busy = false;
    bool reject_gfx = false;
    bool mute = false;        // greets, then never answers input
    std::string error_desc;   // if non-empty, returned as QMP error desc for input & screendump
    std::atomic<int> accept_count{0};
    std::atomic<int> screendump_count{0};
    std::mutex client_mu;
    int active_client = -1;
    std::atomic<bool> stopping{false};
    std::function<void(const std::string&)> on_input;
    std::set<std::string> held;
    std::vector<std::string> log;
    std::vector<std::string> all_cmds;
    std::thread th;

    FakeQemu(const std::string& path, int fail_at, bool start = true) : fail(fail_at), path_(path) {
        if (start) listen_and_start();
    }
    void listen_and_start() {
        std::filesystem::remove(path_);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path_.c_str(), sizeof(a.sun_path) - 1);
        srv = socket(AF_UNIX, SOCK_STREAM, 0);
        check(bind(srv, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(srv, 16) == 0,
              "the fake QEMU listens");
        th = std::thread([this] { serve(); });
    }
    void stop() {   // after this the counters can be read
        if (srv < 0) return;
        stopping.store(true);
        {
            std::lock_guard<std::mutex> lk(client_mu);
            if (active_client >= 0) shutdown(active_client, SHUT_RDWR);
        }
        shutdown(srv, SHUT_RDWR);
        th.join();
        close(srv);
        srv = -1;
    }
    ~FakeQemu() {
        if (srv >= 0) stop();
    }
    void serve() {
        for (int c; (c = accept(srv, nullptr, nullptr)) >= 0; close(c)) {
            accept_count.fetch_add(1);
            {
                std::lock_guard<std::mutex> lk(client_mu);
                active_client = c;
                if (stopping.load()) shutdown(c, SHUT_RDWR);
            }
            if (busy) {
                char sink[64];
                while (!stopping.load() && read(c, sink, sizeof(sink)) > 0) {}
                std::lock_guard<std::mutex> lk(client_mu);
                active_client = -1;
                continue;
            }
            say(c, "{\"QMP\":{}}");
            std::string buf;
            char tmp[4096];
            for (ssize_t n; (n = read(c, tmp, sizeof(tmp))) > 0;) {
                buf.append(tmp, static_cast<size_t>(n));
                for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
                    if (mute && has(buf.substr(0, nl), "input-send-event")) continue;
                    std::string reply;
                    const bool ok = handle(buf.substr(0, nl), reply);
                    say(c, ok ? "{\"return\":{}}" : (reply.empty() ? "{\"error\":{}}" : reply));
                }
            }
            std::lock_guard<std::mutex> lk(client_mu);
            active_client = -1;
        }
    }
    static void say(int c, std::string line) {
        line += "\r\n";
        (void)!write(c, line.data(), line.size());
    }
    static std::string extract_filename(const std::string& line) {
        size_t pos = line.find("\"filename\":\"");
        if (pos == std::string::npos) return {};
        pos += 12;
        std::string out;
        for (; pos < line.size() && line[pos] != '"'; ++pos) {
            if (line[pos] == '\\' && pos + 1 < line.size()) ++pos;
            out.push_back(line[pos]);
        }
        return out;
    }
    static std::string make_error(const std::string& desc) {
        return "{\"error\":{\"class\":\"GenericError\",\"desc\":\"" + desc + "\"}}";
    }
    void write_dummy_ppm(const std::string& file) const {
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        f << "P6\n" << screen_w << " " << screen_h << "\n255\n";
        std::vector<uint8_t> pixels(static_cast<size_t>(screen_w) * static_cast<size_t>(screen_h) * 3, 42);
        f.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
    }
    bool handle(const std::string& line, std::string& error_reply) {
        if (has(line, "screendump")) {
            screendump_count.fetch_add(1);
            if (!error_desc.empty()) {
                error_reply = make_error(error_desc);
                return false;
            }
            if (reject_gfx && has(line, "\"device\":\"gfx\"")) {
                error_reply = make_error("Device 'gfx' not found");
                return false;
            }
            const std::string file = extract_filename(line);
            if (file.empty()) {
                error_reply = make_error("missing filename");
                return false;
            }
            write_dummy_ppm(file);
            return true;
        }
        if (!has(line, "input-send-event")) return true;
        all_cmds.push_back(line);
        if (!error_desc.empty()) {
            error_reply = make_error(error_desc);
            return false;
        }
        if (count++ == fail) return false;
        log.push_back(line);
        // Each key or button event: its "down", then its name.
        for (size_t at = 0; (at = line.find("\"down\":", at)) != std::string::npos;) {
            at += 7;
            const bool down = line.compare(at, 4, "true") == 0;
            size_t name = line.find("\"button\":\"", at), end;
            if (name != std::string::npos) name += 10;
            else name = line.find("\"data\":\"", at) + 8;
            end = line.find('"', name);
            if (down) held.insert(line.substr(name, end - name));
            else held.erase(line.substr(name, end - name));
        }
        if (on_input) on_input(line);
        return true;
    }

private:
    std::string path_;
};

// Whichever command fails, nothing stays down in the guest, and the failure is reported.
void test_release_after_errors(const std::string& sock) {
    const QmpClient q(sock);
    const std::vector<std::pair<std::string, std::function<bool()>>> actions = {
        {"click", [&] { return q.click(1, 1); }},
        {"double click", [&] { return q.double_click(1, 1); }},
        {"drag", [&] { return q.drag(1, 1, 90, 90, "left", 3); }},
        {"scroll", [&] { return q.scroll(1, 1, -6); }},
    };
    for (const auto& [name, act] : actions) {
        FakeQemu fine(sock, -1);
        check(act(), name + " works");
        fine.stop();
        check(fine.held.empty(), name + " lets go");
        for (int i = 0; i < fine.count; ++i) {
            FakeQemu vm(sock, i);
            const bool ok = act();
            vm.stop();
            const std::string what = name + ", command " + std::to_string(i) + " refused";
            check(vm.held.empty(), what + ": nothing stays down");
            // Only a release may fail and still succeed, through its second try.
            check(!ok || vm.count == fine.count + 1, what + ": reported");
            if (i == 0) check(vm.log.empty(), what + ": no click without the move");
        }
    }

    // A failed shift-down during type_text still attempts a shift-up release.
    {
        FakeQemu vm(sock, 1);   // cmd 0 clears modifiers; cmd 1 is shift down
        std::string err;
        check(!q.type_text("A", 1, 1, nullptr, &err), "type_text fails when shift-down fails");
        vm.stop();
        check(vm.held.empty(), "shift-down failure leaves nothing held");
        bool saw_shift_up = false;
        for (size_t i = 2; i < vm.all_cmds.size(); ++i)
            if (has(vm.all_cmds[i], "\"data\":\"shift\"") && has(vm.all_cmds[i], "\"down\":false"))
                saw_shift_up = true;
        check(saw_shift_up, "shift-down failure attempts shift-up release");
    }
}

// Live framebuffer screen size when --screen is omitted, even when vm.toml disagrees.
void test_live_screen_size(const std::string& sock) {
    using lsm::lnx::computer_use_command;
    FakeQemu vm(sock, -1, false);
    vm.screen_w = 640;
    vm.screen_h = 480;
    vm.listen_and_start();

    // vm.toml says 1280x800, live screendump says 640x480.
    {
        StreamCapture cap;
        check_eq(computer_use_command("click", {"700", "100"}), 2, "out-of-bounds vs live framebuffer");
        check(has(cap.err.str(), "640x480"), "bounds error reports live 640x480 size");
    }
    check_eq(vm.count, 0, "out-of-bounds live click sends zero input events");
    check_eq(vm.screendump_count.load(), 1, "omitted --screen queries live screendump");

    // In-bounds click scales against live 640x480.
    {
        StreamCapture cap;
        check_eq(computer_use_command("click", {"320", "240", "--json"}), 0, "in-bounds click vs live framebuffer");
        check(has(cap.out.str(), "\"width\":640,\"height\":480"), "click JSON reports live 640x480 size");
    }
    const std::string expected_x = "\"axis\":\"x\",\"value\":" + std::to_string(QmpClient::px_to_qmp(320, 640));
    const std::string expected_y = "\"axis\":\"y\",\"value\":" + std::to_string(QmpClient::px_to_qmp(240, 480));
    bool scaled_ok = false;
    for (const std::string& cmd : vm.log)
        if (has(cmd, expected_x) && has(cmd, expected_y)) scaled_ok = true;
    check(scaled_ok, "in-bounds click scales to live framebuffer size");
    vm.stop();

    // --screen overrides without querying screendump.
    FakeQemu override_vm(sock, -1, false);
    override_vm.screen_w = 640;
    override_vm.screen_h = 480;
    override_vm.listen_and_start();
    {
        StreamCapture cap;
        check_eq(computer_use_command("click", {"1200", "700", "--screen", "1280x800"}), 0,
                 "--screen override skips live framebuffer");
        check_eq(override_vm.screendump_count.load(), 0, "--screen override sends no screendump");
    }
    {
        StreamCapture cap;
        check_eq(computer_use_command("click", {"1280", "10", "--screen", "1280x800"}), 2,
                 "--screen override rejects out-of-bounds before QMP");
        check_eq(override_vm.screendump_count.load(), 0, "rejected --screen click sends no screendump");
    }
    override_vm.stop();

    // screendump falls back from device:"gfx" to plain screendump on QMP error.
    FakeQemu fallback_vm(sock, -1, false);
    fallback_vm.reject_gfx = true;
    fallback_vm.screen_w = 32;
    fallback_vm.screen_h = 24;
    fallback_vm.listen_and_start();
    const std::string shot = "/tmp/lsm-fallback-" + std::to_string(getpid()) + ".png";
    {
        StreamCapture cap;
        check_eq(computer_use_command("screenshot", {shot}), 0, "screenshot falls back without gfx device");
    }
    check_eq(fallback_vm.screendump_count.load(), 2, "screendump retried once without gfx device");
    std::remove(shot.c_str());
    fallback_vm.stop();
}

// Accurate error reporting for missing socket, busy socket, and QEMU error desc.
void test_error_messages(const std::string& sock) {
    using lsm::lnx::computer_use_command;
    std::filesystem::remove(sock);
    const std::string shot = "/tmp/lsm-err-" + std::to_string(getpid()) + ".png";

    {
        StreamCapture cap;
        check_eq(computer_use_command("screenshot", {shot}), 1, "missing socket screenshot fails");
        check(has(cap.err.str(), "isn't running"), "missing socket screenshot message");
    }
    {
        StreamCapture cap;
        check_eq(computer_use_command("click", {"10", "10", "--screen", "1280x800"}), 1,
                 "missing socket click fails");
        check(has(cap.err.str(), "isn't running"), "missing socket click message");
    }

    // Busy socket: accepts without sending QMP greeting.
    {
        FakeQemu busy_vm(sock, -1, false);
        busy_vm.busy = true;
        busy_vm.listen_and_start();
        {
            StreamCapture cap;
            check_eq(computer_use_command("click", {"10", "10", "--screen", "1280x800"}), 1,
                     "busy socket click fails");
            check(has(cap.err.str(), "busy"), "busy socket click reports busy");
        }
        // screendump must not retry a second timeout when connect/handshake timed out.
        const int before = busy_vm.accept_count.load();
        std::vector<uint8_t> rgb;
        int w = 0, h = 0;
        std::string err;
        const std::string tmp_ppm = "/tmp/lsm-busy-" + std::to_string(getpid()) + ".ppm";
        check(!QmpClient(sock).screendump(tmp_ppm, rgb, w, h, &err), "busy socket screendump fails");
        check(has(err, "busy"), "busy socket screendump reports busy");
        check_eq(busy_vm.accept_count.load() - before, 1, "busy socket screendump does not retry");
        std::remove(tmp_ppm.c_str());
        busy_vm.stop();
    }

    // A timeout after the greeting isn't another client's doing.
    {
        FakeQemu mute_vm(sock, -1, false);
        mute_vm.mute = true;
        mute_vm.listen_and_start();
        std::string err;
        check(!QmpClient(sock).key_events(true, {"a"}, &err), "a command without an answer fails");
        check_eq(err, std::string("The runtime didn't answer in time"), "a command without an answer isn't called busy");
        mute_vm.stop();
    }

    // QEMU QMP error reply with desc ("VM not running").
    {
        FakeQemu paused_vm(sock, -1, false);
        paused_vm.error_desc = "VM not running";
        paused_vm.listen_and_start();
        {
            StreamCapture cap;
            check_eq(computer_use_command("screenshot", {shot}), 1, "paused VM screenshot fails");
            check(has(cap.err.str(), "VM not running"), "paused VM screenshot reports QEMU desc");
            check_eq(paused_vm.screendump_count.load(), 2, "QMP error reply triggers plain screendump fallback");
        }
        {
            StreamCapture cap;
            check_eq(computer_use_command("click", {"10", "10", "--screen", "1280x800"}), 1,
                     "paused VM click fails");
            check(has(cap.err.str(), "VM not running"), "paused VM click reports QEMU desc");
        }
        paused_vm.stop();
    }

    // Unescaping JSON error desc.
    {
        FakeQemu esc_vm(sock, -1, false);
        esc_vm.error_desc = "bad \\\"arg\\\"";
        esc_vm.listen_and_start();
        std::string r, err;
        check(!QmpClient(sock).execute("{\"execute\":\"input-send-event\"}", r, 1500, &err),
              "escaped QMP error returns false");
        check_eq(err, std::string("bad \"arg\""), "escaped QMP error desc is unescaped");
        esc_vm.stop();
    }
    std::remove(shot.c_str());
}

// Ctrl+C (SIGINT) during type interrupts promptly and releases active key and Shift.
void test_type_sigint(const std::string& sock) {
    using lsm::lnx::computer_use_command;
    FakeQemu vm(sock, -1, false);
    std::atomic<bool> fired{false};
    vm.on_input = [&](const std::string& line) {
        if (!fired.load() && has(line, "\"data\":\"c\"") && has(line, "\"down\":true")) {
            fired.store(true);
            kill(getpid(), SIGINT);
        }
    };
    vm.listen_and_start();
    StreamCapture cap;
    std::signal(SIGINT, SIG_DFL);   // a background shell may have it ignored
    const int rc = computer_use_command("type", {"ABCDEFGHIJKL"});
    vm.stop();
    check(fired.load(), "SIGINT fired mid-type while shift and key were held");
    check_eq(rc, 130, "SIGINT during type returns 130");
    check(has(cap.err.str(), "interrupted"), "SIGINT during type reports interrupted");
    check(vm.held.empty(), "SIGINT during type leaves Shift and active key released");
    bool typed_last = false;
    for (const std::string& cmd : vm.log)
        if (has(cmd, "\"data\":\"l\"")) typed_last = true;
    check(!typed_last, "SIGINT during type stops before finishing text");

    // An ignored signal stays ignored, as under nohup.
    FakeQemu ignoring(sock, -1, false);
    ignoring.on_input = [](const std::string&) { kill(getpid(), SIGHUP); };
    ignoring.listen_and_start();
    const auto before = std::signal(SIGHUP, SIG_IGN);
    check_eq(computer_use_command("type", {"Ab"}), 0, "an ignored SIGHUP doesn't interrupt type");
    std::signal(SIGHUP, before);
    ignoring.stop();
}

// Parallel screenshot processes each use their own per-PID temp file cleanly.
void test_parallel_screenshots(const std::string& sock, const std::filesystem::path& tmp) {
    FakeQemu vm(sock, -1, false);
    vm.screen_w = 16;
    vm.screen_h = 12;
    vm.listen_and_start();
    std::vector<pid_t> pids;
    std::vector<std::string> shots;
    for (int i = 0; i < 3; ++i) {
        const std::string out = (tmp / ("par-" + std::to_string(i) + ".png")).string();
        shots.push_back(out);
        const pid_t pid = fork();
        check(pid >= 0, "fork for parallel screenshot succeeded");
        if (pid == 0) {
            const int rc = lsm::lnx::computer_use_command("screenshot", {out});
            _exit(rc);
        }
        pids.push_back(pid);
    }
    for (size_t i = 0; i < pids.size(); ++i) {
        int status = 0;
        waitpid(pids[i], &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "parallel screenshot child succeeded");
        const std::vector<uint8_t> data = read_file_bytes(shots[i]);
        check(starts_with(data, "\x89PNG\r\n\x1a\n", 8), "parallel screenshot wrote valid PNG");
        check_eq(be32(data, 16), 16, "parallel screenshot PNG width");
        check_eq(be32(data, 20), 12, "parallel screenshot PNG height");
        std::remove(shots[i].c_str());
    }
    vm.stop();
}

// What the commands refuse before anything reaches the guest.
void test_arguments(const std::string& sock) {
    using lsm::lnx::computer_use_command;
    FakeQemu vm(sock, -1);
    StreamCapture cap;
    check_eq(computer_use_command("click", {"1280", "10"}), 2, "a click right of the screen");
    check_eq(computer_use_command("click", {"10", "-1"}), 2, "a click above the screen");
    check_eq(computer_use_command("drag", {"1", "1", "10", "800"}), 2, "a drag that leaves the screen");
    check_eq(computer_use_command("scroll", {"1", "1", "-2147483648"}), 2, "a scroll without end");
    check_eq(computer_use_command("key", {"a\"b"}), 2, "a key that isn't a key name");
    check_eq(computer_use_command("type", {"a\u00fcb"}), 2, "text with a character no key has");
    check_eq(computer_use_command("type", {"--nope"}), 2, "an unknown option");
    check_eq(vm.count, 0, "refused arguments send no input");
    check_eq(computer_use_command("click", {"1279", "799"}), 0, "a click in the last pixel");
    check_eq(computer_use_command("type", {"--", "--a"}), 0, "text that starts with --");
    vm.stop();
}

} // namespace

int main() {
    // The commands look the VM up through these: never a real one.
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / ("lsm-cu-" + std::to_string(getpid()));
    for (const char* var : {"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR"}) setenv(var, tmp.c_str(), 1);
    for (const char* var : {"LSM_ROOT", "WSM_ROOT", "LSM_VM_DIR", "WSM_VM_DIR"}) unsetenv(var);
    const std::filesystem::path vm = tmp / "reims-ctl/vms/lsm-default";
    std::filesystem::create_directories(vm);
    std::ofstream(vm / "vm.toml") << "[display]\nresolution = \"1280x800\"\n";
    const std::string sock = (vm / "qmp.sock").string();
    test_release_after_errors(sock);
    test_live_screen_size(sock);
    test_error_messages(sock);
    test_type_sigint(sock);
    test_parallel_screenshots(sock, tmp);
    test_arguments(sock);
    std::filesystem::remove_all(tmp);

    test_px_to_qmp();
    test_png();
    test_qmp_commands();
    test_screen_size();

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("computer_use: all checks passed (pixel mapping, PNG encoding, QMP commands, screen size, release after errors, live screen size, error messages, SIGINT type, parallel screenshots, arguments)");
    return 0;
}
