// SPDX-License-Identifier: MPL-2.0

import AppKit
import arc_clientFFI
import os
import SwiftUI

/// One window per connection: it connects, verifies the host on first use,
/// signs in, and shows one host display at a time.
@MainActor
final class SessionWindowController: NSWindowController, NSWindowDelegate, NSToolbarDelegate {
    /// Records when each step of a connection happens, so slow steps show
    /// up in the unified log with their timestamps.
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "session")

    var onClose: (() -> Void)?

    /// The computer as it will be saved after a successful sign-in.
    private var computer: Computer
    private let onSignedIn: (Computer) -> Void
    private let videoView: VideoView
    private let decoder: VideoDecoder
    private let statusLabel = NSTextField(labelWithString: "")
    private let displayPopUp = NSPopUpButton(frame: .zero, pullsDown: false)
    private var session: ClientSession?
    private var signInSheet: NSWindow?
    private var signInModel: SignInModel?

    init(computer: Computer, onSignedIn: @escaping (Computer) -> Void) {
        self.computer = computer
        self.onSignedIn = onSignedIn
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
        return directory.appending(path: "client-device-key").path(percentEncoded: false)
    }

    private func connect() {
        showStatus("Connecting to \(computer.name)…")
        let keyPath: String
        do {
            keyPath = try Self.deviceKeyPath()
        } catch {
            showStatus(error.localizedDescription)
            return
        }
        let config = ClientConfig(
            host: computer.address,
            port: computer.port,
            keyPath: keyPath,
            deviceName: Host.current().localizedName ?? "Mac",
            pinnedFingerprint: computer.pinnedFingerprint,
            hevc: true
        )
        let session = ClientSession.connect(config: config, delegate: SessionEvents(controller: self))
        Self.logger.notice("Session \(session.id()) connecting")
        // The decoder lives as long as this controller, which removes the
        // sink before it lets go of the session.
        arc_client_set_video_sink(session.id(), receiveAccessUnit, Unmanaged.passUnretained(decoder).toOpaque())
        self.session = session
        videoView.session = session
    }

    // MARK: - Session events

    fileprivate func apply(_ state: SessionState) {
        switch state {
        case .connecting:
            Self.logger.notice("Connecting")
            showStatus("Connecting to \(computer.name)…")
        case .awaitingSignIn(let host, let options):
            Self.logger.notice("Host answered, awaiting sign-in")
            awaitSignIn(host: host, options: options)
        case .signInFailed(let message, let retryAfterSeconds):
            Self.logger.notice("Sign-in failed: \(message, privacy: .public)")
            let text = retryAfterSeconds > 0 ? "\(message) Try again in \(retryAfterSeconds) seconds." : message
            if let signInModel {
                signInModel.message = text
                signInModel.isSigningIn = false
            } else {
                // The host no longer knows this Mac as a paired device.
                computer.isPaired = false
                presentSignIn(message: text)
            }
        case .signedIn(_, _, let monitors):
            Self.logger.notice("Signed in, \(monitors.count) monitors")
            dismissSignIn()
            onSignedIn(computer)
            showMonitors(monitors)
        case .streaming(let displays, let notice):
            Self.logger.notice("Streaming \(displays.count) displays")
            // Phase 1 streams one host display at a time.
            guard let display = displays.first else { return }
            hideStatus()
            videoView.display = display.display
            videoView.videoSize = CGSize(width: Int(display.width), height: Int(display.height))
            window?.makeFirstResponder(videoView)
            if !notice.isEmpty {
                showMessage(notice)
            }
        case .closed(let reason):
            Self.logger.notice("Closed: \(reason, privacy: .public)")
            dismissSignIn()
            showStatus(reason)
            displayPopUp.isEnabled = false
            videoView.session = nil
            session = nil
        }
    }

    fileprivate func showMessage(_ message: String) {
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = computer.name
        alert.informativeText = message
        alert.beginSheetModal(for: window)
    }

    fileprivate func addCursorShape(_ shape: CursorShape) {
        videoView.addCursorShape(shape)
    }

    fileprivate func showCachedCursorShape(hash: UInt64) {
        videoView.showCachedCursorShape(hash: hash)
    }

    fileprivate func setCursorVisible(_ visible: Bool) {
        videoView.setCursorVisible(visible)
    }

    /// Paired Macs sign in without a password. Otherwise the user compares
    /// the fingerprint of a new host before entering a password, because
    /// signing in accepts the host and pins its key.
    private func awaitSignIn(host: HostIdentity, options: [SignInOption]) {
        computer.pinnedFingerprint = host.fingerprint
        if computer.isPaired, options.contains(.pairedDevice) {
            showStatus("Signing in…")
            session?.signInPairedDevice()
        } else if host.firstUse {
            confirmHost(host)
        } else {
            presentSignIn(message: nil)
        }
    }

    private func confirmHost(_ host: HostIdentity) {
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = "Verify \(host.name)"
        alert.informativeText = """
            This is the first connection to this computer. Continue only if this fingerprint matches the one the host shows:

            \(host.fingerprintDisplay)
            """
        alert.addButton(withTitle: "Continue")
        alert.addButton(withTitle: "Cancel")
        alert.beginSheetModal(for: window) { [weak self] response in
            if response == .alertFirstButtonReturn {
                self?.presentSignIn(message: nil)
            } else {
                self?.close()
            }
        }
    }

    private func presentSignIn(message: String?) {
        guard signInSheet == nil, let window else { return }
        showStatus("Signing in…")
        let model = SignInModel(userName: computer.userName)
        model.message = message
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
        computer.userName = signInModel.userName
        computer.isPaired = signInModel.pairDevice
        session.signIn(userName: signInModel.userName, password: signInModel.password, pairDevice: signInModel.pairDevice)
    }

    private func dismissSignIn() {
        if let signInSheet {
            window?.endSheet(signInSheet)
        }
        signInSheet = nil
        signInModel = nil
    }

    /// Lists the host's monitors and streams the primary one.
    private func showMonitors(_ monitors: [HostMonitorInfo]) {
        displayPopUp.removeAllItems()
        for monitor in monitors {
            let name = monitor.name.isEmpty ? "Display \(monitor.index + 1)" : monitor.name
            displayPopUp.addItem(withTitle: "\(name) (\(monitor.width) × \(monitor.height))")
            displayPopUp.lastItem?.tag = Int(monitor.index)
        }
        displayPopUp.isEnabled = monitors.count > 1
        guard let monitor = monitors.first(where: \.primary) ?? monitors.first else {
            showStatus("\(computer.name) has no active display.")
            return
        }
        displayPopUp.selectItem(withTag: Int(monitor.index))
        showStatus("Starting the stream…")
        session?.requestHostDisplay(monitorIndex: monitor.index)
    }

    @objc private func selectDisplay(_ sender: NSPopUpButton) {
        session?.requestHostDisplay(monitorIndex: UInt32(sender.selectedTag()))
    }

    @objc private func sendSecureAttention(_ sender: Any?) {
        session?.secureAttention()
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
        videoView.releaseAll()
    }

    func windowWillClose(_ notification: Notification) {
        if let session {
            // No frame reaches the decoder once this returns.
            arc_client_set_video_sink(session.id(), nil, nil)
            session.disconnect()
        }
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
        [.flexibleSpace, .display, .secureAttention, .disconnect]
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
        case .secureAttention:
            item.label = "Ctrl+Alt+Del"
            item.toolTip = "Send Ctrl+Alt+Del"
            item.image = NSImage(systemSymbolName: "lock.shield", accessibilityDescription: "Send Ctrl+Alt+Del")
            item.target = self
            item.action = #selector(sendSecureAttention)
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
    static let secureAttention = NSToolbarItem.Identifier("secureAttention")
    static let disconnect = NSToolbarItem.Identifier("disconnect")
}

/// Video sink of the core's media ABI, called on the session's thread with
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

/// Receives session callbacks on the session's thread and moves them to the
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

    func onCursorImage(image: CursorImage) {
        let shape = CursorShape(
            hash: image.hash,
            width: Int(image.width),
            height: Int(image.height),
            hotspot: CGPoint(x: Int(image.hotspotX), y: Int(image.hotspotY)),
            argb: Array(image.argb),
            inversionMask: Array(image.inversionMask)
        )
        deliver { $0.addCursorShape(shape) }
    }

    func onCursorCached(hash: UInt64) {
        deliver { $0.showCachedCursorShape(hash: hash) }
    }

    func onCursorPosition(position: CursorPlacement) {
        let visible = position.visible
        deliver { $0.setCursorVisible(visible) }
    }

    func onError(message: String) {
        deliver { $0.showMessage(message) }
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
