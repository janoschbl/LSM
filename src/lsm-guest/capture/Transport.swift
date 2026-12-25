import Darwin
import Foundation
import Security

// Only reachable by the VM account over SSH. A video consumer and the input relay
// use separate connections so a large frame cannot delay an input verification.
func listenSocket(_ path: String) throws -> Int32 {
    var address = sockaddr_un()
    address.sun_family = sa_family_t(AF_UNIX)
    let name = path.utf8CString.map { UInt8(bitPattern: $0) }
    guard name.count <= MemoryLayout.size(ofValue: address.sun_path) else {
        throw POSIXError(.ENAMETOOLONG)
    }
    withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: name) }
    address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { throw POSIXError(.EIO) }
    unlink(path)
    let length = socklen_t(address.sun_len)
    let bound = withUnsafePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            bind(fd, $0, length)
        }
    }
    guard bound == 0, listen(fd, 4) == 0 else {
        close(fd)
        throw POSIXError(.EIO)
    }
    return fd
}

// vsock bypasses SSH and QEMU's user network. Any process on the Linux host can reach the
// port, so a connection first sends
// "AUTH <token>": the token is in a file only the VM account (that is, LSM over SSH) can read.
let vsockPort: UInt32 = 19539

private struct VsockAddress {   // struct sockaddr_vm, <sys/vsock.h>
    var len = UInt8(MemoryLayout<VsockAddress>.size)
    var family = sa_family_t(40)   // AF_VSOCK
    var reserved: UInt16 = 0
    var port: UInt32
    var cid: UInt32 = 0xFFFF_FFFF   // VMADDR_CID_ANY
}

func listenVsock() -> Int32? {
    let fd = socket(40, SOCK_STREAM, 0)
    guard fd >= 0 else { return nil }
    var address = VsockAddress(port: vsockPort)
    let bound = withUnsafePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, socklen_t(MemoryLayout<VsockAddress>.size)) }
    }
    guard bound == 0, listen(fd, 4) == 0 else {
        close(fd)
        return nil
    }
    return fd
}

// A new random token in `path`, readable by the VM account only.
func writeToken(_ path: String) -> String? {
    var bytes = [UInt8](repeating: 0, count: 24)
    let status = bytes.withUnsafeMutableBytes { buffer in
        SecRandomCopyBytes(kSecRandomDefault, buffer.count, buffer.baseAddress!)
    }
    guard status == errSecSuccess else { return nil }
    let token = bytes.map { String(format: "%02x", $0) }.joined()
    unlink(path)
    let fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0o600)
    guard fd >= 0 else { return nil }
    defer { close(fd) }
    guard token.withCString({ write(fd, $0, token.utf8.count) }) == token.utf8.count else {
        unlink(path)
        return nil
    }
    return token
}

final class Connection: @unchecked Sendable {
    private let fd: Int32

    init(_ fd: Int32) {
        self.fd = fd
        var yes: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, socklen_t(MemoryLayout.size(ofValue: yes)))
        var timeout = timeval(tv_sec: 3, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout.size(ofValue: timeout)))
    }

    deinit { close(fd) }

    // Limit the time a new peer can hold the socket without authenticating.
    func receiveTimeout(_ seconds: Int) {
        var timeout = timeval(tv_sec: seconds, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout.size(ofValue: timeout)))
    }

    func line() -> String? {
        var bytes = [UInt8]()
        while bytes.count < 512 {
            var byte: UInt8 = 0
            let n = read(fd, &byte, 1)
            if n < 0 && errno == EINTR { continue }
            guard n == 1 else { return nil }
            if byte == 10 { return String(bytes: bytes, encoding: .utf8) }
            bytes.append(byte)
        }
        return nil
    }

    func send(_ line: String) -> Bool { send(Data((line + "\n").utf8)) }

    func send(_ data: Data) -> Bool {
        data.withUnsafeBytes { bytes in
            var offset = 0
            while offset < bytes.count {
                guard let start = bytes.baseAddress else { return false }
                let n = write(fd, start.advanced(by: offset), bytes.count - offset)
                if n < 0 && errno == EINTR { continue }
                guard n > 0 else { return false }
                offset += n
            }
            return true
        }
    }
}

// Drop obsolete frames under backpressure. Keep the newest capture per stream, and send changed
// scene metadata ahead of its frames. Only the writer touches the socket, and it encodes a
// capture only when it is about to send it, against what the host already has.
final class VideoMailbox: @unchecked Sendable {
    private let condition = NSCondition()
    private let partial: Bool
    private var allowed: [UInt32: UUID] = [:]
    private var frames: [UInt32: Capture] = [:]
    private var order: [UInt32] = []
    private var sent: [UInt32: Data] = [:]       // the pixels the host has, per window
    private var lastFull: [UInt32: Date] = [:]

