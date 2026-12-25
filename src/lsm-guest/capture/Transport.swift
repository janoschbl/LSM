import Darwin
import Foundation
import OSLog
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
    private var readBuf: [UInt8] = []
    private var readPos = 0

    init(_ fd: Int32) {
        self.fd = fd
        var yes: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, socklen_t(MemoryLayout.size(ofValue: yes)))
        var timeout = timeval(tv_sec: 8, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout.size(ofValue: timeout)))
    }

    deinit { close(fd) }

    func shutdownPeer() {
        _ = Darwin.shutdown(fd, SHUT_RDWR)
    }

    func isClosedByPeer() -> Bool {
        var pfd = pollfd(fd: fd, events: Int16(POLLIN | POLLHUP | POLLERR), revents: 0)
        let rc = poll(&pfd, 1, 0)
        if rc <= 0 { return false }
        if (pfd.revents & Int16(POLLHUP | POLLERR | POLLNVAL)) != 0 { return true }
        if (pfd.revents & Int16(POLLIN)) != 0 {
            var byte: UInt8 = 0
            let n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT)
            return n == 0
        }
        return false
    }

    // Limit the time a new peer can hold the socket without authenticating.
    func receiveTimeout(_ seconds: Int) {
        var timeout = timeval(tv_sec: seconds, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout.size(ofValue: timeout)))
    }

    func line() -> String? {
        var bytes = [UInt8]()
        bytes.reserveCapacity(64)
        while true {
            while readPos < readBuf.count {
                let byte = readBuf[readPos]
                readPos += 1
                if byte == 10 {
                    if readPos == readBuf.count {
                        readBuf.removeAll(keepingCapacity: true)
                        readPos = 0
                    }
                    return String(bytes: bytes, encoding: .utf8)
                }
                if bytes.count >= 512 { return nil }
                bytes.append(byte)
            }
            readBuf.removeAll(keepingCapacity: true)
            readPos = 0
            var chunk = [UInt8](repeating: 0, count: 1024)
            let n = chunk.withUnsafeMutableBytes { buf in
                read(fd, buf.baseAddress!, buf.count)
            }
            if n < 0 && errno == EINTR { continue }
            guard n > 0 else { return nil }
            readBuf.append(contentsOf: chunk[0..<n])
        }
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

    // Scatter-gather multi-part frame headers and dirty-rect payloads directly over vhost-vsock
    // via POSIX writev() without copying megabytes into an intermediate combined Data buffer.
    func send(_ parts: [Data]) -> Bool {
        guard !parts.isEmpty else { return true }
        if parts.count == 1 { return send(parts[0]) }
        let nonEmpty = parts.filter { !$0.isEmpty }
        guard !nonEmpty.isEmpty else { return true }
        // Fast path: chunk into batches <= 64 iovecs (frames have <= 33 parts, IOV_MAX = 1024).
        var index = 0
        while index < nonEmpty.count {
            let end = min(index + 64, nonEmpty.count)
            let slice = Array(nonEmpty[index..<end])
            if !sendBatchWritev(slice) { return false }
            index = end
        }
        return true
    }

    private func sendBatchWritev(_ batch: [Data]) -> Bool {
        var iovs = [iovec]()
        iovs.reserveCapacity(batch.count)
        return withPinnedBases(batch, iovs: &iovs, idx: 0)
    }

    private func withPinnedBases(_ batch: [Data], iovs: inout [iovec], idx: Int) -> Bool {
        if idx == batch.count {
            var start = 0
            while start < iovs.count {
                let count = Int32(iovs.count - start)
                let written = iovs.withUnsafeMutableBufferPointer { buf in
                    writev(fd, buf.baseAddress!.advanced(by: start), count)
                }
                if written < 0 {
                    if errno == EINTR { continue }
                    return false
                }
                guard written > 0 else { return false }
                var remaining = written
                while start < iovs.count && remaining > 0 {
                    let len = iovs[start].iov_len
                    if remaining >= len {
                        remaining -= len
                        start += 1
                    } else {
                        iovs[start].iov_base = iovs[start].iov_base!.advanced(by: remaining)
                        iovs[start].iov_len = len - remaining
                        remaining = 0
                    }
                }
            }
            return true
        }
        return batch[idx].withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return false }
            iovs.append(iovec(iov_base: UnsafeMutableRawPointer(mutating: base), iov_len: raw.count))
            return withPinnedBases(batch, iovs: &iovs, idx: idx + 1)
        }
    }
}

