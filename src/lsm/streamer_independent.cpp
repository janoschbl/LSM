#include "streamer.hpp"
#include "qmp.hpp"

#include <lz4.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <utility>

namespace lsm::lnx {
namespace {
constexpr char kDisconnected[] = "\x01";
constexpr char kLost[] = "LOST";   // sent to the guest, no answer in time: it may still act on it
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

int scroll_delta_px(double delta) {
    if (delta == 0.0 || !std::isfinite(delta)) return 0;
    const double scaled = std::clamp(delta * 36.0, -1200.0, 1200.0);
    const int rounded = static_cast<int>(std::lround(scaled));
    if (rounded != 0) return rounded;
    return delta > 0.0 ? 1 : -1;
}

std::string format_guest_scroll(uint32_t wid, int x, int y, int dx_px, int dy_px) {
    return "scroll " + std::to_string(wid) + " " + std::to_string(x) + " " + std::to_string(y) +
           " " + std::to_string(dx_px) + " " + std::to_string(dy_px);
}

std::string format_guest_button(uint32_t wid, int x, int y, int button, bool down) {
    return "btn " + std::to_string(wid) + " " + std::to_string(x) + " " + std::to_string(y) +
           " " + std::to_string(button) + " " + (down ? "1" : "0");
}

std::string format_guest_move(uint32_t wid, int x, int y) {
    return "move " + std::to_string(wid) + " " + std::to_string(x) + " " + std::to_string(y);
}

std::string format_guest_key(uint32_t wid, const std::string& qcode, bool down, bool repeat) {
    return "evkey " + std::to_string(wid) + " " + qcode + " " + (down ? "1" : "0") + (down && repeat ? " 1" : "");
}

bool parse_clipboard_image_header(const std::string& line, size_t& size_out) {
    std::istringstream in(line);
    std::string tag, tail;
    size_t sz = 0;
    if (!(in >> tag >> sz) || in >> tail || tag != "CI" || sz == 0 || sz > 16u * 1024u * 1024u)
        return false;
    size_out = sz;
    return true;
}

bool should_use_guest_key(const std::string& qcode, bool guest_events_supported, int protocol) {
    // Skip caps_lock so native QMP USB HID handles Caps Lock hold-time / input-source switch.
    return guest_events_supported && protocol >= 3 && !qcode.empty() && qcode != "caps_lock";
}

int next_protocol_version(int current, const std::string& reply) {
    if (current > 1 && reply == "L") return current - 1;
    return 0;
}

GuestReplyAction classify_guest_key_reply(const std::string& reply) {
    if (reply == "OK") return GuestReplyAction::Done;
    if (reply == "SEC" || reply.empty()) return GuestReplyAction::FallbackQmp;
    return GuestReplyAction::Reject;
}

GuestReplyAction classify_guest_pointer_reply(const std::string& reply) {
    if (reply == "OK") return GuestReplyAction::Done;
    return reply == kLost ? GuestReplyAction::Reject : GuestReplyAction::FallbackQmp;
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
    // LSM_PROTOCOL=1 or 2 lets comparisons/debugging pin an older protocol version.
    int newest = 3;
    if (const auto p = env("PROTOCOL"); p == "1") newest = 1;
    else if (p == "2") newest = 2;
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
            guest_events_supported_.store(version >= 3 && env("GUEST_EVENTS") != "0");
            watching_.store(true);
            capture_status(std::string(version >= 3 ? "independent window capture connected" :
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
                } else if (line.starts_with("M ")) {
                    out_.set_cursor(line.substr(2));
                } else if (line.starts_with("C ")) {
                    auto clip = b64_decode(line.substr(2));
                    {
                        std::lock_guard lock(clip_mu_);
                        ClipEntry next{ClipEntry::Kind::Text, clip};
                        if (next == last_clip_) continue;
                        last_clip_ = std::move(next);
                    }
                    out_.guest_clipboard(clip);
                } else if (line.starts_with("CI ")) {
                    size_t png_size = 0;
                    std::string png;
                    if (!parse_clipboard_image_header(line, png_size) ||
                        !video.payload(png, png_size, capture_active_, 5000)) {
                        error = "invalid clipboard image; reconnecting";
                        break;
                    }
                    {
                        std::lock_guard lock(clip_mu_);
                        ClipEntry next{ClipEntry::Kind::Png, png};
                        if (next == last_clip_) continue;
                        last_clip_ = std::move(next);
                    }
                    out_.guest_clipboard_png(png);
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
        } else if (const int fallback = next_protocol_version(version, line); fallback > 0 && capture_active_.load()) {
            // The SSH relay connected, but the helper closed it without a greeting (3 -> 2 -> 1).
            version = fallback;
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
        if (input.kind == Input::Move && !target_q_.empty() && target_q_.back().kind == Input::Move) {
            target_q_.back() = std::move(input);
        } else if (input.kind == Input::Wheel && !target_q_.empty() &&
                   target_q_.back().kind == Input::Wheel &&
                   target_q_.back().wid == input.wid &&
                   target_q_.back().code == input.code) {
            auto& back = target_q_.back();
            back.x = input.x;
            back.y = input.y;
            back.dx_px = std::clamp(back.dx_px + input.dx_px, -1200, 1200);
            back.dy_px = std::clamp(back.dy_px + input.dy_px, -1200, 1200);
            back.count = std::min(30, back.count + input.count);
        } else {
            target_q_.push_back(std::move(input));
        }
    }
    in_cv_.notify_one();
}

void Streamer::independent_input() {
    QmpSession qmp(qmp_socket(vm_, "in"), vm_dir_ + "/qmp.sock");
    std::unique_ptr<CaptureConnection> relay;
    std::set<std::string> keys;
    std::map<std::string, int64_t> key_down_ms;
    std::set<int> buttons;
    std::map<int, int64_t> button_down_ms;
    std::set<std::string> guest_keys;
    std::set<int> guest_buttons;
    int64_t last_focus_ms = 0;
    uint32_t last_focus_wid = 0;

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

    auto min_key_hold = [](const std::string& code) -> int64_t {
        // macOS polls virtual usb-kbd at 125 Hz (8 ms) and ignores Caps Lock taps shorter
        // than ~100 ms as accidental presses (including Caps Lock input-source switching).
        return code == "caps_lock" ? 120 : 18;
    };
    auto drop_relay = [&] {
        relay.reset();
        guest_keys.clear();
        guest_buttons.clear();
    };
    auto ensure_relay = [&]() -> bool {
        if (!watching() || !capture_active_.load()) { drop_relay(); return false; }
        if (relay) return true;
        relay = std::make_unique<CaptureConnection>();
        std::string reply;
        if (!relay->connect(ssh_port_, false, 1, capture_active_, reply) || reply != "H 1") {
            drop_relay();
            return false;
        }
        if (protocol_.load() >= 3 && env("GUEST_EVENTS") != "0") {
            std::string probe;
            if (!relay->send("evrel") || !relay->line(probe, capture_active_, 750, 128)) {
                drop_relay();
                return false;
            }
            last_input_ms_.store(now_ms());
            guest_events_supported_.store(probe == "OK");
        } else {
            guest_events_supported_.store(false);
        }
        return true;
    };
    auto request = [&](const std::string& command, bool count = true) {
        if (count) ++asked_;
        if (!ensure_relay()) return std::string();
        std::string reply;
        if (!relay->send(command)) {
            drop_relay();
            return std::string();
        }
        if (!relay->line(reply, capture_active_, 750, 128)) {
            drop_relay();
            return std::string(kLost);
        }
        last_guest_req_ms = now_ms();
        last_input_ms_.store(last_guest_req_ms);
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
    auto tap_key = [&](const std::string& code, int64_t hold_ms) {
        if (!send(key_event(code, true))) return false;
        sleep_ms(hold_ms);
        return send(key_event(code, false));
    };
    auto send_wheel = [&](int wx, int wy, const std::string& code, int count) {
        std::vector<std::string> batch;
        if (auto mv = absolute_events(wx, wy); !mv.empty()) batch.push_back("M" + mv);
        for (int i = 0; i < count; ++i) {
            batch.push_back("E" + button_event(code, true));
            batch.push_back("E" + button_event(code, false));
        }
        for (const auto& cmd : input_commands(batch))
            if (!send(cmd)) break;
    };
    auto release = [&] {
        if (guest_events_supported_.load() && watching())
            request("evrel", false);
        guest_keys.clear();
        guest_buttons.clear();
        int64_t wait = 0;
        const int64_t now = now_ms();
        for (const auto& code : keys) {
            if (auto kt = key_down_ms.find(code); kt != key_down_ms.end())
                wait = std::max(wait, min_key_hold(code) - (now - kt->second));
        }
        for (int button : buttons) {
            if (auto bt = button_down_ms.find(button); bt != button_down_ms.end())
                wait = std::max(wait, int64_t(18) - (now - bt->second));
        }
        if (wait > 0) sleep_ms(wait);
        std::string events;
        auto add = [&](const std::string& e) { if (!events.empty()) events += ','; events += e; };
        for (const auto& code : keys) add(key_event(code, false));
        for (int button : buttons) add(button_event(kButtons[button], false));
        if (events.empty() || send(events)) {
            keys.clear();
            key_down_ms.clear();
            buttons.clear();
            button_down_ms.clear();
        }
    };

    // Resizes macOS refused. Right after a connection or an app start it refuses them for a
    // moment, so ask again before concluding that the app has a fixed size.
    struct Refused { Input event; int64_t since = 0, retry_at = 0; };
    std::unordered_map<uint32_t, Refused> refused;
    while (running()) {
        if (vm_paused_.load()) {
            drop_relay();
            keys.clear();
            key_down_ms.clear();
            buttons.clear();
            button_down_ms.clear();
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
                if (!watching()) { lock.unlock(); drop_relay(); release(); }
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
        if (event.kind == Input::Focus) {
            authorize("focus");
            last_focus_ms = now_ms();
            last_focus_wid = event.wid;
            continue;
        }
        if (event.kind == Input::Close) {
            Win window;
            if (!authorize("close") && lookup(event.wid, window) && window.kind == WindowKind::Dialog && authorize("key"))
                tap_key("esc", 20);
            continue;
        }
        if (event.kind == Input::Dismiss) {
            if (authorize("dismiss")) tap_key("esc", 20);
            continue;
        }
        if (event.kind == Input::Key) {
            if (event.down) {
                if (!relay && watching() && protocol_.load() >= 2) ensure_relay();
                if (should_use_guest_key(event.code, guest_events_supported_.load(), protocol_.load())) {
                    std::string reply = request(format_guest_key(event.wid, event.code, true, event.repeat));
                    if (!event.repeat && reply == "NO" && event.wid == last_focus_wid && now_ms() - last_focus_ms < 500) {
                        for (int i = 0; i < 4 && reply == "NO" && watching(); ++i) {
                            sleep_ms(20);
                            reply = request(format_guest_key(event.wid, event.code, true, false));
                        }
                    }
                    const auto action = classify_guest_key_reply(reply);
                    // A lost press may still land: sending it over QMP too would type it twice. Keep
                    // it as held, so the key-up reconnects and releases it.
                    if (action == GuestReplyAction::Done || reply == kLost) {
                        guest_keys.insert(event.code);
                        continue;
                    }
                    if (action == GuestReplyAction::Reject || event.repeat) continue;
                    // FallbackQmp ("SEC" / disconnect on initial down): fall through to QMP HID.
                } else if (event.repeat) {
                    // QMP USB HID auto-repeats natively in macOS IOHIDSystem; never re-press on repeat.
                    continue;
                }
                bool allowed = keyboard_target(event.wid);
                if (allowed) {
                    ++direct_;
                } else {
                    allowed = authorize("key");
                    if (!allowed && event.wid == last_focus_wid && now_ms() - last_focus_ms < 500) {
                        for (int i = 0; i < 4 && !allowed && watching(); ++i) {
                            sleep_ms(20);
                            allowed = keyboard_target(event.wid) || authorize("key");
                        }
                    }
                }
                if (allowed && send(key_event(event.code, true))) {
                    keys.insert(event.code);
                    key_down_ms[event.code] = now_ms();
                }
            } else {
                if (guest_keys.contains(event.code)) {
                    request(format_guest_key(event.wid, event.code, false));
                    guest_keys.erase(event.code);
                    if (!keys.contains(event.code)) continue;
                }
                if (keys.contains(event.code)) {
                    const int64_t min_hold = min_key_hold(event.code);
                    if (auto kt = key_down_ms.find(event.code); kt != key_down_ms.end()) {
                        const int64_t held = now_ms() - kt->second;
                        if (held < min_hold) sleep_ms(min_hold - held);
                        key_down_ms.erase(kt);
                    }
                    if (send(key_event(event.code, false))) keys.erase(event.code);
                }
            }
            continue;
        }
        if (event.button < 0 || event.button > 2) continue;
        if (event.kind == Input::Button && !event.down &&
            !buttons.contains(event.button) && !guest_buttons.contains(event.button)) continue;

        if (!relay && watching() && protocol_.load() >= 2) ensure_relay();

        if (event.kind == Input::Button) {
            if (!event.down && guest_buttons.contains(event.button)) {
                std::string reply = request(format_guest_button(event.wid, event.x, event.y, event.button, false));
                if (reply != "OK") {
                    Win window;
                    if (lookup(event.wid, window) && window.w > 0 && window.h > 0) {
                        const int cx = std::clamp(event.x, 0, window.w - 1);
                        const int cy = std::clamp(event.y, 0, window.h - 1);
                        reply = request(format_guest_button(event.wid, cx, cy, event.button, false));
                    }
                    if (reply != "OK") request("evrel", false);
                }
                guest_buttons.erase(event.button);
                if (!buttons.contains(event.button)) continue;
            } else if (event.down && guest_events_supported_.load() && protocol_.load() >= 3) {
                const std::string reply = request(format_guest_button(event.wid, event.x, event.y, event.button, true));
                if (classify_guest_pointer_reply(reply) != GuestReplyAction::FallbackQmp) {
                    guest_buttons.insert(event.button);
                    continue;
                }
            }
        } else if (event.kind == Input::Wheel && guest_events_supported_.load() && protocol_.load() >= 3) {
            const std::string reply = request(format_guest_scroll(event.wid, event.x, event.y, event.dx_px, event.dy_px));
            // The QEMU wheel goes through natural scrolling, so it turns the other way and much
            // faster. A turn the guest refuses (covered or unfocused window) is dropped instead.
            if (reply == "NO" || classify_guest_pointer_reply(reply) != GuestReplyAction::FallbackQmp) continue;
        } else if (event.kind == Input::Move && guest_events_supported_.load() && protocol_.load() >= 3) {
            const bool active = keyboard_target(event.wid) || !guest_buttons.empty() ||
                                !buttons.empty() || (now_ms() - last_focus_ms < 500);
            if (!active) continue;
            const std::string reply = request(format_guest_move(event.wid, event.x, event.y));
            if (classify_guest_pointer_reply(reply) != GuestReplyAction::FallbackQmp) continue;
        }

        int gx = 0, gy = 0;
        // Moves and wheel turns: no question to the guest when the answer is known here. One the
        // guest would refuse (a window without keyboard focus) is dropped.
        if (event.kind != Input::Button && protocol_.load() >= 2) {
            if (!direct_point(event.wid, event.x, event.y, gx, gy)) {
                if (!keyboard_target(event.wid)) continue;
            } else {
                ++direct_;
                if (event.kind == Input::Wheel) send_wheel(gx, gy, event.code, event.count);
                else if (auto events = absolute_events(gx, gy); !events.empty()) send(events);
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
            if (!event.down) {
                if (auto bt = button_down_ms.find(event.button); bt != button_down_ms.end()) {
                    const int64_t held = now_ms() - bt->second;
                    if (held < 18) sleep_ms(18 - held);
                    button_down_ms.erase(bt);
                }
            }
            if (!events.empty()) events += ',';
            events += button_event(kButtons[event.button], event.down);
            if (send(events)) {
                if (event.down) { buttons.insert(event.button); button_down_ms[event.button] = now_ms(); }
                else buttons.erase(event.button);
            }
        } else if (!events.empty()) {
            if (event.kind == Input::Wheel) send_wheel(gx, gy, event.code, event.count);
            else send(events);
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
