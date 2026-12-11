// SPDX-License-Identifier: MPL-2.0

import AppKit

/// A session window. Full screen goes through the session, which picks the
/// system's full screen in a Space or full screen on the current desktop.
final class SessionWindow: NSWindow {
    weak var session: SessionWindowController?

    /// Full screen on the current desktop removes the title bar, and the
    /// window still takes keys and becomes the main window without it.
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }

    override func toggleFullScreen(_ sender: Any?) {
        session!.toggleFullScreen()
    }

    /// Enters or leaves the system's full screen.
    func toggleSpaceFullScreen() {
        super.toggleFullScreen(nil)
    }

    override func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        if menuItem.action == #selector(toggleFullScreen(_:)) {
            menuItem.title = session!.menuState.isFullScreen ? "Exit Full Screen" : "Enter Full Screen"
            return true
        }
        return super.validateMenuItem(menuItem)
    }
}
