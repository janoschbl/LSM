#pragma once
// Small POSIX helpers for the Linux host: time, processes with pipes, paths, base64.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace lsm::lnx {

int64_t now_ms();
void sleep_ms(int64_t ms);

std::string b64_encode(const std::string& in);
std::string b64_decode(const std::string& in);

// Single-quotes s for /bin/sh.
std::string sh_quote(const std::string& s);

// LSM's own files: $LSM_ROOT, else $XDG_DATA_HOME/lsm (~/.local/share/lsm).
std::string lsm_root();
// $LSM_<name>, else the older $WSM_<name>; empty when neither is set.
std::string env(const char* name);
// Settings: $LSM_<KEY> (dashes as underscores), else "key = value" in config_path().
std::string config_path();    // $XDG_CONFIG_HOME/lsm/config (~/.config/lsm/config)
std::string setting(const std::string& key);
bool set_setting(const std::string& key, const std::string& value);   // empty value: remove
// Experimental: window-mode = tiled hands window sizes to the compositor (Hyprland tiling).
bool tiling_enabled();
// reims-ctl's binary: $REIMS_CTL, else ~/.local/bin/reims-ctl, ~/.cargo/bin/reims-ctl, or PATH.
std::string reims_ctl_bin();
// Live Hyprland instance signature: validates $HYPRLAND_INSTANCE_SIGNATURE against its .socket2.sock,
// or auto-discovers the newest live instance under $XDG_RUNTIME_DIR/hypr/*/.socket2.sock (and updates
// $HYPRLAND_INSTANCE_SIGNATURE so child hyprctl calls succeed). Empty when Hyprland isn't running.
std::string hyprland_signature();
// The runtime's VM folder: the one reims-ctl's registry names, else (not made yet) the vm-dir
// setting for lsm-default, else default_vm_dir().
std::string vm_dir(const std::string& vm);
std::string default_vm_dir(const std::string& vm);   // ~/.local/share/reims-ctl/vms/<vm>
std::string default_vm();
// Per-login scratch for sockets and frame dumps ($XDG_RUNTIME_DIR/lsm); created on first use.
std::string runtime_dir();
// LSM's own QMP socket for channel ("in", "cap"): the runtime dir's, else the one the running QEMU
// was started with (another session's runtime dir, or an older LSM's VM folder).
std::string qmp_socket(const std::string& vm, const char* channel);
// The running QEMU's -qmp unix socket whose name ends in -<channel>.sock; empty when none.
std::string running_qmp_socket(const std::string& vm, const char* channel);
std::string guest_key();      // the runtime's SSH key (made by setup)
// The folder holding lsm-guest/ (the scripts that run inside macOS).
std::string guest_scripts_dir();
// lsm-prepare.sh, which installs Reims. Empty when it isn't next to LSM.
std::string prepare_script();
// lsm-vsock-sftp helper for high-speed AF_VSOCK sshfs mounts; empty if unavailable.
std::string vsock_sftp_helper();
// Guest AF_VSOCK CID parsed from vm.toml (0 if vsock is not configured).
uint32_t vm_vsock_cid(const std::string& vm);
// Absolute form of a mount folder, and whether something is mounted there. Neither touches the folder
// itself: any access to a mount whose VM is gone blocks.
std::string mount_path(const std::string& path);
bool is_mounted(const std::string& path);
// Builds the optimal sshfs argv (AF_VSOCK direct SFTP when available, else SLIRP TCP fallback).
std::vector<std::string> sshfs_mount_argv(const std::string& vm, const std::string& target, int ssh_port = 2222);
// The running binary's folder (/proc/self/exe's parent).
std::string self_dir();

// A child process with its stdin/stdout (stderr merged into stdout) as pipes.
struct Proc {
    int pid = -1;
    int in_w = -1;    // write end of the child's stdin (-1 once closed)
    int out_r = -1;   // read end of the child's stdout+stderr
};
// SIGTERM, SIGINT and SIGHUP end LSM's children too (each runs in its own process group, so a
// Ctrl+C or the setup screen's Stop wouldn't reach them), then LSM itself.
void end_children_on_signals();
// argv[0] is looked up on PATH.
bool spawn(const std::vector<std::string>& argv, Proc& p);
void close_in(Proc& p);
// Reads what is available within wait_ms. Returns bytes read, 0 on timeout, -1 on EOF.
int read_some(Proc& p, std::string& into, int wait_ms);
// Waits for exit (up to timeout_ms; then kills). Returns exit code, 255 when killed.
int wait_exit(Proc& p, int64_t timeout_ms);
bool alive(const Proc& p);
void kill_proc(Proc& p);

// Runs argv to completion; output (stdout+stderr) into *out. Lines go to on_line as they come.
int run(const std::vector<std::string>& argv, std::string* out = nullptr, int64_t timeout_ms = 120000,
        const std::function<void(const std::string&)>& on_line = {});

// ssh/scp into the runtime (wsm@127.0.0.1:port, the setup's key).
std::vector<std::string> ssh_argv(int port = 2222);
std::vector<std::string> scp_argv(int port = 2222);

std::string read_file(const std::string& path);
bool write_file(const std::string& path, const std::string& data, int mode = 0644);

void log_line(const std::string& tag, const std::string& msg);

// The host monitor macOS is fitted to: its usable area (minus bars) in global desktop
// coordinates. Hyprland: $LSM_MONITOR or the largest monitor; elsewhere: unknown (ok = false).
struct HostArea {
    bool ok = false;
    std::string name;
    int x = 0, y = 0, w = 0, h = 0;
};
HostArea host_area();
// macOS's menu bar (points). LSM doesn't show it, so the runtime's screen is the host area plus
// this much, and a window at the runtime's top edge lands at the host area's top edge.
constexpr int kMenuBarPt = 30;

} // namespace lsm::lnx