// Drop obsolete frames under backpressure. Keep the newest capture per stream, and send changed
// scene metadata ahead of its frames. Only the writer touches the socket, and it encodes a
// capture only when it is about to send it, against what the host already has.
final class VideoMailbox: @unchecked Sendable {
    private let condition = NSCondition()
    private let partial: Bool
    private let onFinish: (@Sendable () -> Void)?
    private let onRealPixels: (@Sendable (Bool) -> Void)?
    private var allowed: [UInt32: UUID] = [:]
    private var frames: [UInt32: (capture: Capture, token: UUID)] = [:]
    private var order: [UInt32] = []
    private var sent: [UInt32: Data] = [:]       // the pixels the host has, per window
    private var lastFull: [UInt32: Date] = [:]
    private var streamFrames: [UInt32: Int] = [:]
    private var peerRef: Connection?
    private var lastActivity = ContinuousClock.now

    init(partial: Bool,
         onFinish: (@Sendable () -> Void)? = nil,
         onRealPixels: (@Sendable (Bool) -> Void)? = nil) {
        self.partial = partial
        self.onFinish = onFinish
        self.onRealPixels = onRealPixels
    }
    private var scene: String?
    private var clipboard: String?
    private var clipboardImage: Data?
    private var cursorShape: String?
    private var notice: String?
    private var ended = false

    func update(_ line: String, allowed next: [UInt32: UUID]) {
        condition.lock()
        guard !ended else {
            condition.unlock()
            return
        }
        scene = line
        frames = frames.filter { id, entry in next[id] == entry.token }
        order.removeAll { frames[$0] == nil }
        // A new stream for a window starts with a full frame.
        for (id, token) in next where allowed[id] != token {
            sent[id] = nil
            streamFrames[id] = nil
        }
        sent = sent.filter { next[$0.key] != nil }
        lastFull = lastFull.filter { next[$0.key] != nil }
        streamFrames = streamFrames.filter { next[$0.key] != nil }
        allowed = next
        condition.signal()
        condition.unlock()
    }

    @discardableResult
    func push(_ capture: Capture, id: UInt32, token: UUID,
              isSeed: Bool = false, expectedStreamFrames: Int? = nil) -> Bool {
        condition.lock()
        defer { condition.unlock() }
        guard !ended, allowed[id] == token else { return false }
        if isSeed {
            if let expected = expectedStreamFrames, (streamFrames[id] ?? 0) > expected {
                return false
            }
        } else {
            streamFrames[id, default: 0] += 1
        }
        if frames[id] == nil { order.append(id) }
        frames[id] = (capture, token)
        condition.signal()
        return true
    }

    func copy(_ line: String) {
        condition.lock()
        if !ended {
            clipboard = line
            clipboardImage = nil
            condition.signal()
        }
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
        if !ended {
            notice = "D " + message.components(separatedBy: .newlines).joined(separator: " ")
            condition.signal()
        }
        condition.unlock()
    }

    var stopped: Bool {
        condition.lock()
        defer { condition.unlock() }
        return ended
    }

    func hasFrame(for id: UInt32, token: UUID) -> Bool {
        condition.lock()
        defer { condition.unlock() }
        return !ended && allowed[id] == token && (sent[id] != nil || frames[id] != nil)
    }

    var isStaleOrClosed: Bool {
        condition.lock()
        let isEnded = ended
        let peer = peerRef
        let idle = ContinuousClock.now - lastActivity
        condition.unlock()
        if isEnded { return true }
        if let peer, peer.isClosedByPeer() { return true }
        return idle > .seconds(4)
    }

