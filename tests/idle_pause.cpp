// Unit tests for idle auto-pause predicate, active guest sshfs mount detection, and wake/stop serialization.
#include "streamer.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

using namespace lsm::lnx;

void check(bool passed, const char* message) {
    if (!passed) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

} // namespace

int main() {
    // 1. Basic idle auto-pause invariants.
    check(!should_idle_pause(0, false, true, false, 0, 500000, 10000), "idle_pause_secs=0 disables auto-pause");
    check(!should_idle_pause(60, true, true, false, 0, 500000, 10000), "already paused does not re-trigger");
    check(!should_idle_pause(60, false, false, false, 0, 500000, 10000), "not watching does not pause");
    check(!should_idle_pause(60, false, true, true, 0, 500000, 10000), "opening apps suppresses auto-pause");
    check(!should_idle_pause(60, false, true, false, 1, 500000, 10000), "visible windows suppress auto-pause");
    check(!should_idle_pause(60, false, true, false, 0, 69999, 10000), "does not pause before timeout");
    check(should_idle_pause(60, false, true, false, 0, 70000, 10000), "pauses once idle >= N seconds with 0 windows");

    // 2. Headless work suppression (lsm shell / lsm install holds and active guest sshfs mounts).
    check(!should_idle_pause(60, false, true, false, 0, 70000, 10000, 1, false),
          "active awake hold suppresses auto-pause");
    check(!should_idle_pause(60, false, true, false, 0, 70000, 10000, 0, true),
          "active guest sshfs mount suppresses auto-pause");

    // 3. /proc/mounts parsing for active guest sshfs mounts.
    const std::string mounts_none =
        "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
        "user@example.com:/srv /mnt/remote fuse.sshfs rw,nosuid,nodev 0 0\n";
    const std::string mounts_guest =
        "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
        "wsm@127.0.0.1:/Users/wsm /home/user/MacHome fuse.sshfs rw,nosuid,nodev 0 0\n";
    check(!has_active_guest_mount(mounts_none), "non-guest sshfs mounts do not block idle pause");
    check(has_active_guest_mount(mounts_guest), "wsm@127.0.0.1 sshfs mount blocks idle pause");

    std::cout << "idle_pause: all checks passed\n";
    return 0;
}
