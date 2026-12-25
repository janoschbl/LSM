import AppKit
import ApplicationServices
import Darwin
import Foundation
import Metal
import os
import OSLog
import ScreenCaptureKit

@MainActor
final class CaptureService {
    private struct Active {
        let stream: SCStream
        var dimensions: CGSize
        var pointPixelScale: CGFloat
        var fps: Int32
        let token: UUID
        let output: WindowOutput
    }

    private struct FailureState {
        var count: Int
        var retryAfter: Date
    }

    private struct StreamBox: @unchecked Sendable {
        let id: UUID
        let stream: SCStream
        let output: WindowOutput
        init(id: UUID = UUID(), stream: SCStream, output: WindowOutput) {
            self.id = id
            self.stream = stream
            self.output = output
        }
    }

    private struct ConfigBox: @unchecked Sendable {
        let config: SCStreamConfiguration
    }

    private struct FilterBox: @unchecked Sendable {
        let filter: SCContentFilter
    }

    private final class OnceCallback: Sendable {
        private let fn: OSAllocatedUnfairLock<(@Sendable (String) -> Void)?>
        init(_ body: @escaping @Sendable (String) -> Void) {
            fn = OSAllocatedUnfairLock(initialState: body)
        }
        func fire(_ source: String) {
            let cb = fn.withLock { slot -> (@Sendable (String) -> Void)? in
                let current = slot
                slot = nil
                return current
            }
            cb?(source)
        }
    }

    private static func configuration(size: CGSize, pointPixelScale: CGFloat, fps: Int32) -> SCStreamConfiguration {
        let config = SCStreamConfiguration()
        let scale = min(max(pointPixelScale, 1), 4096 / max(size.width, size.height))
        config.width = max(1, Int((size.width * scale).rounded()))
        config.height = max(1, Int((size.height * scale).rounded()))
        config.pixelFormat = kCVPixelFormatType_32BGRA
        config.minimumFrameInterval = CMTime(value: 1, timescale: fps)
        // Three buffers prevent replayd from dropping trailing Chromium repaint frames.
        config.queueDepth = 3
        config.includeChildWindows = false
        config.ignoreShadowsSingleWindow = true
        config.ignoreGlobalClipSingleWindow = true
        config.shouldBeOpaque = false
        config.showsCursor = false
        return config
    }

    private static func screenshotConfiguration(size: CGSize, pointPixelScale: CGFloat) -> SCStreamConfiguration {
        let config = SCStreamConfiguration()
        let scale = min(max(pointPixelScale, 1), 4096 / max(size.width, size.height))
        config.width = max(1, Int((size.width * scale).rounded()))
        config.height = max(1, Int((size.height * scale).rounded()))
        config.pixelFormat = kCVPixelFormatType_32BGRA
        config.colorSpaceName = CGColorSpace.sRGB
        config.includeChildWindows = false
        config.ignoreShadowsSingleWindow = true
        config.ignoreGlobalClipSingleWindow = true
        config.shouldBeOpaque = false
        config.showsCursor = false
        return config
    }

    // Seed an initial frame via SCScreenshotManager so static menus, nested submenus,
    // toolbar popovers, and newly opened Chromium popups render immediately instead of sitting
    // at frames:0 while SCStream waits for a post-start repaint or gets suspended (frameStatus=4).
    @discardableResult
    private nonisolated static func seedFrame(id: CGWindowID, token: UUID, output: WindowOutput,
                                              expectedStreamFrames: Int, filter: FilterBox,
                                              config: ConfigBox, mailbox: VideoMailbox, log: Logger,
                                              onFirstFrame: (@Sendable () -> Void)? = nil) async -> Bool {
        do {
            let image = try await SCScreenshotManager.captureImage(
                contentFilter: filter.filter, configuration: config.config)
            guard output.streamFrames == expectedStreamFrames else { return false }
            if let pixels = WindowOutput.pixelBuffer(from: image) {
                guard output.streamFrames == expectedStreamFrames else { return false }
                if mailbox.push(Capture(buffer: pixels), id: id, token: token,
                                isSeed: true, expectedStreamFrames: expectedStreamFrames) {
                    onFirstFrame?()
                    return true
                }
                return false
            }
            log.warning("seedFrame pixelBuffer nil wid=\(id) size=\(image.width)x\(image.height) bpc=\(image.bitsPerComponent) cs=\(String(describing: image.colorSpace?.name), privacy: .public)")
        } catch {
            log.warning("seedFrame captureImage wid=\(id) failed: \(error.localizedDescription, privacy: .public)")
        }
        guard output.streamFrames == expectedStreamFrames else { return false }
        do {
            let sample = try await SCScreenshotManager.captureSampleBuffer(
                contentFilter: filter.filter, configuration: config.config)
            guard output.streamFrames == expectedStreamFrames else { return false }
            if let pixels = sample.imageBuffer,
               CVPixelBufferGetPixelFormatType(pixels) == kCVPixelFormatType_32BGRA {
                if mailbox.push(Capture(buffer: pixels), id: id, token: token,
                                isSeed: true, expectedStreamFrames: expectedStreamFrames) {
                    onFirstFrame?()
                    return true
                }
                return false
            } else {
                let fmt = sample.imageBuffer.map { CVPixelBufferGetPixelFormatType($0) } ?? 0
                log.warning("seedFrame captureSampleBuffer unusable wid=\(id) fmt=\(fmt)")
            }
        } catch {
            log.warning("seedFrame captureSampleBuffer wid=\(id) failed: \(error.localizedDescription, privacy: .public)")
        }
        return false
    }

