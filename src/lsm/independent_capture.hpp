#pragma once

#include "util.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsm::lnx {

enum class CaptureMode { DesktopCrop, Independent };

// LSMCapture over vsock (see Transport.swift): the runtime's vsock address, set in its QEMU
// options by LSM, and the helper's port.
constexpr unsigned kVsockCid = 5002061;   // "LSM" in ASCII
constexpr unsigned kVsockPort = 19539;
enum class WindowKind { Window, Dialog, Menu, Suggestion, Tooltip, Overlay };

struct CaptureFrame {
    uint32_t wid = 0;
    int w = 0, h = 0;
    size_t size = 0;
    bool compressed = false;

    bool parse(const std::string& header);
    bool decode(const std::string& data, std::vector<uint8_t>& pixels) const;
};

// One changed region of a window ("R" frames, protocol 2): "<x> <y> <w> <h> <codec> <size>",
// inside a frame of frame_w x frame_h pixels.
struct CaptureRegion {
    int x = 0, y = 0, w = 0, h = 0;
    size_t size = 0;
    bool compressed = false;

    bool parse(const std::string& line, int frame_w, int frame_h);
    bool decode(const std::string& data, uint8_t* out) const;   // w*h*4 bytes, rows of w*4
};

// "R <wid> <w> <h> <n>": n regions follow, at most 16 (0: nothing changed).
struct RegionFrame {
    uint32_t wid = 0;
    int w = 0, h = 0, count = 0;
    bool parse(const std::string& header);
};

class CaptureConnection {
public:
    CaptureConnection() = default;
    ~CaptureConnection() { kill_proc(proc_); }
    CaptureConnection(const CaptureConnection&) = delete;
    CaptureConnection& operator=(const CaptureConnection&) = delete;

    // version: the protocol to ask for in a video connection (1 or 2).
    bool connect(int port, bool video, int version, const std::atomic<bool>& running, std::string& reply);
    bool over_vsock() const { return vsock_; }
    bool send(const std::string& line);
    bool line(std::string& out, const std::atomic<bool>& running, int timeout, size_t max_size);
    bool payload(std::string& out, size_t size, const std::atomic<bool>& running, int timeout);
    // Zero-copy view into the internal receive buffer; caller must call consume(size) after decoding.
    bool payload_view(std::string_view& out, size_t size, const std::atomic<bool>& running, int timeout);
    void consume(size_t size);

private:
    bool connect_vsock(int port, const std::string& hello, const std::atomic<bool>& running, std::string& reply);
    bool fill(const std::atomic<bool>& running, int64_t deadline);
    void compact();
    Proc proc_;
    bool vsock_ = false;
    std::string buffer_;
    size_t offset_ = 0;
};

int install_capture_helper(int port);

} // namespace lsm::lnx