    init(partial: Bool) { self.partial = partial }
    private var scene: String?
    private var clipboard: String?
    private var clipboardImage: Data?
    private var cursorShape: String?
    private var notice: String?
    private var ended = false

    func update(_ line: String, allowed next: [UInt32: UUID]) {
        condition.lock()
        scene = line
        frames = frames.filter { next[$0.key] == allowed[$0.key] && next[$0.key] != nil }
        order.removeAll { frames[$0] == nil }
        // A new stream for a window starts with a full frame.
        for (id, token) in next where allowed[id] != token { sent[id] = nil }
        sent = sent.filter { next[$0.key] != nil }
        lastFull = lastFull.filter { next[$0.key] != nil }
        allowed = next
        condition.signal()
        condition.unlock()
    }

    func push(_ capture: Capture, id: UInt32, token: UUID) {
        condition.lock()
        if !ended, allowed[id] == token {
            if frames[id] == nil { order.append(id) }
            frames[id] = capture
            condition.signal()
        }
        condition.unlock()
    }

    func copy(_ line: String) {
        condition.lock()
        clipboard = line
        clipboardImage = nil
        condition.signal()
        condition.unlock()
    }

    func copyImage(_ png: Data) {
        condition.lock()
        if !ended {
            clipboardImage = png
            clipboard = nil
            condition.signal()
        }
        condition.unlock()
    }

    func cursor(_ line: String) {
        condition.lock()
        if !ended {
            cursorShape = line
            condition.signal()
        }
        condition.unlock()
    }

    func report(_ message: String) {
        condition.lock()
        notice = "D " + message.components(separatedBy: .newlines).joined(separator: " ")
        condition.signal()
        condition.unlock()
    }

    var stopped: Bool {
        condition.lock()
        defer { condition.unlock() }
        return ended
    }

    func finish() {
        condition.lock()
        ended = true
        condition.signal()
        condition.unlock()
    }

    func write(to peer: Connection) {
        defer { finish() }
        guard peer.send("H 1") else { return }
        // Linux drops a connection that stays silent for 5 s. Unchanged frames send nothing.
        let clock = ContinuousClock()
        var lastSent = clock.now
        while true {
            condition.lock()
            if !ended, scene == nil, clipboard == nil, clipboardImage == nil, cursorShape == nil, notice == nil, order.isEmpty {
                _ = condition.wait(until: Date(timeIntervalSinceNow: 1))
            }
            let done = ended
            let nextScene = scene
            let nextClip = clipboard
            let nextClipImage = clipboardImage
            let nextCursor = cursorShape
            let nextNotice = notice
            scene = nil
            clipboard = nil
            clipboardImage = nil
            cursorShape = nil
            notice = nil
            let nextID = order.isEmpty ? nil : order.removeFirst()
            let capture = nextID.flatMap { frames.removeValue(forKey: $0) }
            var previous = nextID.flatMap { sent[$0] }
            let full = nextID.flatMap { lastFull[$0] } ?? .distantPast
            condition.unlock()
            if let nextNotice, !peer.send(nextNotice) { return }
            if done { return }
            if let nextScene, !peer.send(nextScene) { return }
            if let nextCursor, !peer.send(nextCursor) { return }
            if let nextClip, !peer.send(nextClip) { return }
            if let nextClipImage {
                if !peer.send(Data("CI \(nextClipImage.count)\n".utf8)) || !peer.send(nextClipImage) { return }
            }
            if let id = nextID, let capture {
                // A whole frame every 10 s while the window changes, should the host ever have
                // missed a region.
                let regions = partial && Date().timeIntervalSince(full) < 10
                let parts = FrameEncoder.encode(id, capture, sent: &previous, partial: regions)
                condition.lock()
                if allowed[id] != nil {
                    sent[id] = previous
                    if parts?.first?.first == UInt8(ascii: "F") { lastFull[id] = Date() }
                }
                condition.unlock()
                for part in parts ?? [] where !peer.send(part) { return }
                if parts != nil { lastSent = clock.now }
            }
            if nextScene != nil || nextCursor != nil || nextClip != nil || nextClipImage != nil || nextNotice != nil { lastSent = clock.now }
            if clock.now - lastSent >= .seconds(1) {
                if !peer.send("K") { return }
                lastSent = clock.now
            }
        }
    }
}