    private func scheduleSeed(id: CGWindowID, token: UUID, delayMs: Int, maxStreamFrames: Int, skipIfHasFrame: Bool = true) {
        Task { @MainActor [weak self] in
            if delayMs > 0 {
                try? await Task.sleep(for: .milliseconds(delayMs))
            }
            guard let self, let box = self.mailbox, !box.stopped,
                  let activeValue = self.active[id], activeValue.token == token,
                  activeValue.output.streamFrames <= maxStreamFrames,
                  !(skipIfHasFrame && box.hasFrame(for: id, token: token)),
                  let node = self.scene.nodes[id] else { return }
            let output = activeValue.output
            let expectedStreamFrames = output.streamFrames
            let filter = FilterBox(filter: SCContentFilter(desktopIndependentWindow: node.source))
            let scale = CGFloat(filter.filter.pointPixelScale)
            let config = ConfigBox(config: Self.screenshotConfiguration(
                size: node.bounds.size, pointPixelScale: scale))
            let log = self.log
            // Execute SCScreenshotManager + sRGB pixelBuffer conversion + mailbox.push()
            // completely off @MainActor so popup frame delivery can never be delayed by UI work.
            Task.detached(priority: .userInitiated) {
                await Self.seedFrame(id: id, token: token, output: output,
                                     expectedStreamFrames: expectedStreamFrames,
                                     filter: filter, config: config, mailbox: box, log: log)
            }
        }
    }

    private let scene = WindowScene()
    private let waker = SceneWaker()
    private let guestInput = GuestInput()
    private let cursorTracker = CursorTracker()
    private let log = Logger(subsystem: "org.lsm.capture", category: "capture")
    private let samples = DispatchQueue(label: "org.lsm.capture.samples", qos: .userInitiated)
    private var active: [CGWindowID: Active] = [:]
    private var failed: [CGWindowID: FailureState] = [:]
    private var mailbox: VideoMailbox?
    private var clipCount = 0
    private var lastActivity = Date()
    private var lastUserInput = Date.distantPast
    private var lastThrottleDown = Date.distantPast
    private var resizePendingUntil = Date.distantPast
    private var idlePixelTimes: [Date] = []
    private var isIdleThrottled = false
    // Protocol 3 (Linux asks with "VIDEO 3"): cursor shape ("M") and PNG clipboard ("CI") on top
    // of protocol 2 (regions, 60 fps, keyboard focus). Protocol 1 is legacy whole frames at 20 fps.
    private var version = 1
    private let isSoftwareGPU: Bool = {
        guard let name = MTLCreateSystemDefaultDevice()?.name.lowercased() else { return true }
        return name.contains("llvmpipe") || name.contains("swiftshader") || name.contains("lavapipe")
    }()

    private func noteRealPixels(substantial: Bool) {
        // Ignore tiny <=5-tile repaints (e.g. blinking cursor carets) so they never prevent
        // entering idle throttle or oscillate SCStream out of 2fps idle.
        guard substantial else { return }
        let now = Date()
        if !isIdleThrottled {
            lastActivity = now
            return
        }
        // Require >=5.0s dwell after throttling down and a sustained burst (>=3 substantial
        // frames in 3.5s) before unthrottling on background pixels alone (unfocused windows idle at 1fps).
        if now.timeIntervalSince(lastThrottleDown) < 5.0 { return }
        idlePixelTimes.append(now)
        idlePixelTimes.removeAll { now.timeIntervalSince($0) > 3.5 }
        if idlePixelTimes.count >= 3 {
            idlePixelTimes.removeAll(keepingCapacity: true)
            lastActivity = now
            isIdleThrottled = false
            // FPS-only wake: restore stream FPS without triggering SCShareableContent burst.
            waker.kick(scene: false)
        }
    }

