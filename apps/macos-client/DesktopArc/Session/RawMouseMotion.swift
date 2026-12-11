// SPDX-License-Identifier: MPL-2.0

import AppKit
import GameController

/// Reports the unaccelerated motion counts of every mouse that the
/// GameController framework sees, in screen directions with y down.
/// The framework reports motion only while the app is active. A mouse has
/// one motion handler, so the app has one instance, which the view that
/// captures the mouse receives from.
@MainActor
final class RawMouseMotion: NSObject {
    static let shared = RawMouseMotion()

    /// Receives the counts while it is set.
    var onMotion: ((CGFloat, CGFloat) -> Void)?

    private override init() {
        super.init()
        for mouse in GCMouse.mice() {
            watch(mouse)
        }
        NotificationCenter.default.addObserver(self, selector: #selector(mouseDidConnect), name: .GCMouseDidConnect, object: nil)
    }

    /// The framework posts on the main thread.
    @objc private func mouseDidConnect(_ notification: Notification) {
        if let mouse = notification.object as? GCMouse {
            watch(mouse)
        }
    }

    private func watch(_ mouse: GCMouse) {
        mouse.handlerQueue = .main
        mouse.mouseInput?.mouseMovedHandler = { [weak self] _, deltaX, deltaY in
            MainActor.assumeIsolated {
                self?.onMotion?(CGFloat(deltaX), -CGFloat(deltaY))
            }
        }
    }
}
