#include "streamer.hpp"
#include "qmp.hpp"

#include <lz4.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <utility>

namespace lsm::lnx {
namespace {
constexpr char kDisconnected[] = "\x01";
constexpr int64_t kResizeRetryMs = 250, kResizeRefusedMs = 2000;

std::string key_event(const std::string& code, bool down) {
    return std::string("{\"type\":\"key\",\"data\":{\"down\":") + (down ? "true" : "false") +
           ",\"key\":{\"type\":\"qcode\",\"data\":\"" + code + "\"}}}";
}

std::string button_event(const std::string& button, bool down) {
    return std::string("{\"type\":\"btn\",\"data\":{\"down\":") + (down ? "true" : "false") +
           ",\"button\":\"" + button + "\"}}";
}
constexpr const char* kButtons[] = {"left", "right", "middle"};
}

bool resize_rejected_by_app(int req_w, int req_h, int actual_w, int actual_h, int screen_w, int screen_h) {
    const int cap_w = screen_w > 0 ? std::min(req_w, screen_w) : req_w;
    const int cap_h = screen_h > kMenuBarPt ? std::min(req_h, screen_h - kMenuBarPt) : req_h;
    return std::abs(actual_w - cap_w) > 16 || std::abs(actual_h - cap_h) > 16;
}

std::string Streamer::capture_error() const {
    std::lock_guard lock(mu_);
    return capture_error_;
}

void Streamer::capture_status(const std::string& message, bool rejected) {
    {
        std::lock_guard lock(mu_);
        if (rejected) capture_error_ = message;
        else if (watching()) capture_error_.clear();
        if (capture_status_ == message) return;
        capture_status_ = message;
    }
    log_line("capture", message);
}

void Streamer::independent_watch() {
    capture_status("connecting to LSMCapture in macOS");
    // LSM_PROTOCOL=1 behaves like LSM before protocol 2 (for comparisons).
    const int newest = env("PROTOCOL") == "1" ? 1 : 2;
    int version = newest;
    auto decode_frame_view = [](const CaptureFrame& hdr, std::string_view view, std::vector<uint8_t>& pixels) {
        if (view.size() != hdr.size) return false;
        const size_t raw = size_t(hdr.w) * size_t(hdr.h) * 4;
        pixels.resize(raw);
        if (!hdr.compressed) {
            std::memcpy(pixels.data(), view.data(), raw);
            return true;
        }
        return LZ4_decompress_safe(view.data(), reinterpret_cast<char*>(pixels.data()),
                                   static_cast<int>(hdr.size), static_cast<int>(raw)) == static_cast<int>(raw);
    };
    auto decode_region_view = [](const CaptureRegion& reg, std::string_view view, uint8_t* out) {
        if (view.size() != reg.size) return false;
        const int raw = reg.w * reg.h * 4;
        if (!reg.compressed) {
            std::memcpy(out, view.data(), reg.size);
            return true;
        }
        return LZ4_decompress_safe(view.data(), reinterpret_cast<char*>(out),
                                   static_cast<int>(reg.size), raw) == raw;
    };
    while (running()) {
        if (vm_paused_.load()) {
            std::unique_lock lk(pause_mu_);
            pause_cv_.wait(lk, [&] { return !vm_paused_.load() || !running(); });
            continue;
        }
        CaptureConnection video;
        std::string line, error;
        bool rejected = false;
        if (video.connect(ssh_port_, true, version, capture_active_, line) && line == "H 1") {
            protocol_.store(version);
            watching_.store(true);
            capture_status(std::string(version >= 2 ? "independent window capture connected" :
                                                      "independent window capture connected (older LSMCapture: run lsm capture-setup)") +
                           (video.over_vsock() ? " over vsock" : " over SSH"));
            after_connect();
            while (capture_active_.load() && video.line(line, capture_active_, 10000, 2'000'000)) {
                if (line == "K") continue;
                if (line.starts_with("S ")) {
                    int w = 0, h = 0;
                    std::istringstream dims(line.substr(2));
                    if (dims >> w >> h && w > 1 && h > 1) {
                        std::lock_guard lock(mu_);
                        screen_w_ = w;
                        screen_h_ = h;
                    }
                } else if (line.starts_with("W ")) {
                    apply_window_list(line.substr(2));
                } else if (line.starts_with("P ")) {
                    try { focus_.store(static_cast<uint32_t>(std::stoul(line.substr(2)))); } catch (...) { focus_.store(0); }
                } else if (line.starts_with("C ")) {
                    auto clip = b64_decode(line.substr(2));
                    {
                        std::lock_guard lock(clip_mu_);
                        if (clip == last_clip_) continue;
                        last_clip_ = clip;
                    }
                    out_.guest_clipboard(clip);
                } else if (line.starts_with("D ")) {
                    log_line("capture", line.substr(2));
                } else if (line.starts_with("F ")) {
                    CaptureFrame header;
                    std::string_view view;
                    std::vector<uint8_t> pixels;
                    if (!header.parse(line) || !video.payload_view(view, header.size, capture_active_, 5000) ||
                        !decode_frame_view(header, view, pixels)) {
                        error = "invalid independent frame; reconnecting";
                        break;
                    }
                    video.consume(header.size);
                    Win window;
                    if (!lookup(header.wid, window)) continue;
                    if (window.normal()) keep_title_rows(header.wid, header.w, header.h, pixels.data(), 0, 0, header.w, header.h);
                    if (!window.presented()) continue;
                    {
                        std::lock_guard lock(mu_);
                        ++wins_.at(header.wid).captured_frames;
                    }
                    out_.present(header.wid, header.w, header.h, std::move(pixels));
                } else if (line.starts_with("R ")) {
                    // Changed regions only: zero-copy decode directly from the receive buffer.
                    RegionFrame frame;
                    if (!frame.parse(line)) { error = "invalid region frame (" + line.substr(0, 60) + "); reconnecting"; break; }
                    std::vector<PixelRect> rects;
                    rects.reserve(static_cast<size_t>(frame.count));
                    std::vector<uint8_t> pixels;
                    for (int i = 0; i < frame.count && error.empty(); ++i) {
                        CaptureRegion region;
                        std::string_view view;
                        if (!video.line(line, capture_active_, 5000, 256) || !region.parse(line, frame.w, frame.h) ||
                            !video.payload_view(view, region.size, capture_active_, 5000)) {
                            error = "invalid region; reconnecting";
                            break;
                        }
                        const size_t at = pixels.size();
                        pixels.resize(at + size_t(region.w) * region.h * 4);
                        if (!decode_region_view(region, view, pixels.data() + at)) { error = "invalid region data; reconnecting"; break; }
                        video.consume(region.size);
                        rects.push_back({region.x, region.y, region.w, region.h});
                    }
                    if (!error.empty()) break;
                    Win window;
                    if (rects.empty() || !lookup(frame.wid, window)) continue;
                    size_t at = 0;
                    for (const auto& r : rects) {
                        keep_title_rows(frame.wid, frame.w, frame.h, pixels.data() + at, r.x, r.y, r.w, r.h);
                        at += size_t(r.w) * r.h * 4;
                    }
                    if (!window.presented()) continue;
                    {
                        std::lock_guard lock(mu_);
                        ++wins_.at(frame.wid).captured_frames;
                    }
                    out_.present_rects(frame.wid, frame.w, frame.h, std::move(rects), std::move(pixels));
                } else {
                    error = line.starts_with("E ") ? line.substr(2) : "invalid capture message; reconnecting";
                    break;
                }
            }
            watching_.store(false);
            protocol_.store(0);
            focus_.store(0);
            apply_window_list(kDisconnected);
            if (vm_paused_.load()) {
                capture_status("macOS VM paused while idle");
                continue;
            }
        } else if (vm_paused_.load()) {
            continue;
        } else if (line.starts_with("E ")) {
            error = line.substr(2);
            // The previous session's writer may still be shutting down after disconnect.
            rejected = error != "another capture session is connected";
        } else if (version == 2 && line == "L" && capture_active_.load()) {
            // The SSH relay connected, but the helper closed it without a greeting.
            version = 1;
            continue;
        }
        version = newest;
        if (running() && !vm_paused_.load()) {
            capture_status(error.empty() ? "LSMCapture is unavailable; retrying independent capture" : error, rejected);
            // Short: while macOS boots, every try fails within milliseconds.
            for (int i = 0; i < 3 && running() && !vm_paused_.load(); ++i) sleep_ms(100);
        }
    }
}

void Streamer::keep_title_rows(uint32_t wid, int w, int h, const uint8_t* px, int x0, int y0, int rw, int rh) {
    // Enough rows for a title bar and toolbar at two pixels per point.
    const int band = std::min(h, 160);
    std::lock_guard lock(frame_mu_);
    if (x0 == 0 && y0 == 0 && rw == w && rh == h) {
        Frame& f = frames_[wid];
        f.w = w;
        f.h = band;
        f.full_h = h;
        f.px.assign(px, px + size_t(w) * band * 4);
        return;
    }
    auto it = frames_.find(wid);
    if (it == frames_.end() || it->second.w != w || it->second.full_h != h) return;
    Frame& f = it->second;
    for (int y = y0; y < std::min(y0 + rh, band); ++y)
        std::memcpy(&f.px[(size_t(y) * w + x0) * 4], px + size_t(y - y0) * rw * 4, size_t(rw) * 4);
}

// The guest's own test (WindowScene.keyboard): the focused window, or a menu, popup or sheet
// that hangs off it, and nothing modal in front of the window.
bool Streamer::keyboard_target(uint32_t wid) const {
    const uint32_t focus = focus_.load();
    if (!focus || protocol_.load() < 2) return false;
    std::lock_guard lock(mu_);
    auto it = wins_.find(wid);
    if (it == wins_.end() || it->second.kind == WindowKind::Tooltip) return false;
    for (const auto& [id, w] : wins_)
        if (w.parent == wid && w.modal) return false;
    if (wid == focus) return true;
    const Win& g = it->second;
    if (g.kind != WindowKind::Menu && g.kind != WindowKind::Suggestion && !g.modal) return false;
    uint32_t current = wid;
    for (int depth = 0; depth < 16; ++depth) {
        auto node = wins_.find(current);
        if (node == wins_.end() || !node->second.parent) break;
        if (node->second.parent == focus) return true;
        current = node->second.parent;
    }
    if (g.kind == WindowKind::Menu) {
        auto fit = wins_.find(focus);
        if (fit != wins_.end() && fit->second.kind == WindowKind::Menu) {
            uint32_t cur = focus;
            for (int depth = 0; depth < 16; ++depth) {
                auto node = wins_.find(cur);
                if (node == wins_.end() || !node->second.parent) break;
                if (node->second.parent == wid) return true;
                cur = node->second.parent;
            }
        }
    }
    return false;
}

// A pointer position the guest would accept, worked out here: the window takes keyboard input
// and no window LSM knows lies in front of it at that point.
bool Streamer::direct_point(uint32_t wid, int x, int y, int& gx, int& gy) const {
    if (!keyboard_target(wid)) return false;
    std::lock_guard lock(mu_);
    auto it = wins_.find(wid);
    if (it == wins_.end()) return false;
    const Win& g = it->second;
    if (x < 0 || y < 0 || x >= g.w || y >= g.h) return false;
    gx = g.x + x;
    gy = g.y + y;
    if (gx < 0 || gy < 0 || gx >= screen_w_ || gy >= screen_h_) return false;
    for (const auto& [id, o] : wins_) {
        if (id == wid || o.z <= g.z) continue;
        if (o.kind == WindowKind::Overlay || o.kind == WindowKind::Tooltip || o.embedded) continue;
        if (o.parent == wid && o.kind == WindowKind::Suggestion) continue;
        if (gx >= o.x && gx < o.x + o.w && gy >= o.y && gy < o.y + o.h) return false;
    }
    return true;
}

void Streamer::resize_window(uint32_t wid, int w, int h) {
    if (mode_ != CaptureMode::Independent || !watching() || w <= 0 || h <= 0) return;
    Win window;
    if (lookup(wid, window) && window.normal()) target_input({Input::Resize, wid, w, h});
}

void Streamer::target_input(Input input) {
    {
        std::lock_guard lock(in_mu_);
        if (input.kind == Input::Resize)
            std::erase_if(target_q_, [&](const Input& queued) { return queued.kind == Input::Resize && queued.wid == input.wid; });
        if (input.kind == Input::Move && !target_q_.empty() && target_q_.back().kind == Input::Move)
            target_q_.back() = std::move(input);
        else
            target_q_.push_back(std::move(input));
    }
    in_cv_.notify_one();
}

void Streamer::independent_input() {
    QmpSession qmp(qmp_socket(vm_, "in"), vm_dir_ + "/qmp.sock");
    std::unique_ptr<CaptureConnection> relay;
    std::set<std::string> keys;
    std::set<int> buttons;
    int64_t last_guest_req_ms = 0;

    // Input LSM sends without asking the guest still has to wake LSMCapture from its idle frame
    // rate. That goes over a connection of its own: a slow or reconnecting helper must never hold
    // up the keys and pointer moves behind it.
    std::mutex wake_mu;
    std::condition_variable wake_cv;
    bool wake_wanted = false, wake_stop = false;
    std::thread waker([&] {
        std::unique_ptr<CaptureConnection> link;
        std::unique_lock lock(wake_mu);
        for (;;) {
            wake_cv.wait(lock, [&] { return wake_wanted || wake_stop; });
            if (wake_stop) return;
            wake_wanted = false;
            lock.unlock();
            std::string reply;
            if (!watching()) link.reset();
            else {
                if (!link) {
                    link = std::make_unique<CaptureConnection>();
                    if (!link->connect(ssh_port_, false, 1, capture_active_, reply) || reply != "H 1") link.reset();
                }
                if (link && (!link->send("wake 0") || !link->line(reply, capture_active_, 750, 128))) link.reset();
            }
            lock.lock();
        }
    });

    auto request = [&](const std::string& command) {
        ++asked_;
        std::string reply;
        if (!watching()) { relay.reset(); return reply; }
        if (!relay) {
            relay = std::make_unique<CaptureConnection>();
            if (!relay->connect(ssh_port_, false, 1, capture_active_, reply) || reply != "H 1") {
                relay.reset();
                return std::string();
            }
        }
        if (!relay->send(command) || !relay->line(reply, capture_active_, 750, 128)) {
            relay.reset();
            return std::string();
        }
        const int64_t now = now_ms();
        last_guest_req_ms = now;
        last_input_ms_.store(now);
        return reply;
    };
    auto maybe_wake = [&] {
        const int64_t now = now_ms();
        if (!watching() || now - last_guest_req_ms < 2000) return;
        last_guest_req_ms = now;
        {
            std::lock_guard lock(wake_mu);
            wake_wanted = true;
        }
        wake_cv.notify_one();
    };
    auto send = [&](const std::string& events) {
        std::string reply;
        const bool ok = qmp.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + events + "]}}", reply, 1000)
                        && reply.find("\"return\"") != std::string::npos;
        if (ok) maybe_wake();
        return ok;
    };
    auto release = [&] {
        std::string events;
        auto add = [&](const std::string& e) { if (!events.empty()) events += ','; events += e; };
        for (const auto& code : keys) add(key_event(code, false));
        for (int button : buttons) add(button_event(kButtons[button], false));
        if (events.empty() || send(events)) {
            keys.clear();
            buttons.clear();
        }
    };