    private func noteUserActivity(sceneWake: Bool = false) {
        let now = Date()
        lastActivity = now
        lastUserInput = now
        idlePixelTimes.removeAll(keepingCapacity: true)
        if isIdleThrottled {
            isIdleThrottled = false
            waker.kick(scene: sceneWake)
        } else if sceneWake {
            waker.kick(scene: true)
        }
    }

    private func targetFps(for id: CGWindowID, currentFps: Int32? = nil, idle: Bool = false) -> Int32 {
        if let raw = ProcessInfo.processInfo.environment["LSM_CAPTURE_FPS"], let v = Int32(raw), (1...120).contains(v) {
            return v
        }
        guard version >= 2 else { return 20 }
        let node = scene.nodes[id]
        if node?.kind == .menu { return isSoftwareGPU ? 30 : 60 }
        if scene.keyFocus == 0 {
            if idle { return 1 }
            let floor: Int32 = isSoftwareGPU ? 6 : 15
            if let currentFps, currentFps >= floor { return currentFps }
            return floor
        }
        let focused = (id == scene.keyFocus ||
                       scene.isDescendant(id, of: scene.keyFocus) ||
                       scene.isDescendant(scene.keyFocus, of: id))
        if idle {
            if isSoftwareGPU { return focused ? 2 : 1 }
            return focused ? 4 : 1
        }
        if isSoftwareGPU { return focused ? 30 : 6 }
        return focused ? 60 : 15
    }

    private func recordFailure(for id: CGWindowID) -> Int {
        let count = (failed[id]?.count ?? 0) + 1
        let delays: [TimeInterval] = [2, 4, 8, 16, 30]
        let delay = delays[min(count - 1, delays.count - 1)]
        failed[id] = FailureState(count: count, retryAfter: Date(timeIntervalSinceNow: delay))
        return count
    }

    nonisolated func accept(_ peer: Connection) {
        let greeting = peer.line()
        peer.receiveTimeout(0)
        switch greeting {
        case "VIDEO 1":
            Task { await capture(peer, version: 1) }
        case "VIDEO 2":
            Task { await capture(peer, version: 2) }
        case "VIDEO 3":
            Task { await capture(peer, version: 3) }
        case "INPUT 1":
            Task {
                // SSH and socket reads must not block AppKit or the capture callbacks.
                await relay(peer)
            }
        default: break
        }
    }

    @concurrent private func relay(_ peer: Connection) async {
        guard peer.send("H 1") else { return }
        while let line = peer.line() {
            let response = await input(line)
            if !peer.send(response) { return }
        }
    }

    private func pollClipboard(_ box: VideoMailbox) {
        let pasteboard = NSPasteboard.general
        guard pasteboard.changeCount != clipCount else { return }
        clipCount = pasteboard.changeCount
        // Pick one representation per pasteboard change; prefer plain text when present so a
        // copy carrying both text and a rendered image never races into pasting as an image.
        if let text = pasteboard.string(forType: .string) {
            if text.utf8.count < 1_000_000 {
                box.copy("C " + Data(text.utf8).base64EncodedString())
            }
            return
        }
        guard version >= 3 else { return }
        var png: Data? = pasteboard.data(forType: .png)
        if png == nil, let tiff = pasteboard.data(forType: .tiff),
           let rep = NSBitmapImageRep(data: tiff) {
            png = rep.representation(using: .png, properties: [:])
        }
        if let png, (1...16_777_216).contains(png.count) {
            box.copyImage(png)
        }
    }

    private func pollCursor(_ box: VideoMailbox) {
        guard version >= 3 else { return }
        if let shape = cursorTracker.pollChangedShape() {
            box.cursor("M " + shape)
        }
    }

