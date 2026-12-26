// Unit and integration tests for idle auto-pause: predicate, /proc/mounts parser, strict QMP
// status parsing, flock awake holds across session restarts/crashes, wake/stop serialization,
// computer-use wake on paused VM, quitting lsm run with an open hold, and lsm shell SIGTERM cleanup.
#include "computer_use.hpp"
#include "library.hpp"
#include "streamer.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace lsm::lnx {

struct StreamerTestPeer {
    static void set_watching(Streamer& st, bool v) { st.watching_.store(v); }
    static void set_opening_apps(Streamer& st, bool v) { st.opening_apps_.store(v); }
};

} // namespace lsm::lnx

namespace {

using namespace lsm::lnx;

void check(bool passed, const std::string& message) {
    if (!passed) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

struct DummyPresenter : Presenter {
    void upsert(const GuestWindow&, double) override {}
    void destroy(uint32_t) override {}
    void present(uint32_t, int, int, std::vector<uint8_t>&&) override {}
    void guest_clipboard(const std::string&) override {}
};

struct StreamCapture {
    std::ostringstream out, err;
    std::streambuf* old_out;
    std::streambuf* old_err;
    StreamCapture() : old_out(std::cout.rdbuf(out.rdbuf())), old_err(std::cerr.rdbuf(err.rdbuf())) {}
    ~StreamCapture() {
        std::cout.rdbuf(old_out);
        std::cerr.rdbuf(old_err);
    }
};

struct FakeQemu {
    std::string path;
    int srv = -1;
    std::atomic<bool> stopping{false};
    std::mutex mu;
    std::condition_variable cv;
    std::string status = "running";
    int stop_delay_ms = 0;
    int stop_count = 0;
    int cont_count = 0;
    bool in_stop = false;
    std::vector<std::string> cmds;
    std::thread th;

    explicit FakeQemu(std::string p) : path(std::move(p)) {
        fs::remove(path);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
        srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        check(srv >= 0 && bind(srv, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(srv, 16) == 0,
              "FakeQemu bind/listen failed");
        th = std::thread([this] { serve(); });
    }

    ~FakeQemu() { stop_server(); }

    void stop_server() {
        if (srv < 0) return;
        stopping.store(true);
        shutdown(srv, SHUT_RDWR);
        if (th.joinable()) th.join();
        close(srv);
        srv = -1;
    }

    static void say(int c, std::string line) {
        line += "\r\n";
        (void)!write(c, line.data(), line.size());
    }

    void serve() {
        for (int c; (c = accept(srv, nullptr, nullptr)) >= 0; close(c)) {
            say(c, "{\"QMP\":{}}");
            std::string buf;
            char tmp[4096];
            for (ssize_t n; (n = read(c, tmp, sizeof(tmp))) > 0;) {
                buf.append(tmp, static_cast<size_t>(n));
                for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
                    const std::string line = buf.substr(0, nl);
                    if (line.find("\"query-status\"") != std::string::npos) {
                        std::string st;
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            st = status;
                        }
                        const std::string running = (st == "running") ? "true" : "false";
                        say(c, "{\"return\":{\"status\":\"" + st + "\",\"singlestep\":false,\"running\":" + running + "}}");
                    } else if (line.find("\"stop\"") != std::string::npos) {
                        int delay = 0;
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            delay = stop_delay_ms;
                            in_stop = true;
                            cmds.push_back("stop");
                            ++stop_count;
                        }
                        cv.notify_all();
                        if (delay > 0) sleep_ms(delay);
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            status = "paused";
                            in_stop = false;
                        }
                        cv.notify_all();
                        say(c, "{\"return\":{}}");
                    } else if (line.find("\"cont\"") != std::string::npos) {
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            status = "running";
                            cmds.push_back("cont");
                            ++cont_count;
                        }
                        cv.notify_all();
                        say(c, "{\"return\":{}}");
                    } else if (line.find("\"input-send-event\"") != std::string::npos) {
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            cmds.push_back("input");
                        }
                        say(c, "{\"return\":{}}");
                    } else {
                        say(c, "{\"return\":{}}");
                    }
                }
            }
        }
    }
};

