#include "qmp.hpp"
#include "util.hpp"

#include <cmath>
#include <cstdlib>
#include <set>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <fstream>

namespace lsm::lnx {

namespace {

void set_timeouts(int s, uint32_t ms) {
    timeval tv{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

int connect_unix(const std::string& path, uint32_t timeout_ms) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) return -1;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    set_timeouts(s, timeout_ms);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { ::close(s); return -1; }
    return s;
}

bool send_all(int s, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(s, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

// Reads one line from s, keeping the rest in buf.
bool read_line(int s, std::string& buf, std::string& line) {
    for (;;) {
        size_t nl = buf.find('\n');
        if (nl != std::string::npos) {
            line = buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            buf.erase(0, nl + 1);
            return true;
        }
        char tmp[8192];
        ssize_t n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<size_t>(n));
        if (buf.size() > (1u << 20)) return false;
    }
}

// Sends cmd and returns its reply line, skipping asynchronous events.
bool command(int s, std::string& buf, const std::string& cmd, std::string& response) {
    if (!send_all(s, cmd + "\n")) return false;
    std::string line;
    while (read_line(s, buf, line)) {
        if (line.find("\"return\"") != std::string::npos || line.find("\"error\"") != std::string::npos) {
            response = line;
            return line.find("\"return\"") != std::string::npos;
        }
    }
    return false;
}

bool handshake(int s, std::string& buf) {
    std::string line, resp;
    if (!read_line(s, buf, line)) return false;   // greeting
    return command(s, buf, "{\"execute\":\"qmp_capabilities\"}", resp);
}

struct Conn {
    int s = -1;
    std::string buf;
    ~Conn() { if (s >= 0) ::close(s); }
    bool open(const std::string& path, uint32_t timeout_ms) {
        s = connect_unix(path, timeout_ms);
        return s >= 0 && handshake(s, buf);
    }
    bool cmd(const std::string& c, std::string& r) { return command(s, buf, c, r); }
};

bool ascii_key(char c, bool& shift, const char*& q) {
    static const char* L[26] = {"a","b","c","d","e","f","g","h","i","j","k","l","m",
                                "n","o","p","q","r","s","t","u","v","w","x","y","z"};
    static const char* D[10] = {"0","1","2","3","4","5","6","7","8","9"};
    shift = false;
    if (c >= 'a' && c <= 'z') { q = L[c - 'a']; return true; }
    if (c >= 'A' && c <= 'Z') { q = L[c - 'A']; shift = true; return true; }
    if (c >= '0' && c <= '9') { q = D[c - '0']; return true; }
    struct M { char c; bool s; const char* q; };
    static const M map[] = {
        {' ', false, "spc"}, {'-', false, "minus"}, {'_', true, "minus"}, {'=', false, "equal"},
        {'+', true, "equal"}, {'/', false, "slash"}, {'?', true, "slash"}, {'\\', false, "backslash"},
        {'|', true, "backslash"}, {'.', false, "dot"}, {'>', true, "dot"}, {',', false, "comma"},
        {'<', true, "comma"}, {';', false, "semicolon"}, {':', true, "semicolon"},
        {'\'', false, "apostrophe"}, {'"', true, "apostrophe"}, {'\n', false, "ret"},
        {'\t', false, "tab"}, {'!', true, "1"}, {'@', true, "2"}, {'#', true, "3"}, {'$', true, "4"},
        {'%', true, "5"}, {'^', true, "6"}, {'&', true, "7"}, {'*', true, "8"}, {'(', true, "9"},
        {')', true, "0"}, {'[', false, "bracket_left"}, {'{', true, "bracket_left"},
        {']', false, "bracket_right"}, {'}', true, "bracket_right"}, {'`', false, "grave_accent"},
        {'~', true, "grave_accent"}};
    for (const M& m : map)
        if (m.c == c) { shift = m.s; q = m.q; return true; }
    return false;
}

} // namespace

std::string key_event_cmd(const std::vector<std::pair<std::string, bool>>& events) {
    std::string cmd = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[";
    for (size_t i = 0; i < events.size(); ++i) {
        if (i) cmd += ',';
        cmd += std::string("{\"type\":\"key\",\"data\":{\"down\":") + (events[i].second ? "true" : "false") +
               ",\"key\":{\"type\":\"qcode\",\"data\":\"" + events[i].first + "\"}}}";
    }
    return cmd + "]}}";
}

bool read_ppm(const std::string& path, std::vector<uint8_t>& rgb, int& w, int& h) {
    std::ifstream f(path, std::ios::binary);
    std::string magic;
    int maxv = 0;
    f >> magic >> w >> h >> maxv;
    f.get();
    if (!f || magic != "P6" || w <= 0 || h <= 0) return false;
    rgb.resize(static_cast<size_t>(w) * h * 3);
    f.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    return static_cast<size_t>(f.gcount()) == rgb.size();
}
std::string abs_move_cmd(int ax, int ay) {
    return "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":["
           "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) + "}},"
           "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}]}}";
}

std::string btn_cmd(const std::string& button, bool down) {
    return "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":"
           + std::string(down ? "true" : "false") + ",\"button\":\"" + button + "\"}}]}}";
}

std::string wheel_cmd(bool up) {
    return btn_cmd(up ? "wheel-up" : "wheel-down", true);
}

std::vector<std::pair<int, int>> drag_path(int ax1, int ay1, int ax2, int ay2, int steps) {
    if (steps < 1) steps = 1;
    std::vector<std::pair<int, int>> path;
    path.reserve(static_cast<size_t>(steps) + 1);
    for (int i = 0; i <= steps; ++i)
        path.emplace_back(ax1 + (ax2 - ax1) * i / steps, ay1 + (ay2 - ay1) * i / steps);
    return path;
}

bool QmpClient::execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms) const {
    Conn c;
    if (!c.open(path_, timeout_ms)) return false;
    return c.cmd(json_cmd, response);
}

bool QmpClient::alive() const {
    std::string r;
    return execute("{\"execute\":\"query-status\"}", r, 1500);
}

bool QmpClient::screendump(const std::string& tmp_ppm, std::vector<uint8_t>& rgb, int& w, int& h) const {
    std::string r;
    // reims-ctl names the GPU device "gfx"; without it, QEMU's primary console.
    if (!execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + tmp_ppm +
                 "\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}", r, 5000) &&
        !execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + tmp_ppm + "\"}}", r, 5000))
        return false;
    return read_ppm(tmp_ppm, rgb, w, h);
}

