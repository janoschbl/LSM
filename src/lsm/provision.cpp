#include "provision.hpp"
#include "qmp.hpp"
#include "util.hpp"

#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <random>

namespace fs = std::filesystem;

namespace lsm::lnx {

namespace {

// Colour-coded result channel. Recovery has no network and no shared disk, so a command's
// outcome is reported by painting Terminal's window green (success) or red (failure), which
// the host reads from a QMP screendump.
constexpr const char* kColourFns =
    "G(){ printf '\\033[42m'; printf '\\033[2J\\033[3J\\033[H'; i=0; while [ $i -lt 40 ]; do printf '%130s\\n' ''; i=$((i+1)); done; printf '\\033[0m'; };"
    "R(){ printf '\\033[41m'; printf '\\033[2J\\033[3J\\033[H'; i=0; while [ $i -lt 40 ]; do printf '%130s\\n' ''; i=$((i+1)); done; printf '\\033[0m'; };";

// /etc/kcpassword: the auto-login password, NUL-terminated, padded to 12 bytes, XORed with
// Apple's fixed key.
std::string kcpassword(const std::string& pw) {
    static const unsigned char key[] = {0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F};
    std::string b = pw + '\0';
    while (b.size() % 12) b.push_back('\0');
    for (size_t i = 0; i < b.size(); ++i) b[i] = static_cast<char>(static_cast<unsigned char>(b[i]) ^ key[i % sizeof(key)]);
    return b;
}

std::vector<std::string> split_args(const std::string& s) {
    // reims-ctl arguments: whitespace separated, "..." groups (no escapes needed here).
    std::vector<std::string> out;
    std::string cur;
    bool q = false, any = false;
    for (char c : s) {
        if (c == '"') { q = !q; any = true; continue; }
        if (!q && (c == ' ' || c == '\t')) {
            if (any) out.push_back(cur);
            cur.clear(); any = false;
            continue;
        }
        cur.push_back(c); any = true;
    }
    if (any) out.push_back(cur);
    return out;
}

} // namespace

std::string guest_scripts_dir() {
    if (std::string e = env("GUEST_DIR"); !e.empty()) return e;
    // Next to the binary (installed: <prefix>/share/lsm/lsm-guest), else the source tree.
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        fs::path p = fs::path(exe).parent_path();
        for (auto c : {p / "../share/lsm/lsm-guest", p / "lsm-guest"})
            if (fs::exists(c / "provision")) return fs::weakly_canonical(c).string();
    }
    return LSM_SOURCE_DIR "/src/lsm-guest";
}

Provisioner::Provisioner(std::string vm, int ssh_port)
    : vm_(std::move(vm)), vm_dir_(vm_dir(vm_)), root_(lsm_root()), ssh_port_(ssh_port) {}

void Provisioner::say(const std::string& s) const { log_line("setup", s); }
bool Provisioner::fail(const std::string& s) const { log_line("setup", "FAILED: " + s); return false; }

bool Provisioner::ready() const { return fs::exists(root_ + "/runtime-ready"); }

int Provisioner::reims(const std::string& args, std::string* out) const {
    std::vector<std::string> argv{reims_ctl_bin()};
    for (auto& a : split_args(args)) argv.push_back(a);
    std::string acc;
    int last_pct = -1;
    int rc = lnx::run(argv, &acc, 6 * 3600 * 1000LL, [&](const std::string& line) {
        // Downloads report "... 41% ..."; show each new percent once.
        auto p = line.find('%');
        if (p != std::string::npos && p > 0) {
            size_t b = p;
            while (b > 0 && (std::isdigit(static_cast<unsigned char>(line[b - 1])) || line[b - 1] == '.')) --b;
            int pct = std::atoi(line.c_str() + b);
            if (b < p && pct != last_pct) { last_pct = pct; log_line("reims-ctl", line); }
        } else if (!line.empty()) {
            log_line("reims-ctl", line);
        }
    });
    if (out) *out = acc;
    if (rc != 0) say("reims-ctl " + args + " -> exit " + std::to_string(rc));
    return rc;
}

