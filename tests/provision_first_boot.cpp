// Unit tests for Provisioner's first-boot completion tracker (step_wait_first_boot).
#include "provision.hpp"

#include <cstdio>
#include <string>

using namespace lsm::lnx;

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}
} // namespace

int main() {
    constexpr uint64_t kGiB = 1024ull * 1024 * 1024;
    constexpr uint64_t kMiB = 1024ull * 1024;

    // 1. Quiet-disk path still requires restart, growth >= 6 GiB, rich UI, and no Terminal.
    {
        FirstBootTracker t(10 * kGiB, 0, false);
        check(!t.update(20 * kGiB, 300000, 0.8, 0x1234, false), "does not finish before restart");
        t.restarted = true;
        check(!t.update(15 * kGiB, 600000, 0.8, 0x1234, false), "does not finish before 6 GiB growth");
        check(!t.update(20 * kGiB, 600000, 0.8, 0x1234, true), "does not finish while Recovery Terminal is visible");
        check(!t.update(20 * kGiB, 600000, 0.8, 0, false), "does not finish on monochrome boot screen (sig == 0)");
        // After disk goes quiet for > 240 s and Setup Assistant shows up, completes immediately.
        check(!t.update(20 * kGiB, 700000, 0.8, 0x1234, false), "quiet < 240s after last growth does not finish yet");
        check(t.update(20 * kGiB, 850000, 0.8, 0x1234, false), "quiet > 240s with rich non-Terminal UI finishes");
    }

    // 2. Tahoe Setup Assistant path: disk keeps growing ~45 MiB/min (>64 MiB every ~100 s),
    //    constantly resetting quiet_since_ms, while Setup Assistant UI stays continuously visible.
    {
        FirstBootTracker t(10 * kGiB, 0, false);
        t.restarted = true;
        uint64_t disk = 22 * kGiB;
        int64_t now = 1000000;
        bool finished = false;
        int64_t finish_at = 0;
        for (int step = 0; step < 20; ++step) {
            disk += 15 * kMiB;   // 15 MiB per 20 s tick = 45 MiB/min
            now += 20000;
            if (t.update(disk, now, 0.75, 0x9999, false)) {
                finished = true;
                finish_at = now;
                break;
            }
        }
        check(finished, "sustained non-Terminal UI finishes despite Tahoe background disk writes");
        check(finish_at == 1000000 + 20000 + 260000, "finishes once continuous UI exceeds 240 s");
    }

    // 3. Dropping back to a monochrome boot/progress screen resets the continuous UI timer.
    {
        FirstBootTracker t(10 * kGiB, 0, true);
        uint64_t disk = 10 * kGiB;
        check(!t.update(disk, 10000, 0.8, 0xaaaa, false), "start UI timer at 10s");
        disk += 80 * kMiB;
        check(!t.update(disk, 200000, 0.8, 0xaaaa, false), "190s of UI not enough yet");
        // Reboot / monochrome Apple logo resets ui_since_ms.
        check(!t.update(disk, 220000, 0.02, 0, false), "monochrome screen resets UI timer");
        disk += 80 * kMiB;
        check(!t.update(disk, 260000, 0.8, 0xbbbb, false), "new UI starts fresh at 260s");
        disk += 80 * kMiB;
        check(!t.update(disk, 480000, 0.8, 0xbbbb, false), "220s after reset is still below 240s");
        disk += 80 * kMiB;
        check(t.update(disk, 520000, 0.8, 0xbbbb, false), "260s after reset completes");
    }

    // 4. Disk shrink / du error returning 0 never wraps around into huge growth.
    {
        FirstBootTracker t(10 * kGiB, 0, false);
        t.restarted = true;
        check(!t.update(0, 500000, 0.8, 0x1234, false), "du failure (0 bytes) does not wrap around");
        check(!t.update(0, 760000, 0.8, 0x1234, false), "du failure (0 bytes) never counts as growth");
    }

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("provision_first_boot: all checks passed");
    return 0;
}