    private func input(_ line: String) async -> String {
        guard let mailbox, !mailbox.stopped else { return "NO" }
        let parts = line.split(separator: " ")
        guard let cmd = parts.first else { return "NO" }
        if cmd == "evrel" {
            return guestInput.releaseAll()
        }
        if cmd == "wake" {
            noteUserActivity()
            return "OK"
        }
        guard parts.count >= 2, let id = CGWindowID(parts[1]) else { return "NO" }
        switch cmd {
        case "focus":
            noteUserActivity(sceneWake: true)
            return scene.focus(id) ? "OK" : "NO"
        case "key":
            noteUserActivity()
            return scene.fastKeyboard(id) ? "OK" : "NO"
        case "close":
            noteUserActivity(sceneWake: true)
            return scene.close(id) ? "OK" : "NO"
        case "dismiss":
            noteUserActivity(sceneWake: true)
            return scene.dismiss(id) ? "OK" : "NO"
        case "resize":
            guard parts.count == 4, let width = Int(parts[2]), let height = Int(parts[3]),
                  (1...32768).contains(width), (1...32768).contains(height) else { return "NO" }
            let ok = scene.resize(id, to: CGSize(width: width, height: height))
            if ok {
                // Defer FPS-only SCStream updateConfiguration briefly so we don't stall ~2s
                // reconfiguring the OLD window dimensions while apps apply AXSize async,
                // then wake promptly at +100ms/+250ms to emit the new geometry in ~150-300ms.
                resizePendingUntil = Date(timeIntervalSinceNow: 0.40)
                noteUserActivity(sceneWake: true)
                for delayMs in [100, 250] {
                    Task { @MainActor [weak self] in
                        try? await Task.sleep(for: .milliseconds(delayMs))
                        self?.waker.kick(scene: true)
                    }
                }
            } else {
                noteUserActivity(sceneWake: true)
            }
            return ok ? "OK" : "NO"
        case "point":
            noteUserActivity(sceneWake: true)
            guard parts.count == 4, let x = Int(parts[2]), let y = Int(parts[3]),
                  let p = scene.point(id, x: x, y: y) else { return "NO" }
            return "OK \(Int(p.x)) \(Int(p.y))"
        case "scroll":
            noteUserActivity()
            guard parts.count == 6, let x = Int(parts[2]), let y = Int(parts[3]),
                  let dx = Int32(parts[4]), let dy = Int32(parts[5]) else { return "NO" }
            return guestInput.scroll(scene: scene, wid: id, x: x, y: y, dx: dx, dy: dy)
        case "btn":
            // A click can open a menu or a window: look at the scene right after.
            noteUserActivity(sceneWake: true)
            guard parts.count == 6, let x = Int(parts[2]), let y = Int(parts[3]),
                  let button = Int(parts[4]), let downInt = Int(parts[5]),
                  (0...1).contains(downInt) else { return "NO" }
            let res = await guestInput.button(scene: scene, wid: id, x: x, y: y, button: button, down: downInt == 1)
            pollCursor(mailbox)
            return res
        case "move":
            noteUserActivity()
            guard parts.count == 4, let x = Int(parts[2]), let y = Int(parts[3]) else { return "NO" }
            let res = guestInput.move(scene: scene, wid: id, x: x, y: y)
            pollCursor(mailbox)
            return res
        case "evkey":
            guard (4...5).contains(parts.count), let downInt = Int(parts[3]), (0...1).contains(downInt) else { return "NO" }
            let qcode = String(parts[2])
            let down = downInt == 1
            let isRepeat = (parts.count == 5 && parts[4] == "1")
            noteUserActivity(sceneWake: down && !isRepeat &&
                             (guestInput.hasCommandModifier || qcode == "esc" || qcode == "ret"))
            return guestInput.key(scene: scene, wid: id, qcode: qcode, down: down, isRepeat: isRepeat)
        default: return "NO"
        }
    }

