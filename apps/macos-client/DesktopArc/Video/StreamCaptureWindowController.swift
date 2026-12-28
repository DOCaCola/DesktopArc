// SPDX-License-Identifier: MPL-2.0

import AppKit

/// Plays a stream capture in a window, for testing decoding and presentation
/// without a host.
@MainActor
final class StreamCaptureWindowController: NSWindowController, NSWindowDelegate, VideoWindowController {
    var onClose: (() -> Void)?
    let videoView: VideoView
    var sessionWindow: SessionWindowController? { nil }

    private let playback: Task<Void, Never>

    init(url: URL) throws {
        let capture = try StreamCapture(url: url)
        let videoView = VideoView()
        self.videoView = videoView
        let decoder = VideoDecoder(
            presenter: videoView.presenter,
            onVideoSize: { [weak videoView] size in videoView?.videoSize = size },
            // The capture repeats its keyframes as it loops.
            onKeyframeNeeded: {}
        )
        playback = Task.detached(priority: .userInitiated) {
            await capture.play(into: decoder)
        }

        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 960, height: 540),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.isReleasedWhenClosed = false
        window.title = url.lastPathComponent
        window.collectionBehavior.insert(.fullScreenPrimary)
        window.center()
        super.init(window: window)
        window.contentView = videoView
        window.delegate = self
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    func windowWillClose(_ notification: Notification) {
        playback.cancel()
        onClose?()
    }
}
