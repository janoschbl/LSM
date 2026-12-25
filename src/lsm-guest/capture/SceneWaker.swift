import AppKit
import ApplicationServices
import Darwin
import Foundation

// Wakes the scene loop when windows change, instead of having it look every few hundred
// milliseconds: Accessibility reports windows each app creates, moves, resizes, closes and
// focuses, and NSWorkspace reports apps that launch, quit, hide and come to the front. The loop
// still looks on its own now and then, for what no notification covers (tooltips, for one).
@MainActor
final class SceneWaker {
    enum WakeReason: Equatable {
        case timeout
        case fps
        case scene
    }

    private struct ObserverEntry {
        let observer: AXObserver
        var added: Set<String>
        var complete: Bool
    }

    private var pending: WakeReason?
    private var waiter: (id: Int, continuation: CheckedContinuation<WakeReason, Never>)?
    private var sleepTask: Task<Void, Never>?
    private var next = 0
    private var observers: [pid_t: ObserverEntry] = [:]
    private var tokens: [NSObjectProtocol] = []

    private static let notifications = [
        kAXWindowCreatedNotification, kAXUIElementDestroyedNotification, kAXFocusedWindowChangedNotification,
        kAXMainWindowChangedNotification, kAXWindowMovedNotification, kAXWindowResizedNotification,
        kAXWindowMiniaturizedNotification, kAXWindowDeminiaturizedNotification, kAXSheetCreatedNotification,
        kAXMenuOpenedNotification, kAXMenuClosedNotification, kAXApplicationActivatedNotification,
        kAXApplicationHiddenNotification, kAXApplicationShownNotification, kAXTitleChangedNotification,
    ]

    func start() {
        let center = NSWorkspace.shared.notificationCenter
        tokens.append(center.addObserver(forName: NSWorkspace.didTerminateApplicationNotification, object: nil, queue: .main) { [weak self] note in
            let pid = (note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication)?.processIdentifier
            MainActor.assumeIsolated {
                if let pid { self?.removeObserver(for: pid) }
                self?.kick(scene: true)
            }
        })
        for name in [NSWorkspace.didLaunchApplicationNotification,
                     NSWorkspace.didActivateApplicationNotification,
                     NSWorkspace.didHideApplicationNotification,
                     NSWorkspace.didUnhideApplicationNotification] {
            tokens.append(center.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
                let pid = app?.processIdentifier
                let isRegular = app?.activationPolicy == .regular
                MainActor.assumeIsolated {
                    if let pid, isRegular { self?.attachObserver(for: pid) }
                    self?.kick(scene: true)
                }
            })
        }
        // Seed initial regular applications once on start; lifecycle notifications and extraPids
        // handle all subsequent changes without polling NSWorkspace.runningApplications over XPC.
        for app in NSWorkspace.shared.runningApplications where app.activationPolicy == .regular && app.isFinishedLaunching {
            attachObserver(for: app.processIdentifier)
        }
    }

    func stop() {
        sleepTask?.cancel()
        sleepTask = nil
        for token in tokens { NSWorkspace.shared.notificationCenter.removeObserver(token) }
        tokens.removeAll()
        for entry in observers.values {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(entry.observer), .defaultMode)
        }
        observers.removeAll()
    }

    private func removeObserver(for pid: pid_t) {
        guard let entry = observers.removeValue(forKey: pid) else { return }
        CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(entry.observer), .defaultMode)
    }

    private func attachObserver(for pid: pid_t) {
        guard pid > 0, pid != getpid() else { return }
        if let existing = observers[pid], existing.complete { return }
        let me = Unmanaged.passUnretained(self).toOpaque()
        let callback: AXObserverCallback = { _, _, _, refcon in
            guard let refcon else { return }
            let waker = Unmanaged<SceneWaker>.fromOpaque(refcon).takeUnretainedValue()
            MainActor.assumeIsolated { waker.kick(scene: true) }
        }
        let observer: AXObserver
        var added: Set<String>
        let isNew: Bool
        if let existing = observers[pid] {
            observer = existing.observer
            added = existing.added
            isNew = false
        } else {
            var created: AXObserver?
            guard AXObserverCreate(pid, callback, &created) == .success, let obs = created else { return }
            observer = obs
            added = []
            isNew = true
        }
        let app = AXUIElementCreateApplication(pid)
        var sawTimeout = false
        var registeredAny = !isNew
        for name in Self.notifications where !added.contains(name) {
            let result = AXObserverAddNotification(observer, app, name as CFString, me)
            if result == .cannotComplete {
                sawTimeout = true
                break
            }
            if result == .success || result == .notificationAlreadyRegistered {
                registeredAny = true
            }
            // Treat unsupported notifications as handled so we don't retry them forever.
            added.insert(name)
        }
        if isNew {
            guard registeredAny else { return }
            CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .defaultMode)
        }
        observers[pid] = ObserverEntry(observer: observer, added: added, complete: !sawTimeout)
    }

    // Attach AXObservers only for visible window PIDs not yet completely registered, and drop
    // dead PIDs via a local kill(pid, 0) probe instead of querying NSWorkspace.runningApplications
    // over launchservicesd XPC.
    func refreshObservers(extraPids: Set<pid_t> = []) {
        let selfPid = getpid()
        for pid in Array(observers.keys) where !extraPids.contains(pid) {
            if kill(pid, 0) != 0 && errno == ESRCH {
                removeObserver(for: pid)
            }
        }
        for pid in extraPids where pid != selfPid {
            if let existing = observers[pid], existing.complete { continue }
            attachObserver(for: pid)
        }
    }

    func kick(scene: Bool = true) {
        let reason: WakeReason = scene ? .scene : .fps
        sleepTask?.cancel()
        sleepTask = nil
        if let waiter {
            self.waiter = nil
            waiter.continuation.resume(returning: reason)
        } else if pending != .scene {
            pending = reason
        }
    }

    // Returns `.scene` or `.fps` at the next kick, or `.timeout` after `milliseconds` without one.
    func wait(_ milliseconds: Int) async -> WakeReason {
        if let reason = pending {
            pending = nil
            return reason
        }
        next += 1
        let id = next
        return await withCheckedContinuation { (continuation: CheckedContinuation<WakeReason, Never>) in
            waiter = (id, continuation)
            sleepTask?.cancel()
            sleepTask = Task { @MainActor [weak self] in
                try? await Task.sleep(for: .milliseconds(milliseconds))
                guard !Task.isCancelled, let self, let waiter = self.waiter, waiter.id == id else { return }
                self.waiter = nil
                self.sleepTask = nil
                waiter.continuation.resume(returning: .timeout)
            }
        }
    }
}