    private func capture(_ peer: Connection, version: Int) async {
        if let oldBox = mailbox, oldBox.stopped || oldBox.isStaleOrClosed {
            oldBox.finish()
            waker.kick()
            let deadline = Date(timeIntervalSinceNow: 2.0)
            while mailbox != nil && Date() < deadline {
                try? await Task.sleep(for: .milliseconds(25))
            }
        }
        guard mailbox == nil else { _ = peer.send("E another capture session is connected"); return }
        self.version = version
        guard CGPreflightScreenCaptureAccess(), AXIsProcessTrusted() else {
            _ = peer.send("E grant LSMCapture Screen Recording and Accessibility in macOS, then quit and reopen LSMCapture")
            return
        }
        guard scene.canIdentifyWindows else {
            _ = peer.send("E this macOS version cannot match Accessibility windows to capture IDs")
            return
        }
        lastActivity = Date()
        lastUserInput = Date()
        lastThrottleDown = .distantPast
        idlePixelTimes.removeAll(keepingCapacity: true)
        isIdleThrottled = false
        let box = VideoMailbox(
            partial: version >= 2,
            onFinish: { [weak self] in
                Task { @MainActor in self?.waker.kick(scene: true) }
            },
            onRealPixels: { [weak self] substantial in
                Task { @MainActor in self?.noteRealPixels(substantial: substantial) }
            }
        )
        mailbox = box
        DispatchQueue.global(qos: .userInitiated).async { box.write(to: peer) }
        var previous = ""
        clipCount = NSPasteboard.general.changeCount
        cursorTracker.reset()
        let clipTask = Task { @MainActor [weak self] in
            while !Task.isCancelled && !box.stopped {
                try? await Task.sleep(for: .milliseconds(350))
                guard !Task.isCancelled && !box.stopped, let self else { break }
                self.pollClipboard(box)
            }
        }
        let cursorTask = Task { @MainActor [weak self] in
            while !Task.isCancelled && !box.stopped {
                try? await Task.sleep(for: .milliseconds(50))
                guard !Task.isCancelled && !box.stopped, let self else { break }
                if Date().timeIntervalSince(self.lastUserInput) <= 5 {
                    self.pollCursor(box)
                }
            }
        }
        defer {
            clipTask.cancel()
            cursorTask.cancel()
        }
        var errors = 0
        var burst = Date.distantPast
        var lastPacket = ""
        var lastObserverRefresh = Date.distantPast
        var skipSceneEnum = false
        waker.start()
        while !box.stopped {
            if skipSceneEnum {
                skipSceneEnum = false
                await reconcileFpsOnly()
            } else {
                do {
                    let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
                    errors = 0
                    scene.update(content.windows)
                    if Date().timeIntervalSince(lastObserverRefresh) >= 5.0 {
                        lastObserverRefresh = Date()
                        let visiblePids = Set(scene.nodes.values.map(\.pid))
                        waker.refreshObservers(extraPids: visiblePids)
                    }
                    let display = CGDisplayBounds(CGMainDisplayID())
                    var packet = "S \(Int(display.width)) \(Int(display.height))\nW " +
                        scene.order.compactMap { scene.nodes[$0]?.description }.joined(separator: ";")
                    if version >= 2 { packet += "\nP \(scene.keyFocus)" }
                    await reconcile(box, scenePacket: packet, previous: &previous)
                    pollClipboard(box)
                } catch {
                    errors += 1
                    log.error("Window enumeration: \(error.localizedDescription, privacy: .public)")
                    if errors >= 3 {
                        box.report("Window enumeration failed: \(error.localizedDescription)")
                        break
                    }
                }
                // After a scene change, look again soon: a window can be reported before
                // WindowServer lists it on screen.
                if previous != lastPacket {
                    burst = Date(timeIntervalSinceNow: 1.5)
                    noteUserActivity()
                }
                lastPacket = previous
            }
            let menuOpen = active.keys.contains { scene.nodes[$0]?.kind == .menu }
            let recentInput = Date().timeIntervalSince(lastUserInput) < 5.0
            let waitMs = burst > Date() ? 80 : (menuOpen ? 160 : (recentInput ? 300 : (isIdleThrottled ? 3000 : 1500)))
            let wake = await waker.wait(waitMs)
            if wake == .scene {
                burst = Date(timeIntervalSinceNow: 1.5)
            } else if wake == .fps {
                skipSceneEnum = true
            }
        }
        clipTask.cancel()
        cursorTask.cancel()
        waker.stop()
        _ = guestInput.releaseAll()
        isIdleThrottled = false
        box.finish(drainNotice: true)
        let tearingDown = active.values.map { StreamBox(stream: $0.stream, output: $0.output) }
        active.removeAll()
        failed.removeAll()
        for item in tearingDown {
            try? item.stream.removeStreamOutput(item.output, type: .screen)
        }
        // Release mailbox immediately so a reconnecting client connects in <10ms instead of
        // waiting 5-20s behind replayd stopCapture() teardown.
        mailbox = nil
        if !tearingDown.isEmpty {
            Task.detached {
                await withTaskGroup(of: Void.self) { group in
                    for item in tearingDown {
                        group.addTask { try? await item.stream.stopCapture() }
                    }
                }
            }
        }
    }

