import Compression
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import os
import ScreenCaptureKit

final class WindowOutput: NSObject, SCStreamOutput, SCStreamDelegate, Sendable {
    private struct Target {
        var id: CGWindowID
        var token: UUID
        var mailbox: VideoMailbox?
        var active: Bool
        var streamFrames: Int
        var onFirstFrame: (@Sendable () -> Void)?
    }

    private let state: OSAllocatedUnfairLock<Target>
    private let failure: @Sendable (CGWindowID, UUID, Bool, any Error) -> Void

    var streamFrames: Int {
        state.withLock { $0.streamFrames }
    }

    init(id: CGWindowID, token: UUID, mailbox: VideoMailbox?,
         active: Bool = true,
         onFirstFrame: (@Sendable () -> Void)? = nil,
         failure: @escaping @Sendable (CGWindowID, UUID, Bool, any Error) -> Void) {
        self.state = OSAllocatedUnfairLock(initialState: Target(
            id: id, token: token, mailbox: mailbox, active: active,
            streamFrames: 0, onFirstFrame: onFirstFrame))
        self.failure = failure
    }

    func rebind(id: CGWindowID, token: UUID, mailbox: VideoMailbox,
                onFirstFrame: (@Sendable () -> Void)? = nil) {
        state.withLock { s in
            s.id = id
            s.token = token
            s.mailbox = mailbox
            s.active = true
            s.streamFrames = 0
            s.onFirstFrame = onFirstFrame
        }
    }

    func park() {
        state.withLock { s in
            s.active = false
            s.mailbox = nil
            s.onFirstFrame = nil
            s.streamFrames = 0
        }
    }

    func stream(_ stream: SCStream, didStopWithError error: any Error) {
        let snap = state.withLock { ($0.id, $0.token, $0.active) }
        failure(snap.0, snap.1, snap.2, error)
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, sample.isValid else { return }
        let snap = state.withLock { ($0.active, $0.streamFrames) }
        guard snap.0 else { return }
        guard let info = (CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false)
                          as? [[SCStreamFrameInfo: Any]])?.first,
              let status = info[.status] as? Int,
              (status == SCFrameStatus.complete.rawValue ||
               (snap.1 == 0 && status == SCFrameStatus.started.rawValue)),
              let pixels = sample.imageBuffer,
              CVPixelBufferGetPixelFormatType(pixels) == kCVPixelFormatType_32BGRA else { return }
        let w = CVPixelBufferGetWidth(pixels), h = CVPixelBufferGetHeight(pixels)
        guard (1...4096).contains(w), (1...4096).contains(h) else { return }
        let delivery: (CGWindowID, UUID, VideoMailbox?, (@Sendable () -> Void)?) = state.withLock { s in
            guard s.active else { return (0, UUID(), nil, nil) }
            s.streamFrames += 1
            let cb = s.onFirstFrame
            s.onFirstFrame = nil
            return (s.id, s.token, s.mailbox, cb)
        }
        guard let mailbox = delivery.2 else { return }
        delivery.3?()
        mailbox.push(Capture(buffer: pixels), id: delivery.0, token: delivery.1)
    }

    static func pixelBuffer(from image: CGImage) -> CVPixelBuffer? {
        let w = image.width, h = image.height
        guard (1...4096).contains(w), (1...4096).contains(h) else { return nil }
        var buffer: CVPixelBuffer?
        guard CVPixelBufferCreate(kCFAllocatorDefault, w, h, kCVPixelFormatType_32BGRA, nil, &buffer) == kCVReturnSuccess,
              let pixels = buffer else { return nil }
        guard CVPixelBufferLockBaseAddress(pixels, []) == kCVReturnSuccess else { return nil }
        defer { CVPixelBufferUnlockBaseAddress(pixels, []) }
        guard let base = CVPixelBufferGetBaseAddress(pixels) else { return nil }
        let stride = CVPixelBufferGetBytesPerRow(pixels)
        // Always target 8-bpc sRGB: macOS Tahoe SCScreenshotManager returns extended color spaces
        // (e.g. kCGColorSpaceExtendedSRGB) for which 8-bpc CGBitmapContextCreate returns nil.
        let colorSpace = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
        let bitmapInfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
        guard let ctx = CGContext(data: base, width: w, height: h, bitsPerComponent: 8,
                                  bytesPerRow: stride, space: colorSpace, bitmapInfo: bitmapInfo) else { return nil }
        ctx.clear(CGRect(x: 0, y: 0, width: w, height: h))
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        return pixels
    }
}

// The newest captured buffer of a window, waiting to be sent.
struct Capture: @unchecked Sendable {
    let buffer: CVPixelBuffer
    var width: Int { CVPixelBufferGetWidth(buffer) }
    var height: Int { CVPixelBufferGetHeight(buffer) }
}

// The wire form of a capture. `F` carries the whole window, `R` the changed regions only:
//   F <wid> <w> <h> <codec> <size>\n<bytes>
//   R <wid> <w> <h> <n>\n then n times <x> <y> <w> <h> <codec> <size>\n<bytes>
// Regions come from comparing the capture with what the host has, kept in `sent`. In this VM
// ScreenCaptureKit reports the whole window as changed in almost every frame, many times a
// second, so its own dirty rectangles say nothing.
enum FrameEncoder {
    static let tile = 32

