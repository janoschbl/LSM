// Unit tests for idle auto-pause predicate and AF_VSOCK/TCP sshfs mount helpers.
#include "streamer.hpp"
#include "util.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using namespace lsm::lnx;

void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

bool contains_arg(const std::vector<std::string>& argv, const std::string& needle) {
    return std::any_of(argv.begin(), argv.end(), [&](const std::string& a) {
        return a.find(needle) != std::string::npos;
    });
}

} // namespace

int main() {
    // 1. Idle auto-pause predicate invariants.
    check(!should_idle_pause(0, false, true, false, 0, 500000, 0), "idle_pause_secs=0 disables auto-pause");
    check(!should_idle_pause(60, true, true, false, 0, 500000, 0), "already paused does not re-trigger");
    check(!should_idle_pause(60, false, false, false, 0, 500000, 0), "not watching does not pause");
    check(!should_idle_pause(60, false, true, true, 0, 500000, 0), "opening apps suppresses auto-pause");
    check(!should_idle_pause(60, false, true, false, 1, 500000, 0), "visible windows suppress auto-pause");
    check(!should_idle_pause(60, false, true, false, 0, 69999, 10000), "does not pause before timeout");
    check(should_idle_pause(60, false, true, false, 0, 70000, 10000), "pauses once idle >= N seconds with 0 windows");

    // 2. AF_VSOCK CID parsing and TCP fallback in sshfs_mount_argv().
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / ("lsm-mount-test-" + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    const fs::path data_home = tmp / "data";
    const fs::path cfg_home = tmp / "config";
    const fs::path vm_folder = data_home / "reims-ctl/vms/lsm-test-vm";
    fs::create_directories(vm_folder);
    fs::create_directories(cfg_home);
    std::ofstream(vm_folder / "vm.toml") << "extra_args = [\"-device\", \"vhost-vsock-pci,guest-cid=5002061\"]\n";

    ::setenv("XDG_DATA_HOME", data_home.c_str(), 1);
    ::setenv("XDG_CONFIG_HOME", cfg_home.c_str(), 1);
    ::unsetenv("LSM_MOUNT_TRANSPORT");

    check(vm_vsock_cid("lsm-test-vm") == 5002061, "vm_vsock_cid extracts guest-cid from vm.toml");
    check(vm_vsock_cid("lsm-nonexistent") == 0, "vm_vsock_cid returns 0 when vm.toml is absent");
    check(!vsock_sftp_helper().empty(), "vsock_sftp_helper locates scripts/lsm-vsock-sftp");

    ::setenv("LSM_MOUNT_TRANSPORT", "tcp", 1);
    const auto tcp_argv = sshfs_mount_argv("lsm-test-vm", "/tmp/MacHome", 2222);
    check(!tcp_argv.empty() && tcp_argv[0] == "sshfs", "TCP fallback uses sshfs");
    check(!contains_arg(tcp_argv, "ssh_command="), "LSM_MOUNT_TRANSPORT=tcp disables vsock ssh_command");
    check(contains_arg(tcp_argv, "2222"), "TCP fallback passes SSH port");

    ::unsetenv("LSM_MOUNT_TRANSPORT");
    if (fs::exists("/dev/vsock")) {
        const auto vsock_argv = sshfs_mount_argv("lsm-test-vm", "/tmp/MacHome", 2222);
        check(contains_arg(vsock_argv, "ssh_command="), "AF_VSOCK mount uses lsm-vsock-sftp when /dev/vsock exists");
    }

    fs::remove_all(tmp, ec);
    std::cout << "idle_pause_mount: all checks passed\n";
    return 0;
}