    private func reconcile(_ box: VideoMailbox, scenePacket: String, previous: inout String) async {
        var starting: [(CGWindowID, UUID, StreamBox, FilterBox, ConfigBox)] = []
        var startingPopups: [(CGWindowID, UUID, StreamBox, FilterBox, ConfigBox, OnceCallback)] = []
        var stopping: [StreamBox] = []
        var resizing: [(CGWindowID, UUID, StreamBox, ConfigBox, Bool)] = []
        let menuOpen = scene.nodes.values.contains { $0.kind == .menu }
        let idleThrottled = !menuOpen && Date().timeIntervalSince(lastActivity) >= 3.0
        var throttledDown = false
        for (id, value) in active {
            guard let node = scene.nodes[id] else {
                active.removeValue(forKey: id)
                stopping.append(StreamBox(stream: value.stream, output: value.output))
                continue
            }
            let size = node.bounds.size
            let currentScale = CGFloat(SCContentFilter(desktopIndependentWindow: node.source).pointPixelScale)
            // A window being resized keeps its stream: restarting it for every new size would
            // deliver no frames at all while an edge is dragged.
            let wantFps = targetFps(for: id, currentFps: value.fps, idle: idleThrottled)
            let sizeChanged = size != value.dimensions || currentScale != value.pointPixelScale
            let allowFpsOnlyUpdate = Date() >= resizePendingUntil
            if sizeChanged || (wantFps != value.fps && allowFpsOnlyUpdate) {
                if idleThrottled && wantFps < value.fps {
                    throttledDown = true
                }
                active[id]?.dimensions = size
                active[id]?.fps = wantFps
                active[id]?.pointPixelScale = currentScale
                let config = Self.configuration(size: size, pointPixelScale: currentScale, fps: wantFps)
                resizing.append((id, value.token, StreamBox(stream: value.stream, output: value.output), ConfigBox(config: config), sizeChanged))
            }
        }
        failed = failed.filter { scene.nodes[$0.key] != nil }
        let now = Date()
        for id in scene.order {
            guard active[id] == nil, let node = scene.nodes[id] else { continue }
            if let fail = failed[id] {
                if node.kind != .document && fail.count >= 3 { continue }
                if fail.retryAfter > now { continue }
            }
            let filter = SCContentFilter(desktopIndependentWindow: node.source)
            let size = node.bounds.size
            let pointPixelScale = CGFloat(filter.pointPixelScale)
            let wantFps = targetFps(for: id, idle: idleThrottled)
            let config = Self.configuration(size: size, pointPixelScale: pointPixelScale, fps: wantFps)
            let token = UUID()
            let startClock = ContinuousClock.now
            let isPopup = (node.kind != .document)
            let onceFirst: OnceCallback? = isPopup ? OnceCallback { [log = self.log] source in
                let ms = (ContinuousClock.now - startClock).components
                let totalMs = Double(ms.seconds) * 1000.0 + Double(ms.attoseconds) / 1e15
                log.info("popup_to_frame0_ms wid=\(id) source=\(source, privacy: .public) ms=\(String(format: "%.1f", totalMs), privacy: .public)")
            } : nil
            let onStreamFirst: (@Sendable () -> Void)? = onceFirst.map { cb in
                { @Sendable in cb.fire("stream") }
            }

            let output = WindowOutput(id: id, token: token, mailbox: box, onFirstFrame: onStreamFirst) { [weak self] id, token, isActive, error in
                guard isActive else { return }
                Task { @MainActor in self?.streamFailed(id, token: token, error: error) }
            }
            let stream = SCStream(filter: filter, configuration: config, delegate: output)
            do {
                try stream.addStreamOutput(output, type: .screen, sampleHandlerQueue: samples)
                let value = Active(stream: stream, dimensions: size, pointPixelScale: pointPixelScale,
                                   fps: wantFps, token: token, output: output)
                active[id] = value
                let item = StreamBox(stream: stream, output: output)
                if let onceFirst {
                    let seedCfg = Self.screenshotConfiguration(size: size, pointPixelScale: pointPixelScale)
                    startingPopups.append((id, token, item, FilterBox(filter: filter), ConfigBox(config: seedCfg), onceFirst))
                } else {
                    starting.append((id, token, item, FilterBox(filter: filter), ConfigBox(config: config)))
                }
            } catch {
                let count = recordFailure(for: id)
                if scene.onScreen(id) && (node.kind == .document || count <= 3) {
                    box.report("Window \(id) capture failed: \(error.localizedDescription)")
                    log.error("Window \(id): \(error.localizedDescription, privacy: .public)")
                }
            }
        }
        if scenePacket != previous || !starting.isEmpty || !startingPopups.isEmpty || !stopping.isEmpty {
            previous = scenePacket
            box.update(scenePacket, allowed: active.mapValues(\.token))
        }
        // Tear down closed streams asynchronously so stopping an old window/menu never delays
        // starting a newly opened submenu, popover, or dialog.
        if !stopping.isEmpty {
            for item in stopping {
                try? item.stream.removeStreamOutput(item.output, type: .screen)
            }
            let toStop = stopping
            Task.detached {
                await withTaskGroup(of: Void.self) { group in
                    for item in toStop {
                        group.addTask { try? await item.stream.stopCapture() }
                    }
                }
            }
        }

        if throttledDown {
            lastThrottleDown = Date()
            idlePixelTimes.removeAll(keepingCapacity: true)
        }
        isIdleThrottled = idleThrottled

        if !resizing.isEmpty {
            let resizeFailures = await withTaskGroup(of: (CGWindowID, UUID, StreamBox)?.self) { group in
                for (id, token, item, cfg, _) in resizing {
                    group.addTask {
                        do {
                            try await item.stream.updateConfiguration(cfg.config)
                            return nil
                        } catch {
                            try? item.stream.removeStreamOutput(item.output, type: .screen)
                            try? await item.stream.stopCapture()
                            return (id, token, item)
                        }
                    }
                }
                var failedItems: [(CGWindowID, UUID, StreamBox)] = []
                for await result in group {
                    if let result { failedItems.append(result) }
                }
                return failedItems
            }
            if throttledDown {
                lastThrottleDown = Date()
            }
            for (id, token, _) in resizeFailures {
                guard active[id]?.token == token else { continue }
                active.removeValue(forKey: id)
                waker.kick()
            }
        }
        // Seed-First Async Popup Pipeline: capture & push Frame 0 via SCScreenshotManager FIRST
        // with ZERO replayd contention from SCStream.startCapture(), then start SCStream
        // asynchronously in the background for subsequent live hover/typing repaints.
        for (id, token, item, filter, seedCfg, onceFirst) in startingPopups {
            let log = self.log
            Task.detached(priority: .userInitiated) { [weak self] in
                let seeded = await Self.seedFrame(
                    id: id, token: token, output: item.output, expectedStreamFrames: 0,
                    filter: filter, config: seedCfg,
                    mailbox: box, log: log, onFirstFrame: { onceFirst.fire("seed") }
                )
                guard !box.stopped else { return }
                let stillActive = await MainActor.run { [weak self] in
                    self?.active[id]?.token == token
                }
                guard stillActive else {
                    item.output.park()
                    try? item.stream.removeStreamOutput(item.output, type: .screen)
                    return
                }
                do {
                    try await item.stream.startCapture()
                    await MainActor.run { [weak self] in
                        guard let self, self.active[id]?.token == token else {
                            item.output.park()
                            try? item.stream.removeStreamOutput(item.output, type: .screen)
                            Task.detached { try? await item.stream.stopCapture() }
                            return
                        }
                        self.failed.removeValue(forKey: id)
                        if !seeded {
                            self.scheduleSeed(id: id, token: token, delayMs: 150, maxStreamFrames: 0)
                        }
                    }
                } catch {
                    await MainActor.run { [weak self] in
                        self?.streamFailed(id, token: token, error: error)
                    }
                }
            }
        }

        if !starting.isEmpty {
            let startResults = await withTaskGroup(of: (CGWindowID, UUID, (any Error)?).self) { group in
                for (id, token, item, _, _) in starting {
                    group.addTask {
                        do {
                            try await item.stream.startCapture()
                            return (id, token, nil)
                        } catch {
                            return (id, token, error)
                        }
                    }
                }
                var results: [(CGWindowID, UUID, (any Error)?)] = []
                for await result in group { results.append(result) }
                return results
            }
            for (id, token, error) in startResults {
                if let error {
                    streamFailed(id, token: token, error: error)
                } else if active[id]?.token == token {
                    failed.removeValue(forKey: id)
                    // If SCStream has not delivered a frame within 200ms (e.g. a static menu,
                    // nested submenu, or toolbar popover that finished painting before startCapture),
                    // seed one frame via SCScreenshotManager without contending with startCapture().
                    // Document windows seed after startCapture(); non-document popups already
                    // seeded via the Seed-First pipeline before starting their streams.
                    if scene.nodes[id]?.kind == .document {
                        scheduleSeed(id: id, token: token, delayMs: 200, maxStreamFrames: 0)
                        scheduleSeed(id: id, token: token, delayMs: 650, maxStreamFrames: 1, skipIfHasFrame: false)
                    }
                }
            }
        }
    }

