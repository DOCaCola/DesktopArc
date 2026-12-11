// SPDX-License-Identifier: MPL-2.0

import AppKit
import arc_clientFFI
import SwiftUI

/// One window per connection: it connects, verifies the host on first use,
/// signs in, and shows one host display at a time.
@MainActor
final class SessionWindowController: NSWindowController, NSWindowDelegate, NSToolbarDelegate {
    var onClose: (() -> Void)?

    private let computer: Computer
    private let onSignIn: (String) -> Void
    private let videoView: VideoView
    private let decoder: VideoDecoder
    private let statusLabel = NSTextField(labelWithString: "")
    private let displayPopUp = NSPopUpButton(frame: .zero, pullsDown: false)
    private var session: ClientSession?
    private var signInSheet: NSWindow?
    private var signInModel: SignInModel?

    init(computer: Computer, onSignIn: @escaping (String) -> Void) {
        self.computer = computer
        self.onSignIn = onSignIn
        let videoView = VideoView()
        self.videoView = videoView
        decoder = VideoDecoder(
            renderer: videoView.displayLayer.sampleBufferRenderer,
            onVideoSize: { [weak videoView] size in videoView?.videoSize = size },
            onKeyframeNeeded: { [weak videoView] in videoView?.requestKeyframe() }
        )
        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1280, height: 720),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.isReleasedWhenClosed = false
        window.title = computer.name
        super.init(window: window)
        window.delegate = self
        configureContent(of: window)
        configureToolbar(of: window)
        window.center()
        connect()
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    private func configureContent(of window: NSWindow) {
        let content = NSView()
        videoView.frame = content.bounds
        videoView.autoresizingMask = [.width, .height]
        content.addSubview(videoView)

        statusLabel.font = .systemFont(ofSize: 17)
        statusLabel.textColor = .white
        statusLabel.alignment = .center
        statusLabel.translatesAutoresizingMaskIntoConstraints = false
        content.addSubview(statusLabel)
        NSLayoutConstraint.activate([
            statusLabel.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            statusLabel.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            statusLabel.widthAnchor.constraint(lessThanOrEqualTo: content.widthAnchor, constant: -40),
        ])
        window.contentView = content
        window.initialFirstResponder = videoView
    }

    private static func deviceKeyPath() throws -> String {
        let directory = try FileManager.default
            .url(for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
            .appending(path: "DesktopArc", directoryHint: .isDirectory)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        return directory.appending(path: "client-device-key").path(percentEncoded: false)
    }

    private func connect() {
        showStatus("Connecting to \(computer.name)…")
        do {
            let session = try ClientSession.connect(
                host: computer.address,
                port: computer.port,
                keyPath: try Self.deviceKeyPath(),
                delegate: SessionEvents(controller: self)
            )
            // The decoder lives as long as this controller, and the core stops
            // calling the sink when the session disconnects.
            arc_client_set_video_sink(session.videoSinkId(), receiveAccessUnit, Unmanaged.passUnretained(decoder).toOpaque())
            self.session = session
            videoView.session = session
        } catch {
            showStatus(error.localizedDescription)
        }
    }

    // MARK: - Session events

    fileprivate func apply(_ state: SessionState) {
        switch state {
        case .connecting:
            showStatus("Connecting to \(computer.name)…")
        case .certificateFirstUse(let fingerprint):
            confirmCertificate(fingerprint)
        case .signingIn:
            showStatus("Signing in…")
            presentSignIn()
        case .signedIn(let monitors):
            dismissSignIn()
            showMonitors(monitors)
        case .streaming(let display, _, let width, let height):
            hideStatus()
            videoView.display = UInt8(display)
            videoView.videoSize = CGSize(width: Int(width), height: Int(height))
            window?.makeFirstResponder(videoView)
        case .closed(let reason):
            dismissSignIn()
            showStatus(reason)
            displayPopUp.isEnabled = false
            videoView.session = nil
            session = nil
        }
    }

    fileprivate func showError(_ message: String) {
        if let signInModel {
            signInModel.message = message
            signInModel.isSigningIn = false
            return
        }
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = computer.name
        alert.informativeText = message
        alert.beginSheetModal(for: window)
    }

    fileprivate func setCursorShape(_ shape: CursorShape) {
        videoView.setCursorShape(shape)
    }

    fileprivate func setCursorVisible(_ visible: Bool) {
        videoView.setCursorVisible(visible)
    }

    private func confirmCertificate(_ fingerprint: String) {
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = "Verify \(computer.name)"
        alert.informativeText = """
            DesktopArc has not connected to this computer before. Continue only if this is the fingerprint of its host key:

            \(fingerprint)
            """
        alert.addButton(withTitle: "Trust and Continue")
        alert.addButton(withTitle: "Cancel")
        alert.beginSheetModal(for: window) { [weak self] response in
            if response == .alertFirstButtonReturn {
                self?.session?.acceptCertificate(fingerprint: fingerprint)
            } else {
                self?.close()
            }
        }
    }

    private func presentSignIn() {
        guard signInSheet == nil, let window else { return }
        let model = SignInModel(userName: computer.userName)
        let view = SignInView(
            model: model,
            computerName: computer.name,
            onSignIn: { [weak self] in self?.signIn() },
            onCancel: { [weak self] in self?.close() }
        )
        let sheet = NSWindow(contentViewController: NSHostingController(rootView: view))
        signInModel = model
        signInSheet = sheet
        window.beginSheet(sheet)
    }

    private func signIn() {
        guard let signInModel, let session else { return }
        signInModel.isSigningIn = true
        signInModel.message = nil
        onSignIn(signInModel.userName)
        session.signIn(user: signInModel.userName, password: signInModel.password)
    }

    private func dismissSignIn() {
        if let signInSheet {
            window?.endSheet(signInSheet)
        }
        signInSheet = nil
        signInModel = nil
    }

    /// Lists the host's monitors and streams the primary one.
    private func showMonitors(_ monitors: [HostMonitor]) {
        displayPopUp.removeAllItems()
        for monitor in monitors {
            displayPopUp.addItem(withTitle: "\(monitor.name) (\(monitor.width) × \(monitor.height))")
            displayPopUp.lastItem?.tag = Int(monitor.index)
        }
        displayPopUp.isEnabled = monitors.count > 1
        guard let monitor = monitors.first(where: \.primary) ?? monitors.first else {
            showStatus("\(computer.name) has no active display.")
            return
        }
        displayPopUp.selectItem(withTag: Int(monitor.index))
        showStatus("Starting the stream…")
        session?.requestHostDisplay(index: monitor.index)
    }

    @objc private func selectDisplay(_ sender: NSPopUpButton) {
        session?.requestHostDisplay(index: UInt32(sender.selectedTag()))
    }

    private func showStatus(_ text: String) {
        statusLabel.stringValue = text
        statusLabel.isHidden = false
    }

    private func hideStatus() {
        statusLabel.isHidden = true
    }

    // MARK: - Window

    func windowDidResignKey(_ notification: Notification) {
        // The host must not keep keys or buttons down that the Mac released
        // while another window had focus.
        session?.releaseAll()
    }

    func windowWillClose(_ notification: Notification) {
        session?.disconnect()
        onClose?()
    }

    // MARK: - Toolbar

    private func configureToolbar(of window: NSWindow) {
        displayPopUp.target = self
        displayPopUp.action = #selector(selectDisplay)
        displayPopUp.isEnabled = false
        let toolbar = NSToolbar(identifier: "session")
        toolbar.delegate = self
        toolbar.displayMode = .iconOnly
        window.toolbar = toolbar
        window.toolbarStyle = .unifiedCompact
    }

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.flexibleSpace, .display, .disconnect]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        toolbarDefaultItemIdentifiers(toolbar)
    }

    func toolbar(
        _ toolbar: NSToolbar,
        itemForItemIdentifier itemIdentifier: NSToolbarItem.Identifier,
        willBeInsertedIntoToolbar flag: Bool
    ) -> NSToolbarItem? {
        let item = NSToolbarItem(itemIdentifier: itemIdentifier)
        switch itemIdentifier {
        case .display:
            item.label = "Display"
            item.view = displayPopUp
        case .disconnect:
            item.label = "Disconnect"
            item.image = NSImage(systemSymbolName: "xmark.circle", accessibilityDescription: "Disconnect")
            item.target = self
            item.action = #selector(NSWindowController.close)
        default:
            return nil
        }
        return item
    }
}