    func finish(drainNotice: Bool = false) {
        let callback: (@Sendable () -> Void)?
        let activePeer: Connection?
        condition.lock()
        let wasEnded = ended
        ended = true
        frames.removeAll()
        order.removeAll()
        sent.removeAll()
        lastFull.removeAll()
        streamFrames.removeAll()
        allowed.removeAll()
        scene = nil
        clipboard = nil
        clipboardImage = nil
        cursorShape = nil
        let keepNotice = drainNotice && notice != nil && peerRef != nil
        if !keepNotice {
            notice = nil
            activePeer = peerRef
            peerRef = nil
        } else {
            activePeer = nil
        }
        callback = wasEnded ? nil : onFinish
        condition.broadcast()
        condition.unlock()
        activePeer?.shutdownPeer()
        callback?()
    }

    func write(to peer: Connection) {
        condition.lock()
        peerRef = peer
        lastActivity = ContinuousClock.now
        condition.unlock()
        defer { finish() }
        guard peer.send("H 1") else { return }
        // Linux drops a connection that stays silent for 10 s. Keep sending "K" every 1 s
        // proactively (even before encoding bursts) so keepalives are never starved.
        let tlog = Logger(subsystem: "org.lsm.capture", category: "transport")
        let clock = ContinuousClock()
        let workspace = FrameEncoder.Workspace()
        var lastSent = clock.now
        func touchSent() {
            lastSent = clock.now
            condition.lock()
            lastActivity = lastSent
            condition.unlock()
        }
        while true {
            condition.lock()
            if !ended, scene == nil, clipboard == nil, clipboardImage == nil, cursorShape == nil, notice == nil, order.isEmpty {
                _ = condition.wait(until: Date(timeIntervalSinceNow: 0.25))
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
            let entry = nextID.flatMap { frames.removeValue(forKey: $0) }
            var previous = nextID.flatMap { sent.removeValue(forKey: $0) }
            let full = nextID.flatMap { lastFull[$0] } ?? .distantPast
            condition.unlock()
            if let nextNotice {
                if !peer.send(nextNotice) { tlog.warning("video writer exit: notice send failed errno=\(errno)"); return }
                touchSent()
            }
            if done { return }
            if let nextScene {
                if !peer.send(nextScene) { tlog.warning("video writer exit: scene send failed errno=\(errno)"); return }
                touchSent()
            }
            if let nextCursor {
                if !peer.send(nextCursor) { tlog.warning("video writer exit: cursor send failed errno=\(errno)"); return }
                touchSent()
            }
            if let nextClip {
                if !peer.send(nextClip) { tlog.warning("video writer exit: clip send failed errno=\(errno)"); return }
                touchSent()
            }
            if let nextClipImage {
                if !peer.send(Data("CI \(nextClipImage.count)\n".utf8)) || !peer.send(nextClipImage) {
                    tlog.warning("video writer exit: clip image send failed errno=\(errno)")
                    return
                }
                touchSent()
            }
            if clock.now - lastSent >= .seconds(1) {
                if !peer.send("K") { tlog.warning("video writer exit: pre-frame keepalive failed errno=\(errno)"); return }
                touchSent()
            }
            if let id = nextID, let entry {
                // A whole frame every 5 min while the window changes, should the host ever have
                // missed a region.
                let periodicFull = partial && Date().timeIntervalSince(full) >= 300
                let regions = partial && !periodicFull
                let encoded = FrameEncoder.encode(id, entry.capture, sent: &previous, partial: regions, workspace: workspace)
                condition.lock()
                let stillValid = !ended && allowed[id] == entry.token
                if stillValid {
                    sent[id] = previous
                    if encoded?.parts.first?.first == UInt8(ascii: "F") { lastFull[id] = Date() }
                }
                condition.unlock()
                if stillValid, let encoded {
                    if !peer.send(encoded.parts) { tlog.warning("video writer exit: frame send failed wid=\(id) errno=\(errno)"); return }
                    touchSent()
                    if !periodicFull {
                        // Treat <=5 32x32 tiles (e.g. blinking text caret) as non-substantial so
                        // stray tiny repaints never prevent or bounce adaptive idle throttling.
                        onRealPixels?(encoded.changedPixels >= 6144)
                    }
                }
            }
            if peer.isClosedByPeer() { tlog.info("video writer exit: peer closed"); return }
            if clock.now - lastSent >= .seconds(1) {
                if !peer.send("K") { tlog.warning("video writer exit: keepalive failed errno=\(errno)"); return }
                touchSent()
            }
        }
    }
}