    // Resizes macOS refused. Right after a connection or an app start it refuses them for a
    // moment, so ask again before concluding that the app has a fixed size.
    struct Refused { Input event; int64_t since = 0, retry_at = 0; };
    std::unordered_map<uint32_t, Refused> refused;
    while (running()) {
        if (vm_paused_.load()) {
            relay.reset();
            keys.clear();
            buttons.clear();
            refused.clear();
            std::unique_lock plk(pause_mu_);
            pause_cv_.wait(plk, [&] { return !vm_paused_.load() || !running(); });
            continue;
        }
        Input event{Input::Release};
        {
            std::unique_lock lock(in_mu_);
            in_cv_.wait_for(lock, std::chrono::milliseconds(refused.empty() ? 200 : 50),
                            [&] { return !target_q_.empty() || !running() || vm_paused_.load(); });
            if (!running()) break;
            if (vm_paused_.load()) continue;
            const auto now = now_ms();
            const auto due = std::find_if(refused.begin(), refused.end(),
                                          [&](const auto& entry) { return entry.second.retry_at <= now; });
            if (!watching()) refused.clear();
            else if (due != refused.end() && std::none_of(target_q_.begin(), target_q_.end(), [&](const Input& queued) {
                         return queued.kind == Input::Resize && queued.wid == due->first; }))
                target_q_.push_front(due->second.event);
            if (target_q_.empty()) {
                if (!watching()) { lock.unlock(); relay.reset(); release(); }
                continue;
            }
            event = std::move(target_q_.front());
            target_q_.pop_front();
        }
        const auto id = std::to_string(event.wid);
        auto authorize = [&](const std::string& operation) { return request(operation + " " + id) == "OK"; };
        if (event.kind == Input::Release) { release(); continue; }
        if (event.kind == Input::Resize) {
            const std::string reply = request("resize " + id + " " + std::to_string(event.x) + " " + std::to_string(event.y));
            const auto entry = refused.find(event.wid);
            if (reply == "NO") {
                Win window;
                int sw = 0, sh = 0;
                {
                    std::lock_guard lock(mu_);
                    sw = screen_w_;
                    sh = screen_h_;
                }
                if (!lookup(event.wid, window) || !window.normal() ||
                    !resize_rejected_by_app(event.x, event.y, window.w, window.h, sw, sh)) {
                    if (entry != refused.end()) refused.erase(entry);
                    continue;
                }
                const auto now = now_ms();
                const auto since = entry == refused.end() ? now : entry->second.since;
                if (now - since >= kResizeRefusedMs) {
                    refused.erase(entry);
                    out_.arranged(event.wid, false);
                } else {
                    refused[event.wid] = {event, since, now + kResizeRetryMs};
                }
            } else if (entry != refused.end()) {
                // "OK", or no answer: the connection is gone and a new one starts over.
                refused.erase(entry);
            }
            continue;
        }
        if (event.kind == Input::Focus) { authorize("focus"); continue; }
        if (event.kind == Input::Close) {
            Win window;
            if (!authorize("close") && lookup(event.wid, window) && window.kind == WindowKind::Dialog && authorize("key"))
                send(key_event("esc", true) + "," + key_event("esc", false));
            continue;
        }
        if (event.kind == Input::Dismiss) {
            if (authorize("dismiss")) send(key_event("esc", true) + "," + key_event("esc", false));
            continue;
        }
        if (event.kind == Input::Key) {
            if (event.down) {
                const bool here = keyboard_target(event.wid);
                if (here) ++direct_;
                if ((here || authorize("key")) && send(key_event(event.code, true)))
                    keys.insert(event.code);
            } else if (keys.contains(event.code) && send(key_event(event.code, false))) {
                keys.erase(event.code);
            }
            continue;
        }
        if (event.button < 0 || event.button > 2) continue;
        if (event.kind == Input::Button && !event.down && !buttons.contains(event.button)) continue;

        int gx = 0, gy = 0;
        // Moves and wheel turns: no question to the guest when the answer is known here. One the
        // guest would refuse (a window without keyboard focus) is dropped.
        if (event.kind != Input::Button && protocol_.load() >= 2) {
            if (!direct_point(event.wid, event.x, event.y, gx, gy)) {
                if (!keyboard_target(event.wid)) continue;
            } else {
                ++direct_;
                auto events = absolute_events(gx, gy);
                if (event.kind == Input::Wheel)
                    for (int i = 0; i < event.count; ++i)
                        events += "," + button_event(event.code, true) + "," + button_event(event.code, false);
                send(events);
                continue;
            }
        }
        auto point = [&] {
            std::istringstream answer(request("point " + id + " " + std::to_string(event.x) + " " + std::to_string(event.y)));
            std::string ok;
            return (answer >> ok >> gx >> gy) && ok == "OK";
        };
        bool verified = point();
        if (!verified && event.kind == Input::Button && event.down) {
            authorize("focus");
            for (int i = 0; i < 2 && !verified && watching(); ++i) {
                sleep_ms(25);
                verified = point();
            }
        }
        auto events = verified ? absolute_events(gx, gy) : std::string();
        if (event.kind == Input::Button) {
            if (event.down && events.empty()) continue;
            if (!events.empty()) events += ',';
            events += button_event(kButtons[event.button], event.down);
            if (send(events)) {
                if (event.down) buttons.insert(event.button);
                else buttons.erase(event.button);
            }
        } else if (!events.empty()) {
            if (event.kind == Input::Wheel)
                for (int i = 0; i < event.count; ++i)
                    events += "," + button_event(event.code, true) + "," + button_event(event.code, false);
            send(events);
        }
    }
    release();
    {
        std::lock_guard lock(wake_mu);
        wake_stop = true;
    }
    wake_cv.notify_one();
    waker.join();
}

} // namespace lsm::lnx