bool Provisioner::vm_running() const { return QmpClient(vm_dir_ + "/qmp.sock").alive(); }

uint64_t Provisioner::disk_bytes() const {
    // Allocated bytes (the image is sparse on Linux, so its length says nothing).
    std::error_code ec;
    fs::path d = fs::path(vm_dir_) / "disk.qcow2";
    if (!fs::exists(d, ec)) return 0;
    std::string out;
    if (lnx::run({"du", "-B1", "--", d.string()}, &out, 10000) != 0) return 0;
    return std::strtoull(out.c_str(), nullptr, 10);
}

bool Provisioner::screen(std::vector<uint8_t>& rgb, int& w, int& h) const {
    return QmpClient(vm_dir_ + "/qmp.sock").screendump(runtime_dir() + "/" + vm_ + "-prov-screen.ppm", rgb, w, h);
}

double Provisioner::lit_fraction() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen(px, w, h)) return -1;
    size_t lit = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 7) if (px[i * 3] + px[i * 3 + 1] + px[i * 3 + 2] > 60) ++lit;
    return static_cast<double>(lit) / (total / 7.0);
}

static int verdict_of(const std::vector<uint8_t>& px, int w, int h) {
    size_t green = 0, red = 0, total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; i += 3) {
        int r = px[i * 3], g = px[i * 3 + 1], b = px[i * 3 + 2];
        // Relative, so any Terminal theme works (Tahoe's Recovery paints a muted 108,170,113).
        if (g > 120 && g > r + 40 && g > b + 40) ++green;
        else if (r > 140 && r > g + 50 && r > b + 50) ++red;
    }
    double gf = green / (total / 3.0), rf = red / (total / 3.0);
    if (gf > 0.04 && gf > rf) return 1;
    if (rf > 0.04) return 2;
    return 0;
}

Provisioner::Verdict Provisioner::wait_verdict(int timeout_s) const {
    for (int t = 0; t < timeout_s; t += 3) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (screen(px, w, h)) {
            int v = verdict_of(px, w, h);
            if (v == 1) return Verdict::Green;
            if (v == 2) return Verdict::Red;
        }
        sleep_ms(3000);
    }
    return Verdict::None;
}

bool Provisioner::guest_shell(const std::string& cmd) {
    QmpClient q(vm_dir_ + "/qmp.sock");
    say("guest$ " + cmd);
    q.combo({"ctrl", "c"}, 40);   // clear a partial line or an open quote's continuation prompt
    sleep_ms(200);
    // Clear to neutral first and wait until no verdict shows, so a stale green can't pass a
    // command that hasn't run yet.
    if (!q.type_text("\nprintf '\\033[0m\\033[2J\\033[3J\\033[H'\n")) return false;
    for (int i = 0; i < 60; ++i) {
        std::vector<uint8_t> px; int w = 0, h = 0;
        if (screen(px, w, h) && verdict_of(px, w, h) == 0) break;
        sleep_ms(1000);
    }
    std::string line = std::string(kColourFns) + " printf '\\033[0m'; printf '\\033[2J\\033[3J\\033[H'; ( " + cmd + " ) && G || R";
    return q.type_text(line + "\n");
}

// Terminal's window: its slate background (about 38,44,56) over a real part of the screen.
bool Provisioner::terminal_visible() const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen(px, w, h)) return false;
    size_t hit = 0, n = 0;
    for (int y = 0; y < h; y += 6)
        for (int x = 0; x < w; x += 6, ++n) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            if (std::abs(p[0] - 38) <= 9 && std::abs(p[1] - 44) <= 9 && std::abs(p[2] - 56) <= 9 && p[2] >= p[0] + 10) ++hit;
        }
    return n && hit * 20 > n;
}