void test_predicates() {
    check(!should_idle_pause(0, false, true, false, 0, 500000, 10000), "idle_pause_secs=0 disables auto-pause");
    check(!should_idle_pause(60, true, true, false, 0, 500000, 10000), "already paused does not re-trigger");
    check(!should_idle_pause(60, false, false, false, 0, 500000, 10000), "not watching does not pause");
    check(!should_idle_pause(60, false, true, true, 0, 500000, 10000), "opening apps suppresses auto-pause");
    check(!should_idle_pause(60, false, true, false, 1, 500000, 10000), "visible windows suppress auto-pause");
    check(!should_idle_pause(60, false, true, false, 0, 69999, 10000), "does not pause before timeout");
    check(should_idle_pause(60, false, true, false, 0, 70000, 10000), "pauses once idle >= N seconds with 0 windows");
    check(!should_idle_pause(60, false, true, false, 0, 70000, 10000, 1, false),
          "active awake hold suppresses auto-pause");
    check(!should_idle_pause(60, false, true, false, 0, 70000, 10000, 0, true),
          "active guest sshfs mount suppresses auto-pause");

    const std::string mounts_none =
        "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
        "user@example.com:/srv /mnt/remote fuse.sshfs rw,nosuid,nodev 0 0\n";
    const std::string mounts_guest =
        "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
        "wsm@127.0.0.1:/Users/wsm /home/user/MacHome fuse.sshfs rw,nosuid,nodev 0 0\n";
    check(!has_active_guest_mount(mounts_none), "non-guest sshfs mounts do not block idle pause");
    check(has_active_guest_mount(mounts_guest), "wsm@127.0.0.1 sshfs mount blocks idle pause");
}

void test_qmp_status_is_paused() {
    check(qmp_status_is_paused(R"({"return":{"status":"paused","running":false}})"),
          "matches compact status paused");
    check(qmp_status_is_paused(R"({"return": {"status": "paused", "singlestep": false, "running": false}})"),
          "matches spaced status paused");
    check(!qmp_status_is_paused(R"({"return":{"status":"running","running":true}})"),
          "rejects running");
    check(!qmp_status_is_paused(R"({"return":{"status":"internal-error","running":false}})"),
          "rejects internal-error even with running:false");
    check(!qmp_status_is_paused(R"({"return":{"status":"io-error","running":false}})"),
          "rejects io-error");
    check(!qmp_status_is_paused(R"({"return":{"status":"shutdown","running":false}})"),
          "rejects shutdown");
    check(!qmp_status_is_paused(R"({"return":{"desc":"paused","status":"running"}})"),
          "rejects paused outside status field");
}

void test_awake_hold_files() {
    check(count_awake_holds() == 0, "starts with 0 awake holds");
    {
        AwakeHold h1;
        check(h1.active(), "first AwakeHold active");
        check(count_awake_holds() == 1, "counts 1 awake hold");
        {
            AwakeHold h2;
            check(h2.active(), "second AwakeHold active");
            check(count_awake_holds() == 2, "counts 2 awake holds");
            AwakeHold h3(std::move(h2));
            check(!h2.active() && h3.active(), "move transfers AwakeHold ownership");
            check(count_awake_holds() == 2, "move preserves hold count");
        }
        check(count_awake_holds() == 1, "releasing second hold leaves 1");
    }
    check(count_awake_holds() == 0, "releasing all holds leaves 0");

    // A child killed with SIGKILL must release its lock and be reaped automatically.
    int pipefd[2];
    check(pipe(pipefd) == 0, "pipe for SIGKILL hold test");
    pid_t pid = fork();
    check(pid >= 0, "fork for SIGKILL hold test");
    if (pid == 0) {
        close(pipefd[0]);
        AwakeHold child_hold;
        char c = child_hold.active() ? '1' : '0';
        (void)!write(pipefd[1], &c, 1);
        close(pipefd[1]);
        for (;;) pause();
    }
    close(pipefd[1]);
    char ready = 0;
    check(read(pipefd[0], &ready, 1) == 1 && ready == '1', "child acquired AwakeHold");
    close(pipefd[0]);
    check(count_awake_holds() == 1, "parent sees child's AwakeHold");
    kill(pid, SIGKILL);
    int st = 0;
    waitpid(pid, &st, 0);
    check(count_awake_holds() == 0, "SIGKILLed child hold is released and reaped");

    // A child with a different or unset XDG_RUNTIME_DIR must still coordinate via lsm_root().
    check(pipe(pipefd) == 0, "pipe for cross-XDG_RUNTIME_DIR hold test");
    pid_t xdg_pid = fork();
    check(xdg_pid >= 0, "fork for cross-XDG_RUNTIME_DIR hold test");
    if (xdg_pid == 0) {
        close(pipefd[0]);
        unsetenv("XDG_RUNTIME_DIR");
        AwakeHold child_hold;
        char c = child_hold.active() ? '1' : '0';
        (void)!write(pipefd[1], &c, 1);
        close(pipefd[1]);
        for (;;) pause();
    }
    close(pipefd[1]);
    ready = 0;
    check(read(pipefd[0], &ready, 1) == 1 && ready == '1', "child without XDG_RUNTIME_DIR acquired AwakeHold");
    close(pipefd[0]);
    check(count_awake_holds() == 1, "parent sees AwakeHold from process without XDG_RUNTIME_DIR");
    kill(xdg_pid, SIGKILL);
    waitpid(xdg_pid, &st, 0);
    check(count_awake_holds() == 0, "cross-XDG_RUNTIME_DIR child hold released after exit");
}

