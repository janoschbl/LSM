#include "qmp.hpp"
#include "util.hpp"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace lsm::lnx {

namespace {

// QEMU greets one client at a time: no greeting means another one is connected. A timeout after
// the greeting is QEMU itself not answering.
const char* const kBusy = "The QMP socket is busy (another command is using it)";
const char* const kNoAnswer = "The runtime didn't answer in time";

void set_err(std::string* err, const std::string& msg) {
    if (err) *err = msg;
}

bool parse_hex4(const std::string& s, size_t pos, uint32_t& val) {
    if (pos + 4 > s.size()) return false;
    val = 0;
    for (size_t i = 0; i < 4; ++i) {
        const char ch = s[pos + i];
        val <<= 4;
        if (ch >= '0' && ch <= '9') val |= static_cast<uint32_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') val |= static_cast<uint32_t>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') val |= static_cast<uint32_t>(ch - 'A' + 10);
        else return false;
    }
    return true;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7f) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7ff) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0x10ffff) {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

bool parse_json_string(const std::string& s, size_t& pos, std::string& out) {
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < s.size()) {
        const char ch = s[pos++];
        if (ch == '"') return true;
        if (ch != '\\') {
            out.push_back(ch);
            continue;
        }
        if (pos >= s.size()) return false;
        const char esc = s[pos++];
        switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!parse_hex4(s, pos, cp)) return false;
                pos += 4;
                if (cp >= 0xd800 && cp <= 0xdbff && pos + 6 <= s.size() &&
                    s[pos] == '\\' && s[pos + 1] == 'u') {
                    uint32_t lo = 0;
                    if (parse_hex4(s, pos + 2, lo) && lo >= 0xdc00 && lo <= 0xdfff) {
                        pos += 6;
                        cp = 0x10000 + (((cp - 0xd800) << 10) | (lo - 0xdc00));
                    }
                }
                append_utf8(out, cp);
                break;
            }
            default:
                return false;
        }
    }
    return false;
}

void skip_ws(const std::string& s, size_t& pos) {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
}

bool extract_json_object(const std::string& s, size_t start, std::string& obj) {
    if (start >= s.size() || s[start] != '{') return false;
    int depth = 0;
    bool in_str = false;
    bool escape = false;
    for (size_t i = start; i < s.size(); ++i) {
        const char ch = s[i];
        if (in_str) {
            if (escape) escape = false;
            else if (ch == '\\') escape = true;
            else if (ch == '"') in_str = false;
            continue;
        }
        if (ch == '"') in_str = true;
        else if (ch == '{') ++depth;
        else if (ch == '}') {
            if (--depth == 0) {
                obj = s.substr(start, i - start + 1);
                return true;
            }
        }
    }
    return false;
}

bool json_string_field(const std::string& obj, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while ((pos = obj.find(needle, pos)) != std::string::npos) {
        size_t p = pos + needle.size();
        skip_ws(obj, p);
        if (p < obj.size() && obj[p] == ':') {
            ++p;
            skip_ws(obj, p);
            if (parse_json_string(obj, p, out)) return true;
        }
        pos += needle.size();
    }
    return false;
}

std::string qmp_error_message(const std::string& response) {
    const size_t key_pos = response.find("\"error\"");
    if (key_pos != std::string::npos) {
        size_t p = key_pos + 7;
        skip_ws(response, p);
        if (p < response.size() && response[p] == ':') {
            ++p;
            skip_ws(response, p);
            std::string err_obj;
            if (extract_json_object(response, p, err_obj)) {
                std::string val;
                if (json_string_field(err_obj, "desc", val) && !val.empty()) return val;
                if (json_string_field(err_obj, "class", val) && !val.empty()) return val;
            }
        }
    }
    return response;
}

void set_timeouts(int s, uint32_t ms) {
    timeval tv{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

int connect_unix(const std::string& path, uint32_t timeout_ms, std::string* err = nullptr) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        set_err(err, "QMP socket path is too long: " + path);
        return -1;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        set_err(err, std::string("Cannot open QMP socket: ") + std::strerror(errno));
        return -1;
    }
    set_timeouts(s, timeout_ms);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int e = errno;
        ::close(s);
        if (e == ENOENT || e == ECONNREFUSED) {
            set_err(err, "The macOS runtime isn't running (no QMP socket at " + path + ")");
        } else if (e == EAGAIN || e == EWOULDBLOCK) {
            set_err(err, kBusy);
        } else {
            set_err(err, "Cannot connect to QMP socket at " + path + ": " + std::strerror(e));
        }
        return -1;
    }
    return s;
}

