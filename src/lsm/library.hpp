#pragma once
// The Mac app library (which apps macOS has, with their icons) and the runtime's state.
// Shared by `lsm` and the launcher.
#include <string>
#include <vector>

namespace lsm::lnx {

constexpr int kSshPort = 2222;

struct MacApp {
    std::string id;         // bundle id (com.apple.Safari)
    std::string name;       // as Finder shows it
    std::string version;
    std::string path;       // inside macOS
    std::string category;   // LSApplicationCategoryType without "public.app-category."
    bool system = false;    // ships with macOS (/System/Applications)
};

// A bundle id becomes a file name on the host (icon, launcher), so allow only what bundle ids use.
bool valid_bundle_id(const std::string& id);

// The app's icon on the host (256x256 PNG); the file may not exist yet.
std::string icon_file(const std::string& id);

// The last list macOS gave ($LSM_ROOT/apps.tsv), so the launcher has apps while macOS is off.
std::vector<MacApp> load_catalog();
bool save_catalog(const std::vector<MacApp>& apps);
const MacApp* find_app(const std::vector<MacApp>& apps, const std::string& id);
// Asks macOS (reachable over SSH) for its apps, copies new or changed icons to the host and
// saves the list. Takes about a second, plus ~0.2 s per icon macOS has to draw the first time.
bool refresh_catalog(std::vector<MacApp>& apps, std::string& err);

// The runtime.
bool runtime_set_up();       // created and set up by `lsm setup`
bool runtime_running();      // QEMU is up
// Matches QEMU's query-status reply strictly for "status": "paused" (not internal-error, etc.).
bool qmp_status_is_paused(const std::string& reply);
// True when the running session reports paused or QEMU query-status reports "status": "paused".
bool runtime_paused(const std::string& vm = {});
// Wakes a paused VM via the running session ("wake") or QMP "cont". Returns true if already awake or resumed.
bool wake_runtime(const std::string& vm = {}, std::string* err = nullptr);

// Directory holding flock-backed awake-hold lock files ($XDG_RUNTIME_DIR/lsm/awake-holds).
std::string awake_holds_dir();
// Counts active flock-held awake locks (reaping any stale unlocked files from dead processes).
int count_awake_holds();

// RAII lock-file hold that suppresses idle auto-pause across session starts and restarts.
// Automatically released by the kernel if the holding process terminates abnormally.
class AwakeHold {
public:
    AwakeHold();
    ~AwakeHold();
    AwakeHold(const AwakeHold&) = delete;
    AwakeHold& operator=(const AwakeHold&) = delete;
    AwakeHold(AwakeHold&& other) noexcept;
    AwakeHold& operator=(AwakeHold&& other) noexcept;
    bool active() const { return fd_ >= 0; }
private:
    void release();
    int fd_ = -1;
    std::string path_;
};

// The `lsm run` session's control socket: one request line, one reply line. False when no
// session is running (or it didn't answer in time: "open" waits up to a minute for macOS).
std::string session_socket();
bool session_request(const std::string& line, std::string& reply, int timeout_ms = 90000);
// Bundle ids that have a window in the running session.
std::vector<std::string> open_bundles(const std::string& status_json);

} // namespace lsm::lnx