void test_streamer_pause_and_serialization(const std::string& qmp_sock) {
    FakeQemu qemu(qmp_sock);
    DummyPresenter presenter;

    // 1. Pre-session AwakeHold acquired before Streamer starts must prevent pause.
    {
        std::unique_ptr<AwakeHold> pre_hold = std::make_unique<AwakeHold>();
        Streamer st(presenter, "lsm-default", 1, CaptureMode::Independent);
        st.set_idle_pause_secs(1);
        st.start();
        StreamerTestPeer::set_watching(st, true);
        StreamerTestPeer::set_opening_apps(st, false);

        check(st.awake_holds() == 1, "Streamer sees pre-existing AwakeHold");
        sleep_ms(1400);
        check(!st.vm_paused(), "pre-existing AwakeHold prevents idle pause");
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            check(qemu.stop_count == 0, "QMP stop not called while pre-existing AwakeHold is active");
        }

        // Release the hold: Streamer should now idle-pause within ~2.5s.
        pre_hold.reset();
        const int64_t deadline = now_ms() + 3500;
        while (!st.vm_paused() && now_ms() < deadline) sleep_ms(50);
        check(st.vm_paused(), "Streamer pauses after pre-existing AwakeHold is released");
        {
            // vm_paused() turns true just before the QMP stop is sent.
            std::unique_lock<std::mutex> lk(qemu.mu);
            qemu.cv.wait_for(lk, std::chrono::seconds(3), [&] { return qemu.status == "paused"; });
            check(qemu.stop_count == 1 && qemu.status == "paused", "FakeQemu transitioned to paused");
        }

        // 2. runtime_paused() must distinguish paused vs internal-error vs running.
        check(runtime_paused("lsm-default"), "runtime_paused is true when paused");
        check(st.wake_vm(), "wake_vm resumes paused VM");
        check(!st.vm_paused(), "Streamer vm_paused is false after wake_vm");
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            qemu.status = "internal-error";
        }
        check(!runtime_paused("lsm-default"), "runtime_paused is false for internal-error");
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            qemu.status = "running";
        }

        // 3. Wake/stop serialization: call wake_vm() while QMP stop is in flight.
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            qemu.stop_delay_ms = 250;
            qemu.cmds.clear();
        }
        StreamerTestPeer::set_watching(st, true);
        {
            std::unique_lock<std::mutex> lk(qemu.mu);
            const bool saw_stop = qemu.cv.wait_for(lk, std::chrono::seconds(4), [&] { return qemu.in_stop; });
            check(saw_stop, "idle_loop initiated QMP stop");
        }
        // QMP stop is currently executing under pause_mu_; wake_vm() must wait for it, then send cont.
        const bool woke = st.wake_vm();
        check(woke, "wake_vm succeeded while racing with QMP stop");
        check(!st.vm_paused(), "Streamer ends unpaused after serialized wake/stop");
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            check(qemu.status == "running", "FakeQemu ends running after serialized wake/stop");
            check(qemu.cmds.size() >= 2 && qemu.cmds[0] == "stop" && qemu.cmds[1] == "cont",
                  "QMP cont executed strictly after QMP stop");
        }
        st.stop();
    }
}

