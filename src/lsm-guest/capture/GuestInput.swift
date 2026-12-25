import AppKit
import Carbon
import CoreGraphics
import Foundation

// Direct CGEventPost input injection over the vsock INPUT 1 channel.
// Returns "SEC" whenever macOS Secure Event Input is active (password boxes, TCC, Keychain),
// for Caps Lock (so native TISRomanSwitchState 한/영 toggle runs through HID), or for any
// unmapped qcode so the host falls back transparently to QMP HID.
@MainActor
final class GuestInput {
    private var heldButtons: Set<Int> = []
    private var heldModifiers: Set<String> = []
    private var heldKeys: [String: CGKeyCode] = [:]
    private var modifierFlags: CGEventFlags = []
    private var lastMousePoint: CGPoint?
    private var lastClickTime: Date = .distantPast
    private var lastClickPoint: CGPoint = .zero
    private var lastClickButton: Int = -1
    private var clickCount: Int64 = 0
    private var cachedNonASCIIInputSource = false
    private var lastTISRefresh = Date.distantPast
    private var tisObserver: NSObjectProtocol?

    init() {
        cachedNonASCIIInputSource = Self.queryNonASCIIInputSource()
        lastTISRefresh = Date()
        tisObserver = DistributedNotificationCenter.default().addObserver(
            forName: NSNotification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.refreshInputSourceCache()
            }
        }
    }

    private static let modifierKeyCodes: [String: CGKeyCode] = [
        "shift": CGKeyCode(kVK_Shift),
        "shift_r": CGKeyCode(kVK_RightShift),
        "ctrl": CGKeyCode(kVK_Control),
        "ctrl_r": CGKeyCode(kVK_RightControl),
        "alt": CGKeyCode(kVK_Option),
        "alt_r": CGKeyCode(kVK_RightOption),
        "meta_l": CGKeyCode(kVK_Command),
        "meta_r": CGKeyCode(kVK_RightCommand),
    ]

    private static let keyCodes: [String: CGKeyCode] = [
        "a": CGKeyCode(kVK_ANSI_A),
        "b": CGKeyCode(kVK_ANSI_B),
        "c": CGKeyCode(kVK_ANSI_C),
        "d": CGKeyCode(kVK_ANSI_D),
        "e": CGKeyCode(kVK_ANSI_E),
        "f": CGKeyCode(kVK_ANSI_F),
        "g": CGKeyCode(kVK_ANSI_G),
        "h": CGKeyCode(kVK_ANSI_H),
        "i": CGKeyCode(kVK_ANSI_I),
        "j": CGKeyCode(kVK_ANSI_J),
        "k": CGKeyCode(kVK_ANSI_K),
        "l": CGKeyCode(kVK_ANSI_L),
        "m": CGKeyCode(kVK_ANSI_M),
        "n": CGKeyCode(kVK_ANSI_N),
        "o": CGKeyCode(kVK_ANSI_O),
        "p": CGKeyCode(kVK_ANSI_P),
        "q": CGKeyCode(kVK_ANSI_Q),
        "r": CGKeyCode(kVK_ANSI_R),
        "s": CGKeyCode(kVK_ANSI_S),
        "t": CGKeyCode(kVK_ANSI_T),
        "u": CGKeyCode(kVK_ANSI_U),
        "v": CGKeyCode(kVK_ANSI_V),
        "w": CGKeyCode(kVK_ANSI_W),
        "x": CGKeyCode(kVK_ANSI_X),
        "y": CGKeyCode(kVK_ANSI_Y),
        "z": CGKeyCode(kVK_ANSI_Z),
        "0": CGKeyCode(kVK_ANSI_0),
        "1": CGKeyCode(kVK_ANSI_1),
        "2": CGKeyCode(kVK_ANSI_2),
        "3": CGKeyCode(kVK_ANSI_3),
        "4": CGKeyCode(kVK_ANSI_4),
        "5": CGKeyCode(kVK_ANSI_5),
        "6": CGKeyCode(kVK_ANSI_6),
        "7": CGKeyCode(kVK_ANSI_7),
        "8": CGKeyCode(kVK_ANSI_8),
        "9": CGKeyCode(kVK_ANSI_9),
        "ret": CGKeyCode(kVK_Return),
        "spc": CGKeyCode(kVK_Space),
        "esc": CGKeyCode(kVK_Escape),
        "tab": CGKeyCode(kVK_Tab),
        "backspace": CGKeyCode(kVK_Delete),
        "delete": CGKeyCode(kVK_ForwardDelete),
        "up": CGKeyCode(kVK_UpArrow),
        "down": CGKeyCode(kVK_DownArrow),
        "left": CGKeyCode(kVK_LeftArrow),
        "right": CGKeyCode(kVK_RightArrow),
        "home": CGKeyCode(kVK_Home),
        "end": CGKeyCode(kVK_End),
        "pgup": CGKeyCode(kVK_PageUp),
        "pgdn": CGKeyCode(kVK_PageDown),
        "insert": CGKeyCode(kVK_Help),
        "f1": CGKeyCode(kVK_F1),
        "f2": CGKeyCode(kVK_F2),
        "f3": CGKeyCode(kVK_F3),
        "f4": CGKeyCode(kVK_F4),
        "f5": CGKeyCode(kVK_F5),
        "f6": CGKeyCode(kVK_F6),
        "f7": CGKeyCode(kVK_F7),
        "f8": CGKeyCode(kVK_F8),
        "f9": CGKeyCode(kVK_F9),
        "f10": CGKeyCode(kVK_F10),
        "f11": CGKeyCode(kVK_F11),
        "f12": CGKeyCode(kVK_F12),
        "f13": CGKeyCode(kVK_F13),
        "f14": CGKeyCode(kVK_F14),
        "f15": CGKeyCode(kVK_F15),
        "f16": CGKeyCode(kVK_F16),
        "f17": CGKeyCode(kVK_F17),
        "f18": CGKeyCode(kVK_F18),
        "f19": CGKeyCode(kVK_F19),
        "f20": CGKeyCode(kVK_F20),
        "minus": CGKeyCode(kVK_ANSI_Minus),
        "equal": CGKeyCode(kVK_ANSI_Equal),
        "bracket_left": CGKeyCode(kVK_ANSI_LeftBracket),
        "bracket_right": CGKeyCode(kVK_ANSI_RightBracket),
        "backslash": CGKeyCode(kVK_ANSI_Backslash),
        "semicolon": CGKeyCode(kVK_ANSI_Semicolon),
        "apostrophe": CGKeyCode(kVK_ANSI_Quote),
        "grave_accent": CGKeyCode(kVK_ANSI_Grave),
        "comma": CGKeyCode(kVK_ANSI_Comma),
        "dot": CGKeyCode(kVK_ANSI_Period),
        "slash": CGKeyCode(kVK_ANSI_Slash),
        "less": CGKeyCode(kVK_ISO_Section),
        "lang1": CGKeyCode(kVK_JIS_Kana),
        "lang2": CGKeyCode(kVK_JIS_Eisu),
        "kp_divide": CGKeyCode(kVK_ANSI_KeypadDivide),
        "kp_multiply": CGKeyCode(kVK_ANSI_KeypadMultiply),
        "kp_subtract": CGKeyCode(kVK_ANSI_KeypadMinus),
        "kp_add": CGKeyCode(kVK_ANSI_KeypadPlus),
        "kp_enter": CGKeyCode(kVK_ANSI_KeypadEnter),
        "kp_decimal": CGKeyCode(kVK_ANSI_KeypadDecimal),
        "kp_0": CGKeyCode(kVK_ANSI_Keypad0),
        "kp_1": CGKeyCode(kVK_ANSI_Keypad1),
        "kp_2": CGKeyCode(kVK_ANSI_Keypad2),
        "kp_3": CGKeyCode(kVK_ANSI_Keypad3),
        "kp_4": CGKeyCode(kVK_ANSI_Keypad4),
        "kp_5": CGKeyCode(kVK_ANSI_Keypad5),
        "kp_6": CGKeyCode(kVK_ANSI_Keypad6),
        "kp_7": CGKeyCode(kVK_ANSI_Keypad7),
        "kp_8": CGKeyCode(kVK_ANSI_Keypad8),
        "kp_9": CGKeyCode(kVK_ANSI_Keypad9),
    ]

    private static let arrowKeys: Set<String> = ["up", "down", "left", "right"]
    // Non-character editing/nav keys that should set .keyboardEventAutorepeat = 1 on repeats.
    // Character keys (a-z, digits, punctuation) intentionally leave autorepeat = 0 on synthetic
    // Linux repeat keyDowns so macOS ApplePressAndHoldEnabled never swallows repeated letters
    // (e.g. 'x' -> 'x' instead of 'xxxxxx') or pops up accent pickers on 'a'.
    private static let autoRepeatKeys: Set<String> = [
        "backspace", "delete", "up", "down", "left", "right",
        "home", "end", "pgup", "pgdn", "tab", "ret", "spc", "kp_enter",
    ]
    private static let secondaryFnKeys: Set<String> = [
        "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10",
        "f11", "f12", "f13", "f14", "f15", "f16", "f17", "f18", "f19", "f20",
        "home", "end", "pgup", "pgdn", "delete", "insert",
    ]

    private var isSecureInputEnabled: Bool {
        IsSecureEventInputEnabled()
    }

    private static func queryNonASCIIInputSource() -> Bool {
        guard let src = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue() else { return false }
        if let rawAscii = TISGetInputSourceProperty(src, kTISPropertyInputSourceIsASCIICapable) {
            let ascii = Unmanaged<CFBoolean>.fromOpaque(rawAscii).takeUnretainedValue()
            if !CFBooleanGetValue(ascii) { return true }
        }
        if let rawType = TISGetInputSourceProperty(src, kTISPropertyInputSourceType) {
            let type = Unmanaged<CFString>.fromOpaque(rawType).takeUnretainedValue()
            if type != kTISTypeKeyboardLayout { return true }
        }
        return false
    }

    private func refreshInputSourceCache() {
        cachedNonASCIIInputSource = Self.queryNonASCIIInputSource()
        lastTISRefresh = Date()
    }

    // Cached via kTISNotifySelectedKeyboardInputSourceChanged (with 250ms TTL fallback) to
    // avoid a 6ms HIToolbox Mach IPC on every keystroke while still switching instantaneously
    // on Caps Lock US <-> Korean 2-Set toggles.
    private var isNonASCIIInputSource: Bool {
        if Date().timeIntervalSince(lastTISRefresh) >= 0.25 {
            refreshInputSourceCache()
        }
        return cachedNonASCIIInputSource
    }

    var hasCommandModifier: Bool {
        modifierFlags.contains(.maskCommand)
    }

    private func recomputeModifierFlags() {
        var flags: CGEventFlags = []
        if heldModifiers.contains("shift") || heldModifiers.contains("shift_r") { flags.insert(.maskShift) }
        if heldModifiers.contains("ctrl") || heldModifiers.contains("ctrl_r") { flags.insert(.maskControl) }
        if heldModifiers.contains("alt") || heldModifiers.contains("alt_r") { flags.insert(.maskAlternate) }
        if heldModifiers.contains("meta_l") || heldModifiers.contains("meta_r") { flags.insert(.maskCommand) }
        modifierFlags = flags
    }

    private func activeFlags(extra: CGEventFlags = []) -> CGEventFlags {
        // Do not copy .maskAlphaShift from hidSystemState: with TISRomanSwitchState enabled,
        // Caps Lock switches input sources rather than latching uppercase.
        return modifierFlags.union(extra)
    }

    private func postPointerMove(to point: CGPoint) {
        let mouseType: CGEventType
        let cgButton: CGMouseButton
        var otherButtonNumber: Int64? = nil
        if heldButtons.contains(0) {
            mouseType = .leftMouseDragged
            cgButton = .left
        } else if heldButtons.contains(1) {
            mouseType = .rightMouseDragged
            cgButton = .right
        } else if heldButtons.contains(2) {
            mouseType = .otherMouseDragged
            cgButton = .center
            otherButtonNumber = 2
        } else {
            mouseType = .mouseMoved
            cgButton = .left
        }
        guard let ev = CGEvent(mouseEventSource: nil,
                               mouseType: mouseType,
                               mouseCursorPosition: point,
                               mouseButton: cgButton) else { return }
        if let num = otherButtonNumber {
            ev.setIntegerValueField(.mouseEventButtonNumber, value: num)
        }
        let flags = activeFlags()
        if !flags.isEmpty { ev.flags = flags }
        ev.post(tap: .cghidEventTap)
        lastMousePoint = point
    }

    // Fast in-memory window-bounds + front-to-back occlusion check when focused; avoids
    // AXUIElementCopyElementAtPosition returning hitID == 0 on Chromium/Electron WebViews while
    // falling back to scene.point() whenever occluded or unfocused.
    private func resolvePoint(_ scene: WindowScene, wid: CGWindowID, x: Int, y: Int, allowDragClamp: Bool = false) -> CGPoint? {
        if let node = scene.nodes[wid] {
            let display = CGDisplayBounds(CGMainDisplayID())
            let raw = CGPoint(x: node.bounds.minX + CGFloat(x), y: node.bounds.minY + CGFloat(y))
            if allowDragClamp && !heldButtons.isEmpty && scene.fastKeyboard(wid) {
                return CGPoint(
                    x: min(max(raw.x, display.minX), max(display.minX, display.maxX - 1)),
                    y: min(max(raw.y, display.minY), max(display.minY, display.maxY - 1))
                )
            }
            if scene.fastKeyboard(wid),
               x >= 0, y >= 0,
               CGFloat(x) < node.bounds.width, CGFloat(y) < node.bounds.height,
               display.contains(raw) {
                var occluded = false
                // scene.order runs back to front, so walk it from the front.
                for otherID in scene.order.reversed() {
                    if otherID == wid { break }
                    guard let other = scene.nodes[otherID] else { continue }
                    if other.kind == .tooltip { continue }
                    if other.kind == .overlay && other.parent == wid { continue }
                    if other.bounds.contains(raw) {
                        occluded = true
                        break
                    }
                }
                if !occluded { return raw }
            }
        }
        return scene.point(wid, x: x, y: y)
    }

    func scroll(scene: WindowScene, wid: CGWindowID, x: Int, y: Int, dx: Int32, dy: Int32) -> String {
        // Secure input only covers the keyboard, so a focused password box does not stop scrolling.
        guard let point = resolvePoint(scene, wid: wid, x: x, y: y) else { return "NO" }
        postPointerMove(to: point)
        // CGEvent(scrollWheelEvent2Source:) posted via .cghidEventTap is NOT inverted by
        // IOHIDSystem Natural Scrolling (NSEvent.isDirectionInvertedFromDevice == false):
        // negative dy scrolls page DOWN and positive dy scrolls page UP, matching Linux SDL3.
        guard let ev = CGEvent(scrollWheelEvent2Source: nil,
                               units: .pixel,
                               wheelCount: 2,
                               wheel1: dy,
                               wheel2: dx,
                               wheel3: 0) else { return "NO" }
        ev.location = point
        ev.setIntegerValueField(.scrollWheelEventIsContinuous, value: 1)
        ev.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: Int64(dy))
        ev.setIntegerValueField(.scrollWheelEventPointDeltaAxis2, value: Int64(dx))
        let flags = activeFlags()
        if !flags.isEmpty { ev.flags = flags }
        ev.post(tap: .cghidEventTap)
        return "OK"
    }

    func button(scene: WindowScene, wid: CGWindowID, x: Int, y: Int, button: Int, down: Bool) async -> String {
        guard (0...2).contains(button) else { return "NO" }
        if down && isSecureInputEnabled { return "SEC" }
        var point = resolvePoint(scene, wid: wid, x: x, y: y)
        if point == nil && down {
            _ = scene.focus(wid)
            point = resolvePoint(scene, wid: wid, x: x, y: y)
            if point == nil {
                try? await Task.sleep(for: .milliseconds(25))
                point = resolvePoint(scene, wid: wid, x: x, y: y)
            }
        }
        if point == nil && !down && heldButtons.contains(button) {
            if let node = scene.nodes[wid] {
                let display = CGDisplayBounds(CGMainDisplayID())
                let raw = CGPoint(x: node.bounds.minX + CGFloat(x), y: node.bounds.minY + CGFloat(y))
                point = CGPoint(
                    x: min(max(raw.x, display.minX), max(display.minX, display.maxX - 1)),
                    y: min(max(raw.y, display.minY), max(display.minY, display.maxY - 1))
                )
            } else {
                point = lastMousePoint
            }
        }
        guard let p = point else { return "NO" }

        let clickState: Int64
        if down {
            let now = Date()
            let dx = p.x - lastClickPoint.x
            let dy = p.y - lastClickPoint.y
            if button == lastClickButton &&
               now.timeIntervalSince(lastClickTime) <= NSEvent.doubleClickInterval &&
               (dx * dx + dy * dy) <= 25.0 {
                clickCount = clickCount < 3 ? (clickCount + 1) : 1
            } else {
                clickCount = 1
            }
            lastClickTime = now
            lastClickPoint = p
            lastClickButton = button
            heldButtons.insert(button)
            clickState = clickCount
        } else {
            heldButtons.remove(button)
            clickState = max(1, clickCount)
        }

        let mouseType: CGEventType
        let cgButton: CGMouseButton
        switch button {
        case 0:
            mouseType = down ? .leftMouseDown : .leftMouseUp
            cgButton = .left
        case 1:
            mouseType = down ? .rightMouseDown : .rightMouseUp
            cgButton = .right
        default:
            mouseType = down ? .otherMouseDown : .otherMouseUp
            cgButton = .center
        }
        guard let ev = CGEvent(mouseEventSource: nil,
                               mouseType: mouseType,
                               mouseCursorPosition: p,
                               mouseButton: cgButton) else { return "NO" }
        ev.setIntegerValueField(.mouseEventClickState, value: clickState)
        if button == 2 {
            ev.setIntegerValueField(.mouseEventButtonNumber, value: 2)
        }
        let flags = activeFlags()
        if !flags.isEmpty { ev.flags = flags }
        ev.post(tap: .cghidEventTap)
        lastMousePoint = p
        return "OK"
    }

    func move(scene: WindowScene, wid: CGWindowID, x: Int, y: Int) -> String {
        if isSecureInputEnabled { return "SEC" }
        guard let point = resolvePoint(scene, wid: wid, x: x, y: y, allowDragClamp: true) else { return "NO" }
        postPointerMove(to: point)
        return "OK"
    }

    func key(scene: WindowScene, wid: CGWindowID, qcode: String, down: Bool, isRepeat: Bool = false) -> String {
        // Always release keys/modifiers previously pressed via CGEventPost even if the input
        // source or Secure Input state changed before key-up.
        if !down {
            if heldModifiers.contains(qcode), let modVK = Self.modifierKeyCodes[qcode] {
                heldModifiers.remove(qcode)
                recomputeModifierFlags()
                if let ev = CGEvent(keyboardEventSource: nil, virtualKey: modVK, keyDown: false) {
                    ev.type = .flagsChanged
                    ev.flags = activeFlags()
                    ev.post(tap: .cghidEventTap)
                }
                return "OK"
            }
            if let vk = heldKeys.removeValue(forKey: qcode) {
                var extra: CGEventFlags = []
                if Self.arrowKeys.contains(qcode) {
                    extra.formUnion([.maskNumericPad, .maskSecondaryFn])
                } else if qcode.hasPrefix("kp_") {
                    extra.insert(.maskNumericPad)
                } else if Self.secondaryFnKeys.contains(qcode) {
                    extra.insert(.maskSecondaryFn)
                }
                if let ev = CGEvent(keyboardEventSource: nil, virtualKey: vk, keyDown: false) {
                    ev.flags = activeFlags(extra: extra)
                    ev.post(tap: .cghidEventTap)
                }
                return "OK"
            }
        }

        if isSecureInputEnabled || qcode == "caps_lock" || isNonASCIIInputSource { return "SEC" }

        if let modVK = Self.modifierKeyCodes[qcode] {
            if down {
                guard scene.fastKeyboard(wid) else { return "NO" }
                heldModifiers.insert(qcode)
            } else {
                guard scene.fastKeyboard(wid) else { return "NO" }
            }
            recomputeModifierFlags()
            guard let ev = CGEvent(keyboardEventSource: nil, virtualKey: modVK, keyDown: down) else { return "NO" }
            ev.type = .flagsChanged
            ev.flags = activeFlags()
            ev.post(tap: .cghidEventTap)
            return "OK"
        }

        guard let vk = Self.keyCodes[qcode] else { return "SEC" }
        if down {
            guard scene.fastKeyboard(wid) else { return "NO" }
            heldKeys[qcode] = vk
        } else {
            guard scene.fastKeyboard(wid) else { return "NO" }
        }

        var extra: CGEventFlags = []
        if Self.arrowKeys.contains(qcode) {
            extra.formUnion([.maskNumericPad, .maskSecondaryFn])
        } else if qcode.hasPrefix("kp_") {
            extra.insert(.maskNumericPad)
        } else if Self.secondaryFnKeys.contains(qcode) {
            extra.insert(.maskSecondaryFn)
        }

        guard let ev = CGEvent(keyboardEventSource: nil, virtualKey: vk, keyDown: down) else { return "NO" }
        if down && isRepeat && (hasCommandModifier || Self.autoRepeatKeys.contains(qcode)) {
            ev.setIntegerValueField(.keyboardEventAutorepeat, value: 1)
        }
        ev.flags = activeFlags(extra: extra)
        ev.post(tap: .cghidEventTap)
        return "OK"
    }

    @discardableResult
    func releaseAll() -> String {
        if let p = lastMousePoint {
            for button in heldButtons {
                let mouseType: CGEventType
                let cgButton: CGMouseButton
                switch button {
                case 0: mouseType = .leftMouseUp; cgButton = .left
                case 1: mouseType = .rightMouseUp; cgButton = .right
                default: mouseType = .otherMouseUp; cgButton = .center
                }
                if let ev = CGEvent(mouseEventSource: nil, mouseType: mouseType, mouseCursorPosition: p, mouseButton: cgButton) {
                    if button == 2 { ev.setIntegerValueField(.mouseEventButtonNumber, value: 2) }
                    ev.post(tap: .cghidEventTap)
                }
            }
        }
        heldButtons.removeAll()

        for (_, vk) in heldKeys {
            if let ev = CGEvent(keyboardEventSource: nil, virtualKey: vk, keyDown: false) {
                ev.flags = []
                ev.post(tap: .cghidEventTap)
            }
        }
        heldKeys.removeAll()

        let mods = heldModifiers
        heldModifiers.removeAll()
        modifierFlags = []
        for mod in mods {
            if let vk = Self.modifierKeyCodes[mod],
               let ev = CGEvent(keyboardEventSource: nil, virtualKey: vk, keyDown: false) {
                ev.type = .flagsChanged
                ev.flags = []
                ev.post(tap: .cghidEventTap)
            }
        }
        return "OK"
    }
}