bool send_all(int s, const std::string& data, std::string* err = nullptr) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(s, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK) {
                set_err(err, kNoAnswer);
            } else if (e == EPIPE || e == ECONNRESET) {
                set_err(err, "The runtime closed the QMP connection");
            } else {
                set_err(err, std::string("QMP write failed: ") + std::strerror(e));
            }
            return false;
        }
        if (n == 0) {
            set_err(err, "The runtime closed the QMP connection");
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

// Reads one line from s, keeping the rest in buf.
bool read_line(int s, std::string& buf, std::string& line, std::string* err = nullptr,
               const char* on_timeout = kNoAnswer) {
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
        if (n < 0) {
            if (errno == EINTR) continue;
            const int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK) {
                set_err(err, on_timeout);
            } else if (e == ECONNRESET) {
                set_err(err, "The runtime closed the QMP connection");
            } else {
                set_err(err, std::string("QMP read failed: ") + std::strerror(e));
            }
            return false;
        }
        if (n == 0) {
            set_err(err, "The runtime closed the QMP connection");
            return false;
        }
        buf.append(tmp, static_cast<size_t>(n));
        if (buf.size() > (1u << 20)) {
            set_err(err, "QMP reply was too large");
            return false;
        }
    }
}

// Sends cmd and returns its reply line, skipping asynchronous events.
bool command(int s, std::string& buf, const std::string& cmd, std::string& response,
             std::string* err = nullptr) {
    response.clear();
    if (!send_all(s, cmd + "\n", err)) return false;
    std::string line;
    while (read_line(s, buf, line, err)) {
        if (line.find("\"error\"") != std::string::npos) {
            response = line;
            set_err(err, qmp_error_message(line));
            return false;
        }
        if (line.find("\"return\"") != std::string::npos) {
            response = line;
            return true;
        }
    }
    return false;
}

bool handshake(int s, std::string& buf, std::string* err = nullptr) {
    std::string line, resp;
    if (!read_line(s, buf, line, err, kBusy)) return false;   // greeting
    return command(s, buf, "{\"execute\":\"qmp_capabilities\"}", resp, err);
}

struct Conn {
    int s = -1;
    std::string buf;
    ~Conn() { if (s >= 0) ::close(s); }
    bool open(const std::string& path, uint32_t timeout_ms, std::string* err = nullptr) {
        s = connect_unix(path, timeout_ms, err);
        return s >= 0 && handshake(s, buf, err);
    }
    bool cmd(const std::string& c, std::string& r, std::string* err = nullptr) {
        return command(s, buf, c, r, err);
    }
};

// Lets go of a button, with a second try: a button that stays down breaks every later click.
bool release(Conn& c, const std::string& button, std::string* err = nullptr) {
    std::string r;
    return c.cmd(btn_cmd(button, false), r, err) || c.cmd(btn_cmd(button, false), r, err);
}

// One press and release. A press that got no answer may still have reached the guest.
bool press(Conn& c, const std::string& button, uint32_t hold_ms, std::string* err = nullptr) {
    std::string r, down_err, up_err;
    const bool down = c.cmd(btn_cmd(button, true), r, &down_err);
    if (down && hold_ms) sleep_ms(hold_ms);
    const bool up = release(c, button, &up_err);
    if (!down) { set_err(err, down_err); return false; }
    if (!up) { set_err(err, up_err); return false; }
    return true;
}

void sleep_interruptible(uint32_t ms, const volatile sig_atomic_t* stop) {
    if (ms == 0) return;
    if (!stop) { sleep_ms(ms); return; }
    if (*stop != 0) return;
    const int wait_ms = ms > static_cast<uint32_t>(std::numeric_limits<int>::max())
                            ? std::numeric_limits<int>::max()
                            : static_cast<int>(ms);
    poll(nullptr, 0, wait_ms);
}

bool screendump_to_file(const std::string& path, const std::string& tmp_ppm, std::string* err) {
    const std::string escaped = json_escape(tmp_ppm);
    std::string r;
    QmpClient client(path);
    // reims-ctl names the GPU device "gfx"; without it, QEMU's primary console.
    if (client.execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + escaped +
                       "\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}", r, 5000, err))
        return true;
    // Only fall back when QEMU actually replied with a QMP error (e.g. no "gfx" device).
    if (r.find("\"error\"") == std::string::npos) return false;
    r.clear();
    return client.execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + escaped + "\"}}",
                          r, 5000, err);
}

bool read_ppm_header(std::ifstream& f, int& w, int& h) {
    std::string magic;
    int maxv = 0;
    f >> magic >> w >> h >> maxv;
    return static_cast<bool>(f) && magic == "P6" && w > 0 && h > 0 && maxv > 0;
}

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

bool typeable(char c) {
    bool shift;
    const char* q;
    return ascii_key(c, shift, q);
}