// 0 = not a UI yet: mostly black (Apple logo, progress bar) or a plain screen. Recovery has a
// gradient, a window and icons. Otherwise a hash of the screen, to see when it stops changing.
bool Provisioner::ui_signature(uint64_t& sig) const {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen(px, w, h)) return false;
    uint64_t s = 1469598103934665603ull; size_t lit = 0, n = 0;
    std::vector<bool> seen(4096, false);
    int colours = 0;
    for (int y = 0; y < h; y += 8)
        for (int x = 0; x < w; x += 8, ++n) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            s = (s ^ (p[0] >> 3) ^ ((p[1] >> 3) << 5) ^ ((p[2] >> 3) << 10)) * 1099511628211ull;
            if (p[0] + p[1] + p[2] > 60) ++lit;
            int q = (p[0] >> 4) << 8 | (p[1] >> 4) << 4 | (p[2] >> 4);
            if (!seen[q]) { seen[q] = true; ++colours; }
        }
    sig = (n && lit * 20 > n && colours >= 24) ? s : 0;
    return true;
}

bool Provisioner::open_recovery_terminal() {
    QmpClient q(vm_dir_ + "/qmp.sock");
    for (int attempt = 0; attempt < 4; ++attempt) {
        q.key("esc");
        sleep_ms(800);
        q.combo({"shift", "meta_l", "t"}, 100);
        sleep_ms(6000);
        if (!terminal_visible()) {
            // Utilities > Terminal through the menu bar.
            q.click(static_cast<int>(122.0 / 872 * 32767), static_cast<int>(7.0 / 492 * 32767));
            sleep_ms(1200);
            q.click(static_cast<int>(125.0 / 872 * 32767), static_cast<int>(48.0 / 492 * 32767));
            sleep_ms(5000);
        }
        if (terminal_visible()) {
            sleep_ms(3000);
            guest_shell("true");
            if (wait_verdict(30) == Verdict::Green) return true;
        }
        say("Terminal not confirmed, retrying");
        q.key("esc");
        sleep_ms(5000);
    }
    return false;
}

bool Provisioner::step_create() {
    if (fs::exists(vm_dir_ + "/vm.toml")) { say("reusing the existing runtime " + vm_); return true; }
    say("Downloading macOS from Apple (about 19.7 GB) and creating the runtime");
    // The offline installer: setup drives its install script, no network needed in the guest.
    if (reims("create " + vm_ + " --macos tahoe --offline --memory 6G --cpus 4 --ssh-port " +
              std::to_string(ssh_port_) + " --network false") != 0)
        return fail("macOS couldn't be prepared. Check the internet connection and free space, then try again.");
    reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=1");
    return true;
}

bool Provisioner::step_boot_recovery() {
    say("Starting the macOS installer");
    if (!vm_running() && reims("start " + vm_) != 0) return fail("The macOS installer didn't start.");
    // Recovery's UI, drawn and unchanged for 15 s (the Apple logo and progress bar don't count).
    uint64_t prev = 0;
    for (int t = 0, still = 0; still < 3; t += 5) {
        if (t >= 900) return fail("The macOS installer didn't finish starting within 15 minutes.");
        sleep_ms(5000);
        uint64_t sig = 0;
        if (!ui_signature(sig) || sig == 0) { still = 0; prev = 0; continue; }
        still = sig == prev ? still + 1 : 0;
        prev = sig;
    }
    if (!open_recovery_terminal()) return fail("LSM couldn't take control of the macOS installer.");
    return true;
}

