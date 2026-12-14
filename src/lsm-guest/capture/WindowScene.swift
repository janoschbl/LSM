import AppKit
import ApplicationServices
import Darwin
import OSLog
import ScreenCaptureKit

enum WindowKind: String {
    case document = "window"
    case dialog, menu, suggestion, tooltip, overlay
}

struct WindowNode {
    let source: SCWindow
    let pid: pid_t
    let bounds: CGRect
    let kind: WindowKind
    var parent: CGWindowID
    let modal: Bool
    // Close, minimize and zoom buttons, relative to the window. While a window is captured,
    // Tahoe draws a sharing badge over them, so Linux draws its own in their place.
    var buttons: [(rect: CGRect, enabled: Bool)] = []

    var id: CGWindowID { source.windowID }

    var description: String {
        let app = source.owningApplication
        let fields = [String(id), String(pid), String(source.windowLayer),
                      String(Int(bounds.minX.rounded())), String(Int(bounds.minY.rounded())),
                      String(Int(bounds.width.rounded())), String(Int(bounds.height.rounded())),
                      Self.clean(app?.applicationName), Self.clean(app?.bundleIdentifier), "0",
                      String(parent), kind.rawValue, modal ? "1" : "0", Self.clean(source.title),
                      buttons.map { b in
                          [b.rect.minX, b.rect.minY, b.rect.width, b.rect.height]
                              .map { String(Int($0.rounded())) }.joined(separator: ",") + (b.enabled ? ",1" : ",0")
                      }.joined(separator: "/")]
        return fields.joined(separator: "|")
    }

    private static func clean(_ s: String?) -> String {
        (s ?? "").components(separatedBy: CharacterSet(charactersIn: "|;").union(.newlines)).joined(separator: " ")
    }
}

private enum AXFetch {
    case value(CFTypeRef)
    case missing
    case timedOut
}

private func fetchAttribute(_ element: AXUIElement, _ name: String) -> AXFetch {
    var value: CFTypeRef?
    let err = AXUIElementCopyAttributeValue(element, name as CFString, &value)
    if err == .success, let value { return .value(value) }
    if err == .cannotComplete { return .timedOut }
    return .missing
}

private func attribute(_ element: AXUIElement, _ name: String) -> CFTypeRef? {
    if case .value(let value) = fetchAttribute(element, name) { return value }
    return nil
}

private func element(_ value: CFTypeRef?) -> AXUIElement? {
    guard let value, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
    return unsafeDowncast(value, to: AXUIElement.self)
}

private struct AXWindow {
    let element: AXUIElement
    let pid: pid_t
    let role: String
    let subrole: String
    let panel: Bool
    let modal: Bool
    let parent: CGWindowID
    let title: String
    let closable: Bool

    var dialog: Bool { panel || modal || role == "AXSheet" || ["AXDialog", "AXSystemDialog"].contains(subrole) }
    // Completion lists, HUDs, and titlebar overlays report as dialogs with no
    // close button. Unlike real dialogs, they never take focus from their owner.
    var auxiliary: Bool { !panel && !modal && role != "AXSheet" && !closable }
}

private struct ButtonCacheEntry {
    let size: CGSize
    let buttons: [(rect: CGRect, enabled: Bool)]
}

private struct MenuKey: Hashable {
    let pid: pid_t
    let layer: Int
}