std::string key_event_cmd(const std::vector<std::pair<std::string, bool>>& events) {
    std::string cmd = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[";
    for (size_t i = 0; i < events.size(); ++i) {
        if (i) cmd += ',';
        cmd += std::string("{\"type\":\"key\",\"data\":{\"down\":") + (events[i].second ? "true" : "false") +
               ",\"key\":{\"type\":\"qcode\",\"data\":\"" + events[i].first + "\"}}}";
    }
    return cmd + "]}}";
}

bool read_ppm_size(const std::string& path, int& w, int& h) {
    std::ifstream f(path, std::ios::binary);
    return read_ppm_header(f, w, h);
}

bool read_ppm(const std::string& path, std::vector<uint8_t>& rgb, int& w, int& h) {
    std::ifstream f(path, std::ios::binary);
    if (!read_ppm_header(f, w, h)) return false;
    f.get();
    if (!f) return false;
    rgb.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3);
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

std::vector<std::pair<int, int>> drag_path(int ax1, int ay1, int ax2, int ay2, int steps) {
    if (steps < 1) steps = 1;
    std::vector<std::pair<int, int>> path;
    path.reserve(static_cast<size_t>(steps) + 1);
    for (int i = 0; i <= steps; ++i)
        path.emplace_back(ax1 + (ax2 - ax1) * i / steps, ay1 + (ay2 - ay1) * i / steps);
    return path;
}

bool QmpClient::execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms,
                        std::string* err) const {
    Conn c;
    if (!c.open(path_, timeout_ms, err)) return false;
    return c.cmd(json_cmd, response, err);
}

bool QmpClient::alive() const {
    std::string r;
    return execute("{\"execute\":\"query-status\"}", r, 1500);
}

bool QmpClient::screendump(const std::string& tmp_ppm, std::vector<uint8_t>& rgb, int& w, int& h,
                           std::string* err) const {
    if (!screendump_to_file(path_, tmp_ppm, err)) return false;
    if (!read_ppm(tmp_ppm, rgb, w, h)) {
        set_err(err, "The runtime's screen dump could not be read");
        return false;
    }
    return true;
}

bool QmpClient::screen_size(const std::string& tmp_ppm, int& w, int& h, std::string* err) const {
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{tmp_ppm};
    if (!screendump_to_file(path_, tmp_ppm, err)) return false;
    if (!read_ppm_size(tmp_ppm, w, h)) {
        set_err(err, "The runtime's screen dump could not be read");
        return false;
    }
    return true;
}

bool QmpClient::click(int ax, int ay, const std::string& button, std::string* err) const {
    Conn c;
    if (!c.open(path_, 1500, err)) return false;
    std::string r;
    // Without the move, the click would land wherever the pointer is.
    return c.cmd(abs_move_cmd(ax, ay), r, err) && press(c, button, 40, err);
}

int QmpClient::px_to_qmp(int px, int screen_px) {
    // QEMU's absolute axes run from 0 to 32767 over the guest's screen.
    const int denom = screen_px > 1 ? screen_px - 1 : 1;
    const double v = std::round(static_cast<double>(px) * 32767.0 / static_cast<double>(denom));
    if (v <= 0) return 0;
    if (v >= 32767) return 32767;
    return static_cast<int>(v);
}

bool QmpClient::move(int ax, int ay, std::string* err) const {
    std::string r;
    return execute(abs_move_cmd(ax, ay), r, 1500, err);
}

bool QmpClient::double_click(int ax, int ay, const std::string& button, std::string* err) const {
    Conn c;
    if (!c.open(path_, 1500, err)) return false;
    std::string r;
    if (!c.cmd(abs_move_cmd(ax, ay), r, err)) return false;
    for (int i = 0; i < 2; ++i) {
        if (!press(c, button, 40, err)) return false;
        if (i == 0) sleep_ms(80);   // the gap between the two clicks
    }
    return true;
}

bool QmpClient::drag(int ax1, int ay1, int ax2, int ay2, const std::string& button, int steps,
                     std::string* err) const {
    Conn c;
    if (!c.open(path_, 2000, err)) return false;
    std::string r;
    const std::vector<std::pair<int, int>> path = drag_path(ax1, ay1, ax2, ay2, steps);
    if (!c.cmd(abs_move_cmd(path.front().first, path.front().second), r, err)) return false;
    // A failed drag must not leave the button down.
    std::string step_err;
    if (!c.cmd(btn_cmd(button, true), r, &step_err)) {
        release(c, button);
        set_err(err, step_err);
        return false;
    }
    for (size_t i = 1; i < path.size(); ++i) {
        if (!c.cmd(abs_move_cmd(path[i].first, path[i].second), r, &step_err)) {
            release(c, button);
            set_err(err, step_err);
            return false;
        }
        sleep_ms(8);
    }
    return release(c, button, err);
}

