// Computer Use: the CLI half of driving the macOS guest from the host.
//
// What the guest shows comes from a QMP screendump; what the user does goes out as QMP
// input-send-event. The PNG encoding is SDL3's, which LSM already links: no new dependency.
#include "computer_use.hpp"

#include "library.hpp"
#include "qmp.hpp"
#include "util.hpp"

#include <SDL3/SDL.h>

#include <csignal>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace lsm::lnx {

namespace {

// The most lines one scroll takes: it holds the QMP socket while it runs.
constexpr int kMaxScroll = 300;

// The buttons the guest's pointer has.
const char* kButtons[] = {"left", "right", "middle"};

bool known_button(const std::string& b) {
    for (const char* k : kButtons)
        if (b == k) return true;
    return false;
}

bool parse_int(const std::string& s, int& out) {
    if (s.empty()) return false;
    try {
        size_t at = 0;
        const int v = std::stoi(s, &at);
        if (at != s.size()) return false;
        out = v;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

// The options every Computer Use subcommand takes.
struct Options {
    std::vector<std::string> pos;   // the arguments that aren't options
    bool json = false;              // --json: machine-readable output
    bool twice = false;             // --double: a double click
    std::string button = "left";    // --button left|right|middle
    int screen_w = 0;               // --screen WxH
    int screen_h = 0;
    bool have_screen = false;
};

bool parse_options(const std::vector<std::string>& args, Options& o, std::string& err) {
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        std::string v;
        if (a == "--") {   // the rest is text, e.g. lsm type -- --version
            o.pos.insert(o.pos.end(), args.begin() + static_cast<std::ptrdiff_t>(i) + 1, args.end());
            break;
        }
        const bool flag_value = a.rfind("--", 0) == 0 && a.find('=') != std::string::npos;
        if (flag_value) v = a.substr(a.find('=') + 1);
        if (a == "--json") { o.json = true; continue; }
        if (a == "--double") { o.twice = true; continue; }
        if (a == "--button" || a.rfind("--button=", 0) == 0) {
            if (a == "--button") {
                if (i + 1 >= args.size()) { err = "--button needs a button name"; return false; }
                v = args[++i];
            }
            o.button = v;
            continue;
        }
        if (a == "--screen" || a.rfind("--screen=", 0) == 0) {
            if (a == "--screen") {
                if (i + 1 >= args.size()) { err = "--screen needs a size, e.g. 1920x1080"; return false; }
                v = args[++i];
            }
            if (!parse_screen_size(v, o.screen_w, o.screen_h)) {
                err = "--screen needs a size like 1920x1080";
                return false;
            }
            o.have_screen = true;
            continue;
        }
        if (a.rfind("--", 0) == 0) { err = "unknown option: " + a; return false; }
        o.pos.push_back(a);
    }
    if (!known_button(o.button)) {
        err = "unknown button: " + o.button + " (left, right or middle)";
        return false;
    }
    return true;
}

// A failure goes to stderr, and to stdout as JSON when the caller asked for it.
void report_error(const Options& o, const std::string& err) {
    std::cerr << err << "\n";
    if (o.json) std::cout << "{\"ok\":false,\"error\":\"" << json_escape(err) << "\"}\n";
}

std::string format_qmp_error(const std::string& fallback, const std::string& detail) {
    if (detail.empty()) return fallback;
    if (detail.rfind("The ", 0) == 0) return detail;
    return fallback + ": " + detail;
}

bool ensure_awake_for_qmp(const std::string& sock, std::string& err) {
    // Notify any active session first so it both resumes a paused VM and resets its idle timer.
    // Remember a non-ok reply rather than failing immediately: an older session that doesn't know
    // "wake" (v0.1.0-alpha.18 and earlier) or closes without replying must not block commands when
    // the VM is already running.
    std::string reply;
    std::string session_err;
    if (session_request("wake", reply, 3000) && reply != "ok" && reply != "error unknown request")
        session_err = reply.empty() ? "The paused runtime could not be resumed" : reply;
    reply.clear();
    std::string qmp_err;
    if (!QmpClient(sock).execute(R"({"execute":"query-status"})", reply, 1500, &qmp_err)) {
        err = qmp_err;
        return false;
    }
    if (qmp_status_is_paused(reply)) {
        if (!session_err.empty()) {
            err = session_err;
            return false;
        }
        reply.clear();
        if (!QmpClient(sock).execute(R"({"execute":"cont"})", reply, 3000, &qmp_err)) {
            err = qmp_err.empty() ? "The paused runtime could not be resumed" : qmp_err;
            return false;
        }
    }
    return true;
}

std::string screenshot_tmp_path() {
    // A file of its own, so screenshots taken at the same time don't read each other's.
    return runtime_dir() + "/lsm-screenshot-" + std::to_string(getpid()) + ".ppm";
}

struct FileCleanup {
    const std::string& path;
    ~FileCleanup() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct SigBlockGuard {
    sigset_t old{};
    bool active = false;
    explicit SigBlockGuard(bool enable) {
        if (!enable) return;
        sigset_t hold;
        sigemptyset(&hold);
        for (int sig : {SIGINT, SIGTERM, SIGHUP}) sigaddset(&hold, sig);
        active = sigprocmask(SIG_BLOCK, &hold, &old) == 0;
    }
    ~SigBlockGuard() {
        if (active) sigprocmask(SIG_SETMASK, &old, nullptr);
    }
};

volatile sig_atomic_t g_stop_signal = 0;

void on_stop_signal(int sig) {
    g_stop_signal = sig;
}

struct TypeSignalGuard {
    static constexpr int kSigs[3] = {SIGINT, SIGTERM, SIGHUP};
    struct sigaction prev[3]{};
    bool installed[3]{};
    TypeSignalGuard() {
        g_stop_signal = 0;
        struct sigaction sa{};
        sa.sa_handler = on_stop_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;   // no SA_RESTART: wake blocking sleep promptly on Ctrl+C
        for (size_t i = 0; i < 3; ++i)
            // A signal the caller ignores stays ignored, e.g. SIGHUP under nohup.
            installed[i] = sigaction(kSigs[i], nullptr, &prev[i]) == 0 && prev[i].sa_handler != SIG_IGN &&
                           sigaction(kSigs[i], &sa, nullptr) == 0;
    }
    ~TypeSignalGuard() {
        for (size_t i = 0; i < 3; ++i)
            if (installed[i]) sigaction(kSigs[i], &prev[i], nullptr);
    }
};

bool number(const Options& o, size_t i, int& out, std::string& err) {
    if (!parse_int(o.pos[i], out)) {
        err = o.pos[i] + " is not a number";
        return false;
    }
    return true;
}

int cmd_screenshot(const Options& o, const std::string& sock) {
    if (o.pos.size() != 1) {
        report_error(o, "screenshot needs one file name, e.g. lsm screenshot /tmp/shot.png");
        return 2;
    }
    const std::string out_path = o.pos[0];
    std::string ext = fs::path(out_path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    if (ext != ".png" && ext != ".ppm") {
        report_error(o, "screenshot writes a .png or a .ppm file");
        return 2;
    }
    const bool png = ext == ".png";
    AwakeHold hold;
    std::string wake_err;
    if (!ensure_awake_for_qmp(sock, wake_err)) {
        report_error(o, format_qmp_error("The runtime's screen could not be captured", wake_err));
        return 1;
    }
    const std::string tmp = screenshot_tmp_path();
    FileCleanup cleanup{tmp};
    QmpClient qmp(sock);
    std::vector<uint8_t> rgb;
    int w = 0, h = 0;
    std::string qmp_err;
    if (!qmp.screendump(tmp, rgb, w, h, &qmp_err)) {
        report_error(o, format_qmp_error("The runtime's screen could not be captured", qmp_err));
        return 1;
    }
    if (png) {
        if (!write_png(out_path, rgb, w, h)) {
            report_error(o, "Can't write " + out_path);
            return 1;
        }
    } else {
        std::error_code ec;
        fs::copy_file(tmp, out_path, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            report_error(o, "Can't write " + out_path + ": " + ec.message());
            return 1;
        }
    }
    if (o.json) {
        std::cout << "{\"ok\":true,\"action\":\"screenshot\",\"path\":\"" << json_escape(out_path)
                  << "\",\"width\":" << w << ",\"height\":" << h << ",\"format\":\"" << (png ? "png" : "ppm")
                  << "\"}\n";
    } else {
        std::cout << out_path << " (" << w << "x" << h << ")\n";
    }
    return 0;
}

// move, click, drag and scroll: the pointer actions, in the guest's pixels.
int cmd_pointer(const std::string& cmd, const Options& o, const std::string& sock) {
    const size_t want = cmd == "drag" ? 4 : cmd == "scroll" ? 3 : 2;
    if (o.pos.size() != want) {
        std::string err;
        if (cmd == "drag") err = "drag needs four numbers: x1 y1 x2 y2";
        else if (cmd == "scroll") err = "scroll needs three numbers: x y delta";
        else err = cmd + " needs two numbers: x y";
        report_error(o, err);
        return 2;
    }
    int v[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < want; ++i) {
        std::string err;
        if (!number(o, i, v[i], err)) {
            report_error(o, err);
            return 2;
        }
    }
    if (cmd == "scroll" && (v[2] < -kMaxScroll || v[2] > kMaxScroll)) {
        report_error(o, "scroll takes at most " + std::to_string(kMaxScroll) + " lines at a time");
        return 2;
    }
    auto check_bounds = [&](int sw, int sh) {
        for (size_t i = 0; i < (cmd == "drag" ? 4u : 2u); i += 2) {
            if (v[i] < 0 || v[i] >= sw || v[i + 1] < 0 || v[i + 1] >= sh) {
                report_error(o, std::to_string(v[i]) + " " + std::to_string(v[i + 1]) + " is outside the " +
                                    std::to_string(sw) + "x" + std::to_string(sh) +
                                    " screen (--screen WxH if the screenshot has another size)");
                return false;
            }
        }
        return true;
    };
    QmpClient qmp(sock);
    int sw = o.screen_w, sh = o.screen_h;
    if (o.have_screen) {
        if (!check_bounds(sw, sh)) return 2;
    }
    AwakeHold hold;
    std::string wake_err;
    if (!ensure_awake_for_qmp(sock, wake_err)) {
        report_error(o, format_qmp_error("The runtime did not take the " + cmd, wake_err));
        return 1;
    }
    if (!o.have_screen) {
        std::string qmp_err;
        if (!qmp.screen_size(screenshot_tmp_path(), sw, sh, &qmp_err)) {
            report_error(o, format_qmp_error("The runtime's screen could not be captured", qmp_err));
            return 1;
        }
        if (!check_bounds(sw, sh)) return 2;
    }
    const int ax = QmpClient::px_to_qmp(v[0], sw);
    const int ay = QmpClient::px_to_qmp(v[1], sh);
    std::string qmp_err;
    bool ok = false;
    if (cmd == "move") {
        ok = qmp.move(ax, ay, &qmp_err);
    } else if (cmd == "click") {
        ok = o.twice ? qmp.double_click(ax, ay, o.button, &qmp_err) : qmp.click(ax, ay, o.button, &qmp_err);
    } else if (cmd == "drag") {
        ok = qmp.drag(ax, ay, QmpClient::px_to_qmp(v[2], sw), QmpClient::px_to_qmp(v[3], sh), o.button, 12,
                      &qmp_err);
    } else if (cmd == "scroll") {
        ok = qmp.scroll(ax, ay, v[2], &qmp_err);
    }
    if (!ok) {
        report_error(o, format_qmp_error("The runtime did not take the " + cmd, qmp_err));
        return 1;
    }
    if (o.json) {
        std::cout << "{\"ok\":true,\"action\":\"" << cmd << "\",\"x\":" << v[0] << ",\"y\":" << v[1]
                  << ",\"width\":" << sw << ",\"height\":" << sh;
        if (cmd == "drag") std::cout << ",\"x2\":" << v[2] << ",\"y2\":" << v[3];
        if (cmd == "scroll") std::cout << ",\"delta\":" << v[2];
        if (cmd == "click" || cmd == "drag")
            std::cout << ",\"button\":\"" << o.button << "\",\"double\":" << (o.twice ? "true" : "false");
        std::cout << "}\n";
    } else {
        std::cout << cmd << " (" << v[0] << ", " << v[1] << ") on a " << sw << "x" << sh << " screen\n";
    }
    return 0;
}

int cmd_key(const Options& o, const std::string& sock) {
    if (o.pos.empty()) {
        report_error(o, "key needs at least one key, e.g. lsm key ret");
        return 2;
    }
    for (const std::string& k : o.pos)
        if (k.empty() || k.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos) {
            report_error(o, k + " is not a QEMU key name (like ret, esc, spc, meta_l)");
            return 2;
        }
    AwakeHold hold;
    std::string wake_err;
    if (!ensure_awake_for_qmp(sock, wake_err)) {
        report_error(o, format_qmp_error("The runtime did not take the key", wake_err));
        return 1;
    }
    QmpClient qmp(sock);
    std::string qmp_err;
    if (!qmp.combo(o.pos, 30, &qmp_err)) {
        report_error(o, format_qmp_error("The runtime did not take the key", qmp_err));
        return 1;
    }
    if (o.json) {
        std::cout << "{\"ok\":true,\"action\":\"key\",\"keys\":[";
        for (size_t i = 0; i < o.pos.size(); ++i) std::cout << (i ? "," : "") << "\"" << json_escape(o.pos[i]) << "\"";
        std::cout << "]}\n";
    } else {
        std::cout << "key " << o.pos.size() << " pressed\n";
    }
    return 0;
}

int cmd_type(const Options& o, const std::string& sock) {
    if (o.pos.empty()) {
        report_error(o, "type needs some text");
        return 2;
    }
    std::string text;
    for (size_t i = 0; i < o.pos.size(); ++i) {
        if (i) text += ' ';
        text += o.pos[i];
    }
    if (!std::all_of(text.begin(), text.end(), typeable)) {
        report_error(o, "type only knows the characters of a US keyboard; nothing was typed");
        return 2;
    }
    TypeSignalGuard sig_guard;
    AwakeHold hold;
    std::string wake_err;
    if (!ensure_awake_for_qmp(sock, wake_err)) {
        report_error(o, format_qmp_error("The runtime did not take the text", wake_err));
        return 1;
    }
    QmpClient qmp(sock);
    std::string qmp_err;
    if (!qmp.type_text(text, 20, 45, &g_stop_signal, &qmp_err)) {
        if (g_stop_signal != 0) {
            const int sig = static_cast<int>(g_stop_signal);
            report_error(o, "interrupted");
            return 128 + sig;
        }
        report_error(o, format_qmp_error("The runtime did not take the text", qmp_err));
        return 1;
    }
    if (o.json) {
        std::cout << "{\"ok\":true,\"action\":\"type\",\"length\":" << text.size() << "}\n";
    } else {
        std::cout << "typed " << text.size() << " character(s)\n";
    }
    return 0;
}

} // namespace

bool parse_screen_size(const std::string& text, int& w, int& h) {
    const size_t x = text.find_first_of("xX");
    if (x == std::string::npos) return false;
    if (!parse_int(text.substr(0, x), w) || !parse_int(text.substr(x + 1), h)) return false;
    return w > 0 && h > 0;
}

bool encode_png(const std::vector<uint8_t>& rgb, int w, int h, std::vector<uint8_t>& out) {
    out.clear();
    if (w <= 0 || h <= 0) return false;
    if (rgb.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 3) return false;
    SDL_Surface* surface = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGB24, const_cast<uint8_t*>(rgb.data()), w * 3);
    if (!surface) return false;
    SDL_IOStream* io = SDL_IOFromDynamicMem();
    if (!io) {
        SDL_DestroySurface(surface);
        return false;
    }
    bool ok = SDL_SavePNG_IO(surface, io, false);
    if (ok) {
        const Sint64 size = SDL_GetIOSize(io);
        ok = size > 0 && SDL_SeekIO(io, 0, SDL_IO_SEEK_SET) == 0;
        if (ok) {
            out.resize(static_cast<size_t>(size));
            ok = SDL_ReadIO(io, out.data(), static_cast<size_t>(size)) == static_cast<size_t>(size);
        }
    }
    SDL_CloseIO(io);
    SDL_DestroySurface(surface);
    if (!ok) out.clear();
    return ok;
}

bool write_png(const std::string& path, const std::vector<uint8_t>& rgb, int w, int h) {
    std::vector<uint8_t> bytes;
    if (!encode_png(rgb, w, h, bytes)) return false;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    f.close();   // a full disk can show only here
    return static_cast<bool>(f);
}

int computer_use_command(const std::string& cmd, const std::vector<std::string>& args) {
    // --json is looked for first, so a bad argument is reported as JSON too.
    Options o;
    for (const std::string& a : args)
        if (a == "--json") o.json = true;
    std::string err;
    if (!parse_options(args, o, err)) {
        report_error(o, err);
        return 2;
    }
    // Ctrl+C waits for these short commands, so it can't leave a button or key down in macOS or
    // a dump behind. A long text stays interruptible.
    SigBlockGuard sig_guard(cmd != "type");
    const std::string dir = vm_dir(default_vm());
    const std::string sock = dir + "/qmp.sock";
    if (cmd == "screenshot") return cmd_screenshot(o, sock);
    if (cmd == "move" || cmd == "click" || cmd == "drag" || cmd == "scroll") return cmd_pointer(cmd, o, sock);
    if (cmd == "key") return cmd_key(o, sock);
    if (cmd == "type") return cmd_type(o, sock);
    report_error(o, "unknown command: " + cmd);
    return 2;
}

} // namespace lsm::lnx