bool Provisioner::step_install() {
    say("Preparing the disk");
    // The system disk: the internal physical disk that holds neither OpenCore nor the installer.
    guest_shell(
        "if [ -d '/Volumes/Macintosh HD/Applications' ] || [ -d /Volumes/MacintoshHD/Applications ]; then true; else "
        "T=; for d in $(diskutil list internal physical | grep '^/dev/disk' | cut -d' ' -f1); do "
        "diskutil list $d | grep -qE 'OPENCORE|Installer|RECOVERY' || T=$d; done; "
        "[ -n \"$T\" ] && diskutil eraseDisk APFS 'Macintosh HD' GPT $T; fi");
    if (wait_verdict(180) != Verdict::Green) return fail("The disk for macOS couldn't be prepared.");

    // The writable volume, by diskutil's plist ("WritableVolume"). The text field is the fallback
    // for a Recovery whose plutil can't read the plist.
    const std::string pick_target =
        "V=; for c in '/Volumes/Macintosh HD' /Volumes/MacintoshHD; do "
        "W=$(diskutil info -plist \"$c\" 2>/dev/null | plutil -extract WritableVolume raw -o - - 2>/dev/null); "
        "if [ \"$W\" = true ] || diskutil info \"$c\" 2>/dev/null | grep -qE '(Volume Read-Only|Read-Only Volume): *No'; "
        "then V=$c; fi; done; [ -n \"$V\" ]";
    guest_shell(pick_target);
    if (wait_verdict(60) != Verdict::Green) return fail("The prepared disk wasn't available to the installer.");

    say("Copying the installer (a few minutes)");
    // Re-runnable: the existing disk is kept, an installer app without startosinstall is
    // installed again, and a SharedSupport.dmg that has to be copied goes to a .part name and is
    // renamed after a size check against the source, so an interrupted copy is never taken for
    // a finished one.
    guest_shell(pick_target + " && A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app 2>/dev/null | head -1); "
                "if [ -z \"$A\" ] || [ ! -x \"$A/Contents/Resources/startosinstall\" ]; then L=\"${V}Applications\"; "
                "mkdir -p \"$V/Applications\"; ln -sfn \"$V/Applications\" \"$L\"; "
                "CM_BUILD=CM_BUILD installer -pkg /Volumes/Installer/InstallAssistant.pkg -target \"$V\"; rm -f \"$L\"; "
                "A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1); fi; "
                "S=/Volumes/Installer/InstallAssistant.pkg; D=\"$A/Contents/SharedSupport/SharedSupport.dmg\"; "
                "if [ ! -f \"$D\" ]; then N=$(stat -f %z \"$S\") && [ -n \"$N\" ] && [ \"$N\" -gt 0 ] && "
                "mkdir -p \"$A/Contents/SharedSupport\" && rm -f \"$D.part\" && cp \"$S\" \"$D.part\" && "
                "[ \"$(stat -f %z \"$D.part\")\" = \"$N\" ] && mv \"$D.part\" \"$D\"; fi; "
                "[ -f \"$D\" ] && chmod -R 755 \"$A\" && [ -x \"$A/Contents/Resources/startosinstall\" ]");
    if (wait_verdict(1800) != Verdict::Green) return fail("The macOS installer couldn't be copied to the disk.");

    // Apple's license was accepted by the user when they ran `lsm setup --accept-license`.
    say("Installing macOS (this takes a while; the PC stays usable)");
    guest_shell(pick_target + " && A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1) && "
                "\"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\"");
    write_file(root_ + "/install-started", "startosinstall\n");
    return true;
}