    // Fast FPS-only reconfiguration on idle->active wake without running SCShareableContent XPC.
    private func reconcileFpsOnly() async {
        guard Date() >= resizePendingUntil else { return }
        let menuOpen = scene.nodes.values.contains { $0.kind == .menu }
        let idleThrottled = !menuOpen && Date().timeIntervalSince(lastActivity) >= 3.0
        var updating: [(CGWindowID, UUID, StreamBox, ConfigBox)] = []
        var throttledDown = false
        for (id, value) in active {
            let wantFps = targetFps(for: id, currentFps: value.fps, idle: idleThrottled)
            if wantFps != value.fps {
                if idleThrottled && wantFps < value.fps { throttledDown = true }
                active[id]?.fps = wantFps
                let config = Self.configuration(size: value.dimensions, pointPixelScale: value.pointPixelScale, fps: wantFps)
                updating.append((id, value.token, StreamBox(stream: value.stream, output: value.output), ConfigBox(config: config)))
            }
        }
        if throttledDown {
            lastThrottleDown = Date()
            idlePixelTimes.removeAll(keepingCapacity: true)
        }
        isIdleThrottled = idleThrottled
        guard !updating.isEmpty else { return }
        let failures = await withTaskGroup(of: (CGWindowID, UUID)?.self) { group in
            for (id, token, item, cfg) in updating {
                group.addTask {
                    do {
                        try await item.stream.updateConfiguration(cfg.config)
                        return nil
                    } catch {
                        try? item.stream.removeStreamOutput(item.output, type: .screen)
                        try? await item.stream.stopCapture()
                        return (id, token)
                    }
                }
            }
            var failedItems: [(CGWindowID, UUID)] = []
            for await result in group {
                if let result { failedItems.append(result) }
            }
            return failedItems
        }
        if throttledDown { lastThrottleDown = Date() }
        for (id, token) in failures {
            guard active[id]?.token == token else { continue }
            active.removeValue(forKey: id)
            waker.kick(scene: true)
        }
    }