@MainActor
final class WindowScene {
    // AX does not publish a WindowServer ID attribute. Resolve the optional
    // bridge at runtime. If it vanishes, never guess which window gets input.
    private typealias WindowIDFunction = @convention(c) (AXUIElement, UnsafeMutablePointer<CGWindowID>) -> AXError
    private let windowID: WindowIDFunction? = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "_AXUIElementGetWindow")
        .map { unsafeBitCast($0, to: WindowIDFunction.self) }
    private let system: AXUIElement = {
        let element = AXUIElementCreateSystemWide()
        // The helper uses this timeout for observers and window elements returned by AX,
        // too. 0.12s prevents multi-second MainActor stalls when Chromium/Electron opens modals.
        AXUIElementSetMessagingTimeout(element, 0.12)
        return element
    }()
    private var appPolicyCache: [pid_t: NSApplication.ActivationPolicy] = [:]
    private var childrenScannedFor: [pid_t: Set<CGWindowID>] = [:]
    private var axByID: [CGWindowID: AXWindow] = [:]
    private var inWindow: [CGWindowID: CGWindowID] = [:]
    private var lastDocument: [pid_t: CGWindowID] = [:]
    private var lastFocused: [pid_t: CGWindowID] = [:]
    private var lastMain: [pid_t: CGWindowID] = [:]
    private var everReportedWindows = Set<pid_t>()
    private var buttonCache: [CGWindowID: ButtonCacheEntry] = [:]
    private(set) var order: [CGWindowID] = []
    private(set) var nodes: [CGWindowID: WindowNode] = [:]
    // The window that gets keyboard input: the front app's focused window, an overlay's
    // document in its place. Linux checks keys and pointer moves against it without asking.
    private(set) var keyFocus: CGWindowID = 0
    private var skipped = Set<CGWindowID>()
    private var frames: [CGWindowID: CGRect] = [:]
    private let log = Logger(subsystem: "org.lsm.capture", category: "scene")

    var canIdentifyWindows: Bool { windowID != nil }

    private func idWithTimeout(_ ax: AXUIElement?) -> (CGWindowID, Bool) {
        guard let ax, let windowID else { return (0, false) }
        var result: CGWindowID = 0
        let err = windowID(ax, &result)
        if err == .success { return (result, false) }
        return (0, err == .cannotComplete)
    }

    private func id(_ ax: AXUIElement?) -> CGWindowID {
        idWithTimeout(ax).0
    }

    private func appElement(_ pid: pid_t) -> AXUIElement {
        AXUIElementCreateApplication(pid)
    }

    @discardableResult
    private func record(_ ax: AXUIElement, pid: pid_t, knownWID: CGWindowID? = nil, under container: CGWindowID = 0, depth: Int = 0, scanChildren: Bool = true) -> Bool {
        var timedOut = false
        let wid: CGWindowID
        if let knownWID {
            wid = knownWID
        } else {
            let (resolved, idTimedOut) = idWithTimeout(ax)
            wid = resolved
            if idTimedOut { timedOut = true }
        }
        let role: String
        switch fetchAttribute(ax, kAXRoleAttribute) {
        case .value(let v): role = v as? String ?? ""
        case .timedOut: role = ""; timedOut = true
        case .missing: role = ""
        }
        if timedOut && (wid == 0 || role.isEmpty) { return true }
        let subrole = attribute(ax, kAXSubroleAttribute) as? String ?? ""
        let identifier = attribute(ax, kAXIdentifierAttribute) as? String ?? ""
        let modal = attribute(ax, kAXModalAttribute) as? Bool ?? false
        let attrParent = id(element(attribute(ax, kAXParentAttribute)))
        let resolvedParent = container != 0 ? container : attrParent
        let panel = ["open-panel", "save-panel"].contains(identifier)
        if wid != 0, container == 0 || (wid != container && ["AXSheet", "AXWindow", "AXMenu", "AXPopover"].contains(role)) {
            let existingParent = axByID[wid]?.parent ?? 0
            let finalParent = (resolvedParent != 0 && resolvedParent != wid) ? resolvedParent :
                (existingParent != 0 && existingParent != wid ? existingParent : 0)
            axByID[wid] = AXWindow(element: ax, pid: pid, role: role, subrole: subrole, panel: panel,
                                   modal: modal, parent: finalParent,
                                   title: attribute(ax, kAXTitleAttribute) as? String ?? "",
                                   closable: element(attribute(ax, kAXCloseButtonAttribute)) != nil)
        } else if wid != 0, wid != container {
            // An out-of-process view inside an open/save panel belongs to its panel.
            inWindow[wid] = container
        }
        guard depth < 2, wid != 0 else { return timedOut }
        let sheets = attribute(ax, "AXSheets") as? [AXUIElement] ?? []
        let children = (depth == 0 && (scanChildren || panel))
            ? (attribute(ax, kAXChildrenAttribute) as? [AXUIElement] ?? []) : []
        for child in children + sheets {
            let (cid, childTimedOut) = idWithTimeout(child)
            if childTimedOut { timedOut = true }
            if cid != 0 && cid != wid {
                if record(child, pid: pid, knownWID: cid, under: wid, depth: depth + 1, scanChildren: scanChildren) { timedOut = true }
            }
        }
        return timedOut
    }

    private func activationPolicy(for pid: pid_t) -> NSApplication.ActivationPolicy? {
        if let cached = appPolicyCache[pid] { return cached }
        guard let running = NSRunningApplication(processIdentifier: pid) else { return nil }
        let policy = running.activationPolicy
        appPolicyCache[pid] = policy
        return policy
    }

    private func candidate(_ w: SCWindow) -> Bool {
        guard w.isOnScreen, let app = w.owningApplication, app.processID != getpid(),
              let policy = activationPolicy(for: app.processID),
              w.frame.width >= 8, w.frame.height >= 8 else { return false }
        // Background agents only show normal-level windows when they ask the
        // user something (permission warnings, installers, password prompts).
        guard policy == .regular ||
              (w.windowLayer >= 0 && w.windowLayer <= Int(CGWindowLevelForKey(.modalPanelWindow))) else { return false }
        let bundle = app.bundleIdentifier.lowercased()
        let blocked = ["com.apple.notificationcenterui", "com.apple.notificationcenter",
                       "com.apple.usernotificationcenter", "com.apple.controlcenter",
                       "com.apple.dock", "com.apple.systemuiserver", "com.apple.wallpaper.agent",
                       "com.apple.windowmanager", "com.apple.tips"]
        return !blocked.contains(bundle)
    }

    /// The frontmost window among `docs` that contains the top-left corner of `frame`.
    private func container(of frame: CGRect, in docs: [CGWindowID], ids: [CGWindowID]) -> CGWindowID? {
        let corner = CGPoint(x: frame.minX + 1, y: frame.minY + 1)
        return ids.reversed().first { wid in docs.contains(wid) && frames[wid]?.contains(corner) == true }
    }

    /// True when `frame` is a tiny unclosable titlebar/traffic-light overlay sitting in a parent document's top strip.
    private func titlebarOverlayParent(for w: SCWindow, ax: AXWindow?, in docs: [CGWindowID]) -> CGWindowID? {
        guard w.windowLayer == 0,
              w.frame.width <= 100, w.frame.height <= 40,
              ax?.closable != true, ax?.modal != true, ax?.panel != true,
              ax?.role != "AXSheet", ax?.role != "AXMenu",
              ax?.role != "AXHelpTag", ax?.role != "AXTooltip" else { return nil }
        for docID in docs where docID != w.windowID {
            guard let df = frames[docID] else { continue }
            if let cached = buttonCache[docID], !cached.buttons.isEmpty {
                let buttonUnion = cached.buttons.reduce(CGRect.null) { acc, b in
                    acc.union(b.rect.offsetBy(dx: df.minX, dy: df.minY))
                }
                if !buttonUnion.isNull && buttonUnion.insetBy(dx: -16, dy: -12).intersects(w.frame) {
                    return docID
                }
            }
            let topStrip = CGRect(x: df.minX - 4, y: df.minY - 4, width: df.width + 8, height: min(df.height, 68))
            if topStrip.intersects(w.frame) && df.insetBy(dx: -4, dy: -4).contains(w.frame) {
                return docID
            }
        }
        return nil
    }

    func update(_ windows: [SCWindow]) {
        let candidates = windows.filter(candidate)
        let candidateIDs = Set(candidates.map(\.windowID))
        frames = Dictionary(candidates.map { ($0.windowID, $0.frame) }, uniquingKeysWith: { a, _ in a })
        let pids = Set(candidates.compactMap { $0.owningApplication?.processID })
        var candidateIDsByPid: [pid_t: Set<CGWindowID>] = [:]
        for w in candidates {
            if let pid = w.owningApplication?.processID {
                candidateIDsByPid[pid, default: []].insert(w.windowID)
            }
        }
        // Prune exited PIDs via kill(pid, 0) instead of NSWorkspace.runningApplications XPC spam.
        everReportedWindows = everReportedWindows.filter { pid in pids.contains(pid) || kill(pid, 0) == 0 }
        appPolicyCache = appPolicyCache.filter { pid, _ in pids.contains(pid) || kill(pid, 0) == 0 }
        for pid in Array(childrenScannedFor.keys) {
            if let current = candidateIDsByPid[pid] {
                childrenScannedFor[pid]?.formIntersection(current)
            } else {
                childrenScannedFor.removeValue(forKey: pid)
            }
        }
        buttonCache = buttonCache.filter { candidateIDs.contains($0.key) }
        let previousAxByID = axByID
        axByID.removeAll(keepingCapacity: true)
        inWindow.removeAll(keepingCapacity: true)
        lastDocument = lastDocument.filter { pids.contains($0.key) }
        lastFocused = lastFocused.filter { pids.contains($0.key) }
        lastMain = lastMain.filter { pids.contains($0.key) }
        let stack = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], 0) as? [[String: Any]] ?? []
        let ids = stack.reversed().compactMap { $0[kCGWindowNumber as String] as? CGWindowID }
        var alphaByID: [CGWindowID: Double] = [:]
        for item in stack {
            if let wid = item[kCGWindowNumber as String] as? CGWindowID {
                alphaByID[wid] = item[kCGWindowAlpha as String] as? Double ?? 1.0
            }
        }
        var focused: [pid_t: CGWindowID] = [:]
        var main: [pid_t: CGWindowID] = [:]
        var reportedWindows = Set<pid_t>()
        for pid in pids {
            let app = appElement(pid)
            var timedOut = false
            switch fetchAttribute(app, kAXWindowsAttribute) {
            case .value(let raw):
                if let axWindows = raw as? [AXUIElement], !axWindows.isEmpty {
                    reportedWindows.insert(pid)
                    everReportedWindows.insert(pid)
                    for win in axWindows {
                        if record(win, pid: pid, scanChildren: false) { timedOut = true }
                    }
                    // Only walk kAXChildrenAttribute ONCE when this app gains a brand-new
                    // layer-0 non-titlebar SCWindow that top-level AXWindows/AXSheets did not
                    // already identify (never re-scan on every 40ms poll for AX-less popups/badges).
                    let pidCandidates = candidateIDsByPid[pid] ?? []
                    let alreadyScanned = childrenScannedFor[pid] ?? []
                    let needsChildScan = candidates.contains { w in
                        guard w.owningApplication?.processID == pid else { return false }
                        let wid = w.windowID
                        guard axByID[wid] == nil, inWindow[wid] == nil, !alreadyScanned.contains(wid) else { return false }
                        if w.windowLayer >= Int(CGWindowLevelForKey(.popUpMenuWindow)) { return false }
                        if w.windowLayer == 0 && w.frame.width <= 100 && w.frame.height <= 40 { return false }
                        return true
                    }
                    if needsChildScan && !timedOut {
                        for win in axWindows {
                            if record(win, pid: pid, scanChildren: true) { timedOut = true }
                        }
                        if !timedOut {
                            childrenScannedFor[pid, default: []].formUnion(pidCandidates)
                        }
                    }
                }
            case .timedOut:
                timedOut = true
            case .missing:
                break
            }
            if timedOut {
                var restored = false
                for (wid, prev) in previousAxByID where prev.pid == pid && candidateIDs.contains(wid) && axByID[wid] == nil {
                    axByID[wid] = prev
                    restored = true
                }
                if restored || everReportedWindows.contains(pid) {
                    reportedWindows.insert(pid)
                }
            }
            switch fetchAttribute(app, kAXFocusedWindowAttribute) {
            case .value(let raw):
                let (fid, idTimedOut) = idWithTimeout(element(raw))
                if idTimedOut, let prev = lastFocused[pid], candidateIDs.contains(prev) {
                    focused[pid] = prev
                } else {
                    focused[pid] = fid
                    lastFocused[pid] = fid
                }
            case .timedOut:
                if let prev = lastFocused[pid], candidateIDs.contains(prev) {
                    focused[pid] = prev
                } else {
                    focused[pid] = 0
                }
            case .missing:
                focused[pid] = 0
                lastFocused[pid] = 0
            }
            switch fetchAttribute(app, kAXMainWindowAttribute) {
            case .value(let raw):
                let (mid, idTimedOut) = idWithTimeout(element(raw))
                if idTimedOut, let prev = lastMain[pid], candidateIDs.contains(prev) {
                    main[pid] = prev
                } else {
                    main[pid] = mid
                    lastMain[pid] = mid
                }
            case .timedOut:
                if let prev = lastMain[pid], candidateIDs.contains(prev) {
                    main[pid] = prev
                } else {
                    main[pid] = 0
                }
            case .missing:
                main[pid] = 0
                lastMain[pid] = 0
            }
        }
        let documentCandidates = candidates.filter { w in
            guard w.windowLayer == 0, inWindow[w.windowID] == nil else { return false }
            let pid = w.owningApplication?.processID ?? 0
            if let former = nodes[w.windowID], former.pid == pid {
                if former.kind == .document {
                    if let ax = axByID[w.windowID], ax.dialog { return false }
                    return true
                }
                return false
            }
            if let ax = axByID[w.windowID] { return ax.role == "AXWindow" && !ax.dialog }
            // Some apps have no AX windows. An unnamed auxiliary surface is
            // ambiguous, so only use a named layer-zero surface in that case,
            // and never for an app that has ever reported AX windows.
            return !(w.title ?? "").isEmpty && !reportedWindows.contains(pid) && !everReportedWindows.contains(pid)
        }
        func unknownAuxiliary(_ id: CGWindowID) -> Bool {
            guard let ax = axByID[id] else { return false }
            return ax.subrole == "AXUnknown" && !ax.closable
        }
        let modalLayer = Int(CGWindowLevelForKey(.modalPanelWindow))
        var overlays: [CGWindowID: CGWindowID] = [:]
        var auxPopups: [CGWindowID: CGWindowID] = [:]
        for w in candidates where unknownAuxiliary(w.windowID) {
            // Chess exposes the board as an untitled AXUnknown window that fills
            // the content area. Keep it with its document rather than opening a tile.
            // Chromium/Electron custom menus, Find bars, Print modals, Downloads,
            // Extensions, and profile popups also appear as unclosable AXUnknown windows
            // (titled or untitled) across 0...modalPanelWindow above a real document:
            // anchor them to their document so Wayland/Hyprland places them in-place
            // instead of spawning detached floating top-level windows.
            guard let index = ids.firstIndex(of: w.windowID) else { continue }
            let possible = documentCandidates.filter {
                $0.owningApplication?.processID == w.owningApplication?.processID && !unknownAuxiliary($0.windowID)
            }.map(\.windowID)
            let isUntitled = axByID[w.windowID]?.title.isEmpty == true
            if isUntitled, let cover = ids[..<index].reversed().first(where: { id in
                guard possible.contains(id), let frame = frames[id] else { return false }
                return frame.contains(w.frame) && abs(frame.minX - w.frame.minX) <= 1 &&
                    abs(frame.maxX - w.frame.maxX) <= 1 && abs(frame.maxY - w.frame.maxY) <= 1
            }) {
                overlays[w.windowID] = cover
            } else if (0...modalLayer).contains(w.windowLayer),
                      let owner = container(of: w.frame, in: possible, ids: ids)
                          ?? ids[..<index].reversed().first(where: { possible.contains($0) })
                          ?? possible.first {
                auxPopups[w.windowID] = owner
            }
        }
        let documents = documentCandidates.filter { overlays[$0.windowID] == nil && auxPopups[$0.windowID] == nil }
        let frontPID = NSWorkspace.shared.frontmostApplication?.processIdentifier
        var next: [CGWindowID: WindowNode] = [:]
        for w in candidates {
            let wid = w.windowID
            guard let pid = w.owningApplication?.processID, inWindow[wid] == nil else { continue }
            let ax = axByID[wid]
            let docs = documents.filter { $0.owningApplication?.processID == pid }.map(\.windowID)
            if let focus = focused[pid], docs.contains(focus) { lastDocument[pid] = focus }
            let doc = [main[pid], lastDocument[pid], docs.count == 1 ? docs.first : nil]
                .compactMap { $0 }.first { docs.contains($0) } ?? 0
            // Suppress tiny unclosable titlebar/traffic-light overlays (e.g. 66x20)
            // instead of spinning up SCStreams or mapping them as suggestions.
            if !docs.contains(wid), let titlebarOwner = titlebarOverlayParent(for: w, ax: ax, in: docs) {
                inWindow[wid] = titlebarOwner
                continue
            }
            let role = ax?.role ?? ""
            let explicitParent = ax?.parent ?? 0
            let kind: WindowKind
            let parent: CGWindowID
            var modal = ax?.modal == true || role == "AXSheet" || ax?.panel == true
            let auxiliary = ax?.auxiliary == true && ax?.dialog == true &&
                (explicitParent != 0 && explicitParent != wid || doc != 0 && doc != wid)
            if let former = nodes[wid], former.pid == pid, former.kind != .document {
                // AppKit can stop reporting AX metadata before WindowServer stops
                // reporting a closing surface. Keep its known role until it disappears,
                // and never keep a dead former.parent if its parent already closed.
                kind = former.kind
                let liveFormerParent = (former.parent != 0 && former.parent != wid &&
                                        candidateIDs.contains(former.parent) && inWindow[former.parent] == nil)
                    ? former.parent : 0
                let liveExplicit = (explicitParent != 0 && explicitParent != wid && candidateIDs.contains(explicitParent))
                    ? explicitParent : 0
                let docFallback = (former.kind == .dialog || former.kind == .menu ||
                                   former.kind == .suggestion || former.kind == .tooltip) && doc != wid ? doc : 0
                parent = liveFormerParent != 0 ? liveFormerParent : (liveExplicit != 0 ? liveExplicit : docFallback)
                modal = former.modal || modal
            } else if auxiliary {
                // Shown as a popup anchored to its window, never a separate dialog.
                kind = .suggestion
                parent = explicitParent != 0 && explicitParent != wid ? explicitParent :
                    container(of: w.frame, in: docs, ids: ids) ?? doc
            } else if ax?.dialog == true {
                kind = .dialog
                parent = explicitParent != wid && (docs.contains(explicitParent) || axByID[explicitParent]?.dialog == true)
                    ? explicitParent : doc
            } else if let cover = overlays[wid] {
                kind = .overlay
                parent = cover
            } else if let owner = auxPopups[wid] {
                // Modal/sheet-like AXUnknown windows (e.g. Chromium Print) must render inline
                // as a modal dialog anchored to their owner; lighter popups (Find bar, Downloads,
                // Extensions, custom menus) anchor as .menu.
                let isPrintOrModal = ax?.modal == true || ax?.title == "Print"
                if isPrintOrModal {
                    kind = .dialog
                    parent = owner
                    modal = true
                } else {
                    kind = .menu
                    parent = owner
                }
            } else if ["AXScrollArea", "AXPopover", "AXMenu", "AXHelpTag", "AXTooltip"].contains(role),
                      let anchor = [explicitParent, container(of: w.frame, in: docs, ids: ids), doc]
                          .compactMap({ $0 }).first(where: { $0 != 0 && $0 != wid }) {
                kind = (role == "AXMenu" || role == "AXPopover") ? .menu :
                    ["AXHelpTag", "AXTooltip"].contains(role) ? .tooltip : .suggestion
                parent = anchor
            } else if w.windowLayer == Int(CGWindowLevelForKey(.popUpMenuWindow)),
                      (frontPID == pid || doc != 0),
                      let anchor = [focused[pid], doc].compactMap({ $0 }).first(where: { $0 != 0 && $0 != wid }) {
                // AppKit context menus are often absent from AXWindows.
                kind = .menu
                parent = anchor
            } else if docs.contains(wid) {
                kind = .document
                parent = 0
            } else if w.windowLayer == 0, ax == nil, everReportedWindows.contains(pid),
                      (alphaByID[wid] ?? 1.0) > 0,
                      w.frame.width >= 24, w.frame.height >= 24,
                      let widIdx = ids.firstIndex(of: wid),
                      let owner = { () -> CGWindowID? in
                          let below = Array(ids[..<widIdx])
                          let docsBelow = below.filter { docs.contains($0) }
                          guard !docsBelow.isEmpty else { return nil }
                          return container(of: w.frame, in: docsBelow, ids: below)
                              ?? docsBelow.reversed().first(where: { frames[$0]?.intersects(w.frame) == true })
                      }(),
                      let ownerFrame = frames[owner],
                      w.frame.width * w.frame.height < ownerFrame.width * ownerFrame.height {
                // Chromium/Electron toolbar popovers (Key/Vault, Extensions) can open as
                // layer-0 windows absent from AXWindows. Anchor them as menus to their document.
                kind = .menu
                parent = owner
            } else {
                if skipped.insert(wid).inserted {
                    log.info("skip \(wid) pid=\(pid) layer=\(w.windowLayer) role=\(role, privacy: .public) subrole=\(ax?.subrole ?? "-", privacy: .public)")
                }
                continue
            }
            var node = WindowNode(source: w, pid: pid, bounds: w.frame, kind: kind, parent: parent, modal: modal)
            if kind == .document, let ax = ax?.element { node.buttons = titleButtons(for: wid, window: ax, in: w.frame) }
            next[wid] = node
        }

        // A foreground app has one active native menu stack per non-zero window layer.
        // Some AppKit submenus have no AX window of their own; attach those to the menu
        // directly below them on the same layer. An explicit AX menu parent takes precedence.
        var menuBelow: [MenuKey: CGWindowID] = [:]
        for wid in ids {
            guard var node = next[wid], node.kind == .menu, node.source.windowLayer > 0 else { continue }
            let key = MenuKey(pid: node.pid, layer: node.source.windowLayer)
            let explicitParent = axByID[wid]?.parent ?? 0
            if node.parent == 0 || next[node.parent]?.kind != .menu,
               explicitParent == 0, let below = menuBelow[key] {
                node.parent = below
                next[wid] = node
            }
            menuBelow[key] = wid
        }

        // If a sheet or menu loses its parent, remove it too. Keep a standalone
        // dialog only when it had no identified parent in the first place.
        next = next.filter { _, node in
            var seen: Set<CGWindowID> = [node.id]
            var parent = node.parent
            while parent != 0 {
                guard seen.insert(parent).inserted, let p = next[parent], p.pid == node.pid else { return false }
                parent = p.parent
            }
            return true
        }
        for (wid, node) in next where nodes[wid] == nil {
            skipped.remove(wid)
            let ax = axByID[wid]
            log.info("map \(wid) pid=\(node.pid) layer=\(node.source.windowLayer) kind=\(node.kind.rawValue, privacy: .public) parent=\(node.parent) role=\(ax?.role ?? "-", privacy: .public) subrole=\(ax?.subrole ?? "-", privacy: .public) title=\(ax?.title ?? "-", privacy: .public) closable=\(ax?.closable ?? false) modal=\(node.modal)")
        }
        skipped.formIntersection(candidateIDs)
        nodes = next
        let front = frontPID.flatMap { focused[$0] } ?? 0
        keyFocus = next[front]?.kind == .overlay ? next[front]?.parent ?? 0 : (next[front] != nil ? front : 0)
        order = ids.filter { next[$0] != nil }
        order += next.keys.filter { !order.contains($0) }.sorted()
    }

    private func titleButtons(for wid: CGWindowID, window: AXUIElement, in frame: CGRect) -> [(rect: CGRect, enabled: Bool)] {
        if let cached = buttonCache[wid], cached.size == frame.size {
            return cached.buttons
        }
        var out: [(rect: CGRect, enabled: Bool)] = []
        var sawTimeout = false
        for name in [kAXCloseButtonAttribute, kAXMinimizeButtonAttribute, kAXZoomButtonAttribute] {
            let btnFetch = fetchAttribute(window, name)
            guard case .value(let rawBtn) = btnFetch, let button = element(rawBtn) else {
                if case .timedOut = btnFetch { sawTimeout = true }
                if !sawTimeout { buttonCache[wid] = ButtonCacheEntry(size: frame.size, buttons: []) }
                return []
            }
            let posFetch = fetchAttribute(button, kAXPositionAttribute)
            let sizeFetch = fetchAttribute(button, kAXSizeAttribute)
            guard case .value(let p) = posFetch, CFGetTypeID(p) == AXValueGetTypeID(),
                  case .value(let z) = sizeFetch, CFGetTypeID(z) == AXValueGetTypeID() else {
                if case .timedOut = posFetch { sawTimeout = true }
                if case .timedOut = sizeFetch { sawTimeout = true }
                if !sawTimeout { buttonCache[wid] = ButtonCacheEntry(size: frame.size, buttons: []) }
                return []
            }
            var origin = CGPoint.zero, size = CGSize.zero
            guard AXValueGetValue(unsafeDowncast(p, to: AXValue.self), .cgPoint, &origin),
                  AXValueGetValue(unsafeDowncast(z, to: AXValue.self), .cgSize, &size),
                  size.width > 0, size.height > 0 else { return [] }
            let rect = CGRect(x: origin.x - frame.minX, y: origin.y - frame.minY, width: size.width, height: size.height)
            guard frame.width > rect.maxX, frame.height > rect.maxY, rect.minX >= 0, rect.minY >= 0 else { return [] }
            out.append((rect, attribute(button, kAXEnabledAttribute) as? Bool ?? true))
        }
        buttonCache[wid] = ButtonCacheEntry(size: frame.size, buttons: out)
        return out
    }

    func focus(_ wid: CGWindowID) -> Bool {
        guard let node = nodes[wid], node.kind != .tooltip, !blocked(wid) else { return false }
        if keyboard(wid) { return true }
        if node.kind == .menu || node.kind == .suggestion { return false }
        guard let win = axByID[wid],
              let app = NSRunningApplication(processIdentifier: node.pid) else { return false }
        let axApp = appElement(node.pid)
        if !app.isActive || NSWorkspace.shared.frontmostApplication?.processIdentifier != node.pid {
            _ = app.activate(options: [])
            _ = AXUIElementSetAttributeValue(axApp, kAXFrontmostAttribute as CFString, kCFBooleanTrue)
        }
        _ = AXUIElementPerformAction(win.element, kAXRaiseAction as CFString)
        if id(element(attribute(axApp, kAXFocusedWindowAttribute))) != wid {
            _ = AXUIElementSetAttributeValue(axApp, kAXFocusedWindowAttribute as CFString, win.element)
            _ = AXUIElementSetAttributeValue(win.element, kAXMainAttribute as CFString, kCFBooleanTrue)
        }
        let ok = keyboard(wid)
        if ok {
            keyFocus = node.kind == .overlay ? node.parent : wid
        }
        return ok
    }

    func resize(_ wid: CGWindowID, to requested: CGSize) -> Bool {
        guard let node = nodes[wid], node.kind == .document, node.parent == 0,
              let window = axByID[wid]?.element else { return false }
        let display = CGDisplayBounds(CGMainDisplayID())
        let visible = NSScreen.screens.first?.visibleFrame
        let work = visible.map {
            CGRect(x: $0.minX, y: display.maxY - $0.maxY, width: $0.width, height: $0.height)
        } ?? display
        var settable = DarwinBoolean(false)
        guard AXUIElementIsAttributeSettable(window, kAXSizeAttribute as CFString, &settable) == .success,
              settable.boolValue else { return false }
        var size = CGSize(width: min(requested.width, work.width), height: min(requested.height, work.height))
        let original = node.bounds.origin
        func fittingOrigin(for size: CGSize) -> CGPoint {
            CGPoint(x: max(work.minX, min(original.x, work.maxX - size.width)),
                    y: max(work.minY, min(original.y, work.maxY - size.height)))
        }
        func move(to point: CGPoint) {
            var position = point
            if let value = AXValueCreate(.cgPoint, &position) {
                _ = AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, value)
            }
        }

        // Some apps cap AXSize at the space below their existing top edge.
        // Make room in the guest first, without changing the Linux placement.
        let target = fittingOrigin(for: size)
        if target != original { move(to: target) }
        guard let value = AXValueCreate(.cgSize, &size),
              AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, value) == .success else {
            if target != original { move(to: original) }
            return false
        }
        guard let raw = attribute(window, kAXSizeAttribute), CFGetTypeID(raw) == AXValueGetTypeID() else { return true }
        var actual = CGSize.zero
        if AXValueGetValue(unsafeDowncast(raw, to: AXValue.self), .cgSize, &actual) {
            // Async apps (Chromium/Electron) may still report their previous size right after
            // AXSize is set; avoid snapping the window back before the resize settles.
            if actual != node.bounds.size {
                let fitted = fittingOrigin(for: actual)
                if fitted != target { move(to: fitted) }
            }
        }
        return true
    }

    private func blocked(_ wid: CGWindowID) -> Bool {
        nodes.values.contains { $0.parent == wid && $0.modal }
    }

    private func anchored(_ child: CGWindowID, to ancestor: CGWindowID) -> Bool {
        var current = child
        while let node = nodes[current], node.parent != 0 {
            if node.parent == ancestor { return true }
            current = node.parent
        }
        return false
    }

    func isDescendant(_ child: CGWindowID, of ancestor: CGWindowID) -> Bool {
        ancestor != 0 && child != ancestor && anchored(child, to: ancestor)
    }

    // Fast in-memory focus check (0.01ms, zero XPC/AX IPC) for high-frequency CGEventPost
    // input (move/scroll/evkey/btn). Falls back to synchronous AX verification only when
    // cached keyFocus does not already authorize `wid`.
    func fastKeyboard(_ wid: CGWindowID) -> Bool {
        guard let node = nodes[wid], node.kind != .tooltip, !blocked(wid) else { return false }
        if keyFocus != 0 {
            if keyFocus == wid { return true }
            if (node.kind == .menu || node.kind == .suggestion || node.modal) && anchored(wid, to: keyFocus) { return true }
            if let f = nodes[keyFocus], (f.kind == .menu || f.kind == .suggestion), anchored(keyFocus, to: wid) { return true }
        }
        return keyboard(wid)
    }

    func keyboard(_ wid: CGWindowID) -> Bool {
        guard let node = nodes[wid], node.kind != .tooltip, !blocked(wid),
              NSWorkspace.shared.frontmostApplication?.processIdentifier == node.pid else { return false }
        let reported: CGWindowID
        switch fetchAttribute(appElement(node.pid), kAXFocusedWindowAttribute) {
        case .value(let raw):
            let (fid, idTimedOut) = idWithTimeout(element(raw))
            reported = idTimedOut ? (lastFocused[node.pid] ?? 0) : fid
        case .timedOut:
            reported = lastFocused[node.pid] ?? 0
        case .missing:
            reported = 0
        }
        let focused = nodes[reported]?.kind == .overlay ? nodes[reported]?.parent ?? reported : reported
        guard focused != 0 else { return false }
        if focused == wid { return true }
        if (node.kind == .menu || node.kind == .suggestion || node.modal) && anchored(wid, to: focused) { return true }
        if let f = nodes[focused], (f.kind == .menu || f.kind == .suggestion), anchored(focused, to: wid) { return true }
        return false
    }

    func point(_ wid: CGWindowID, x: Int, y: Int) -> CGPoint? {
        guard let node = nodes[wid], keyboard(wid),
              let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], 0)
                    as? [[String: Any]],
              let entry = list.first(where: { ($0[kCGWindowNumber as String] as? CGWindowID) == wid }),
              let bounds = rect(entry), x >= 0, y >= 0, CGFloat(x) < bounds.width, CGFloat(y) < bounds.height else { return nil }
        let p = CGPoint(x: bounds.minX + CGFloat(x), y: bounds.minY + CGFloat(y))
        guard CGDisplayBounds(CGMainDisplayID()).contains(p) else { return nil }
        var hit: AXUIElement?
        let status = AXUIElementCopyElementAtPosition(system, Float(p.x), Float(p.y), &hit)
        let hitID = id(hit)
        if status == .success,
           hitID == wid || inWindow[hitID] == wid ||
           (nodes[hitID]?.kind == .overlay && nodes[hitID]?.parent == wid) ||
           nodes[hitID]?.kind == .tooltip { return p }

        // AppKit sheets, popups, and timed-out AX hits can return their parent's AX window ID,
        // an element from a separate view service, or .cannotComplete. The focused target must
        // also be the topmost WindowServer surface at this exact point (ignoring tooltips and
        // suppressed overlays belonging to this window).
        guard status == .cannotComplete || node.kind == .menu || node.kind == .suggestion || node.modal else { return nil }
        let front = list.first { item in
            guard (item[kCGWindowAlpha as String] as? Double ?? 1) > 0,
                  rect(item)?.contains(p) == true,
                  let itemID = item[kCGWindowNumber as String] as? CGWindowID else { return false }
            if nodes[itemID]?.kind == .tooltip { return false }
            if inWindow[itemID] == wid { return false }
            if nodes[itemID]?.kind == .overlay && nodes[itemID]?.parent == wid { return false }
            return true
        }
        return front?[kCGWindowNumber as String] as? CGWindowID == wid ? p : nil
    }

    private func rect(_ item: [String: Any]) -> CGRect? {
        guard let bounds = item[kCGWindowBounds as String] as? NSDictionary else { return nil }
        return CGRect(dictionaryRepresentation: bounds as CFDictionary)
    }

    func onScreen(_ wid: CGWindowID) -> Bool {
        let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], 0) as? [[String: Any]] ?? []
        return list.contains { ($0[kCGWindowNumber as String] as? CGWindowID) == wid }
    }

    func dismiss(_ wid: CGWindowID) -> Bool {
        guard let node = nodes[wid], node.kind == .menu || node.kind == .suggestion else { return false }
        return keyboard(wid) && onScreen(wid)
    }

    func close(_ wid: CGWindowID) -> Bool {
        guard let node = nodes[wid], node.kind == .document || node.kind == .dialog, !blocked(wid),
              let ax = axByID[wid]?.element,
              let button = element(attribute(ax, kAXCloseButtonAttribute)) else { return false }
        return AXUIElementPerformAction(button, kAXPressAction as CFString) == .success
    }
}