bool Provisioner::step_wait_first_boot(bool resumed) {
    // startosinstall restarts several times. Progress is the disk's growth; done is the first
    // boot that stays up with the disk quiet.
    uint64_t start = disk_bytes(), last = start;
    int64_t quiet_since = now_ms();
    int last_pct = -1;
    bool restarted = resumed;   // a resumed run: the runtime was started again already
    const uint64_t min_growth = resumed ? 0 : 6ull * 1024 * 1024 * 1024;
    for (int t = 0; t < 4 * 3600; t += 20) {
        sleep_ms(20000);
        if (!vm_running()) {
            say("the runtime stopped during the install; starting it again");
            restarted = true;
            reims("start " + vm_);
            continue;
        }
        uint64_t now = disk_bytes();
        // The image can shrink (discarded blocks), and du fails to 0: never let that wrap
        // around into "grew by 16 EiB", which would pass the growth check below at once.
        const uint64_t grown = now > start ? now - start : 0;
        int pct = static_cast<int>(std::min(100.0, 100.0 * static_cast<double>(grown) / (14.0 * 1024 * 1024 * 1024)));
        if (pct / 10 != last_pct / 10) { last_pct = pct; say("install progress ~" + std::to_string(pct) + "%"); }
        // Quiet means no real writing: a booted desktop (Spotlight, Photos, logs) keeps adding a
        // cluster or two (64-128 KB) every minute, which would hold off "quiet" forever.
        if ((now > last ? now - last : last - now) > 64ull * 1024 * 1024) { last = now; quiet_since = now_ms(); }
        // A black screen is a restart: startosinstall's "Preparing" ends with one. Before that,
        // the disk goes quiet too (fast hosts finish copying minutes before the restart), so
        // done needs a restart seen, Recovery's Terminal gone, and a lit, quiet screen.
        double lit = lit_fraction();
        if (lit >= 0 && lit < 0.01 && !restarted) { restarted = true; say("the installer restarted the runtime"); }
        // Setup Assistant turns the display off after a few minutes: a black screen then
        // hides the finished install. A pointer nudge wakes it (and does nothing otherwise).
        if (restarted && lit >= 0 && lit < 0.01) {
            QmpClient q(vm_dir_ + "/qmp.sock");
            std::string r;
            for (int x : {16000, 16400, 16000})
                q.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" +
                          std::to_string(x) + "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":16000}}]}}", r, 1000);
            sleep_ms(1500);
            lit = lit_fraction();
        }
        // A real screen (many colours: Setup Assistant, a login window), not the installer's flat
        // grey or black phases, and not Recovery's Terminal.
        uint64_t sig = 0;
        if (restarted && grown >= min_growth && now_ms() - quiet_since > 240000 && lit > 0.05 &&
            ui_signature(sig) && sig != 0 && !terminal_visible())
            return true;
    }
    return fail("Installing macOS took longer than 4 hours and was stopped.");
}

