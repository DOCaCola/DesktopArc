// SPDX-License-Identifier: MPL-2.0

import AppKit
import ApplicationServices

/// Sees every key event before macOS acts on it, so system shortcuts such
/// as Command-Tab and Command-Space reach a session. It needs the
/// Accessibility permission, and it lives only while a session window is key.
@MainActor
final class SystemShortcutTap {
    private let handler: (NSEvent) -> Bool
    private var tap: CFMachPort?
    private var source: CFRunLoopSource?

    /// Asks for the Accessibility permission unless the app already has it.
    /// macOS shows its own prompt, which leads to System Settings.
    static func requestPermission() {
        // The value of kAXTrustedCheckOptionPrompt, which Swift 6 treats as shared mutable state.
        let options = ["AXTrustedCheckOptionPrompt": true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(options)
    }

    /// Nil without the Accessibility permission. The handler returns
    /// whether it took the event, which then goes nowhere else.
    init?(handler: @escaping (NSEvent) -> Bool) {
        self.handler = handler
        let events: [CGEventType] = [.keyDown, .keyUp, .flagsChanged]
        let mask = events.reduce(CGEventMask(0)) { $0 | (1 << $1.rawValue) }
        let callback: CGEventTapCallBack = { _, type, event, userInfo in
            let tap = Unmanaged<SystemShortcutTap>.fromOpaque(userInfo!).takeUnretainedValue()
            // The tap's run loop source runs on the main run loop.
            let takesEvent = MainActor.assumeIsolated { tap.takes(type, event) }
            return takesEvent ? nil : Unmanaged.passUnretained(event)
        }
        guard let tap = CGEvent.tapCreate(
            tap: .cgSessionEventTap,
            place: .headInsertEventTap,
            options: .defaultTap,
            eventsOfInterest: mask,
            callback: callback,
            userInfo: Unmanaged.passUnretained(self).toOpaque()
        ) else {
            return nil
        }
        let source = CFMachPortCreateRunLoopSource(nil, tap, 0)
        CFRunLoopAddSource(CFRunLoopGetMain(), source, .commonModes)
        self.tap = tap
        self.source = source
    }

    /// Removes the tap. It must be called before the tap is released,
    /// because the tap's callback holds no reference to it.
    func invalidate() {
        guard let tap, let source else { return }
        CFRunLoopRemoveSource(CFRunLoopGetMain(), source, .commonModes)
        CFMachPortInvalidate(tap)
        self.tap = nil
        self.source = nil
    }

    /// Whether the handler took the event, which then goes nowhere else.
    private func takes(_ type: CGEventType, _ event: CGEvent) -> Bool {
        switch type {
        case .tapDisabledByTimeout, .tapDisabledByUserInput:
            // macOS turns off a tap whose callback took too long.
            if let tap {
                CGEvent.tapEnable(tap: tap, enable: true)
            }
            return false
        default:
            guard let keyEvent = NSEvent(cgEvent: event) else { return false }
            return handler(keyEvent)
        }
    }
}