    private func streamFailed(_ id: CGWindowID, token: UUID, error: any Error) {
        guard let activeValue = active[id], activeValue.token == token else { return }
        active.removeValue(forKey: id)
        try? activeValue.stream.removeStreamOutput(activeValue.output, type: .screen)
        // ScreenCaptureKit may stop or fail to start when the app closes a window.
        // Suppress logging/reporting whenever the window is no longer on screen.
        guard scene.onScreen(id) else {
            waker.kick()
            return
        }
        let count = recordFailure(for: id)
        let isDoc = scene.nodes[id]?.kind == .document
        if isDoc || count <= 3 {
            let reason = error.localizedDescription
            mailbox?.report("Window \(id) capture stopped: \(reason)")
            log.error("Window \(id): \(reason, privacy: .public)")
        }
        waker.kick()
    }
}

_ = NSApplication.shared
if CommandLine.arguments.contains("--request") {
    if !CGPreflightScreenCaptureAccess() { _ = CGRequestScreenCaptureAccess() }
    let prompt = ["AXTrustedCheckOptionPrompt": true]
    _ = AXIsProcessTrustedWithOptions(prompt as CFDictionary)
}

let service = CaptureService()
let directory = NSHomeDirectory() + "/Library/Caches/LSM/capture"
do {
    try FileManager.default.createDirectory(atPath: directory, withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    let lockFd = open(directory + "/lock", O_CREAT | O_RDWR, 0o600)
    if lockFd >= 0 && flock(lockFd, LOCK_EX | LOCK_NB) != 0 {
        Logger(subsystem: "org.lsm.capture", category: "startup").info("Another LSMCapture instance is already running; exiting.")
        close(lockFd)
        exit(0)
    }
    let server = try listenSocket(directory + "/socket")
    DispatchQueue.global().async {
        while true {
            let fd = accept(server, nil, nil)
            if fd < 0 {
                if errno == EINTR { continue }
                break
            }
            let peer = Connection(fd)
            DispatchQueue.global().async {
                peer.receiveTimeout(5)
                service.accept(peer)
            }
        }
    }
    if let vsock = listenVsock() {
        if let token = writeToken(directory + "/token") {
            DispatchQueue.global().async {
                defer { close(vsock) }
                while true {
                    let fd = accept(vsock, nil, nil)
                    if fd < 0 {
                        if errno == EINTR { continue }
                        break
                    }
                    let peer = Connection(fd)
                    DispatchQueue.global().async {
                        peer.receiveTimeout(5)
                        guard peer.line() == "AUTH " + token else { return }
                        service.accept(peer)
                    }
                }
            }
        } else {
            close(vsock)
        }
    }
    NSApplication.shared.run()
} catch {
    Logger(subsystem: "org.lsm.capture", category: "startup").error("\(error.localizedDescription, privacy: .public)")
    exit(1)
}