void test_computer_use_wakes_paused(const std::string& qmp_sock) {
    FakeQemu qemu(qmp_sock);
    {
        std::lock_guard<std::mutex> lk(qemu.mu);
        qemu.status = "paused";
        qemu.cmds.clear();
    }
    StreamCapture cap;
    const int rc = computer_use_command("key", {"ret"});
    check(rc == 0, "lsm key succeeds on paused VM by waking it first");
    {
        std::lock_guard<std::mutex> lk(qemu.mu);
        check(qemu.status == "running", "lsm key left VM running");
        check(qemu.cmds.size() >= 2 && qemu.cmds[0] == "cont" && qemu.cmds[1] == "input",
              "lsm key sent QMP cont before input-send-event");
    }

    // Even when the VM is already running, an active session must receive "wake" so its idle
    // pause countdown resets on every computer-use command; and an older or broken session
    // replying non-ok must not block commands while QMP reports the VM is running.
    auto run_with_mock_session = [&](const std::string& session_reply, const std::string& vm_status,
                                     int& wake_seen) {
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            qemu.status = vm_status;
            qemu.cmds.clear();
        }
        const std::string sock = session_socket();
        fs::remove(sock);
        int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        check(srv >= 0, "mock session socket created");
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, sock.c_str(), sizeof(a.sun_path) - 1);
        check(bind(srv, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(srv, 4) == 0,
              "mock session bind/listen");
        std::atomic<int> count{0};
        std::thread srv_th([&] {
            for (int c; (c = accept(srv, nullptr, nullptr)) >= 0; close(c)) {
                char buf[256]{};
                ssize_t n = read(c, buf, sizeof(buf) - 1);
                if (n > 0 && std::string(buf, static_cast<size_t>(n)).rfind("wake", 0) == 0)
                    ++count;
                if (!session_reply.empty())
                    (void)!write(c, session_reply.data(), session_reply.size());
            }
        });
        const int rc_call = computer_use_command("key", {"ret"});
        shutdown(srv, SHUT_RDWR);
        srv_th.join();
        close(srv);
        fs::remove(sock);
        wake_seen = count.load();
        return rc_call;
    };

    int wake_seen = 0;
    check(run_with_mock_session("ok\n", "running", wake_seen) == 0,
          "lsm key succeeds when active session acknowledges wake");
    check(wake_seen == 1, "lsm key sent wake to active session even while VM was running");

    check(run_with_mock_session("error unknown request\n", "running", wake_seen) == 0,
          "lsm key still succeeds when older session replies error unknown request on running VM");
    check(run_with_mock_session("", "running", wake_seen) == 0,
          "lsm key still succeeds when session closes without replying on running VM");
    check(run_with_mock_session("error could not resume macOS\n", "paused", wake_seen) != 0,
          "lsm key fails when session wake fails and VM is still paused");
    check(run_with_mock_session("error unknown request\n", "paused", wake_seen) == 0,
          "lsm key falls back to QMP cont when older session replies error unknown request on paused VM");
}

void write_executable(const fs::path& p, const std::string& content) {
    {
        std::ofstream f(p);
        f << content;
    }
    chmod(p.c_str(), 0755);
}