private extension NSToolbarItem.Identifier {
    static let display = NSToolbarItem.Identifier("display")
    static let disconnect = NSToolbarItem.Identifier("disconnect")
}

/// Video sink of the core's media ABI, called on the core's media thread with
/// one access unit in Annex B format. A top-level function, because a closure
/// written inside the controller would inherit its main actor isolation.
private func receiveAccessUnit(
    context: UnsafeMutableRawPointer?,
    display: UInt32,
    codec: UInt32,
    keyframe: Bool,
    captureMicroseconds: UInt64,
    data: UnsafePointer<UInt8>?,
    length: Int
) {
    let decoder = Unmanaged<VideoDecoder>.fromOpaque(context!).takeUnretainedValue()
    decoder.decode(
        UnsafeRawBufferPointer(start: data, count: length),
        codec: VideoCodecID(rawValue: codec)!,
        keyframe: keyframe,
        captureMicroseconds: captureMicroseconds
    )
}

/// Receives session callbacks on the core's threads and moves them to the
/// main thread in order. It holds the window controller weakly, because the
/// session it belongs to holds it strongly.
private final class SessionEvents: SessionDelegate {
    private weak let controller: SessionWindowController?

    init(controller: SessionWindowController) {
        self.controller = controller
    }

    func onState(state: SessionState) {
        deliver { $0.apply(state) }
    }

    func onCursorShape(hash: UInt64, width: UInt32, height: UInt32, hotspotX: Int32, hotspotY: Int32, argb: Data, inversionMask: Data) {
        let shape = CursorShape(
            width: Int(width),
            height: Int(height),
            hotspot: CGPoint(x: Int(hotspotX), y: Int(hotspotY)),
            argb: Array(argb),
            inversionMask: Array(inversionMask)
        )
        deliver { $0.setCursorShape(shape) }
    }

    func onCursorPosition(display: UInt32, x: UInt16, y: UInt16, visible: Bool) {
        deliver { $0.setCursorVisible(visible) }
    }

    func onError(message: String) {
        deliver { $0.showError(message) }
    }

    private func deliver(_ action: @escaping @MainActor (SessionWindowController) -> Void) {
        DispatchQueue.main.async { [controller] in
            MainActor.assumeIsolated {
                if let controller {
                    action(controller)
                }
            }
        }
    }
}
