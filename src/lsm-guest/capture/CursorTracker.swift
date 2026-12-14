import AppKit
import CoreGraphics
import Darwin
import Foundation

// Tracks macOS system cursor shape changes with ~5us CGSCurrentCursorSeed() polling
// (skipped completely while idle-throttled) and classifies NSCursor.currentSystem into
// the canonical LSM VIDEO 2 cursor names:
//   arrow | ibeam | pointer | ew | ns | nwse | nesw | crosshair | not-allowed | grab
@MainActor
final class CursorTracker {
    private typealias CursorSeedFn = @convention(c) () -> Int32

    private struct Signature {
        let shape: String
        let bitmap: Data
        let hotSpot: CGPoint
        let size: CGSize
    }

    private let seedFn: CursorSeedFn?
    private let signatures: [Signature]
    private var lastSeed: Int32 = Int32.min
    private var lastShape: String = ""

    init() {
        if let sym = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGSCurrentCursorSeed") {
            seedFn = unsafeBitCast(sym, to: CursorSeedFn.self)
        } else {
            seedFn = nil
        }

        var refs: [(String, NSCursor)] = [
            ("arrow", .arrow),
            ("ibeam", .iBeam),
            ("ibeam", .iBeamCursorForVerticalLayout),
            ("pointer", .pointingHand),
            ("ew", .resizeLeftRight),
            ("ew", .resizeLeft),
            ("ew", .resizeRight),
            ("ns", .resizeUpDown),
            ("ns", .resizeUp),
            ("ns", .resizeDown),
            ("crosshair", .crosshair),
            ("not-allowed", .operationNotAllowed),
            ("grab", .openHand),
            ("grab", .closedHand),
        ]
        if #available(macOS 15.0, *) {
            refs.append(("nwse", .frameResize(position: .topLeft, directions: .all)))
            refs.append(("nwse", .frameResize(position: .bottomRight, directions: .all)))
            refs.append(("nesw", .frameResize(position: .topRight, directions: .all)))
            refs.append(("nesw", .frameResize(position: .bottomLeft, directions: .all)))
        }
        signatures = refs.map { (shape, cursor) in
            Signature(
                shape: shape,
                bitmap: Self.fingerprint(cursor.image),
                hotSpot: cursor.hotSpot,
                size: cursor.image.size
            )
        }
    }

    func reset() {
        lastSeed = Int32.min
        lastShape = ""
    }

    // Returns a new canonical shape name only when the system cursor actually changed.
    func pollChangedShape() -> String? {
        if let seedFn {
            let seed = seedFn()
            if seed == lastSeed { return nil }
            lastSeed = seed
        }
        guard let current = NSCursor.currentSystem else { return nil }
        let shape = classify(current)
        guard shape != lastShape else { return nil }
        lastShape = shape
        return shape
    }

    private func classify(_ cursor: NSCursor) -> String {
        let fp = Self.fingerprint(cursor.image)
        if let exact = signatures.first(where: { $0.bitmap == fp }) {
            return exact.shape
        }
        // Fallback: closest (hotSpot, size) match for apps that set slightly rescaled cursors.
        let hot = cursor.hotSpot
        let size = cursor.image.size
        if let geom = signatures.first(where: {
            abs($0.hotSpot.x - hot.x) < 0.5 && abs($0.hotSpot.y - hot.y) < 0.5 &&
            abs($0.size.width - size.width) < 0.5 && abs($0.size.height - size.height) < 0.5
        }) {
            return geom.shape
        }
        return "arrow"
    }

    private static func fingerprint(_ image: NSImage) -> Data {
        var data = Data(count: 16 * 16 * 4)
        data.withUnsafeMutableBytes { ptr in
            guard let base = ptr.baseAddress,
                  let cs = CGColorSpace(name: CGColorSpace.sRGB) ?? Optional(CGColorSpaceCreateDeviceRGB()) else { return }
            let bi = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
            guard let ctx = CGContext(data: base, width: 16, height: 16, bitsPerComponent: 8,
                                      bytesPerRow: 16 * 4, space: cs, bitmapInfo: bi) else { return }
            NSGraphicsContext.saveGraphicsState()
            NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: false)
            image.draw(in: NSRect(x: 0, y: 0, width: 16, height: 16), from: .zero, operation: .copy, fraction: 1.0)
            NSGraphicsContext.restoreGraphicsState()
        }
        return data
    }
}