bool QmpClient::click(int ax, int ay, const std::string& button) const {
    Conn c;
    if (!c.open(path_, 1500)) return false;
    std::string r;
    c.cmd("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":["
          "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) + "}},"
          "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}]}}", r);
    c.cmd("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"" + button + "\"}}]}}", r);
    sleep_ms(40);
    return c.cmd("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + button + "\"}}]}}", r);
}
int QmpClient::px_to_qmp(int px, int screen_px) {
    // QEMU's absolute axes run from 0 to 32767 over the guest's screen.
    const int denom = screen_px > 1 ? screen_px - 1 : 1;
    const double v = std::round(static_cast<double>(px) * 32767.0 / static_cast<double>(denom));
    if (v <= 0) return 0;
    if (v >= 32767) return 32767;
    return static_cast<int>(v);
}

bool QmpClient::move(int ax, int ay) const {
    std::string r;
    return execute(abs_move_cmd(ax, ay), r, 1500);
}

bool QmpClient::double_click(int ax, int ay, const std::string& button) const {
    Conn c;
    if (!c.open(path_, 1500)) return false;
    std::string r;
    if (!c.cmd(abs_move_cmd(ax, ay), r)) return false;
    for (int i = 0; i < 2; ++i) {
        if (!c.cmd(btn_cmd(button, true), r)) return false;
        sleep_ms(40);
        if (!c.cmd(btn_cmd(button, false), r)) return false;
        if (i == 0) sleep_ms(80);   // the gap between the two clicks
    }
    return true;
}

bool QmpClient::drag(int ax1, int ay1, int ax2, int ay2, const std::string& button, int steps) const {
    Conn c;
    if (!c.open(path_, 2000)) return false;
    std::string r;
    const std::vector<std::pair<int, int>> path = drag_path(ax1, ay1, ax2, ay2, steps);
    if (!c.cmd(abs_move_cmd(path.front().first, path.front().second), r)) return false;
    if (!c.cmd(btn_cmd(button, true), r)) return false;
    for (size_t i = 1; i < path.size(); ++i) {
        if (!c.cmd(abs_move_cmd(path[i].first, path[i].second), r)) {
            c.cmd(btn_cmd(button, false), r);   // a failed drag must not leave the button down
            return false;
        }
        sleep_ms(8);
    }
    return c.cmd(btn_cmd(button, false), r);
}

bool QmpClient::scroll(int abs_x_32k, int abs_y_32k, int delta) const {
    if (delta == 0) return true;
    Conn c;
    if (!c.open(path_, 1500)) return false;
    std::string r;
    if (!c.cmd(abs_move_cmd(abs_x_32k, abs_y_32k), r)) return false;
    const std::string button = delta > 0 ? "wheel-up" : "wheel-down";
    int ticks = (std::abs(delta) + 2) / 3;   // a wheel step scrolls three lines
    if (ticks < 1) ticks = 1;
    for (int i = 0; i < ticks; ++i) {
        if (!c.cmd(btn_cmd(button, true), r)) return false;
        if (!c.cmd(btn_cmd(button, false), r)) return false;
        sleep_ms(20);
    }
    return true;
}