bool QmpClient::scroll(int abs_x_32k, int abs_y_32k, int delta, std::string* err) const {
    if (delta == 0) return true;
    Conn c;
    if (!c.open(path_, 1500, err)) return false;
    std::string r;
    if (!c.cmd(abs_move_cmd(abs_x_32k, abs_y_32k), r, err)) return false;
    const std::string button = delta > 0 ? "wheel-up" : "wheel-down";
    int ticks = (std::abs(delta) + 2) / 3;   // a wheel step scrolls three lines
    if (ticks < 1) ticks = 1;
    for (int i = 0; i < ticks; ++i) {
        if (!press(c, button, 0, err)) return false;
        sleep_ms(20);
    }
    return true;
}

bool QmpClient::key_events(bool down, const std::vector<std::string>& qcodes, std::string* err) const {
    std::vector<std::pair<std::string, bool>> ev;
    for (auto& q : qcodes) ev.emplace_back(q, down);
    std::string r;
    return execute(key_event_cmd(ev), r, 1000, err);
}

bool QmpClient::combo(const std::vector<std::string>& qcodes, uint32_t hold_ms, std::string* err) const {
    if (qcodes.empty()) return true;
    Conn c;
    if (!c.open(path_, 2000, err)) return false;
    std::vector<std::pair<std::string, bool>> down, up;
    for (auto& q : qcodes) down.emplace_back(q, true);
    for (auto it = qcodes.rbegin(); it != qcodes.rend(); ++it) up.emplace_back(*it, false);
    std::string r, cmd_err;
    // If a command fails midway, still try to release, so no key stays down in the guest.
    if (!c.cmd(key_event_cmd(down), r, &cmd_err)) {
        c.cmd(key_event_cmd(up), r);
        set_err(err, cmd_err);
        return false;
    }
    sleep_ms(hold_ms);
    if (!c.cmd(key_event_cmd(up), r, &cmd_err) && !c.cmd(key_event_cmd(up), r, &cmd_err)) {
        set_err(err, cmd_err);
        return false;
    }
    return true;
}

bool QmpClient::type_text(const std::string& text, uint32_t hold_ms, uint32_t gap_ms,
                          const volatile sig_atomic_t* stop, std::string* err) const {
    if (text.empty()) return true;
    auto interrupted = [&] { return stop && *stop != 0; };
    if (interrupted()) {
        set_err(err, "interrupted");
        return false;
    }
    Conn c;
    if (!c.open(path_, 2000, err)) return false;
    std::string r;
    auto one = [&](const char* q, bool down, std::string* e = nullptr) {
        return c.cmd(key_event_cmd({{q, down}}), r, e);
    };
    auto release_key = [&](const char* q) {
        if (!one(q, false)) one(q, false);
    };
    // Release any modifier an earlier shortcut left down.
    if (!c.cmd(key_event_cmd({{"shift", false}, {"shift_r", false}, {"ctrl", false}, {"ctrl_r", false},
                              {"meta_l", false}, {"meta_r", false}}), r, err))
        return false;
    // Explicit down/up on one connection, paced below usb-kbd's 10 ms poll so its 16-entry
    // queue never drops a key-up or shift-up.
    bool held = false;
    auto finish_interrupted = [&] {
        if (held) { release_key("shift"); held = false; }
        set_err(err, "interrupted");
        return false;
    };
    for (char ch : text) {
        if (interrupted()) return finish_interrupted();
        bool shift;
        const char* q;
        if (!ascii_key(ch, shift, q)) continue;
        if (shift != held) {
            std::string shift_err;
            if (!one("shift", shift, &shift_err)) {
                release_key("shift");
                set_err(err, interrupted() ? "interrupted" : shift_err);
                return false;
            }
            held = shift;
            sleep_interruptible(hold_ms, stop);
            if (interrupted()) return finish_interrupted();
        }
        std::string key_err;
        if (!one(q, true, &key_err)) {
            release_key(q);
            if (held) release_key("shift");
            set_err(err, interrupted() ? "interrupted" : key_err);
            return false;
        }
        sleep_interruptible(hold_ms, stop);
        std::string up_err;
        if (!one(q, false, &up_err) && !one(q, false, &up_err)) {
            if (held) release_key("shift");
            set_err(err, interrupted() ? "interrupted" : up_err);
            return false;
        }
        if (interrupted()) return finish_interrupted();
        sleep_interruptible(gap_ms, stop);
        if (interrupted()) return finish_interrupted();
    }
    if (held) {
        std::string shift_err;
        if (!one("shift", false, &shift_err) && !one("shift", false, &shift_err)) {
            set_err(err, interrupted() ? "interrupted" : shift_err);
            return false;
        }
        held = false;
    }
    if (interrupted()) {
        set_err(err, "interrupted");
        return false;
    }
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
