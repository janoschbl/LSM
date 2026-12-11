// Computer Use: the CLI half of driving the macOS guest from the host.
//
// What the guest shows comes from a QMP screendump; what the user does goes out as QMP
// input-send-event. The PNG encoding is SDL3's, which LSM already links: no new dependency.
#include "computer_use.hpp"

#include "qmp.hpp"
#include "util.hpp"

#include <SDL3/SDL.h>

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

// The buttons the guest's pointer has.
const char* kButtons[] = {"left", "right", "middle"};

bool known_button(const std::string& b) {
    for (const char* k : kButtons)
        if (b == k) return true;
    return false;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c) & 0xff);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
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

// The guest's screen: what --screen says, else the runtime's own resolution.
ScreenSize screen_for(const Options& o, const std::string& vm_dir) {
    if (o.have_screen) return ScreenSize{o.screen_w, o.screen_h};
    return screen_size_of_vm(vm_dir);
}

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
    QmpClient qmp(sock);
    if (!qmp.alive()) {
        report_error(o, "The macOS runtime isn't running (no QMP socket at " + sock + ")");
        return 1;
    }
    const std::string tmp = runtime_dir() + "/lsm-screenshot.ppm";
    std::vector<uint8_t> rgb;
    int w = 0, h = 0;
    if (!qmp.screendump(tmp, rgb, w, h)) {
        report_error(o, "The runtime's screen could not be captured");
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
int cmd_pointer(const std::string& cmd, const Options& o, const std::string& vm_dir, const std::string& sock) {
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
    const ScreenSize s = screen_for(o, vm_dir);
    QmpClient qmp(sock);
    if (!qmp.alive()) {
        report_error(o, "The macOS runtime isn't running (no QMP socket at " + sock + ")");
        return 1;
    }
    const int ax = QmpClient::px_to_qmp(v[0], s.w);
    const int ay = QmpClient::px_to_qmp(v[1], s.h);
    bool ok = false;
    if (cmd == "move") {
        ok = qmp.move(ax, ay);
    } else if (cmd == "click") {
        ok = o.twice ? qmp.double_click(ax, ay, o.button) : qmp.click(ax, ay, o.button);
    } else if (cmd == "drag") {
        ok = qmp.drag(ax, ay, QmpClient::px_to_qmp(v[2], s.w), QmpClient::px_to_qmp(v[3], s.h), o.button);
    } else if (cmd == "scroll") {
        ok = qmp.scroll(ax, ay, v[2]);
    }
    if (!ok) {
        report_error(o, "The runtime did not take the " + cmd);
        return 1;
    }
    if (o.json) {
        std::cout << "{\"ok\":true,\"action\":\"" << cmd << "\",\"x\":" << v[0] << ",\"y\":" << v[1]
                  << ",\"width\":" << s.w << ",\"height\":" << s.h;
        if (cmd == "drag") std::cout << ",\"x2\":" << v[2] << ",\"y2\":" << v[3];
        if (cmd == "scroll") std::cout << ",\"delta\":" << v[2];
        if (cmd == "click" || cmd == "drag")
            std::cout << ",\"button\":\"" << o.button << "\",\"double\":" << (o.twice ? "true" : "false");
        std::cout << "}\n";
    } else {
        std::cout << cmd << " (" << v[0] << ", " << v[1] << ") on a " << s.w << "x" << s.h << " screen\n";
    }
    return 0;
}

int cmd_key(const Options& o, const std::string& sock) {
    if (o.pos.empty()) {
        report_error(o, "key needs at least one key, e.g. lsm key ret");
        return 2;
    }
    QmpClient qmp(sock);
    if (!qmp.alive()) {
        report_error(o, "The macOS runtime isn't running (no QMP socket at " + sock + ")");
        return 1;
    }
    if (!qmp.combo(o.pos)) {
        report_error(o, "The runtime did not take the key");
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
    QmpClient qmp(sock);
    if (!qmp.alive()) {
        report_error(o, "The macOS runtime isn't running (no QMP socket at " + sock + ")");
        return 1;
    }
    if (!qmp.type_text(text)) {
        report_error(o, "The runtime did not take the text");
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

ScreenSize screen_size_from_toml(const std::string& toml) {
    // The [display] section's resolution, e.g. resolution = "1920x1080".
    const size_t at = toml.find("[display]");
    if (at == std::string::npos) return ScreenSize{};
    const size_t end = toml.find("\n[", at);
    const std::string section = toml.substr(at, end == std::string::npos ? std::string::npos : end - at);
    const size_t p = section.find("resolution");
    if (p == std::string::npos) return ScreenSize{};
    const size_t q = section.find('"', p);
    if (q == std::string::npos) return ScreenSize{};
    const size_t e = section.find('"', q + 1);
    if (e == std::string::npos) return ScreenSize{};
    int w = 0, h = 0;
    if (!parse_screen_size(section.substr(q + 1, e - q - 1), w, h)) return ScreenSize{};
    return ScreenSize{w, h};
}

ScreenSize screen_size_of_vm(const std::string& vm_dir) {
    return screen_size_from_toml(read_file(vm_dir + "/vm.toml"));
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
    const std::string dir = vm_dir(default_vm());
    const std::string sock = dir + "/qmp.sock";
    if (cmd == "screenshot") return cmd_screenshot(o, sock);
    if (cmd == "move" || cmd == "click" || cmd == "drag" || cmd == "scroll") return cmd_pointer(cmd, o, dir, sock);
    if (cmd == "key") return cmd_key(o, sock);
    if (cmd == "type") return cmd_type(o, sock);
    report_error(o, "unknown command: " + cmd);
    return 2;
}

} // namespace lsm::lnx
