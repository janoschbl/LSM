#pragma once
// QMP over QEMU's unix sockets.
#include <csignal>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace lsm::lnx {

// One connection per call: connect, greeting, qmp_capabilities, command.
class QmpClient {
public:
    explicit QmpClient(std::string socket_path) : path_(std::move(socket_path)) {}
    bool execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms = 3000,
                 std::string* err = nullptr) const;
    bool alive() const;   // query-status answers
    // Screen as RGB (3 bytes per pixel), through a PPM screendump into tmp_ppm.
    bool screendump(const std::string& tmp_ppm, std::vector<uint8_t>& rgb, int& w, int& h,
                    std::string* err = nullptr) const;
    // Live framebuffer dimensions through a PPM screendump into tmp_ppm (removed on return).
    bool screen_size(const std::string& tmp_ppm, int& w, int& h, std::string* err = nullptr) const;
    bool click(int abs_x_32k, int abs_y_32k, const std::string& button = "left",
               std::string* err = nullptr) const;
    bool move(int abs_x_32k, int abs_y_32k, std::string* err = nullptr) const;
    bool double_click(int abs_x_32k, int abs_y_32k, const std::string& button = "left",
                      std::string* err = nullptr) const;
    bool drag(int ax1, int ay1, int ax2, int ay2, const std::string& button = "left", int steps = 12,
              std::string* err = nullptr) const;
    bool scroll(int abs_x_32k, int abs_y_32k, int delta, std::string* err = nullptr) const;
    static int px_to_qmp(int px, int screen_px);
    bool key(const std::string& qcode, std::string* err = nullptr) const { return combo({qcode}, 30, err); }
    bool combo(const std::vector<std::string>& qcodes, uint32_t hold_ms = 30,
               std::string* err = nullptr) const;
    bool key_events(bool down, const std::vector<std::string>& qcodes, std::string* err = nullptr) const;
    // Types printable ASCII (plus \n and \t) as US-layout key presses.
    bool type_text(const std::string& text, uint32_t hold_ms = 20, uint32_t gap_ms = 45,
                   const volatile sig_atomic_t* stop = nullptr, std::string* err = nullptr) const;

private:
    std::string path_;
};

// One connection held open for many commands. QEMU serves one client per QMP socket, so a
// session needs a socket of its own; without it, calls fall back to a QmpClient on `fallback`.
class QmpSession {
public:
    QmpSession(std::string own_socket, std::string fallback_socket);
    ~QmpSession();
    QmpSession(const QmpSession&) = delete;
    QmpSession& operator=(const QmpSession&) = delete;
    bool execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms = 3000);
    void close();

private:
    bool connect_locked(uint32_t timeout_ms);
    bool read_line_locked(std::string& line);
    std::string own_, fallback_;
    int sock_ = -1;
    std::string buf_;
    int64_t retry_after_ms_ = 0;
    std::mutex mu_;
};

// Queued input ('M' pointer move, 'E' key or button event, each with its JSON after the tag) as
// the event lists of input-send-event commands, split so one command never holds two events for the same key or button.
std::vector<std::string> input_commands(const std::vector<std::string>& batch);
// Whether type_text has a key for c; it skips the characters it has none for.
bool typeable(char c);
std::string key_event_cmd(const std::vector<std::pair<std::string, bool>>& events);
std::string abs_move_cmd(int ax, int ay);
std::string btn_cmd(const std::string& button, bool down);
// The pointer positions a drag passes through: the start, then `steps` moves to the end.
std::vector<std::pair<int, int>> drag_path(int ax1, int ay1, int ax2, int ay2, int steps);
// s as the inside of a JSON string.
std::string json_escape(const std::string& s);
bool read_ppm_size(const std::string& path, int& w, int& h);
bool read_ppm(const std::string& path, std::vector<uint8_t>& rgb, int& w, int& h);

} // namespace lsm::lnx