bool Provisioner::make_payload(std::string& dir, std::string& err) {
    const std::string gdir = root_ + "/guest", key = guest_key(), pwfile = gdir + "/password";
    std::error_code ec;
    fs::create_directories(gdir, ec);
    fs::permissions(gdir, fs::perms::owner_all, ec);
    if (!fs::exists(key)) {
        if (lnx::run({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "lsm-runtime", "-f", key}, nullptr, 60000) != 0 ||
            !fs::exists(key + ".pub")) {
            err = "ssh-keygen isn't available (install openssh).";
            return false;
        }
    }
    std::string pw = read_file(pwfile);
    while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r' || pw.back() == ' ')) pw.pop_back();
    if (pw.empty()) {
        static const char cs[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
        std::random_device rd;   // getrandom(2)
        for (int i = 0; i < 20; ++i) pw.push_back(cs[rd() % (sizeof(cs) - 1)]);
        write_file(pwfile, pw, 0600);
    }
    dir = root_ + "/tmp/lsm-payload";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    write_file(dir + "/authorized_keys", read_file(key + ".pub"));
    write_file(dir + "/password", pw, 0600);
    write_file(dir + "/kcpassword", kcpassword(pw), 0600);
    fs::copy_file(guest_scripts_dir() + "/provision/lsm-offline-setup.sh", dir + "/lsm-offline-setup.sh",
                  fs::copy_options::overwrite_existing, ec);
    if (ec) { err = "LSM's guest scripts weren't found (" + guest_scripts_dir() + ")."; return false; }
    return true;
}

bool Provisioner::restart_vm() {
    reims("stop " + vm_ + " --force");
    for (int i = 0; i < 30 && vm_running(); ++i) sleep_ms(1000);
    sleep_ms(3000);
    for (int t = 0; t < 4; ++t) {
        if (reims("start " + vm_) == 0) return true;
        say("start failed, retrying");
        reims("stop " + vm_ + " --force");
        sleep_ms(5000);
    }
    return false;
}

bool Provisioner::boot_into_recovery() {
    QmpClient q(vm_dir_ + "/qmp.sock");
    for (int attempt = 0; attempt < 4; ++attempt) {   // the Cmd+R tap misses about half the time
        if (!restart_vm()) return false;
        for (int i = 0; i < 50 && !q.alive(); ++i) sleep_ms(200);
        // Tap Cmd+R through OpenCore's start (KeySupport forgets keys that don't repeat).
        int64_t t0 = now_ms();
        while (now_ms() - t0 < 25000) {
            q.key_events(true, {"meta_l", "r"});
            sleep_ms(40);
            q.key_events(false, {"r"});
            sleep_ms(40);
        }
        q.key_events(false, {"meta_l"});
        // Wait until Recovery's UI is lit and has stopped changing, then open Terminal.
        auto signature = [&](uint64_t& sig) { return ui_signature(sig); };
        uint64_t prev = 0;
        int settled = 0;
        bool opened = false;
        for (int t = 0; t < 300 && !opened; t += 5) {
            sleep_ms(5000);
            uint64_t sig = 0;
            bool got = signature(sig);
            if (!got || sig == 0) { settled = 0; prev = 0; continue; }
            settled = (sig == prev) ? settled + 1 : 0;
            prev = sig;
            if (settled < 3) continue;
            for (int tries = 0; tries < 3 && !opened; ++tries) {
                uint64_t before = sig, after = 0;
                q.key("esc");
                sleep_ms(800);
                q.combo({"shift", "meta_l", "t"}, 100);
                sleep_ms(6000);
                signature(after);
                if (after != 0 && after != before && terminal_visible()) opened = true;
            }
            if (!opened) { settled = 0; prev = 0; }
        }
        if (opened) {
            sleep_ms(3000);
            guest_shell("ls /Volumes/*/lsm-offline-setup.sh >/dev/null");
            if (wait_verdict(60) == Verdict::Green) return true;
        }
        say("Recovery Terminal not confirmed (attempt " + std::to_string(attempt + 1) + ")");
    }
    return false;
}

bool Provisioner::ssh_ok(int timeout_ms) const {
    auto a = ssh_argv(ssh_port_);
    // Ready means LSM's account owns the desktop (auto-login is past any first-run screen)
    // and sudo needs no password.
    a.push_back("sudo -n true && [ \"$(stat -f %Su /dev/console)\" = wsm ]");
    return lnx::run(a, nullptr, timeout_ms) == 0;
}

bool Provisioner::click_blue_button() {
    std::vector<uint8_t> px; int w = 0, h = 0;
    if (!screen(px, w, h)) return false;
    long sx = 0, sy = 0, n = 0;
    for (int y = h / 2; y < h; y += 2)
        for (int x = w / 4; x < w * 3 / 4; x += 2) {
            const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 3];
            if (p[2] > 190 && p[0] < 60 && p[1] > 90 && p[1] < 170) { sx += x; sy += y; ++n; }
        }
    if (n < 150) return false;
    int cx = static_cast<int>(sx / n), cy = static_cast<int>(sy / n);
    say("clicking the blue button at " + std::to_string(cx) + "," + std::to_string(cy));
    QmpClient(vm_dir_ + "/qmp.sock").click(cx * 32767 / w, cy * 32767 / h);
    return true;
}