    // Reusable per-writer-thread buffers to eliminate per-frame LZ4 scratch (~64KB) and
    // multi-megabyte temporary encode buffer allocations.
    final class Workspace {
        let scratch: UnsafeMutableRawPointer?
        var lz4Out: [UInt8] = []
        var regionScratch: [UInt8] = []

        init() {
            let size = compression_encode_scratch_buffer_size(COMPRESSION_LZ4_RAW)
            scratch = size > 0 ? UnsafeMutableRawPointer.allocate(byteCount: size, alignment: 64) : nil
        }

        deinit {
            scratch?.deallocate()
        }
    }

    // nil for a capture equal to what the host has: nothing to send.
    static func encode(_ id: CGWindowID, _ capture: Capture, sent: inout Data?, partial: Bool,
                       workspace: Workspace) -> (parts: [Data], changedPixels: Int)? {
        let buffer = capture.buffer
        guard CVPixelBufferLockBaseAddress(buffer, .readOnly) == kCVReturnSuccess else { return nil }
        defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }
        guard let base = CVPixelBufferGetBaseAddress(buffer) else { return nil }
        let w = capture.width, h = capture.height, stride = CVPixelBufferGetBytesPerRow(buffer)
        if partial, var previous = sent, previous.count == w * h * 4 {
            // Exact duplicate frame early-out: single memcmp when tightly packed,
            // row-wise memcmp fallback when stride != w * 4 (e.g. odd tiled widths).
            let identical = previous.withUnsafeBytes { old -> Bool in
                guard let oldBase = old.baseAddress else { return false }
                let rowBytes = w * 4
                if stride == rowBytes {
                    return memcmp(base, oldBase, rowBytes * h) == 0
                }
                for y in 0..<h {
                    if memcmp(base.advanced(by: y * stride), oldBase.advanced(by: y * rowBytes), rowBytes) != 0 {
                        return false
                    }
                }
                return true
            }
            if identical { return nil }
            // Tile-level diff with >70% dirty early-bailout (replaces the old 4-row full-width
            // probe that falsely triggered full 8MB frames on 2px vertical scrollbar motion).
            let rawRegions = previous.withUnsafeBytes { old in
                changes(UnsafeRawPointer(base), stride: stride, old.baseAddress!, width: w, height: h)
            }
            if let rawRegions {
                let regions = coalesce(rawRegions, width: w, height: h)
                if regions.isEmpty { return nil }
                let area = regions.reduce(0) { $0 + Int($1.width * $1.height) }
                if area * 2 <= w * h {
                    sent = nil // drop second reference so copy-on-write mutates `previous` in place (zero 8MB alloc)
                    var out = [Data("R \(id) \(w) \(h) \(regions.count)\n".utf8)]
                    out.reserveCapacity(1 + regions.count * 2)
                    for r in regions {
                        let byteCount = copy(base, stride: stride, r, into: &previous, width: w, scratch: &workspace.regionScratch)
                        let (codec, bytes) = compress(workspace.regionScratch, count: byteCount, workspace: workspace)
                        out.append(Data("\(Int(r.minX)) \(Int(r.minY)) \(Int(r.width)) \(Int(r.height)) \(codec) \(bytes.count)\n".utf8))
                        out.append(bytes)
                    }
                    sent = previous
                    return (out, area)
                }
            }
        }
        var frame = (sent?.count == w * h * 4) ? sent! : Data(count: w * h * 4)
        sent = nil // drop second reference so copy-on-write mutates `previous` in place (zero 8MB alloc)
        frame.withUnsafeMutableBytes { dst in
            guard let out = dst.baseAddress else { return }
            if stride == w * 4 { out.copyMemory(from: base, byteCount: w * h * 4); return }
            for row in 0..<h { out.advanced(by: row * w * 4).copyMemory(from: base.advanced(by: row * stride), byteCount: w * 4) }
        }
        sent = frame
        let (codec, bytes) = compress(frame, workspace: workspace)
        return ([Data("F \(id) \(w) \(h) \(codec) \(bytes.count)\n".utf8), bytes], w * h)
    }

    // Tiles of `tile` x `tile` pixels that differ, joined along each band of tiles and then
    // with the same run in the band below. Returns nil if >70% of tiles are dirty so the caller
    // falls straight through to a full frame without coalescing overhead.
    static func changes(_ base: UnsafeRawPointer, stride: Int, _ old: UnsafeRawPointer, width w: Int, height h: Int) -> [CGRect]? {
        let cols = (w + tile - 1) / tile, rows = (h + tile - 1) / tile
        let totalTiles = cols * rows
        let bailoutTiles = (totalTiles * 7) / 10
        var dirty = [Bool](repeating: false, count: totalTiles)
        var bandDirtyCount = [Int](repeating: 0, count: rows)
        var dirtyTileCount = 0
        for y in 0..<h {
            let ty = y / tile
            if bandDirtyCount[ty] == cols { continue }
            let now = base.advanced(by: y * stride), was = old.advanced(by: y * w * 4)
            if memcmp(now, was, w * 4) == 0 { continue }
            let band = ty * cols
            for tx in 0..<cols where !dirty[band + tx] {
                let x = tx * tile
                if memcmp(now.advanced(by: x * 4), was.advanced(by: x * 4), min(tile, w - x) * 4) != 0 {
                    dirty[band + tx] = true
                    bandDirtyCount[ty] += 1
                    dirtyTileCount += 1
                    if dirtyTileCount > bailoutTiles { return nil }
                }
            }
        }
        var out: [CGRect] = []
        var open: [Int: Int] = [:]   // run (x0 << 16 | x1) of the band above -> index in out
        for ty in 0..<rows {
            var next: [Int: Int] = [:]
            var tx = 0
            while tx < cols {
                guard dirty[ty * cols + tx] else { tx += 1; continue }
                let start = tx
                while tx < cols && dirty[ty * cols + tx] { tx += 1 }
                let x0 = start * tile, x1 = min(w, tx * tile), y0 = ty * tile, y1 = min(h, y0 + tile)
                let key = x0 << 16 | x1
                if let i = open[key] {
                    out[i].size.height = CGFloat(y1) - out[i].minY
                    next[key] = i
                } else {
                    next[key] = out.count
                    out.append(CGRect(x: x0, y: y0, width: x1 - x0, height: y1 - y0))
                }
            }
            open = next
        }
        return out
    }

    // Overlapping regions joined; at most 16.
    static func coalesce(_ rects: [CGRect], width: Int, height: Int) -> [CGRect] {
        let frame = CGRect(x: 0, y: 0, width: width, height: height)
        var out: [CGRect] = []
        for raw in rects {
            var r = raw.integral.intersection(frame)
            guard !r.isNull, r.width >= 1, r.height >= 1 else { continue }
            while let i = out.firstIndex(where: { $0.intersects(r) }) { r = r.union(out.remove(at: i)) }
            out.append(r)
        }
        while out.count > 16 {
            let last = out.removeLast()
            var merged = out.removeLast().union(last)
            while let i = out.firstIndex(where: { $0.intersects(merged) }) { merged = merged.union(out.remove(at: i)) }
            out.append(merged)
        }
        return out
    }

    // Copy the region's rows tightly packed into reusable `scratch` and update `frame` in place.
    static func copy(_ base: UnsafeMutableRawPointer, stride: Int, _ r: CGRect,
                     into frame: inout Data, width w: Int, scratch: inout [UInt8]) -> Int {
        let x = Int(r.minX), y = Int(r.minY), rw = Int(r.width), rh = Int(r.height)
        let total = rw * rh * 4
        if scratch.count < total { scratch = [UInt8](repeating: 0, count: total) }
        scratch.withUnsafeMutableBytes { dst in
            frame.withUnsafeMutableBytes { whole in
                guard let out = dst.baseAddress, let all = whole.baseAddress else { return }
                let rowBytes = rw * 4
                for row in 0..<rh {
                    let src = base.advanced(by: (y + row) * stride + x * 4)
                    out.advanced(by: row * rowBytes).copyMemory(from: src, byteCount: rowBytes)
                    all.advanced(by: ((y + row) * w + x) * 4).copyMemory(from: src, byteCount: rowBytes)
                }
            }
        }
        return total
    }

    // LZ4 with reusable scratch & output buffers, or raw bytes if incompressible.
    static func compress(_ raw: [UInt8], count size: Int, workspace: Workspace) -> (Int, Data) {
        if workspace.lz4Out.count < size { workspace.lz4Out = [UInt8](repeating: 0, count: size) }
        let compressed = workspace.lz4Out.withUnsafeMutableBufferPointer { dst in
            raw.withUnsafeBufferPointer { src -> Int in
                guard let out = dst.baseAddress, let input = src.baseAddress else { return 0 }
                return compression_encode_buffer(out, size, input, size, workspace.scratch, COMPRESSION_LZ4_RAW)
            }
        }
        if compressed > 0 && compressed < size {
            return (1, Data(workspace.lz4Out[0..<compressed]))
        }
        return (0, Data(raw[0..<size]))
    }

    static func compress(_ raw: Data, workspace: Workspace) -> (Int, Data) {
        let size = raw.count
        if workspace.lz4Out.count < size { workspace.lz4Out = [UInt8](repeating: 0, count: size) }
        let compressed = workspace.lz4Out.withUnsafeMutableBufferPointer { dst in
            raw.withUnsafeBytes { src -> Int in
                guard let out = dst.baseAddress,
                      let input = src.bindMemory(to: UInt8.self).baseAddress else { return 0 }
                return compression_encode_buffer(out, size, input, size, workspace.scratch, COMPRESSION_LZ4_RAW)
            }
        }
        if compressed > 0 && compressed < size {
            return (1, Data(workspace.lz4Out[0..<compressed]))
        }
        return (0, raw)
    }
}
