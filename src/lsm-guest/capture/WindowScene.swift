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

private func attribute(_ element: AXUIElement, _ name: String) -> CFTypeRef? {
    var value: CFTypeRef?
    return AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success ? value : nil
}

private func element(_ value: CFTypeRef?) -> AXUIElement? {
    guard let value, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
    return unsafeDowncast(value, to: AXUIElement.self)
}

private struct AXWindow {
    let element: AXUIElement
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
        // too. An app still launching must not hold up the whole scene for seconds.
        AXUIElementSetMessagingTimeout(element, 0.1)
        return element
    }()
    private var axByID: [CGWindowID: AXWindow] = [:]
    private var inWindow: [CGWindowID: CGWindowID] = [:]
    private var lastDocument: [pid_t: CGWindowID] = [:]
    private(set) var order: [CGWindowID] = []
    private(set) var nodes: [CGWindowID: WindowNode] = [:]
    // The window that gets keyboard input: the front app's focused window, an overlay's
    // document in its place. Linux checks keys and pointer moves against it without asking.
    private(set) var keyFocus: CGWindowID = 0
    private var skipped = Set<CGWindowID>()
    private var focusedOnce = Set<CGWindowID>()
    private var frames: [CGWindowID: CGRect] = [:]
    private let log = Logger(subsystem: "org.lsm.capture", category: "scene")

    var canIdentifyWindows: Bool { windowID != nil }

    private func id(_ ax: AXUIElement?) -> CGWindowID {
        guard let ax, let windowID else { return 0 }
        var result: CGWindowID = 0
        return windowID(ax, &result) == .success ? result : 0
    }

    private func appElement(_ pid: pid_t) -> AXUIElement {
        AXUIElementCreateApplication(pid)
    }

    private func record(_ ax: AXUIElement, under container: CGWindowID = 0, depth: Int = 0) {
        let wid = id(ax)
        let role = attribute(ax, kAXRoleAttribute) as? String ?? ""
        let subrole = attribute(ax, kAXSubroleAttribute) as? String ?? ""
        let identifier = attribute(ax, kAXIdentifierAttribute) as? String ?? ""
        let modal = attribute(ax, kAXModalAttribute) as? Bool ?? false
        let parent = id(element(attribute(ax, kAXParentAttribute)))
        let panel = ["open-panel", "save-panel"].contains(identifier)
        if wid != 0, container == 0 || (wid != container && ["AXSheet", "AXWindow", "AXMenu", "AXPopover"].contains(role)) {
            axByID[wid] = AXWindow(element: ax, role: role, subrole: subrole, panel: panel,
                                   modal: modal, parent: container == 0 ? parent : container,
                                   title: attribute(ax, kAXTitleAttribute) as? String ?? "",
                                   closable: element(attribute(ax, kAXCloseButtonAttribute)) != nil)
        } else if wid != 0, wid != container {
            // An out-of-process view inside an open/save panel belongs to its panel.
            inWindow[wid] = container
        }
        guard depth == 0, wid != 0 else { return }
        let children = (attribute(ax, kAXChildrenAttribute) as? [AXUIElement] ?? []) +
                       (attribute(ax, "AXSheets") as? [AXUIElement] ?? [])
        for child in children where id(child) != 0 && id(child) != wid {
            record(child, under: wid, depth: 1)
        }
    }

    private func candidate(_ w: SCWindow) -> Bool {
        guard w.isOnScreen, let app = w.owningApplication, app.processID != getpid(),
              let running = NSRunningApplication(processIdentifier: app.processID),
              w.frame.width >= 8, w.frame.height >= 8 else { return false }
        // Background agents only show normal-level windows when they ask the
        // user something (permission warnings, installers, password prompts).
        guard running.activationPolicy == .regular ||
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

    func update(_ windows: [SCWindow]) {
        let candidates = windows.filter(candidate)
        frames = Dictionary(candidates.map { ($0.windowID, $0.frame) }, uniquingKeysWith: { a, _ in a })
        let pids = Set(candidates.compactMap { $0.owningApplication?.processID })
        axByID.removeAll(keepingCapacity: true)
        inWindow.removeAll(keepingCapacity: true)
        lastDocument = lastDocument.filter { pids.contains($0.key) }
        let stack = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], 0) as? [[String: Any]] ?? []
        let ids = stack.reversed().compactMap { $0[kCGWindowNumber as String] as? CGWindowID }
        var focused: [pid_t: CGWindowID] = [:]
        var main: [pid_t: CGWindowID] = [:]
        var reportedWindows = Set<pid_t>()
        for pid in pids {
            let app = appElement(pid)
            if let windows = attribute(app, kAXWindowsAttribute) as? [AXUIElement], !windows.isEmpty {
                reportedWindows.insert(pid)
                for win in windows { record(win) }
            }
            focused[pid] = id(element(attribute(app, kAXFocusedWindowAttribute)))
            if let wid = focused[pid], wid != 0 { focusedOnce.insert(wid) }
            main[pid] = id(element(attribute(app, kAXMainWindowAttribute)))
        }
        let documentCandidates = candidates.filter { w in
            guard w.windowLayer == 0, inWindow[w.windowID] == nil,
                  (nodes[w.windowID]?.kind ?? .document) == .document else { return false }
            if let ax = axByID[w.windowID] { return ax.role == "AXWindow" && !ax.dialog }
            // Some apps have no AX windows. An unnamed auxiliary surface is
            // ambiguous, so only use a named layer-zero surface in that case.
            return !(w.title ?? "").isEmpty && !reportedWindows.contains(w.owningApplication?.processID ?? 0)
        }
        func untitledAuxiliary(_ id: CGWindowID) -> Bool {
            guard let ax = axByID[id] else { return false }
            return ax.subrole == "AXUnknown" && !ax.closable && ax.title.isEmpty
        }
        var overlays: [CGWindowID: CGWindowID] = [:]
        for w in candidates where untitledAuxiliary(w.windowID) {
            // Chess exposes the board as an untitled AXUnknown window that fills
            // the content area. Keep it with its document rather than opening a tile.
            guard let index = ids.firstIndex(of: w.windowID) else { continue }
            let possible = documentCandidates.filter {
                $0.owningApplication?.processID == w.owningApplication?.processID && !untitledAuxiliary($0.windowID)
            }.map(\.windowID)
            overlays[w.windowID] = ids[..<index].reversed().first { id in
                guard possible.contains(id), let frame = frames[id] else { return false }
                return frame.contains(w.frame) && abs(frame.minX - w.frame.minX) <= 1 &&
                    abs(frame.maxX - w.frame.maxX) <= 1 && abs(frame.maxY - w.frame.maxY) <= 1
            }
        }
        let documents = documentCandidates.filter { overlays[$0.windowID] == nil }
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
            let role = ax?.role ?? ""
            let explicitParent = ax?.parent ?? 0
            let kind: WindowKind
            let parent: CGWindowID
            var modal = ax?.modal == true || role == "AXSheet" || ax?.panel == true
            let auxiliary = ax?.auxiliary == true && ax?.dialog == true && !focusedOnce.contains(wid) &&
                (explicitParent != 0 && explicitParent != wid || doc != 0 && doc != wid)
            if let former = nodes[wid], former.pid == pid, former.kind != .document,
               !(former.kind == .suggestion && focusedOnce.contains(wid)) {
                // AppKit can stop reporting AX metadata before WindowServer stops
                // reporting a closing surface. Keep its known role until it disappears.
                kind = former.kind
                parent = former.parent != 0 ? former.parent :
                    (explicitParent != 0 ? explicitParent : former.kind == .dialog ? doc : 0)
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
            } else if explicitParent != 0, explicitParent != wid,
                      ["AXScrollArea", "AXPopover", "AXMenu", "AXHelpTag", "AXTooltip"].contains(role) {
                kind = role == "AXMenu" ? .menu :
                    ["AXHelpTag", "AXTooltip"].contains(role) ? .tooltip : .suggestion
                parent = explicitParent
            } else if ["AXHelpTag", "AXTooltip"].contains(role), frontPID == pid,
                      let anchor = [focused[pid], doc].compactMap({ $0 }).first(where: { $0 != 0 && $0 != wid }) {
                kind = .tooltip
                parent = anchor
            } else if w.windowLayer == Int(CGWindowLevelForKey(.popUpMenuWindow)),
                      frontPID == pid, let focus = focused[pid], focus != 0, focus != wid {
                // AppKit context menus are often absent from AXWindows.
                kind = .menu
                parent = focus
            } else if docs.contains(wid) {
                kind = .document
                parent = 0
            } else {
                if skipped.insert(wid).inserted {
                    log.info("skip \(wid) pid=\(pid) layer=\(w.windowLayer) role=\(role, privacy: .public) subrole=\(ax?.subrole ?? "-", privacy: .public)")
                }
                continue
            }
            var node = WindowNode(source: w, pid: pid, bounds: w.frame, kind: kind, parent: parent, modal: modal)
            if kind == .document, let ax = ax?.element { node.buttons = titleButtons(ax, in: w.frame) }
            next[wid] = node
        }

        // A foreground app has one active native menu stack. Some AppKit
        // submenus have no AX window of their own; attach those to the menu
        // directly below them. An explicit AX menu parent takes precedence.
        var menuBelow: [pid_t: CGWindowID] = [:]
        for wid in ids {
            guard var node = next[wid], node.kind == .menu else { continue }
            let explicitParent = axByID[wid]?.parent ?? 0
            if node.parent == 0 || next[node.parent]?.kind != .menu,
               explicitParent == 0, let below = menuBelow[node.pid] {
                node.parent = below
                next[wid] = node
            }
            menuBelow[node.pid] = wid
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
            let ax = axByID[wid]
            log.info("map \(wid) pid=\(node.pid) layer=\(node.source.windowLayer) kind=\(node.kind.rawValue, privacy: .public) parent=\(node.parent) role=\(ax?.role ?? "-", privacy: .public) subrole=\(ax?.subrole ?? "-", privacy: .public) title=\(ax?.title ?? "-", privacy: .public) closable=\(ax?.closable ?? false) modal=\(node.modal)")
        }
        focusedOnce.formIntersection(candidates.map(\.windowID))
        nodes = next
        let front = frontPID.flatMap { focused[$0] } ?? 0
        keyFocus = next[front]?.kind == .overlay ? next[front]?.parent ?? 0 : (next[front] != nil ? front : 0)
        order = ids.filter { next[$0] != nil }
        order += next.keys.filter { !order.contains($0) }.sorted()
    }

    private func titleButtons(_ window: AXUIElement, in frame: CGRect) -> [(rect: CGRect, enabled: Bool)] {
        var out: [(rect: CGRect, enabled: Bool)] = []
        for name in [kAXCloseButtonAttribute, kAXMinimizeButtonAttribute, kAXZoomButtonAttribute] {
            guard let button = element(attribute(window, name)),
                  let p = attribute(button, kAXPositionAttribute), CFGetTypeID(p) == AXValueGetTypeID(),
                  let z = attribute(button, kAXSizeAttribute), CFGetTypeID(z) == AXValueGetTypeID() else { return [] }
            var origin = CGPoint.zero, size = CGSize.zero
            guard AXValueGetValue(unsafeDowncast(p, to: AXValue.self), .cgPoint, &origin),
                  AXValueGetValue(unsafeDowncast(z, to: AXValue.self), .cgSize, &size),
                  size.width > 0, size.height > 0 else { return [] }
            let rect = CGRect(x: origin.x - frame.minX, y: origin.y - frame.minY, width: size.width, height: size.height)
            guard frame.width > rect.maxX, frame.height > rect.maxY, rect.minX >= 0, rect.minY >= 0 else { return [] }
            out.append((rect, attribute(button, kAXEnabledAttribute) as? Bool ?? true))
        }
        return out
    }

    func focus(_ wid: CGWindowID) -> Bool {
        guard let node = nodes[wid], node.kind != .tooltip, !blocked(wid) else { return false }
        if keyboard(wid) { return true }
        if node.kind == .menu || node.kind == .suggestion { return false }
        guard let win = axByID[wid],
              let app = NSRunningApplication(processIdentifier: node.pid) else { return false }
        if !app.isActive { _ = app.activate(options: []) }
        _ = AXUIElementPerformAction(win.element, kAXRaiseAction as CFString)
        let axApp = appElement(node.pid)
        if id(element(attribute(axApp, kAXFocusedWindowAttribute))) != wid {
            _ = AXUIElementSetAttributeValue(axApp, kAXFocusedWindowAttribute as CFString, win.element)
            _ = AXUIElementSetAttributeValue(win.element, kAXMainAttribute as CFString, kCFBooleanTrue)
        }
        return keyboard(wid)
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
            let fitted = fittingOrigin(for: actual)
            if fitted != target { move(to: fitted) }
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
        let reported = id(element(attribute(appElement(node.pid), kAXFocusedWindowAttribute)))
        let focused = nodes[reported]?.kind == .overlay ? nodes[reported]?.parent ?? reported : reported
        guard focused != 0 else { return false }
        if focused == wid { return true }
        return (node.kind == .menu || node.kind == .suggestion || node.modal) && anchored(wid, to: focused)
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
        if status == .success, hitID == wid || inWindow[hitID] == wid ||
            (nodes[hitID]?.kind == .overlay && nodes[hitID]?.parent == wid) { return p }

        // AppKit sheets and popups can return their parent's AX window ID, or
        // an element from a separate view service. The focused target must
        // also be the topmost WindowServer surface at this exact point.
        guard node.kind == .menu || node.kind == .suggestion || node.modal else { return nil }
        let front = list.first { item in
            (item[kCGWindowAlpha as String] as? Double ?? 1) > 0 && rect(item)?.contains(p) == true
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
