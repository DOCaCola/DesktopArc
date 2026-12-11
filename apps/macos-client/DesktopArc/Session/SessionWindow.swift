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

/// The content of a session window, which sends files dropped on it to
/// the host, design document 16.
final class SessionContentView: NSView {
    /// Whether the session sends files now, which shows the copy cursor.
    var acceptsFiles: () -> Bool = { false }
    var onDropFiles: ([URL]) -> Void = { _ in }

    override init(frame: NSRect) {
        super.init(frame: frame)
        registerForDraggedTypes([.fileURL])
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override func draggingEntered(_ sender: any NSDraggingInfo) -> NSDragOperation {
        dragOperation(sender)
    }

    override func draggingUpdated(_ sender: any NSDraggingInfo) -> NSDragOperation {
        dragOperation(sender)
    }

    override func performDragOperation(_ sender: any NSDraggingInfo) -> Bool {
        let urls = fileURLs(sender)
        guard acceptsFiles(), !urls.isEmpty else { return false }
        onDropFiles(urls)
        return true
    }

    private func dragOperation(_ sender: any NSDraggingInfo) -> NSDragOperation {
        acceptsFiles() && !fileURLs(sender).isEmpty ? .copy : []
    }

    private func fileURLs(_ sender: any NSDraggingInfo) -> [URL] {
        let options: [NSPasteboard.ReadingOptionKey: Any] = [.urlReadingFileURLsOnly: true]
        return sender.draggingPasteboard.readObjects(forClasses: [NSURL.self], options: options) as? [URL] ?? []
    }
}