bool QmpClient::key_events(bool down, const std::vector<std::string>& qcodes) const {
    std::vector<std::pair<std::string, bool>> ev;
    for (auto& q : qcodes) ev.emplace_back(q, down);
    std::string r;
    return execute(key_event_cmd(ev), r, 1000);
}

bool QmpClient::combo(const std::vector<std::string>& qcodes, uint32_t hold_ms) const {
    if (qcodes.empty()) return true;
    Conn c;
    if (!c.open(path_, 2000)) return false;
    std::vector<std::pair<std::string, bool>> down, up;
    for (auto& q : qcodes) down.emplace_back(q, true);
    for (auto it = qcodes.rbegin(); it != qcodes.rend(); ++it) up.emplace_back(*it, false);
    std::string r;
    // If a command fails midway, still try to release, so no key stays down in the guest.
    if (!c.cmd(key_event_cmd(down), r)) { c.cmd(key_event_cmd(up), r); return false; }
    sleep_ms(hold_ms);
    return c.cmd(key_event_cmd(up), r);
}

bool QmpClient::type_text(const std::string& text, uint32_t hold_ms, uint32_t gap_ms) const {
    if (text.empty()) return true;
    Conn c;
    if (!c.open(path_, 2000)) return false;
    std::string r;
    auto one = [&](const char* q, bool down) { return c.cmd(key_event_cmd({{q, down}}), r); };
    // Release any modifier an earlier shortcut left down.
    if (!c.cmd(key_event_cmd({{"shift", false}, {"shift_r", false}, {"ctrl", false}, {"ctrl_r", false},
                              {"meta_l", false}, {"meta_r", false}}), r))
        return false;
    // Explicit down/up on one connection, paced below usb-kbd's 10 ms poll so its 16-entry
    // queue never drops a key-up or shift-up.
    bool held = false;
    for (char ch : text) {
        bool shift;
        const char* q;
        if (!ascii_key(ch, shift, q)) continue;
        if (shift != held) {
            if (!one("shift", shift)) return false;
            held = shift;
            sleep_ms(hold_ms);
        }
        if (!one(q, true)) { one(q, false); if (held) one("shift", false); return false; }
        sleep_ms(hold_ms);
        if (!one(q, false)) { one(q, false); if (held) one("shift", false); return false; }
        sleep_ms(gap_ms);
    }
    if (held) one("shift", false);
    return true;
}

std::vector<std::string> input_commands(const std::vector<std::string>& batch) {
    // Collapse runs of pointer moves to the last one; keep everything else in order.
    // QEMU applies one input-send-event as a single report, so a press and release of the
    // same key or button in one command can cancel out. Start a new command before an
    // event whose key or button is already in the current one.
    std::vector<std::string> out;
    std::string events;
    std::set<std::string> seen;
    auto flush = [&] {
        if (!events.empty()) out.push_back(events);
        events.clear();
        seen.clear();
    };
    for (size_t i = 0; i < batch.size(); ++i) {
        const std::string& e = batch[i];
        if (e[0] == 'M' && i + 1 < batch.size() && batch[i + 1][0] == 'M') continue;
        if (e[0] == 'E') {
            // The target is the "button" or the key's "data" value; "down" differs within a pair.
            size_t at = e.find("\"button\":");
            if (at == std::string::npos) at = e.find("\"data\":\"");
            std::string id = at == std::string::npos ? e : e.substr(at);
            if (!seen.insert(id).second) { flush(); seen.insert(id); }
        }
        if (!events.empty()) events += ",";
        events += e.substr(1);
    }
    flush();
    return out;
}

QmpSession::QmpSession(std::string own, std::string fallback) : own_(std::move(own)), fallback_(std::move(fallback)) {}

QmpSession::~QmpSession() { close(); }

void QmpSession::close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (sock_ >= 0) ::close(sock_);
    sock_ = -1;
    buf_.clear();
}

bool QmpSession::read_line_locked(std::string& line) { return read_line(sock_, buf_, line); }

bool QmpSession::connect_locked(uint32_t timeout_ms) {
    if (sock_ >= 0) return true;
    if (own_.empty() || now_ms() < retry_after_ms_) return false;
    int s = connect_unix(own_, timeout_ms);
    if (s < 0) { retry_after_ms_ = now_ms() + 2000; return false; }
    buf_.clear();
    if (!handshake(s, buf_)) { ::close(s); return false; }
    sock_ = s;
    return true;
}

bool QmpSession::execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!connect_locked(timeout_ms)) break;
            set_timeouts(sock_, timeout_ms);
            if (command(sock_, buf_, json_cmd, response)) return true;
            if (response.find("\"error\"") != std::string::npos) return false;
            ::close(sock_);   // dropped (QEMU restarted, timeout): reconnect once
            sock_ = -1;
            buf_.clear();
        }
    }
    return QmpClient(fallback_).execute(json_cmd, response, timeout_ms);
}

} // namespace lsm::lnx