void test_lsm_binary(const std::string& lsm_bin, const fs::path& tmp, const std::string& qmp_sock) {
    FakeQemu qemu(qmp_sock);
    const fs::path fake_bin = tmp / "bin";
    fs::create_directories(fake_bin);
    const fs::path ssh_stub = fake_bin / "ssh";
    write_executable(ssh_stub, "#!/bin/sh\nexit 1\n");

    const char* old_path = std::getenv("PATH");
    const std::string new_path = fake_bin.string() + ":" + (old_path ? old_path : "/usr/bin:/bin");

    // 1. lsm run must exit promptly on quit even while a "hold" socket client stays connected,
    //    and unlink lsm.sock before stopping so a new session never loses its socket.
    //    It also resumes a VM that QEMU stopped itself (io-error after a full disk).
    {
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            qemu.status = "io-error";
        }
        pid_t run_pid = fork();
        check(run_pid >= 0, "fork lsm run");
        if (run_pid == 0) {
            setenv("PATH", new_path.c_str(), 1);
            setenv("SDL_VIDEO_DRIVER", "dummy", 1);
            setenv("LSM_KEEP_RESOLUTION", "1", 1);
            setenv("REIMS_CTL", "/bin/false", 1);
            unsetenv("WAYLAND_DISPLAY");
            unsetenv("DISPLAY");
            unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
            unsetenv("XDG_CURRENT_DESKTOP");
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) { dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
            execl(lsm_bin.c_str(), "lsm", "run", "--idle-pause-secs", "60", static_cast<char*>(nullptr));
            _exit(127);
        }

        // Wait until lsm.sock answers "status".
        std::string status;
        const int64_t up_deadline = now_ms() + 5000;
        while (now_ms() < up_deadline) {
            status.clear();
            if (session_request("status", status, 250)) break;
            sleep_ms(50);
        }
        check(!status.empty(), "lsm run control socket came up");
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            check(qemu.status == "running", "lsm run resumes a VM stopped with io-error");
        }

        // Open a "hold" socket connection and keep it open across quit.
        int hold_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        check(hold_fd >= 0, "hold socket created");
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, session_socket().c_str(), sizeof(a.sun_path) - 1);
        check(connect(hold_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0, "hold socket connected");
        const char msg[] = "hold\n";
        check(write(hold_fd, msg, sizeof(msg) - 1) == static_cast<ssize_t>(sizeof(msg) - 1), "sent hold");
        char reply[32]{};
        check(read(hold_fd, reply, sizeof(reply) - 1) >= 2 && std::strncmp(reply, "ok", 2) == 0,
              "hold socket acknowledged");

        status.clear();
        check(session_request("status", status, 1000) && status.find("\"awake_holds\":1") != std::string::npos,
              "status reports awake_holds:1 while hold socket is open");

        // Quit while hold_fd is STILL open.
        std::string quit_reply;
        const int64_t quit_start = now_ms();
        check(session_request("quit", quit_reply, 1000) && quit_reply == "ok", "quit acknowledged");

        int wstatus = 0;
        pid_t reaped = 0;
        const int64_t exit_deadline = now_ms() + 2500;
        while (now_ms() < exit_deadline) {
            reaped = waitpid(run_pid, &wstatus, WNOHANG);
            if (reaped == run_pid) break;
            sleep_ms(25);
        }
        const int64_t elapsed = now_ms() - quit_start;
        if (reaped != run_pid) {
            kill(run_pid, SIGKILL);
            waitpid(run_pid, &wstatus, 0);
        }
        close(hold_fd);
        check(reaped == run_pid, "lsm run exited promptly while hold socket remained open");
        check(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, "lsm run exited with status 0");
        check(elapsed < 2000, "lsm run exited in under 2s with open hold");
        check(!fs::exists(session_socket()), "lsm.sock was unlinked on exit");
    }

    // 2. lsm shell acquires a pre-session AwakeHold and SIGTERM to lsm shell terminates child ssh.
    {
        const fs::path pid_file = tmp / "fake-ssh.pid";
        fs::remove(pid_file);
        write_executable(ssh_stub,
                         "#!/bin/sh\n"
                         "echo $$ > \"" + pid_file.string() + "\"\n"
                         "exec sleep 30\n");

        // Orphans come to this process, so it can reap ssh: PID 1 in a container may leave it a zombie.
        check(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0, "become a subreaper");
        pid_t shell_pid = fork();
        check(shell_pid >= 0, "fork lsm shell");
        if (shell_pid == 0) {
            setenv("PATH", new_path.c_str(), 1);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) { dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
            execl(lsm_bin.c_str(), "lsm", "shell", "sleep", "30", static_cast<char*>(nullptr));
            _exit(127);
        }

        pid_t ssh_pid = -1;
        const int64_t wait_pid_deadline = now_ms() + 3000;
        while (now_ms() < wait_pid_deadline) {
            std::string raw = read_file(pid_file.string());
            if (!raw.empty() && std::atoi(raw.c_str()) > 0) {
                ssh_pid = std::atoi(raw.c_str());
                break;
            }
            sleep_ms(25);
        }
        check(ssh_pid > 0, "lsm shell launched child ssh");
        check(count_awake_holds() == 1, "lsm shell holds AwakeHold even with no lsm run session");

        // SIGTERM to lsm shell must terminate child ssh via PR_SET_PDEATHSIG and drop the hold.
        kill(shell_pid, SIGTERM);
        int wstatus = 0;
        const int64_t term_deadline = now_ms() + 2000;
        pid_t reaped = 0;
        while (now_ms() < term_deadline) {
            reaped = waitpid(shell_pid, &wstatus, WNOHANG);
            if (reaped == shell_pid) break;
            sleep_ms(25);
        }
        check(reaped == shell_pid, "lsm shell exited on SIGTERM");

        bool ssh_dead = false;
        const int64_t ssh_deadline = now_ms() + 1500;
        while (now_ms() < ssh_deadline) {
            if (waitpid(ssh_pid, &wstatus, WNOHANG) == ssh_pid) { ssh_dead = true; break; }
            sleep_ms(25);
        }
        if (!ssh_dead) kill(ssh_pid, SIGKILL);
        check(ssh_dead && WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGTERM,
              "SIGTERM to lsm shell terminated child ssh");
        check(count_awake_holds() == 0, "AwakeHold released after lsm shell SIGTERM");
    }

    // 3. refresh_catalog wakes a paused VM and holds an AwakeHold while SSH runs.
    {
        const fs::path hold_seen = tmp / "refresh-saw-hold";
        fs::remove(hold_seen);
        write_executable(ssh_stub,
                         "#!/bin/sh\n"
                         "if ls \"" + awake_holds_dir() + "\"/hold-*.lock >/dev/null 2>&1; then\n"
                         "  : > \"" + hold_seen.string() + "\"\n"
                         "fi\n"
                         "exit 1\n");
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            qemu.status = "paused";
            qemu.cmds.clear();
        }
        const std::string saved_path = old_path ? old_path : "";
        setenv("PATH", new_path.c_str(), 1);
        std::vector<MacApp> apps;
        std::string err;
        (void)refresh_catalog(apps, err);
        setenv("PATH", saved_path.c_str(), 1);
        {
            std::lock_guard<std::mutex> lk(qemu.mu);
            check(qemu.status == "running" && !qemu.cmds.empty() && qemu.cmds[0] == "cont",
                  "refresh_catalog woke paused VM via QMP cont");
        }
        check(fs::exists(hold_seen), "refresh_catalog held AwakeHold while running SSH");
        check(count_awake_holds() == 0, "refresh_catalog released AwakeHold on return");
    }
}

} // namespace

int main(int argc, char** argv) {
    const fs::path tmp = fs::temp_directory_path() / ("lsm-idle-test-" + std::to_string(getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    for (const char* var : {"HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR"})
        setenv(var, tmp.c_str(), 1);
    for (const char* var : {"LSM_ROOT", "WSM_ROOT", "LSM_VM_DIR", "WSM_VM_DIR"})
        unsetenv(var);

    const fs::path vm = tmp / "reims-ctl/vms/lsm-default";
    fs::create_directories(vm);
    std::ofstream(vm / "vm.toml") << "[display]\nresolution = \"1280x800\"\n";
    fs::create_directories(tmp / "lsm/guest");
    std::ofstream(tmp / "lsm/guest/id_ed25519") << "dummy\n";
    const std::string qmp_sock = (vm / "qmp.sock").string();

    test_predicates();
    test_qmp_status_is_paused();
    test_awake_hold_files();
    test_streamer_pause_and_serialization(qmp_sock);
    test_computer_use_wakes_paused(qmp_sock);
    if (argc >= 2 && argv[1][0] != '\0')
        test_lsm_binary(argv[1], tmp, qmp_sock);

    fs::remove_all(tmp);
    std::cout << "idle_pause: all checks passed\n";
    return 0;
}
