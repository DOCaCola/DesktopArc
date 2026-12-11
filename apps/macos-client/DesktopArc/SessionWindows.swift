// SPDX-License-Identifier: MPL-2.0

import AppKit
import Observation

/// A window that shows video, which the View menu scales.
@MainActor
protocol VideoWindowController: NSWindowController {
    var videoView: VideoView { get }
}

/// Keeps the open session and stream capture windows alive until they
/// close, and tracks the key one for the Session and View menus.
@MainActor
@Observable
final class SessionWindows: NSObject {
    @ObservationIgnored private let computers: ComputerStore
    @ObservationIgnored private let nearby: NearbyComputers
    @ObservationIgnored private let account: AccountModel
    @ObservationIgnored let fileTransfers: FileTransferList
    @ObservationIgnored private let gameControllers = GameControllers()
    @ObservationIgnored private var fileTransfersWindow: FileTransfersWindowController?
    @ObservationIgnored private var controllers: [NSWindowController] = []
    /// The computers with an open session window, once for each window.
    private(set) var sessionComputerIDs: [Computer.ID] = []
    /// The video window the user works in.
    private(set) var keyVideoWindow: VideoWindowController?
    /// The session window that was key last, which takes new tabs.
    @ObservationIgnored private weak var lastSession: SessionWindowController?

    var keySession: SessionWindowController? {
        keyVideoWindow as? SessionWindowController
    }

    init(computers: ComputerStore, nearby: NearbyComputers, account: AccountModel, fileTransfers: FileTransferList) {
        self.computers = computers
        self.nearby = nearby
        self.account = account
        self.fileTransfers = fileTransfers
        super.init()
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(windowDidBecomeKey),
            name: NSWindow.didBecomeKeyNotification,
            object: nil
        )
    }

    @objc private func windowDidBecomeKey(_ notification: Notification) {
        let window = notification.object as! NSWindow
        keyVideoWindow = window.windowController as? VideoWindowController
        if let session = window.windowController as? SessionWindowController {
            lastSession = session
            gameControllers.target = session
        }
    }

    /// Opens a session. Sessions of saved computers save the computer after
    /// each sign-in and change, and sessions to a typed address once the user adds them.
    func connect(to computer: Computer, isSaved: Bool) {
        open(makeSession(computer: computer, isSaved: isSaved))
    }

    /// Opens a session as a tab of the session window that was key last, or
    /// in its own window when there is none.
    func connectInNewTab(to computer: Computer, isSaved: Bool) {
        let controller = makeSession(computer: computer, isSaved: isSaved)
        if let tabbedWindow = lastSession?.window {
            tabbedWindow.addTabbedWindow(controller.window!, ordered: .above)
        }
        open(controller)
    }

    private func makeSession(computer: Computer, isSaved: Bool) -> SessionWindowController {
        let controller = SessionWindowController(
            computer: computer,
            isSaved: isSaved,
            computers: computers,
            nearby: nearby,
            account: account,
            fileTransfers: fileTransfers,
            gameControllers: gameControllers
        )
        controller.onClose = { [weak self, weak controller] in
            self?.windowClosed(controller)
        }
        controller.onShowFileTransfers = { [weak self] in
            self?.showFileTransfers()
        }
        return controller
    }

    private func open(_ controller: NSWindowController) {
        controllers.append(controller)
        updateSessionComputerIDs()
        controller.showWindow(nil)
    }

    /// Closes the session windows of a computer, which disconnects their sessions.
    func disconnect(_ computerID: Computer.ID) {
        for case let session as SessionWindowController in controllers where session.computerID == computerID {
            session.close()
        }
    }

    private func updateSessionComputerIDs() {
        sessionComputerIDs = controllers.compactMap { ($0 as? SessionWindowController)?.computerID }
    }

    /// Connects to the saved computer at this address, or else without saving
    /// the computer, and remembers the address for the next connection.
    func connect(to address: HostAddress) {
        if let saved = computers.computers.first(where: { $0.address == address.host && $0.port == address.port }) {
            connect(to: saved, isSaved: true)
            return
        }
        computers.addRecentAddress(address)
        connect(to: Computer(name: address.host, address: address.host, port: address.port), isSaved: false)
    }

    /// Brings the transfers window to the front without taking the keyboard
    /// from the session window, or makes it key when no session window is key.
    func showFileTransfers(makingKey: Bool = false) {
        let controller = fileTransfersWindow ?? FileTransfersWindowController(list: fileTransfers)
        fileTransfersWindow = controller
        if makingKey {
            controller.showWindow(nil)
        } else {
            controller.window?.orderFront(nil)
        }
    }

    func openStreamCapture() {
        let panel = NSOpenPanel()
        panel.message = "Choose an H.264 or HEVC stream in Annex B format (.h264, .264, .h265, .265, .hevc)."
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            let controller = try StreamCaptureWindowController(url: url)
            controller.onClose = { [weak self, weak controller] in
                self?.windowClosed(controller)
            }
            open(controller)
        } catch {
            NSAlert(error: error).runModal()
        }
    }

    private func windowClosed(_ controller: NSWindowController?) {
        controllers.removeAll { $0 === controller }
        updateSessionComputerIDs()
        if keyVideoWindow === controller {
            keyVideoWindow = nil
        }
        if gameControllers.target === controller {
            gameControllers.target = nil
        }
    }
}
