// SPDX-License-Identifier: MPL-2.0

import AppKit

/// A window of its own for a host display after the first, while the
/// session shows several displays in separate windows. Its keys go to the
/// host while it is key, like those of the session window.
@MainActor
final class DisplayWindowController: NSWindowController, NSWindowDelegate, VideoWindowController {
    let videoView: VideoView
    private(set) weak var sessionWindow: SessionWindowController?

    init(videoView: VideoView, title: String, sessionWindow: SessionWindowController) {
        self.videoView = videoView
        self.sessionWindow = sessionWindow
        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 960, height: 540),
            styleMask: [.titled, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.isReleasedWhenClosed = false
        window.title = title
        window.collectionBehavior.insert(.fullScreenPrimary)
        let content = NSView()
        videoView.frame = content.bounds
        videoView.autoresizingMask = [.width, .height]
        // The arrangement view hides views it has no display for, and the
        // view came from there before the session streamed this display.
        videoView.isHidden = false
        content.addSubview(videoView)
        window.contentView = content
        super.init(window: window)
        window.delegate = self
        videoView.handlesKeyboard = true
        window.center()
        window.orderFront(nil)
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    func windowDidBecomeKey(_ notification: Notification) {
        videoView.updateSystemShortcutTap()
    }

    /// The host must not keep keys or buttons down that the Mac released
    /// while another window had focus.
    func windowDidResignKey(_ notification: Notification) {
        videoView.releaseAll()
        videoView.updateSystemShortcutTap()
    }
}
