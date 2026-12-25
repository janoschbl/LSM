// Unit tests for AF_VSOCK/TCP sshfs mount helpers and lsm-vsock-sftp fallback behavior.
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
    // 1. AF_VSOCK CID parsing and TCP fallback in sshfs_mount_argv().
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

    check(is_mounted("/proc") && is_mounted("/proc/"), "is_mounted finds a mount, with and without a trailing slash");
    check(!is_mounted("/proc/self") && !is_mounted(tmp.string()), "is_mounted is false for plain folders");

    ::unsetenv("LSM_MOUNT_TRANSPORT");
    if (fs::exists("/dev/vsock")) {
        const std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
        ::setenv("PATH", tmp.c_str(), 1);
        check(!contains_arg(sshfs_mount_argv("lsm-test-vm", "/tmp/MacHome", 2222), "ssh_command="), "no python3 on the host: TCP");
        ::setenv("PATH", path.c_str(), 1);
        const auto vsock_argv = sshfs_mount_argv("lsm-test-vm", "/tmp/MacHome", 2222);
        check(contains_arg(vsock_argv, "ssh_command="), "AF_VSOCK mount uses lsm-vsock-sftp when /dev/vsock exists");
    }

    // 2. The helper's own fallback to ssh must still name the guest's port and key: sshfs passes neither.
    if (std::system("command -v python3 >/dev/null 2>&1") == 0) {
        const fs::path bin = tmp / "bin", log = tmp / "ssh-args";
        fs::create_directories(bin);
        std::ofstream(bin / "ssh") << "#!/bin/sh\nprintf '%s\\n' \"$*\" > '" << log.string() << "'\n";
        fs::permissions(bin / "ssh", fs::perms::owner_all);
        const std::string cmd = "PATH='" + bin.string() + "':\"$PATH\" LSM_MOUNT_TRANSPORT=tcp LSM_ROOT=/lsm-test-root "
                                "python3 '" + vsock_sftp_helper() + "' -x wsm@127.0.0.1 -s sftp";
        check(std::system(cmd.c_str()) == 0, "helper falls back to ssh");
        const std::string args = read_file(log.string());
        check(args.find("-p 2222") != std::string::npos, "helper fallback connects to the guest's SSH port");
        check(args.find("-i /lsm-test-root/guest/id_ed25519") != std::string::npos, "helper fallback uses LSM's key");
        check(args.find("wsm@127.0.0.1 -s sftp") != std::string::npos, "helper fallback keeps sshfs's arguments");

        // 3. When the guest has no working python3 (e.g. clean macOS without Xcode CLT), the remote
        //    command checks Homebrew/xcode-select before touching /usr/bin/python3 and falls back to SSH.
        if (fs::exists("/dev/vsock")) {
            const fs::path probe_log = tmp / "ssh-calls";
            std::ofstream(bin / "ssh") << "#!/bin/sh\nprintf '%s\\n' \"$*\" >> '" << probe_log.string() << "'\n"
                                          "case \"$*\" in *xcode-select*) exit 127 ;; *) exit 0 ;; esac\n";
            fs::permissions(bin / "ssh", fs::perms::owner_all);
            const std::string vcmd = "PATH='" + bin.string() + "':\"$PATH\" LSM_VSOCK_CID=5002061 LSM_ROOT=/lsm-test-root "
                                     "XDG_RUNTIME_DIR='" + tmp.string() + "' "
                                     "python3 '" + vsock_sftp_helper() + "' -x wsm@127.0.0.1 -s sftp";
            check(std::system(vcmd.c_str()) == 0, "helper falls back cleanly when guest lacks python3/CLT");
            const std::string calls = read_file(probe_log.string());
            check(calls.find("xcode-select -p") != std::string::npos,
                  "guest command checks xcode-select before /usr/bin/python3 to avoid macOS CLT GUI prompt");
            check(calls.find("wsm@127.0.0.1 -s sftp") != std::string::npos,
                  "missing guest python3 falls back to plain ssh SFTP");
        }
    }

    fs::remove_all(tmp, ec);
    std::cout << "vsock_mount: all checks passed\n";
    return 0;
}