bool Provisioner::step_first_boot_setup() {
    say("Setting up macOS for LSM: account, sign-in and remote access");
    if (fs::exists(guest_key())) {
        // An earlier run may have set up the account already; then only the network was missing.
        if (read_file(vm_dir_ + "/vm.toml").find("enabled = false") != std::string::npos) {
            reims("set " + vm_ + " --network true");
            if (vm_running()) restart_vm();
        }
        for (int t = 0; t < 180 && vm_running(); t += 20)
            if (ssh_ok(20000)) { say("already reachable over SSH"); return true; } else sleep_ms(20000);
    }
    std::string dir, err;
    if (!make_payload(dir, err)) return fail(err);
    // The payload as a read-only FAT stick, only for this boot.
    reims("stop " + vm_);
    reims("set " + vm_ + " --extra-args \"-drive if=none,id=lsmpayload,driver=vvfat,dir=" + dir +
          ",fat-type=16,label=LSMPAYLOAD,read-only=on -device usb-storage,bus=xhci.0,drive=lsmpayload,removable=on\"");
    bool ok = boot_into_recovery();
    if (ok) {
        guest_shell("P=$(dirname \"$(ls /Volumes/*/lsm-offline-setup.sh | head -1)\") && sh \"$P/lsm-offline-setup.sh\" \"$P\"");
        ok = wait_verdict(300) == Verdict::Green;
        if (!ok) err = "macOS couldn't be set up for LSM.";
    } else {
        err = "LSM couldn't start macOS's recovery system to finish the setup.";
    }
    if (ok) {
        // Let the writes reach the disk, then let QEMU flush its image (stop) and quit cleanly;
        // killing QEMU loses qcow2 index entries it still holds in memory.
        guest_shell("sync; sync");
        sleep_ms(10000);
        QmpClient q(vm_dir_ + "/qmp.sock");
        std::string r;
        q.execute("{\"execute\":\"stop\"}", r, 30000);
        q.execute("{\"execute\":\"quit\"}", r, 30000);
        for (int i = 0; i < 60 && vm_running(); ++i) sleep_ms(1000);
    }
    reims("stop " + vm_ + " --force");
    reims("set " + vm_ + " --extra-args \"\"");
    std::error_code ec;
    fs::remove_all(dir, ec);   // holds the password in clear text
    if (!ok) return fail(err);

    say("Starting macOS for its first sign-in");
    // The install ran without a network card (so it fetched no updates); SSH needs one now.
    reims("set " + vm_ + " --network true");
    if (!restart_vm()) return fail("macOS didn't start after setup.");
    for (int t = 0; t < 20 * 60; t += 20) {
        if (ssh_ok(20000)) { say("runtime reachable after " + std::to_string(t) + " s"); return true; }
        if (t >= 120) click_blue_button();
        sleep_ms(20000);
    }
    return fail("macOS started, but LSM couldn't sign in to it.");
}

bool Provisioner::step_finish() {
    say("Finishing up");
    reims("eject " + vm_);
    reims("set " + vm_ + " --network true");
    // From now on macOS's own screen is never shown; LSM shows app windows instead.
    reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=0");
    write_file(root_ + "/runtime-ready", vm_ + "\n");
    say("macOS is ready");
    return true;
}

bool Provisioner::run() {
    if (ready()) { say("macOS is already set up"); return true; }
    if (access("/dev/kvm", R_OK | W_OK) != 0) return fail("/dev/kvm isn't usable: enable virtualization and join the kvm group.");
    if (!step_create()) return false;
    // An installed system (an interrupted run after the install) goes straight to account setup.
    // Markers, so a rerun picks up where the last one stopped: install-started once
    // startosinstall runs, install-done once the installed macOS has booted.
    if (!fs::exists(root_ + "/install-done")) {
        const bool fresh = !fs::exists(root_ + "/install-started");
        if (fresh) {
            if (!step_boot_recovery()) return false;
            if (!step_install()) return false;
        } else {
            say("resuming: macOS's installer already ran; waiting for it to finish");
            if (!vm_running()) reims("start " + vm_);
        }
        if (!step_wait_first_boot(!fresh)) return false;
        write_file(root_ + "/install-done", "ok\n");
    }
    if (!step_first_boot_setup()) return false;
    return step_finish();
}

bool Provisioner::repair_first_boot() {
    if (!step_first_boot_setup()) return false;
    if (!ready()) return step_finish();
    return true;
}

} // namespace lsm::lnx
