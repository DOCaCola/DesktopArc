// SPDX-License-Identifier: MPL-2.0

import AppKit
import AVFoundation
import os
import SwiftUI

/// What the Session and View menus show for a session window.
@MainActor
@Observable
final class SessionMenuState {
    var monitors: [HostMonitorInfo] = []
    /// The host monitors the session asked for, in the order of display numbers.
    var shownMonitors: [UInt32] = []
    /// The user chose All Displays, so a monitor the host turns on or gets
    /// plugged in joins the session, also one that it lost before.
    var showsAllDisplays = false
    /// What the host can do with virtual displays, nil while it offers none.
    var virtualDisplayOffer: VirtualDisplayOffer?
    /// The session shows a virtual display.
    var showsVirtualDisplay = false
    /// Host displays after the first show in windows of their own.
    var hasDisplayWindows = false
    var display: DisplaySettings
    var isStreaming = false
    /// Known once the host answered.
    var hostPlatform: HostPlatform?
    /// The keyboard settings the session applies, known once the host answered.
    var keyboard: KeyboardSettings?
    /// Send keys entries for the host's platform, known once the host answered.
    var sendKeys: [SendKeysGroup] = []
    /// The host's lock keys, reported after sign-in and on every change.
    var lockKeys: LockKeyState?
    /// System shortcuts such as Command-Tab go to the host.
    var capturesSystemShortcuts = UserDefaults.standard.bool(forKey: AppSettings.systemShortcutsInSessions)
    var stream: StreamSettings
    var clipboard: ClipboardSettings
    var fileTransfer: FileTransferSettings
    var sound: SoundSettings
    /// Refresh rate of the screen the window is on, for Match Display.
    var screenRate = 60
    /// The statistics overlay shows over the video.
    var showsStatistics = UserDefaults.standard.bool(forKey: AppSettings.showsStatistics)
    /// The window is in full screen, in its own Space or on the current desktop.
    var isFullScreen = false
    /// The session asks the host for view only, so it sends no input.
    var isObserving: Bool
    /// The host takes this session's input, reported after sign-in and on every change.
    var ownsInput = false
    /// The clients of a shared session, design document 18, including this one.
    var participants: [SessionParticipant] = []
    /// What the host's foreground app does with the cursor, reported after
    /// sign-in and on every change.
    var captureHint: CaptureHint?
    /// The video view sends relative mouse motion.
    var capturesMouse = false
    /// The host's sound outputs, reported after sign-in and on every change.
    var hostAudioEndpoints: [HostAudioEndpoint]?
    /// The host's cable for the microphone, reported with the sound outputs.
    var hostMicrophoneCable: HostMicrophoneCable?
    /// The session takes the microphone, which it does while the settings
    /// turn it on and this Mac controls the host.
    var isMicrophoneSending = false
    /// The host knows this Mac as a paired device, so it can remove that access.
    var isPaired = false
    /// The host injects pen input, reported at sign-in.
    var hostTakesPen = false
    /// The host signs in accounts at its sign-in and lock screens, reported at sign-in.
    var hostSignsInAtConsole = false
    /// The computer is in the computer list, so sessions save changes to it.
    var isSaved: Bool

    init(
        isSaved: Bool,
        isObserving: Bool,
        stream: StreamSettings,
        clipboard: ClipboardSettings,
        fileTransfer: FileTransferSettings,
        sound: SoundSettings,
        display: DisplaySettings
    ) {
        self.isSaved = isSaved
        self.isObserving = isObserving
        self.stream = stream
        self.clipboard = clipboard
        self.fileTransfer = fileTransfer
        self.sound = sound
        self.display = display
    }

    /// The monitors that All Displays streams, as many as a session can show.
    var allMonitorIndexes: [UInt32] {
        monitors.prefix(SessionWindowController.maxDisplays).map(\.index)
    }

    /// The host reported its sound outputs without a cable for the microphone.
    var lacksMicrophoneCable: Bool {
        hostAudioEndpoints != nil && hostMicrophoneCable == nil
    }

    /// Files go to the host while video runs, this Mac controls the host,
    /// and the computer's settings send files.
    var canSendFiles: Bool {
        isStreaming && ownsInput && fileTransfer.direction.sendsToHost
    }

    /// Other people see the session too.
    var isShared: Bool {
        participants.count > 1
    }

    /// This Mac may take control from the person who has it.
    var canTakeControl: Bool {
        isStreaming && !ownsInput && participants.contains { $0.isYou && $0.role != .viewer }
    }
}

/// A message over the video that leaves all mouse events to the video. It has
/// a color of its own, because a material shows the windows and the wallpaper
/// behind the session window.
final class OverlayView: NSView {
    init(cornerRadius: CGFloat) {
        super.init(frame: .zero)
        wantsLayer = true
        layer!.cornerRadius = cornerRadius
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override var wantsUpdateLayer: Bool { true }

    override func updateLayer() {
        layer!.backgroundColor = NSColor.windowBackgroundColor.cgColor
    }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

/// Banners over the top of the video that leave all mouse events to the video.
final class BannerStackView: NSStackView {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

/// The content of the banner of a clipboard transfer, with its progress while it runs.
final class ClipboardTransferView: NSStackView {
    private let symbol = NSImageView()
    private let title = NSTextField(labelWithString: "")
    private let progress = NSProgressIndicator()
    private let detail = NSTextField(labelWithString: "")

    init() {
        super.init(frame: .zero)
        symbol.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 22, weight: .regular)
        symbol.contentTintColor = .secondaryLabelColor
        title.font = .systemFont(ofSize: 13, weight: .semibold)
        progress.style = .bar
        progress.controlSize = .small
        progress.minValue = 0
        progress.maxValue = 1
        progress.widthAnchor.constraint(equalToConstant: 220).isActive = true
        detail.font = .monospacedDigitSystemFont(ofSize: NSFont.smallSystemFontSize, weight: .regular)
        detail.textColor = .secondaryLabelColor
        let text = NSStackView(views: [title, progress, detail])
        text.orientation = .vertical
        text.alignment = .leading
        text.spacing = 4
        orientation = .horizontal
        alignment = .centerY
        spacing = 12
        addArrangedSubview(symbol)
        addArrangedSubview(text)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    /// Shows the bytes that arrived so far. A total of 0 stands for an unknown size.
    func showRunning(_ text: String, bytes: UInt64, totalBytes: UInt64) {
        symbol.image = NSImage(systemSymbolName: "doc.on.clipboard", accessibilityDescription: nil)
        title.stringValue = text
        progress.isHidden = false
        detail.isHidden = false
        progress.isIndeterminate = totalBytes == 0
        if totalBytes == 0 {
            progress.startAnimation(nil)
            detail.stringValue = Self.size(bytes)
        } else {
            progress.doubleValue = Double(bytes) / Double(totalBytes)
            detail.stringValue = "\(Self.size(bytes)) of \(Self.size(totalBytes))"
        }
    }

    func showFinished(_ text: String) {
        symbol.image = NSImage(systemSymbolName: "checkmark.circle", accessibilityDescription: nil)
        title.stringValue = text
        progress.stopAnimation(nil)
        progress.isHidden = true
        detail.isHidden = true
    }

    private static func size(_ bytes: UInt64) -> String {
        ByteCountFormatter.string(fromByteCount: Int64(bytes), countStyle: .file)
    }
}

/// The clipboard transfer whose banner the window shows.
private struct ClipboardBanner {
    let direction: TransferDirection
    let sequence: UInt64
    let isImage: Bool
    let banner: OverlayView
    let view: ClipboardTransferView
}

extension LockKeyState {
    /// Whether the lock key that a Send keys entry toggles is on, nil for other entries.
    func isOn(_ action: SendKeysAction) -> Bool? {
        guard case .keys(let usages) = action, usages.count == 1 else { return nil }
        switch usages[0] {
        case 0x39: return capsLock
        case 0x53: return numLock
        case 0x47: return scrollLock
        default: return nil
        }
    }
}

/// One window per connection: it connects, verifies the host on first use,
/// signs in, and shows one host display at a time.
@MainActor
final class SessionWindowController: NSWindowController, NSWindowDelegate, NSToolbarDelegate, NSMenuItemValidation,
    NSMenuDelegate, VideoWindowController, GameControllerTarget, SharingTarget
{
    /// Where a connection attempt goes.
    private enum Route: Equatable {
        /// A direct-mode connection to the host name or IP address.
        case address(String)
        /// A brokered session with the host of this device ID in the account.
        case account(deviceID: String)
    }

    /// Records when each step of a connection happens, so slow steps show
    /// up in the unified log with their timestamps.
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "session")
    /// The host streams up to four displays to a session.
    static let maxDisplays = 4

    var onClose: (() -> Void)?
    /// Called when `activity` changes.
    var onActivityChange: (() -> Void)?
    var onShowFileTransfers: (() -> Void)?
    /// Called after the windows of the further displays closed.
    var onDisplayWindowsClose: (() -> Void)?
    let menuState: SessionMenuState
    /// Shows the first streamed display and takes the keyboard.
    let videoView: VideoView
    var sessionWindow: SessionWindowController? { self }
    private let arrangementView: DisplayArrangementView

    /// The session's copy of the computer. A saved computer takes what the
    /// session learns at sign-in and the keyboard settings the session changes.
    private var computer: Computer
    var computerID: Computer.ID { computer.id }
    private let computers: ComputerStore
    private let nearby: NearbyComputers
    private let account: AccountModel
    /// What the session does. Nil while the window shows an ended session.
    private(set) var activity: SessionActivity? {
        didSet {
            if activity != oldValue {
                onActivityChange?()
            }
        }
    }
    /// Where the current connection attempt goes.
    private var route = Route.address("")
    private let decoders: DisplayDecoders
    /// Display numbers of the stream that runs.
    private var streamedDisplays: [UInt32] = []
    /// The codec and color format of each streamed display, for the statistics overlay.
    private var streamFormats: [UInt32: String] = [:]
    /// Blurs the video while no stream runs, under the status and the buttons that connect again.
    private let statusPanel = NSVisualEffectView()
    private let statusLabel = NSTextField(wrappingLabelWithString: "")
    /// Offered after the session ended.
    private let reconnectButton = NSButton(title: "Reconnect", target: nil, action: nil)
    /// Offered when the host did not answer and reported adapter addresses before.
    private let wakeButton = NSButton(title: "Wake and Connect", target: nil, action: nil)
    private let statisticsLabel = NSTextField(labelWithString: "")
    private let statisticsOverlay = OverlayView(cornerRadius: 8)
    /// Messages, the session end warning and short notes at the top of the window, oldest first.
    private let banners = BannerStackView()
    /// Shows a clipboard transfer while it runs and for a moment after it finished.
    private var clipboardBanner: ClipboardBanner?
    /// Seconds in a row in which the network carried less than a fixed rate.
    private var congestedSeconds = 0
    private let displayPopUp = NSPopUpButton(frame: .zero, pullsDown: false)
    private let sendKeysToolbarMenu = NSMenu(title: "Send Keys")
    private var session: StreamSession?
    fileprivate weak var sessionEvents: SessionEvents?
    private var clipboard: ClipboardSharing?
    private let fileTransfers: FileTransferList
    private let gameControllers: GameControllers
    /// The transfers of the current connection attempt's session.
    private var transfers: SessionTransfers?
    /// Plays the host's sound while video runs, and records the microphone while the session takes it.
    private var sessionAudio: SessionAudio?
    /// The speakers of the current connection, which the hello told the host.
    private var speakers = SpeakerLayout.stereo
    private var signInSheet: NSWindow?
    private var signInModel: SignInModel?
    /// The sign-in methods the host's hello offers.
    private var signInOptions: [SignInOption] = []
    /// Keeps the Mac's display awake while video runs.
    private var displaySleepActivity: NSObjectProtocol?
    /// The host stopped the video because the window is minimized or covered.
    private var isVideoPaused = false
    /// A pause that waits for the window to stay hidden, because a sheet or
    /// a Space switch hides it only for a moment and a resume costs a keyframe.
    private var pendingPause: Task<Void, Never>?
    private static let pauseDelay = Duration.milliseconds(500)
    /// The window's frame and style before full screen on the current
    /// desktop, nil outside of it.
    private var desktopFullScreen: (frame: NSRect, style: NSWindow.StyleMask)?
    /// The folder for the host's logs of the last request.
    private var hostLogFolder: URL?
    /// After a wake request, connection attempts that find no host repeat
    /// until this time, because the host takes a while to start up.
    private var wakeDeadline: ContinuousClock.Instant?
    private var wakeRetry: Task<Void, Never>?
    private static let wakeTimeout = Duration.seconds(120)
    private static let wakeRetryDelay = Duration.seconds(3)
    /// A virtual display follows the window once its size stayed the same this long.
    private static let resizeDelay = Duration.milliseconds(500)
    private var pendingResize: Task<Void, Never>?
    /// The displays of the last virtual display request, empty while the session shows host monitors.
    private var virtualDisplays: [PlacedVirtualDisplay] = []
    /// An app on the host, such as a game, set the mode of a streamed
    /// display. Window and screen changes leave the host's resolution
    /// alone then, and the video scales to the window.
    private var hostAppSetsResolution = false
    /// Windows of the host displays after the first, while they show in windows of their own.
    private var displayWindows: [DisplayWindowController] = []
    /// The banner that counts down to the end the host announced, and its countdown.
    private var endWarning: (banner: OverlayView, countdown: Task<Void, Never>)?
    private var cursorShapes = CursorShapeCache()

    init(
        computer: Computer,
        isSaved: Bool,
        computers: ComputerStore,
        nearby: NearbyComputers,
        account: AccountModel,
        fileTransfers: FileTransferList,
        gameControllers: GameControllers
    ) {
        self.computer = computer
        self.computers = computers
        self.nearby = nearby
        self.account = account
        self.fileTransfers = fileTransfers
        self.gameControllers = gameControllers
        menuState = SessionMenuState(
            isSaved: isSaved,
            isObserving: computer.startsObserving == true,
            stream: computer.stream ?? StreamSettings(),
            clipboard: computer.clipboard ?? ClipboardSettings(),
            fileTransfer: computer.fileTransfer ?? FileTransferSettings(),
            sound: computer.sound ?? SoundSettings(),
            display: computer.display ?? DisplaySettings()
        )
        let videoViews = (0..<Self.maxDisplays).map { _ in VideoView() }
        for view in videoViews.dropFirst() {
            view.handlesKeyboard = false
        }
        videoView = videoViews[0]
        arrangementView = DisplayArrangementView(videoViews: videoViews)
        decoders = DisplayDecoders(decoders: videoViews.map { view in
            VideoDecoder(
                presenter: view.presenter,
                onVideoSize: { [weak view] size in view?.videoSize = size },
                onKeyframeNeeded: { [weak view] in view?.requestKeyframe() }
            )
        })
        let window = SessionWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1280, height: 720),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.isReleasedWhenClosed = false
        window.title = computer.name
        window.collectionBehavior.insert(.fullScreenPrimary)
        // Session windows join each other's tabs, also when macOS prefers tabs.
        window.tabbingIdentifier = "DesktopArc Session"
        super.init(window: window)
        window.session = self
        setCapturesSystemShortcuts(menuState.capturesSystemShortcuts)
        applyColorMatching()
        videoView.onMouseCaptureChange = { [weak self] captures in
            self?.mouseCaptureChanged(captures)
        }
        window.delegate = self
        configureContent(of: window)
        configureToolbar(of: window)
        window.center()
        if isSaved {
            restoreFrame()
        }
        followSavedSettings()
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(screensDidChange),
            name: NSApplication.didChangeScreenParametersNotification,
            object: nil
        )
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(followCursorSize),
            name: UserDefaults.didChangeNotification,
            object: nil
        )
        connectToComputer()
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    private func configureContent(of window: NSWindow) {
        let content = SessionContentView()
        content.acceptsFiles = { [weak self] in self?.menuState.canSendFiles == true }
        content.onDropFiles = { [weak self] urls in self?.sendFiles(urls) }
        arrangementView.frame = content.bounds
        arrangementView.autoresizingMask = [.width, .height]
        content.addSubview(arrangementView)

        statusLabel.font = .systemFont(ofSize: 17)
        statusLabel.alignment = .center
        statusLabel.preferredMaxLayoutWidth = 520
        reconnectButton.target = self
        reconnectButton.action = #selector(connectToComputer)
        reconnectButton.keyEquivalent = "\r"
        reconnectButton.isHidden = true
        wakeButton.target = self
        wakeButton.action = #selector(wakeAndConnect)
        wakeButton.isHidden = true
        let statusStack = NSStackView(views: [statusLabel, reconnectButton, wakeButton])
        statusStack.orientation = .vertical
        statusStack.spacing = 16
        statusStack.translatesAutoresizingMaskIntoConstraints = false
        statusPanel.material = .hudWindow
        statusPanel.blendingMode = .withinWindow
        statusPanel.state = .active
        statusPanel.appearance = NSAppearance(named: .darkAqua)
        statusPanel.frame = content.bounds
        statusPanel.autoresizingMask = [.width, .height]
        statusPanel.addSubview(statusStack)
        content.addSubview(statusPanel)
        NSLayoutConstraint.activate([
            statusStack.centerXAnchor.constraint(equalTo: statusPanel.centerXAnchor),
            statusStack.centerYAnchor.constraint(equalTo: statusPanel.centerYAnchor),
            statusStack.widthAnchor.constraint(lessThanOrEqualTo: statusPanel.widthAnchor, constant: -40),
        ])

        statisticsLabel.font = .monospacedDigitSystemFont(ofSize: NSFont.smallSystemFontSize, weight: .regular)
        statisticsLabel.maximumNumberOfLines = 0
        statisticsLabel.stringValue = "Waiting for statistics…"
        statisticsLabel.translatesAutoresizingMaskIntoConstraints = false
        statisticsOverlay.translatesAutoresizingMaskIntoConstraints = false
        statisticsOverlay.addSubview(statisticsLabel)
        // Statistics show while video runs.
        statisticsOverlay.isHidden = true
        content.addSubview(statisticsOverlay)
        NSLayoutConstraint.activate([
            statisticsLabel.leadingAnchor.constraint(equalTo: statisticsOverlay.leadingAnchor, constant: 10),
            statisticsLabel.trailingAnchor.constraint(equalTo: statisticsOverlay.trailingAnchor, constant: -10),
            statisticsLabel.topAnchor.constraint(equalTo: statisticsOverlay.topAnchor, constant: 8),
            statisticsLabel.bottomAnchor.constraint(equalTo: statisticsOverlay.bottomAnchor, constant: -8),
            statisticsOverlay.leadingAnchor.constraint(equalTo: content.safeAreaLayoutGuide.leadingAnchor, constant: 12),
            statisticsOverlay.topAnchor.constraint(equalTo: content.safeAreaLayoutGuide.topAnchor, constant: 12),
        ])

        banners.orientation = .vertical
        banners.spacing = 8
        banners.translatesAutoresizingMaskIntoConstraints = false
        content.addSubview(banners)
        NSLayoutConstraint.activate([
            banners.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            banners.topAnchor.constraint(equalTo: content.safeAreaLayoutGuide.topAnchor, constant: 12),
            banners.widthAnchor.constraint(lessThanOrEqualTo: content.widthAnchor, constant: -40),
        ])
        window.contentView = content
        window.initialFirstResponder = videoView
    }

    /// Each saved computer's window opens where and as large as it was last time.
    private func restoreFrame() {
        window?.setFrameAutosaveName("Session \(computer.id.uuidString)")
    }

    /// Connects to the computer's address, or through the account for a
    /// computer of the account that has no address.
    @objc private func connectToComputer() {
        guard computer.address.isEmpty else {
            connect(.address(computer.address))
            return
        }
        guard let host = account.host(matching: computer) else {
            showStatus("\(computer.name) has no address, and your account lists no such computer. Sign in to the account in Settings > Account.")
            return
        }
        connect(.account(deviceID: host.deviceId))
    }

    private func connect(_ route: Route) {
        showStatus(connectingStatus)
        reconnectButton.isHidden = true
        wakeButton.isHidden = true
        self.route = route
        virtualDisplays = []
        hostAppSetsResolution = false
        stopClipboard()
        let destination: StreamSession.Destination
        switch route {
        case .address(let host):
            do {
                destination = .direct(host: host, port: computer.port, fingerprint: computer.pinnedFingerprint,
                                      keyPath: try DeviceIdentity.keyPath())
            } catch {
                showStatus(error.localizedDescription)
                reconnectButton.isHidden = false
                return
            }
        case .account(let deviceID):
            guard let connection = account.account, let host = account.hosts.first(where: { $0.deviceId == deviceID }) else {
                showStatus("The account no longer lists \(computer.name).")
                reconnectButton.isHidden = false
                return
            }
            // A stored pin always takes precedence over a fresh directory listing.
            destination = .brokered(account: connection, deviceID: deviceID,
                                    fingerprint: computer.pinnedFingerprint ?? host.fingerprint)
        }
        speakers = SessionAudio.speakers()
        let hostClipboard = HostClipboard()
        let transfers = SessionTransfers(computerName: computer.name, list: fileTransfers)
        transfers.onUpdate = { [weak self] item, update in
            self?.showFileTransfer(item, update)
        }
        let events = SessionEvents(controller: self, decoders: decoders, hostClipboard: hostClipboard, transfers: transfers)
        let session: StreamSession
        do {
            session = try StreamSession(
                deviceName: Host.current().localizedName ?? "Mac",
                codec: Self.codec(menuState.stream.codec ?? .automatic).preference,
                colorFormat: (menuState.stream.colorFormat ?? .yuv420).format,
                decoders: DecoderFormats.supported, speakers: speakers,
                screens: Self.clientScreens(first: window?.screen ?? NSScreen.main),
                sharing: events, authentication: .interactive, chooseDisplays: true,
                onState: events.onState
            )
        } catch {
            showStatus("The session could not be initialized. \(error.localizedDescription)")
            reconnectButton.isHidden = false
            return
        }
        Self.logger.notice("Session \(session.id) connecting")
        sessionEvents = events
        session.setClipboardOptions(options: menuState.clipboard.options)
        session.setFileOptions(options: menuState.fileTransfer.options)
        if menuState.isObserving { session.setObserving(observing: true) }
        // The decoders live as long as this controller, which removes the
        // sink before it lets go of the session.
        arc_client_set_video_sink(session.id, receiveAccessUnit, Unmanaged.passUnretained(decoders).toOpaque())
        self.session = session
        activity = .connecting
        transfers.session = session
        self.transfers = transfers
        gameControllers.update()
        // Clipboard changes before the sign-in wait in the core until it completes.
        let clipboard = ClipboardSharing(
            session: session,
            host: hostClipboard,
            settings: menuState.clipboard,
            fileSettings: menuState.fileTransfer
        )
        clipboard.onMessage = { [weak self] message in
            self?.showMessage(message)
        }
        self.clipboard = clipboard
        // The core sends the settings after sign-in and after every resume.
        applyVideoSettings()
        session.setAudioSettings(settings: menuState.sound.audioSettings)
        applyMicrophone()
        // The session worker delivers .closed once, after detaching the sink.
        Task {
            do {
                try await session.run(destination)
            } catch {
                Self.logger.error("Session \(session.id) ended with \(String(describing: error), privacy: .private)")
            }
        }
    }

    /// A saved computer that also advertises on the local network keeps its
    /// own address, and a connection there that did not reach the host
    /// tries the advertised address once. Returns whether it started that connection.
    private func connectToAdvertisedAddress() -> Bool {
        guard let session, menuState.isSaved,
              let advertised = nearby.host(matching: computer)?.connectAddress, Route.address(advertised) != route
        else {
            return false
        }
        Self.logger.notice("Trying the address the host advertises on the local network")
        // The failed session sends no more frames.
        arc_client_set_video_sink(session.id, nil, nil)
        connect(.address(advertised))
        return true
    }

    /// A computer that did not answer at its address and is online in the
    /// account connects through the account. Returns whether it started that connection.
    private func connectThroughAccount() -> Bool {
        guard let session, case .address = route, let host = account.host(matching: computer), host.online else {
            return false
        }
        Self.logger.notice("Connecting through the account")
        // The failed session sends no more frames.
        arc_client_set_video_sink(session.id, nil, nil)
        connect(.account(deviceID: host.deviceId))
        return true
    }

    private var connectingStatus: String {
        wakeDeadline == nil ? "Connecting to \(computer.name)…" : "Waiting for \(computer.name) to wake up…"
    }

    /// Wakes the host with magic packets and connects once it answers.
    @objc private func wakeAndConnect() {
        guard computer.wake() else { return }
        wakeDeadline = .now + Self.wakeTimeout
        connectToComputer()
    }

    /// A host that is still starting up after a wake request gets another
    /// connection attempt after a pause. Returns whether it scheduled one.
    private func connectWhileWaking() -> Bool {
        guard let session, let wakeDeadline, ContinuousClock.now < wakeDeadline else { return false }
        // The failed session sends no more frames.
        arc_client_set_video_sink(session.id, nil, nil)
        wakeRetry = Task { [weak self] in
            do {
                try await Task.sleep(for: Self.wakeRetryDelay)
            } catch {
                return
            }
            guard let self else { return }
            connectToComputer()
        }
        return true
    }

    // MARK: - Session events

    fileprivate func apply(_ state: StreamEvent) {
        switch state {
        case .compareHostKey(let key):
            confirmHost(key)
        case .audioEndpoints(let endpoints, let cable):
            showHostAudioEndpoints(endpoints, microphoneCable: cable)
        case .inputOwnership(let granted):
            showInputOwnership(granted)
        case .gamepadStatus(let index, let attached, let emulated, let message):
            showGamepadStatus(index: index, attached: attached, emulated: emulated, message: message)
        case .gamepadFeedback(let feedback):
            applyGamepadFeedback(feedback)
        case .lockKeys(let keys):
            showLockKeys(keys)
        case .captureHint(let hint):
            applyCaptureHint(hint)
        case .microphoneSending(let sending):
            showMicrophoneSending(sending)
        case .microphoneUnavailable(let message):
            showMicrophoneUnavailable(message)
        case .participants(let people):
            showParticipants(people)
        case .partnerPointer(let pointer):
            showPartnerPointer(pointer)
        case .cursor(let image):
            addCursorShape(image)
        case .cursorHash(let hash):
            showCachedCursorShape(hash: hash)
        case .cursorPosition(let position):
            setCursorPosition(position)
        case .hostLog(let name, let size, let text):
            saveHostLog(name: name, size: size, text: text)
        case .endWarning(let reason, let secondsLeft, let withdrawn):
            showSessionEndWarning(reason, secondsLeft: secondsLeft, withdrawn: withdrawn)
        case .statistics(let stats):
            showStatistics(stats)
        case .interrupted(let silent):
            showConnectionInterrupted(silent)
        case .hostError(let message):
            // The sign-in sheet stays up until the host offers its displays.
            if let signInModel {
                signInModel.isAwaitingAnswer = false
                signInModel.message = message
            } else {
                if !menuState.isStreaming {
                    showStatus(message)
                }
                // A surviving display can hide the status panel immediately.
                showMessage(message)
            }
        case .consoleSignInResult(let signedIn, let message):
            showConsoleSignInResult(signedIn: signedIn, message: message)
        case .sharing:
            preconditionFailure("Clipboard and file events must be delivered on the session worker")
        case .connecting:
            Self.logger.notice("Connecting")
            showStatus(connectingStatus)
        case .awaitingSignIn(let host, let options):
            Self.logger.notice("Host answered, awaiting sign-in")
            awaitSignIn(host: host, options: options)
        case .signInFailed(let failure, let message, let retryAfterSeconds):
            Self.logger.notice("Sign-in failed, \(String(describing: failure), privacy: .public): \(message, privacy: .private)")
            if failure == .notPaired {
                // The host no longer knows this Mac as a paired device.
                computer.isPaired = false
            }
            let text = signInFailureText(failure, message: message, retryAfterSeconds: retryAfterSeconds)
            if let signInModel {
                signInModel.message = text
                signInModel.isSigningIn = false
                signInModel.isAwaitingAnswer = false
            } else {
                presentSignIn(message: text)
            }
        case .awaitingApproval:
            Self.logger.notice("The host asks the person signed in there")
            signInModel?.isAwaitingAnswer = true
        case .signedIn(
            _, _, let monitors, let macAddresses, let virtualDisplay, let virtualDisplayAbsence, let penInput,
            _, _, let hostChoosesCodec, let consoleSignIn
        ):
            Self.logger.notice("Signed in, \(monitors.count) monitors")
            activity = .connected
            if let signInModel, menuState.isSaved, !signInModel.isAsking {
                storePassword(from: signInModel)
            }
            wakeDeadline = nil
            dismissSignIn()
            computer.lastConnected = .now
            computer.addMACAddresses(macAddresses)
            computer.hostChoosesCodec = hostChoosesCodec
            menuState.isPaired = computer.isPaired
            saveSignIn()
            menuState.hostTakesPen = penInput
            updatePenInput()
            menuState.hostSignsInAtConsole = consoleSignIn
            showOffer(monitors, virtualDisplay, virtualDisplayAbsence)
        case .displayOffer(let monitors, let virtualDisplay, let virtualDisplayAbsence):
            // A resumed connection can ask for a display before its first picture.
            activity = .connected
            menuState.isStreaming = false
            menuState.shownMonitors = []
            streamedDisplays = []
            virtualDisplays = []
            updateStatisticsOverlay()
            showOffer(monitors, virtualDisplay, virtualDisplayAbsence)
        case .streaming(let displays, let monitors, let virtualDisplays, let notice):
            Self.logger.notice("Streaming \(displays.count) displays")
            // A resumed session can also go straight to the stream.
            activity = .connected
            guard !displays.isEmpty else { return }
            hideStatus()
            let previousMonitors = Set(menuState.allMonitorIndexes)
            listMonitors(monitors)
            if virtualDisplays {
                displayPopUp.selectItem(withTag: Self.virtualDisplayTag)
            } else {
                showStreamedMonitors(displays.map(\.monitorIndex))
            }
            menuState.isStreaming = true
            updateStatisticsOverlay()
            if displaySleepActivity == nil {
                displaySleepActivity = ProcessInfo.processInfo.beginActivity(
                    options: [.userInitiated, .idleDisplaySleepDisabled],
                    reason: "Showing a remote session"
                )
            }
            let previousDisplays = streamedDisplays
            streamedDisplays = displays.map(\.display)
            if isVideoPaused {
                for display in streamedDisplays where !previousDisplays.contains(display) {
                    session?.setVideoPaused(display: display, paused: true)
                }
            }
            streamFormats = Dictionary(uniqueKeysWithValues: displays.map { ($0.display, Self.formatTitle($0)) })
            placeDisplays(count: displays.count)
            updateSessionAudio()
            // Assigning a session clears the view's held modifiers. A layout
            // update on the same connection must leave those keys alone.
            let attaching = videoView.session !== session
            for (position, view) in arrangementView.videoViews.enumerated() {
                if position < displays.count {
                    view.display = displays[position].display
                    view.videoSize = CGSize(width: Int(displays[position].width), height: Int(displays[position].height))
                    if view.session !== session {
                        view.session = session
                    }
                } else {
                    view.session = nil
                }
            }
            if attaching {
                window?.makeFirstResponder(videoView)
                if window?.isKeyWindow == true {
                    sendFocusCapsLock()
                }
            }
            if !notice.isEmpty {
                showMessage(notice)
            }
            followAppResolution(displays)
            updateVideoPause()
            // Retry All Displays only for a newly available monitor. A failed
            // encoder leaves its monitor listed while the others keep streaming.
            let addedMonitors = Set(menuState.allMonitorIndexes).subtracting(previousMonitors)
            if !virtualDisplays, menuState.showsAllDisplays,
               !addedMonitors.isSubset(of: displays.map(\.monitorIndex)) {
                selectDisplays(menuState.allMonitorIndexes)
            }
        case .reconnecting(let attempt, let reason):
            Self.logger.notice("Reconnecting, attempt \(attempt): \(reason, privacy: .private)")
            for hash in cursorShapes.hashes {
                for view in arrangementView.videoViews {
                    view.forgetCursor(hash: hash)
                }
            }
            cursorShapes = CursorShapeCache()
            showCursorShape(nil)
            activity = .reconnecting
            // The last frame stays visible under the message. The core
            // resets the host's input when it reconnects.
            menuState.isStreaming = false
            updateStatisticsOverlay()
            for view in arrangementView.videoViews {
                view.session = nil
            }
            showStatus("Reconnecting to \(computer.name)…")
        case .closed(let end, let error):
            sessionEvents = nil
            let reason = error ?? ""
            Self.logger.notice("Closed: \(reason, privacy: .private)")
            // A retry on another route below marks the window as connecting again.
            activity = nil
            if end == .hostUnreachable, connectToAdvertisedAddress() || connectThroughAccount() || connectWhileWaking() {
                return
            }
            let wasWaking = wakeDeadline != nil
            wakeDeadline = nil
            dismissSignIn()
            if end == .hostUnreachable, wasWaking {
                showStatus("\(computer.name) did not answer within two minutes of the wake request. Wake-on-LAN needs to be on in its firmware and network adapter settings, and this Mac needs to be on the same network.")
            } else {
                showStatus(message(for: end, reason: reason))
            }
            reconnectButton.isHidden = false
            wakeButton.isHidden = !(end == .hostUnreachable && computer.canWake)
            displayPopUp.isEnabled = false
            menuState.isStreaming = false
            menuState.showsVirtualDisplay = false
            updateStatisticsOverlay()
            menuState.monitors = []
            pendingPause?.cancel()
            pendingPause = nil
            isVideoPaused = false
            streamedDisplays = []
            endDisplaySleepActivity()
            stopClipboard()
            menuState.isMicrophoneSending = false
            stopSessionAudio()
            closeDisplayWindows()
            hideSessionEndWarning()
            for view in arrangementView.videoViews {
                view.session = nil
            }
            session = nil
            menuState.ownsInput = false
            menuState.participants = []
            updatePeopleToolbarItem()
            gameControllers.update()
            window?.subtitle = ""
            if end == .accessRemoved {
                computer.isPaired = false
                menuState.isPaired = false
                saveSignIn()
            }
            if case .hostKeyChanged(_, _, let presented, let presentedDisplay) = end {
                confirmChangedKey(presented: presented, presentedDisplay: presentedDisplay)
            }
        }
    }

    /// What the window says after the session ended.
    private func message(for end: SessionEnd, reason: String) -> String {
        let name = computer.name
        return switch end {
        case .disconnected: "Disconnected from \(name)."
        case .endedByHost: "\(name) ended the session."
        case .hostBusy: "\(name) is in a session with another device."
        case .replaced: "This Mac connected to \(name) again, and the new connection took over the session."
        case .hostShutdown: "\(name) shut down."
        case .hostUnreachable:
            switch route {
            case .address(let address):
                "\(name) did not answer at \(address), port \(computer.port). Check that it is on and that DesktopArc runs there."
            case .account:
                "\(name) could not be reached through your account, because \(reason)."
            }
        case .hostKeyChanged: "\(name) presented a different identity."
        case .connectionLost: "The connection to \(name) was lost."
        case .clientOutdated: "\(name) needs a newer version of DesktopArc on this Mac."
        case .hostOutdated: "\(name) runs an older version of DesktopArc. Update it there."
        case .hostRestarted: "\(name) restarted, so the session ended. Connect again to sign in."
        case .accessRemoved: "This Mac no longer has access to \(name). Connecting again needs an account on \(name)."
        case .idleTimeout: "\(name) ended the session because it had no keyboard or mouse input for a while."
        case .timeLimit: "The session reached the time limit that \(name) sets for sessions."
        case .failed: reason
        }
    }

    /// What the sign-in sheet says after the host refused a sign-in. The
    /// host's message covers reasons this version does not know.
    private func signInFailureText(_ failure: SignInFailure, message: String, retryAfterSeconds: UInt32) -> String {
        let name = computer.name
        let reason = switch failure {
        case .wrongCredentials: "The user name or password is wrong."
        case .passwordChangeRequired: "The password of this account has expired or has to be changed. Sign in at \(name) once to change it."
        case .emptyPassword: "This account has no password. Signing in from another device needs an account with a password."
        case .tooManyAttempts: "Too many sign-ins failed."
        case .methodDisabled: "\(name) does not allow this way of signing in."
        case .notPaired: "\(name) no longer knows this Mac. Sign in with an account on \(name)."
        case .resumeExpired: "The session on \(name) can no longer resume. Sign in again."
        case .hostError: "\(name) could not check the sign-in (\(message))."
        case .computerInUse: "Someone is using the keyboard or mouse of \(name), which accepts new sessions only after they were idle for a while."
        case .declined: "The person at \(name) declined the request."
        case .notAnswered: "The person at \(name) did not answer the request within a minute."
        case .busy: "The person at \(name) is answering another request. Ask again in a moment."
        case .noOnePresent: "No one is signed in at \(name), or its screen is locked, so there is no one to ask."
        case .unspecified: message
        }
        return retryAfterSeconds > 0 ? "\(reason) Try again in \(retryAfterSeconds) seconds." : reason
    }

    /// Switches between view only and control. The host confirms with an
    /// input ownership report.
    func setObserving(_ observing: Bool) {
        menuState.isObserving = observing
        session?.setObserving(observing: observing)
    }

    fileprivate func showInputOwnership(_ ownsInput: Bool) {
        menuState.ownsInput = ownsInput
        window?.subtitle = ownsInput ? "" : "View only"
        for view in arrangementView.videoViews {
            view.ownsInput = ownsInput
        }
        updatePeopleToolbarItem()
        if ownsInput {
            captureMouseIfGameAsks()
        } else {
            videoView.setCapturesMouse(false)
        }
    }

    fileprivate func applyCaptureHint(_ hint: CaptureHint) {
        Self.logger.notice("Capture hint: capture \(hint.capture), confined \(hint.cursorConfined), hidden \(hint.cursorHidden), full screen \(hint.fullscreenWindow)")
        let wasAsking = menuState.captureHint?.capture == true
        menuState.captureHint = hint
        if hint.capture {
            captureMouseIfGameAsks()
        } else if wasAsking, menuState.keyboard?.capturesMouseAutomatically != false {
            videoView.setCapturesMouse(false)
        }
    }

    /// Captures the mouse when the computer's settings let the host's
    /// foreground app ask for it and the app does.
    private func captureMouseIfGameAsks() {
        guard menuState.keyboard?.capturesMouseAutomatically != false,
              menuState.captureHint?.capture == true,
              menuState.ownsInput
        else {
            return
        }
        videoView.setCapturesMouse(true)
    }

    fileprivate func showHostAudioEndpoints(_ endpoints: [HostAudioEndpoint], microphoneCable: HostMicrophoneCable?) {
        // The IDs match the host's logs.
        let names = endpoints.map { "\($0.name) \($0.id)\($0.isDefault ? " default" : "")" }.joined(separator: ", ")
        let cable = microphoneCable.map { "\($0.renderName) to \($0.captureName)" } ?? "none"
        Self.logger.notice("Host sound outputs: \(names, privacy: .public), microphone cable: \(cable, privacy: .public)")
        menuState.hostAudioEndpoints = endpoints
        menuState.hostMicrophoneCable = microphoneCable
    }

    fileprivate func showMicrophoneSending(_ sending: Bool) {
        Self.logger.notice("Microphone sending: \(sending)")
        menuState.isMicrophoneSending = sending
        updateSessionAudio()
    }

    /// The host refused the microphone, so it goes off for this computer
    /// until the user turns it on again.
    fileprivate func showMicrophoneUnavailable(_ message: String) {
        var sound = menuState.sound
        sound.usesMicrophone = false
        setSound(sound)
        showMessage("The microphone is off, because \(message).")
    }

    /// Shows a banner that counts down to the end of the session, until the
    /// session ends or input withdraws an idle timeout.
    fileprivate func showSessionEndWarning(_ reason: SessionEndWarningReason, secondsLeft: UInt32, withdrawn: Bool) {
        Self.logger.notice("Session end warning: \(String(describing: reason), privacy: .public), \(secondsLeft) s, withdrawn \(withdrawn)")
        hideSessionEndWarning()
        guard !withdrawn else { return }
        let label = NSTextField(wrappingLabelWithString: "")
        label.font = .systemFont(ofSize: 15, weight: .semibold)
        label.alignment = .center
        let banner = addBanner(with: label)
        let name = computer.name
        let end = ContinuousClock.now + .seconds(secondsLeft)
        let countdown = Task {
            while !Task.isCancelled {
                let seconds = max(0, Int(((end - .now) / .seconds(1)).rounded(.up)))
                label.stringValue = switch reason {
                case .idleTimeout: "\(name) ends this session in \(seconds) s because it had no input. Move the mouse or press a key to keep it."
                case .timeLimit: "This session reaches the time limit of \(name) in \(seconds) s."
                }
                try? await Task.sleep(for: .seconds(1))
            }
        }
        endWarning = (banner, countdown)
    }

    private func hideSessionEndWarning() {
        endWarning?.countdown.cancel()
        endWarning?.banner.removeFromSuperview()
        endWarning = nil
    }

    /// Captures or releases the mouse for the menu. The keyboard may be with
    /// the toolbar in full screen or with another display's window, and a
    /// capture needs it in this one.
    func setCapturesMouse(_ captures: Bool) {
        if captures {
            window!.makeKeyAndOrderFront(nil)
        }
        videoView.setCapturesMouse(captures)
    }

    private func mouseCaptureChanged(_ captures: Bool) {
        menuState.capturesMouse = captures
        if captures {
            showOverlay("Press Control-Option-Command-G to release the mouse", fontSize: 15)
        }
    }

    /// Asks for confirmation and then deletes this Mac's pairing on the host,
    /// which ends the session.
    func confirmRemoveMyAccess() {
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = "Remove this Mac's access to \(computer.name)?"
        alert.informativeText = """
            \(computer.name) forgets this Mac as a paired device and ends the session. \
            Connecting again needs the user name and password of an account on \(computer.name).
            """
        alert.addButton(withTitle: "Remove Access")
        alert.addButton(withTitle: "Cancel")
        alert.buttons[0].hasDestructiveAction = true
        alert.beginSheetModal(for: window) { [weak self] response in
            guard response == .alertFirstButtonReturn else { return }
            self?.session?.removeMyAccess()
        }
    }

    /// Asks for a folder, then asks the host for the ends of its logs, which
    /// arrive one file at a time. Only owners of the host may read them.
    func saveHostLogs() {
        guard let window else { return }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Save Here"
        panel.message = "Choose a folder for the logs of \(computer.name)."
        panel.beginSheetModal(for: window) { [weak self] response in
            guard let self, response == .OK, let folder = panel.url else { return }
            hostLogFolder = folder
            session?.requestHostLog()
        }
    }

    fileprivate func saveHostLog(name: String, size: UInt64, text: String) {
        guard let hostLogFolder else { return }
        do {
            try HostLogExport.save(name: name, text: text, in: hostLogFolder)
            let part = UInt64(text.utf8.count) < size ? "the end of " : ""
            showMessage("Saved \(part)\(name) from \(computer.name).")
        } catch {
            showMessage("\(name) was not saved: \(error.localizedDescription)")
        }
    }

    /// The host's key differs from the pinned one. The user compares the new
    /// fingerprint with the one the host shows and may trust it, which pins
    /// the new key and connects again.
    private func confirmChangedKey(presented: String, presentedDisplay: String) {
        guard let window else { return }
        let alert = NSAlert()
        alert.alertStyle = .critical
        alert.messageText = "The identity of \(computer.name) changed"
        alert.informativeText = """
            The computer presented a key that differs from the one this Mac trusted before. \
            This happens after DesktopArc was reinstalled there, and also when another computer pretends to be it. \
            Trust the new key only if this fingerprint matches the one the host shows:

            \(presentedDisplay)
            """
        alert.addButton(withTitle: "Trust New Key")
        alert.addButton(withTitle: "Cancel")
        alert.beginSheetModal(for: window) { [weak self] response in
            guard let self, response == .alertFirstButtonReturn else { return }
            computer.pinnedFingerprint = presented
            if menuState.isSaved {
                computers.update(computer.id) { $0.pinnedFingerprint = presented }
            }
            connect(route)
        }
    }

    /// Pauses the video while the window is minimized or covered, so the host
    /// stops capturing and encoding it. The host sends a keyframe on resume.
    private func updateVideoPause() {
        guard let window, menuState.isStreaming else { return }
        pendingPause?.cancel()
        pendingPause = nil
        if window.occlusionState.contains(.visible) {
            setVideoPaused(false)
            return
        }
        pendingPause = Task { [weak self] in
            do {
                try await Task.sleep(for: Self.pauseDelay)
            } catch {
                return
            }
            self?.setVideoPaused(true)
        }
    }

    private func setVideoPaused(_ paused: Bool) {
        guard let session, paused != isVideoPaused else { return }
        isVideoPaused = paused
        Self.logger.notice("Video \(paused ? "paused" : "resumed", privacy: .public)")
        for display in streamedDisplays {
            session.setVideoPaused(display: display, paused: paused)
            if !paused {
                decoders.decoders[Int(display)].presenter.resumeAfterPause()
            }
        }
    }

    private func stopClipboard() {
        clipboard?.stop()
        clipboard = nil
    }

    /// Plays sound while the session streams and the settings ask for it,
    /// and records the microphone while the session takes it.
    private func updateSessionAudio() {
        let role = SessionAudioRole(
            plays: menuState.isStreaming && menuState.sound.playsOnMac,
            records: menuState.isMicrophoneSending,
            cancelsEcho: menuState.sound.cancelsEcho ?? true
        )
        guard let session, role.plays || role.records else {
            stopSessionAudio()
            return
        }
        let audio = sessionAudio ?? SessionAudio(sessionID: session.id, role: role, speakers: speakers)
        audio.setRole(role)
        audio.setVolume(menuState.sound.volume, muted: menuState.sound.isMuted)
        sessionAudio = audio
    }

    private func stopSessionAudio() {
        sessionAudio?.stop()
        sessionAudio = nil
    }

    /// Turns the session's microphone on or off as the settings ask. The
    /// first time, macOS asks the user for the Microphone permission. When
    /// the user denied it, the setting goes back off.
    private func applyMicrophone() {
        guard let session else { return }
        guard menuState.sound.usesMicrophone == true else {
            session.setMicrophone(on: false)
            return
        }
        switch AVCaptureDevice.authorizationStatus(for: .audio) {
        case .authorized:
            session.setMicrophone(on: true)
        case .notDetermined:
            AVCaptureDevice.requestAccess(for: .audio) { _ in
                Task { @MainActor [weak self] in
                    self?.applyMicrophone()
                }
            }
        default:
            var sound = menuState.sound
            sound.usesMicrophone = false
            setSound(sound)
            showMessage("DesktopArc may not use the microphone. Allow it in System Settings > Privacy & Security > Microphone.")
        }
    }

    /// Applies the settings to the session and keeps them for the computer.
    func setSound(_ settings: SoundSettings) {
        applySound(settings)
        if menuState.isSaved {
            computers.update(computer.id) { $0.sound = settings }
        }
    }

    private func applySound(_ settings: SoundSettings) {
        let microphoneChanged = settings.usesMicrophone != menuState.sound.usesMicrophone
        menuState.sound = settings
        computer.sound = settings
        session?.setAudioSettings(settings: settings.audioSettings)
        updateSessionAudio()
        window?.toolbar?.validateVisibleItems()
        if microphoneChanged {
            applyMicrophone()
        }
    }

    private func endDisplaySleepActivity() {
        if let displaySleepActivity {
            ProcessInfo.processInfo.endActivity(displaySleepActivity)
        }
        displaySleepActivity = nil
    }

    func showMessage(_ message: String) {
        Self.logger.notice("Message: \(message, privacy: .private)")
        let label = NSTextField(wrappingLabelWithString: message)
        label.font = .systemFont(ofSize: NSFont.systemFontSize)
        let banner = addBanner(with: label)
        NSAccessibility.post(
            element: window as Any,
            notification: .announcementRequested,
            userInfo: [.announcement: message, .priority: NSAccessibilityPriorityLevel.high.rawValue]
        )
        // Long enough to read the message, at about 15 characters a second.
        removeBanner(banner, after: .seconds(4 + message.count / 15))
    }

    // MARK: - Game controllers

    /// The session that gets the Mac's game controllers while this window
    /// is the last session window the user worked in, nil while the
    /// computer's settings keep them on the Mac.
    var gameControllerSession: (any GameControllerSession)? {
        let keyboard = menuState.keyboard ?? computer.keyboard
        return keyboard?.sendsGameControllers == false ? nil : session
    }

    fileprivate func showGamepadStatus(index: UInt32, attached: Bool, emulated: GamepadKind, message: String) {
        let name = "Controller \(index + 1)"
        if attached {
            showOverlay("\(name) plays as \(emulated.title) on \(computer.name)", fontSize: 15)
        } else {
            showOverlay("\(name) stays on this Mac, because \(message)", fontSize: 15)
        }
    }

    fileprivate func applyGamepadFeedback(_ feedback: GamepadFeedback) {
        guard let session else { return }
        gameControllers.apply(feedback, from: session)
    }

    /// Keeps a shape whose pixels the host sent. Pixels sent again for a
    /// shape in the cache make it the newest, as the host counts it.
    fileprivate func addCursorShape(_ shape: CursorShape) {
        Self.logger.debug("Host cursor shape \(shape.hash, format: .hex) arrived, \(shape.width)×\(shape.height) pixels")
        if let evicted = cursorShapes.insert(shape) {
            for view in arrangementView.videoViews {
                view.forgetCursor(hash: evicted)
            }
        }
        showCursorShape(shape)
    }

    fileprivate func showCachedCursorShape(hash: UInt64) {
        Self.logger.debug("Host cursor shape \(hash, format: .hex) shown again")
        if cursorShapes[hash] == nil {
            Self.logger.error("Host cursor shape \(hash, format: .hex) is not cached")
        }
        showCursorShape(cursorShapes[hash])
    }

    private func showCursorShape(_ shape: CursorShape?) {
        for view in arrangementView.videoViews {
            view.cursorShape = shape
        }
    }

    @objc private func followCursorSize() {
        let size = CursorSize.current
        for view in arrangementView.videoViews where view.cursorSize != size {
            view.cursorSize = size
        }
    }

    fileprivate func setCursorPosition(_ position: CursorPlacement) {
        for view in arrangementView.videoViews {
            view.setCursorPosition(position)
        }
    }

    /// Shows who joined, left, or took control of a shared session, and
    /// passes the person with control and the people without it to the video views.
    fileprivate func showParticipants(_ participants: [SessionParticipant]) {
        let summary = participants.map { "\($0.id) \($0.name)\($0.isYou ? " (you)" : "")\($0.ownsInput ? " with input" : "")" }
        Self.logger.notice("Participants: \(summary.joined(separator: ", "), privacy: .public)")
        let previous = menuState.participants
        menuState.participants = participants
        updatePeopleToolbarItem()
        let others = participants.filter { !$0.isYou }
        let controller = others.first { $0.ownsInput }
        let pointing = Set(others.filter { !$0.ownsInput }.map(\.id))
        for view in arrangementView.videoViews {
            view.controller = controller
            view.keepPartnerPointers(of: pointing)
        }
        // Someone else took control, so this Mac watches until it takes control again.
        if controller != nil {
            menuState.isObserving = true
        }
        if let notice = Self.participantNotice(previous: previous, current: participants) {
            showOverlay(notice, fontSize: 15)
        }
    }

    /// Who joined, left, or took control since the previous list. The first
    /// list names the people already in the session.
    private static func participantNotice(previous: [SessionParticipant], current: [SessionParticipant]) -> String? {
        let others = current.filter { !$0.isYou }
        guard !previous.isEmpty else {
            return others.isEmpty ? nil : "Also in this session: \(others.map(\.name).joined(separator: ", "))"
        }
        let previousIDs = Set(previous.map(\.id))
        let currentIDs = Set(current.map(\.id))
        var lines = others.filter { !previousIDs.contains($0.id) }.map { "\($0.name) joined" }
        lines += previous.filter { !currentIDs.contains($0.id) }.map { "\($0.name) left" }
        let previousController = previous.first { $0.ownsInput }?.id
        if let controller = others.first(where: { $0.ownsInput }), controller.id != previousController {
            lines.append("\(controller.name) has control")
        }
        return lines.isEmpty ? nil : lines.joined(separator: "\n")
    }

    fileprivate func showPartnerPointer(_ pointer: ParticipantPlacement) {
        guard let partner = menuState.participants.first(where: { $0.id == pointer.participant && !$0.isYou && !$0.ownsInput }) else {
            return
        }
        for view in arrangementView.videoViews {
            view.showPartnerPointer(pointer, name: partner.name)
        }
    }

    /// Asks the host for control, which the person who has it loses.
    @objc func takeControl() {
        setObserving(false)
    }

    /// The toolbar lists the people while others share the session.
    private func updatePeopleToolbarItem() {
        guard let item = window?.toolbar?.items.first(where: { $0.itemIdentifier == .people }) as? NSMenuToolbarItem else {
            return
        }
        item.isHidden = !menuState.isShared
        let menu = NSMenu(title: "People")
        menu.autoenablesItems = false
        // Take Control gets its state each time the menu opens.
        menu.delegate = self
        for participant in menuState.participants {
            let entry = NSMenuItem(title: participant.title, action: nil, keyEquivalent: "")
            entry.isEnabled = false
            menu.addItem(entry)
        }
        menu.addItem(.separator())
        let takeControl = NSMenuItem(title: "Take Control", action: #selector(takeControl), keyEquivalent: "")
        takeControl.target = self
        menu.addItem(takeControl)
        item.menu = menu
    }

    fileprivate func showLockKeys(_ state: LockKeyState) {
        Self.logger.notice("Host lock keys: Caps \(state.capsLock), Num \(state.numLock), Scroll \(state.scrollLock)")
        menuState.lockKeys = state
        for item in sendKeysToolbarMenu.items {
            let isOn = (item.representedObject as? SendKeysAction).flatMap(state.isOn)
            item.state = isOn == true ? .on : .off
        }
    }

    /// Updates the overlay with the stream's last second.
    fileprivate func showStatistics(_ statistics: StreamStatistics) {
        let isFixed = if case .fixed = menuState.stream.bandwidth { true } else { false }
        congestedSeconds = isFixed && statistics.estimateKbps < statistics.targetKbps ? congestedSeconds + 1 : 0
        var lines = [
            [statistics.encoder, streamFormats[statistics.display]].compactMap { $0 }.joined(separator: ", "),
            String(format: "%.1f fps received, %u encoded", statistics.receivedFps, statistics.encodedFrames),
        ]
        let decoder = decoders.decoders[Int(statistics.display)]
        let presentation = decoder.presenter.takePresentation()
        lines.append("\(presentation.shown) shown, \(presentation.replaced) replaced before drawn, \(presentation.notShown) not shown")
        if let gaps = presentation.gaps {
            lines.append(
                String(
                    format: "Between frames %.1f ms median, %.1f ms at 99%%, %d freezes, %d missed refreshes",
                    gaps.median * 1000, gaps.p99 * 1000, presentation.freezes, presentation.missedRefreshes
                )
            )
        }
        lines += [
            "Received \(Self.mbps(statistics.receivedKbps)), sent \(Self.mbps(statistics.sentKbps))",
            "Target \(Self.mbps(statistics.targetKbps)), estimate \(Self.mbps(statistics.estimateKbps))",
            String(format: "Encode %.1f ms median, %.1f ms at 95%%", Double(statistics.encodeP50Us) / 1000, Double(statistics.encodeP95Us) / 1000),
        ]
        if statistics.arrivalMaxUs > 0 {
            lines.append(
                String(
                    format: "Capture to arrival %.1f ms median, %.1f ms longest",
                    Double(statistics.arrivalP50Us) / 1000,
                    Double(statistics.arrivalMaxUs) / 1000
                )
            )
        }
        let frameTimes = decoder.frameTimes()
        if let handOver = frameTimes.handOver, let inDecoder = frameTimes.inDecoder {
            lines.append(
                String(
                    format: "Handed to the decoder in %.2f ms median, %.2f ms longest, up to %.0f frames in it, %d dropped by it",
                    handOver.median * 1000, handOver.largest * 1000, inDecoder.largest, frameTimes.dropped
                )
            )
        }
        if let decode = frameTimes.decode {
            lines.append(String(format: "Decode %.1f ms median, %.1f ms longest", decode.median * 1000, decode.largest * 1000))
        }
        if let present = frameTimes.present {
            lines.append(String(format: "Decoded to screen %.1f ms median, %.1f ms longest", present.median * 1000, present.largest * 1000))
        }
        if statistics.roundTripUs > 0 {
            lines.append(String(format: "Round trip %.1f ms, %.1f%% lost", Double(statistics.roundTripUs) / 1000, statistics.lossFraction * 100))
            videoView.inputTrail.roundTrip = .microseconds(statistics.roundTripUs)
        }
        if let route = statistics.route {
            var line = "\(route.localAddress) to \(route.remoteAddress) over \(route.protocol)"
            if let relay = route.relay {
                line += relay.server.isEmpty ? " through a relay" : " through \(relay.server) over \(relay.protocol)"
            }
            lines.append(line)
        }
        lines.append("Keyframe requests \(statistics.keyframeRequests)")
        // Design document 13 warns after 2 seconds of congestion.
        if congestedSeconds > 2 {
            lines.append("The network carries less than the fixed rate")
        }
        statisticsLabel.stringValue = lines.joined(separator: "\n")
        Self.logger.debug("Display \(statistics.display) statistics: \(lines.joined(separator: "; "), privacy: .public)")
    }

    private static func mbps(_ kbps: UInt32) -> String {
        String(format: "%.1f Mbps", Double(kbps) / 1000)
    }

    /// Such as "HEVC 4:2:0 10-bit HDR".
    private static func formatTitle(_ display: StreamedDisplayInfo) -> String {
        let codec = switch display.codec {
        case .h264: "H.264"
        case .hevc: "HEVC"
        case .av1: "AV1"
        }
        let color = switch display.colorFormat {
        case .yuv420Bit8: "4:2:0 8-bit"
        case .yuv444Bit8: "4:4:4 8-bit"
        case .yuv420Bit10: "4:2:0 10-bit"
        case .yuv444Bit10: "4:4:4 10-bit"
        }
        return display.hdr ? "\(codec) \(color) HDR" : "\(codec) \(color)"
    }

    func setShowsStatistics(_ shows: Bool) {
        menuState.showsStatistics = shows
        updateStatisticsOverlay()
        // The next session starts with the overlay as the user left it.
        UserDefaults.standard.set(shows, forKey: AppSettings.showsStatistics)
    }

    private func updateStatisticsOverlay() {
        statisticsOverlay.isHidden = !(menuState.showsStatistics && menuState.isStreaming)
    }

    /// Applies the settings to the session and keeps them for the computer.
    func setStream(_ settings: StreamSettings) {
        applyStream(settings)
        if menuState.isSaved {
            computers.update(computer.id) { $0.stream = settings }
        }
    }

    private func applyStream(_ settings: StreamSettings) {
        menuState.stream = settings
        computer.stream = settings
        applyVideoSettings()
        applyColorMatching()
    }

    /// Match Display follows the refresh rate of the screen the window is on.
    private func applyVideoSettings() {
        menuState.screenRate = (window?.screen ?? NSScreen.main)?.maximumFramesPerSecond ?? 60
        session?.setVideoSettings(settings: menuState.stream.videoSettings(screenRate: menuState.screenRate))
    }

    /// Color passthrough leaves the host's colors as they are on every display of the session.
    private func applyColorMatching() {
        for view in arrangementView.videoViews {
            view.presenter.matchesColors = menuState.stream.colorPassthrough != true
        }
    }

    /// Applies the settings to the session and keeps them for the computer.
    private func applyClipboard(_ settings: ClipboardSettings) {
        menuState.clipboard = settings
        computer.clipboard = settings
        clipboard?.setSettings(settings)
    }

    func sendClipboard() {
        clipboard?.sendToHost()
    }

    func getClipboard() {
        clipboard?.getFromHost()
    }

    /// Applies the settings to the session and keeps them for the computer.
    private func applyFileTransfer(_ settings: FileTransferSettings) {
        menuState.fileTransfer = settings
        computer.fileTransfer = settings
        session?.setFileOptions(options: settings.options)
        clipboard?.setFileSettings(settings)
    }

    /// Asks for files and folders and sends them to the host.
    func chooseFilesToSend() {
        guard let window else { return }
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = true
        panel.prompt = "Send"
        panel.message = "Choose files and folders to send to \(computer.name). They arrive in the Downloads folder of the signed-in user."
        panel.beginSheetModal(for: window) { [weak self] response in
            guard let self, response == .OK else { return }
            sendFiles(panel.urls)
        }
    }

    private func sendFiles(_ urls: [URL]) {
        session?.sendFiles(paths: urls.map { $0.path(percentEncoded: false) })
    }

    /// Tells the user about the transfers of this session while its window
    /// is open. A transfer to the host brings up the transfers window, which
    /// leaves the keyboard with the session. Files on the clipboard travel
    /// while someone pastes, so only their failures show.
    private func showFileTransfer(_ item: FileTransferItem, _ update: FileTransferUpdate) {
        switch (update, item.isIncoming, item.isClipboard) {
        case (.failed(let message), true, true):
            showMessage("The files from the host's clipboard did not arrive, because \(message).")
        case (.failed(let message), false, true):
            showMessage("The files the host pasted were not sent, because \(message).")
        case (_, _, true):
            break
        case (.started, false, false):
            onShowFileTransfers?()
        case (.started, true, false):
            showOverlay("Receiving \(item.title)", fontSize: 15)
        case (.finished, true, false):
            showOverlay("\(item.title) arrived in \(AppSettings.fileReceiveFolderURL.lastPathComponent)", fontSize: 15)
        case (.finished, false, false):
            showOverlay("Sent \(item.title)", fontSize: 15)
        case (.failed(let message), true, false):
            showMessage("\(item.title) did not arrive, because \(message).")
        case (.failed(let message), false, false):
            showMessage("\(item.title) was not sent, because \(message).")
        case (.progress, _, false), (.cancelled, _, false):
            break
        }
    }

    func placeHostClipboard(_ offer: HostOffer) {
        clipboard?.place(offer)
    }

    /// Shows a clipboard transfer that carries an image or at least this many bytes.
    private static let clipboardBannerBytes: UInt64 = 1_000_000

    /// Shows a clipboard transfer with an image or a large size in a banner,
    /// which stays for a moment after the transfer finished. A newer
    /// transfer takes over the banner while it shows.
    func showClipboardTransfer(direction: TransferDirection, sequence: UInt64, update: ClipboardTransferUpdate) {
        let shown = clipboardBanner.flatMap { $0.direction == direction && $0.sequence == sequence ? $0 : nil }
        switch update {
        case .progress(let mimes, let bytes, let totalBytes):
            let isImage = mimes.contains("image/png")
            guard shown != nil || isImage || totalBytes >= Self.clipboardBannerBytes else { return }
            let view = clipboardBanner?.view ?? ClipboardTransferView()
            let banner = clipboardBanner?.banner ?? addBanner(containing: view)
            clipboardBanner = ClipboardBanner(direction: direction, sequence: sequence, isImage: isImage, banner: banner, view: view)
            view.showRunning(clipboardText(direction: direction, isImage: isImage, finished: false), bytes: bytes, totalBytes: totalBytes)
        case .finished:
            guard let shown else { return }
            shown.view.showFinished(clipboardText(direction: direction, isImage: shown.isImage, finished: true))
            removeBanner(shown.banner, after: .milliseconds(1500))
            clipboardBanner = nil
        case .cancelled:
            guard let shown else { return }
            removeBanner(shown.banner, after: .zero)
            clipboardBanner = nil
        }
    }

    private func clipboardText(direction: TransferDirection, isImage: Bool, finished: Bool) -> String {
        let content = isImage ? "image" : "clipboard"
        let place = direction == .toHost ? "to \(computer.name)" : "from \(computer.name)"
        return finished ? "\(content.capitalized) copied \(place)" : "Copying \(content) \(place)…"
    }

    func placeHostFiles(of offer: HostOffer, list: HostFileList) {
        clipboard?.placeFiles(of: offer, list: list)
    }

    func hostPastes(sequence: UInt64, mimes: [String]) {
        clipboard?.hostPastes(sequence: sequence, mimes: mimes)
    }

    /// The host sets its Caps Lock to the Mac's, which may have changed while another window had focus.
    private func sendFocusCapsLock() {
        session?.sendFocusCapsLock(capsLock: NSEvent.modifierFlags.contains(.capsLock))
    }

    /// A first-use comparison has already completed before this event.
    /// Save a new pin only when sign-in succeeds.
    private func awaitSignIn(host: HostIdentity, options: [SignInOption]) {
        signInOptions = options
        computer.pinnedFingerprint = host.key.fingerprint
        computer.hostID = host.key.shortId
        computer.platform = Platform(host.platform)
        if !menuState.isSaved {
            // A computer reached by an address takes the name the host gives itself.
            computer.name = host.name
            window?.title = host.name
        }
        menuState.hostPlatform = host.platform
        let keyboard = computers.keyboardSettings(for: computer)
        menuState.keyboard = keyboard
        // The profile depends on the host's platform, and keys reach the host only once video runs.
        session?.setKeyboardProfile(profile: keyboard.profile(host: host.platform))
        setClickMappings(keyboard.clickMappings ?? [])
        menuState.sendKeys = sendKeysMenu(host: host.platform)
        fillSendKeysMenu()
        if computer.isPaired, options.contains(.pairedDevice) {
            showStatus("Signing in…")
            if session?.signInPairedDevice() != true {
                presentSignIn(message: "The paired sign-in request could not be sent.")
            }
        } else if menuState.isSaved, options.contains(.hostAccount), !computer.userName.isEmpty {
            signInWithSavedPassword()
        } else {
            presentSignIn(message: nil)
        }
    }

    private func signInWithSavedPassword() {
        let password: String?
        do {
            password = try PasswordStore.password(for: computer.id)
        } catch {
            presentSignIn(message: "The saved password could not be read. \(error.localizedDescription)")
            return
        }
        guard let password else {
            presentSignIn(message: nil)
            return
        }
        showStatus("Signing in…")
        if session?.signIn(userName: computer.userName, password: password, pairDevice: false) != true {
            presentSignIn(message: "The saved sign-in request could not be sent.")
        }
    }

    /// Saves the password of a successful sign-in, or deletes the saved one
    /// when the user turned Save password off.
    private func storePassword(from model: SignInModel) {
        do {
            if model.savePassword {
                try PasswordStore.save(model.password, for: computer)
            } else {
                try PasswordStore.deletePassword(for: computer.id)
            }
        } catch {
            showMessage("The keychain could not be updated. \(error.localizedDescription)")
        }
    }

    private var hasSavedPassword: Bool {
        do {
            return try PasswordStore.containsPassword(for: computer.id)
        } catch {
            Self.logger.error("Keychain could not be searched: \(error)")
            return false
        }
    }

    private func confirmHost(_ key: HostKey) {
        guard let window, let session else { return }
        let alert = NSAlert()
        alert.messageText = "Verify \(computer.name)"
        alert.informativeText = """
            This is the first connection to this computer. Continue only if this fingerprint matches the one the host shows:

            \(key.fingerprintDisplay)
            """
        alert.addButton(withTitle: "Continue")
        alert.addButton(withTitle: "Cancel")
        alert.beginSheetModal(for: window) { [weak self, weak session] response in
            guard let self, let session, self.session === session else { return }
            if response == .alertFirstButtonReturn {
                if !session.confirmHostKey(key) {
                    showStatus("The host verification request expired.")
                }
            } else {
                close()
            }
        }
    }

    private func presentSignIn(message: String?) {
        guard signInSheet == nil, let window else { return }
        showStatus("Signing in…")
        let model = SignInModel(
            userName: computer.userName,
            savePassword: menuState.isSaved && hasSavedPassword,
            offersAccount: signInOptions.contains(.hostAccount),
            offersAsking: signInOptions.contains(.attendedApproval)
        )
        model.message = message
        let view = SignInView(
            model: model,
            computerName: computer.name,
            canSavePassword: menuState.isSaved,
            onSignIn: { [weak self] in self?.signIn() },
            onAsk: { [weak self] in self?.askToShareScreen() },
            onCancel: { [weak self] in self?.close() }
        )
        let sheet = NSWindow(contentViewController: NSHostingController(rootView: view))
        signInModel = model
        signInSheet = sheet
        window.beginSheet(sheet)
    }

    private func signIn() {
        guard let signInModel, let session else { return }
        guard session.signIn(userName: signInModel.userName, password: signInModel.password,
                             pairDevice: signInModel.pairDevice) else {
            signInModel.message = signInModel.message ?? "The host is not ready for a sign-in attempt."
            return
        }
        signInModel.isSigningIn = true
        signInModel.isAsking = false
        signInModel.message = nil
        computer.userName = signInModel.userName
        computer.isPaired = signInModel.pairDevice
    }

    /// Asks the person signed in at the host to allow the session, in the
    /// name of this Mac's user. The host may allow watching only.
    private func askToShareScreen() {
        guard let signInModel, let session else { return }
        guard session.signInAttended(requesterName: NSFullUserName(), control: !signInModel.asksViewOnly) else {
            signInModel.message = signInModel.message ?? "The host is not ready for an approval request."
            return
        }
        signInModel.isSigningIn = true
        signInModel.isAsking = true
        signInModel.message = nil
    }

    private func dismissSignIn() {
        if let signInSheet {
            window?.endSheet(signInSheet)
        }
        signInSheet = nil
        signInModel = nil
    }

    /// A new inventory can replace a failed layout. Preserve the user's
    /// choice of All Displays even if only one monitor is available now.
    private func showOffer(_ monitors: [HostMonitorInfo], _ virtualDisplay: VirtualDisplayOffer?,
                           _ absence: VirtualDisplayAbsence?) {
        menuState.virtualDisplayOffer = virtualDisplay
        if menuState.display.mode == .virtualDisplay, let absence {
            showMessage(Self.explanation(of: absence))
        }
        showMonitors(monitors)
    }

    private func showMonitors(_ monitors: [HostMonitorInfo]) {
        listMonitors(monitors)
        showStatus("Starting the stream…")
        if menuState.display.mode == .virtualDisplay, menuState.virtualDisplayOffer != nil {
            requestVirtualDisplay()
            return
        }
        guard let monitor = monitors.first(where: \.primary) ?? monitors.first else {
            if menuState.virtualDisplayOffer != nil {
                showStatus("Choose Virtual Display in the Session menu to start the stream.")
            } else {
                showStatus("\(computer.name) has no active display.")
            }
            return
        }
        selectDisplays(menuState.showsAllDisplays ? menuState.allMonitorIndexes : [monitor.index])
    }

    /// Fills the Display menus with the host's monitors. Selects nothing.
    private func listMonitors(_ monitors: [HostMonitorInfo]) {
        menuState.monitors = monitors
        displayPopUp.removeAllItems()
        for monitor in monitors {
            displayPopUp.addItem(withTitle: monitor.title)
            displayPopUp.lastItem?.tag = Int(monitor.index)
        }
        if monitors.count > 1 {
            displayPopUp.menu?.addItem(.separator())
            displayPopUp.addItem(withTitle: "All Displays")
            displayPopUp.lastItem?.tag = Self.allDisplaysTag
        }
        if menuState.virtualDisplayOffer != nil {
            if !monitors.isEmpty {
                displayPopUp.menu?.addItem(.separator())
            }
            displayPopUp.addItem(withTitle: "Virtual Display")
            displayPopUp.lastItem?.tag = Self.virtualDisplayTag
        }
        let waitingForSelection = monitors.isEmpty && menuState.virtualDisplayOffer != nil
        if waitingForSelection {
            displayPopUp.select(nil)
        }
        displayPopUp.isEnabled = waitingForSelection || displayPopUp.numberOfItems > 1
    }

    /// The tags of All Displays and Virtual Display in the toolbar's display menu.
    private static let allDisplaysTag = -1
    private static let virtualDisplayTag = -2

    /// Streams these host monitors, each in its own part of the window.
    @discardableResult
    private func selectDisplays(_ monitorIndexes: [UInt32]) -> Bool {
        guard let first = monitorIndexes.first,
              session?.requestHostDisplays(monitorIndexes: monitorIndexes) == true else {
            displayRequestFailed()
            return false
        }
        menuState.shownMonitors = monitorIndexes
        menuState.showsVirtualDisplay = false
        virtualDisplays = []
        displayPopUp.selectItem(withTag: monitorIndexes.count > 1 ? Self.allDisplaysTag : Int(first))
        return true
    }

    private func displayRequestFailed() {
        let message = "The selected displays are unavailable. Choose a different display in the Session menu."
        if menuState.isStreaming {
            showMessage(message)
        } else {
            showStatus(message)
        }
    }

    /// Shows the host monitors that the host streams, which can differ from
    /// the requested ones after the host restored its monitors. A session
    /// that showed virtual displays follows the host to its monitors, where
    /// it moved the session after the local restore shortcut or after
    /// another program removed the virtual displays. Window and screen
    /// changes then request no virtual display, and the computer keeps its
    /// setting for later sessions.
    private func showStreamedMonitors(_ monitorIndexes: [UInt32]) {
        if menuState.showsVirtualDisplay {
            menuState.display.mode = .hostDisplays
            menuState.showsVirtualDisplay = false
            virtualDisplays = []
        }
        menuState.shownMonitors = monitorIndexes
        displayPopUp.selectItem(withTag: monitorIndexes.count > 1 ? Self.allDisplaysTag : Int(monitorIndexes[0]))
    }

    /// Streams the virtual displays the settings choose, while the host's
    /// monitors stay dark. The host turns them back on when the session
    /// ends or streams them again. With `fitsRunningModes` the host may
    /// pick a smaller size it already runs, and the video scales to the window.
    private func requestVirtualDisplay(fitsRunningModes: Bool = false) {
        guard let displays = currentVirtualDisplays(), !displays.isEmpty else {
            displayRequestFailed()
            return
        }
        guard displays != virtualDisplays else { return }
        showVirtualDisplays(displays, fitsRunningModes: fitsRunningModes)
    }

    private func showVirtualDisplays(_ displays: [PlacedVirtualDisplay], fitsRunningModes: Bool) {
        guard session?.requestVirtualDisplays(
            displays: displays,
            anticipatedSizes: fullScreenDisplaySizes(),
            keepAfterDisconnect: menuState.display.keepsVirtualDisplay ?? false,
            fitRunningModes: fitsRunningModes && displays.count == 1
        ) == true else {
            displayRequestFailed()
            return
        }
        for display in displays {
            let size = display.size
            Self.logger.notice(
                "Virtual display \(size.width) × \(size.height) at \(display.x),\(display.y), \(size.scalePercent)%, \(size.refreshMhz) mHz"
            )
        }
        menuState.shownMonitors = []
        menuState.showsVirtualDisplay = true
        menuState.showsAllDisplays = false
        virtualDisplays = displays
        displayPopUp.selectItem(withTag: Self.virtualDisplayTag)
    }

    /// The displays a full-screen window asks for on each Mac screen while
    /// the display follows the window, with Retina resolution and without,
    /// since the Session menu switches it during the session. The host keeps
    /// their exact sizes among its running modes, so Enter Full Screen needs
    /// no scaling.
    private func fullScreenDisplaySizes() -> [VirtualDisplaySize] {
        guard let offer = menuState.virtualDisplayOffer,
              menuState.display.resolution == .matchWindow,
              !menuState.display.keepsSessionResolution
        else { return [] }
        return NSScreen.screens.flatMap { screen in
            [true, false].map { retina in
                matchedDisplaySize(points: Self.fullScreenPoints(of: screen), screen: screen, offer: offer, retina: retina)
            }
        }
    }

    /// The virtual displays for the window's screen and the settings, in
    /// pixels of the Mac screens. Design document 04 sizes a display by the video area.
    private func currentVirtualDisplays() -> [PlacedVirtualDisplay]? {
        guard let offer = menuState.virtualDisplayOffer, let screen = window?.screen else { return nil }
        let size: VirtualDisplaySize
        switch menuState.display.resolution {
        case .matchWindow:
            size = matchedDisplaySize(points: arrangementView.bounds.size, screen: screen, offer: offer, retina: usesRetinaResolution)
        case .matchScreen:
            size = matchedDisplaySize(points: Self.fullScreenPoints(of: screen), screen: screen, offer: offer, retina: usesRetinaResolution)
        case .matchAllScreens:
            return matchedScreenDisplays(offer: offer)
        case .preset(let preset):
            return preset.displays.prefix(min(Int(offer.maxDisplays), Self.maxDisplays)).map { display in
                PlacedVirtualDisplay(
                    size: VirtualDisplaySize(
                        width: UInt32(display.width),
                        height: UInt32(display.height),
                        refreshMhz: UInt32(display.refreshMhz),
                        scalePercent: UInt32(display.scalePercent)
                    ),
                    x: Int32(display.x),
                    y: Int32(display.y)
                )
            }
        case .fixed(let width, let height):
            size = virtualDisplaySize(
                pixels: CGSize(width: width, height: height),
                scalePercent: menuState.display.scalePercent ?? Int(offer.defaultScalePercent),
                screen: screen
            )
        }
        return [PlacedVirtualDisplay(size: size, x: 0, y: 0)]
    }

    /// One display per Mac screen in the order of `NSScreen.screens`, so
    /// the main screen's display becomes the host's primary display and
    /// Full Screen on All Mac Screens puts each display on its own screen.
    /// The host places them side by side from left to right as the Mac
    /// screens are, all with their tops at the same height.
    private func matchedScreenDisplays(offer: VirtualDisplayOffer) -> [PlacedVirtualDisplay] {
        let screens = Array(NSScreen.screens.prefix(min(Int(offer.maxDisplays), Self.maxDisplays)))
        let sizes = screens.map {
            matchedDisplaySize(points: Self.fullScreenPoints(of: $0), screen: $0, offer: offer, retina: usesRetinaResolution)
        }
        var positions = [Int32](repeating: 0, count: screens.count)
        var nextX: Int32 = 0
        for position in screens.indices.sorted(by: { screens[$0].frame.minX < screens[$1].frame.minX }) {
            positions[position] = nextX
            nextX += Int32(sizes[position].width)
        }
        return zip(sizes, positions).map { PlacedVirtualDisplay(size: $0, x: $1, y: 0) }
    }

    /// The points of a full-screen window on this screen, below the camera housing.
    private static func fullScreenPoints(of screen: NSScreen) -> CGSize {
        CGSize(width: screen.frame.width, height: screen.frame.height - screen.safeAreaInsets.top)
    }

    /// The settings ask for Retina resolution, which is on unless turned off.
    private var usesRetinaResolution: Bool {
        menuState.display.usesRetinaResolution ?? true
    }

    /// A virtual display that matches these points of a Mac screen. With
    /// Retina resolution it has the screen's pixels and the settings' scale
    /// times the screen's backing scale, so the host draws as sharply as the
    /// screen shows and its apps keep the size they have in points.
    /// Without it, the display has one pixel per point.
    private func matchedDisplaySize(points: CGSize, screen: NSScreen, offer: VirtualDisplayOffer, retina: Bool) -> VirtualDisplaySize {
        let pixelsPerPoint = retina ? screen.backingScaleFactor : 1
        let scalePercent = CGFloat(menuState.display.scalePercent ?? Int(offer.defaultScalePercent)) * pixelsPerPoint
        return virtualDisplaySize(
            pixels: CGSize(width: points.width * pixelsPerPoint, height: points.height * pixelsPerPoint),
            scalePercent: Int(scalePercent.rounded()),
            screen: screen
        )
    }

    /// A virtual display of these pixels and this scale with the settings'
    /// refresh rate or that of the screen it shows on.
    private func virtualDisplaySize(pixels: CGSize, scalePercent: Int, screen: NSScreen) -> VirtualDisplaySize {
        // The host rounds odd sizes down to even ones.
        VirtualDisplaySize(
            width: UInt32(pixels.width) & ~1,
            height: UInt32(pixels.height) & ~1,
            refreshMhz: UInt32((menuState.display.refreshRate ?? screen.maximumFramesPerSecond) * 1000),
            scalePercent: UInt32(scalePercent)
        )
    }

    /// Applies display settings from the Session menu at once and keeps them for the computer.
    func setDisplay(_ settings: DisplaySettings) {
        applyDisplay(settings)
        if menuState.isSaved {
            computers.update(computer.id) { $0.display = settings }
        }
    }

    private func applyDisplay(_ settings: DisplaySettings) {
        menuState.display = settings
        computer.display = settings
        // A host with only a virtual display needs this selection to start
        // its first picture. An offer is usable as soon as we are signed in.
        guard activity == .connected else { return }
        if settings.mode == .virtualDisplay, menuState.virtualDisplayOffer != nil {
            requestVirtualDisplay()
        } else if menuState.showsVirtualDisplay {
            showMonitors(menuState.monitors)
        }
    }

    /// Asks for a name and saves the virtual displays the session shows as
    /// a preset of the computer, which this and later sessions then use.
    func saveDisplayPreset() {
        guard let window else { return }
        let displays = virtualDisplays.map { display in
            PresetDisplay(
                width: Int(display.size.width),
                height: Int(display.size.height),
                x: Int(display.x),
                y: Int(display.y),
                refreshMhz: Int(display.size.refreshMhz),
                scalePercent: Int(display.size.scalePercent)
            )
        }
        let suggestedName = displays.map { "\($0.width) × \($0.height)" }.joined(separator: " + ")
        let alert = NSAlert()
        alert.messageText = "Save Current Display Layout as Preset"
        alert.informativeText = "Sessions with \(computer.name) use the preset from now on. It keeps the size, position, refresh rate, and scale of each virtual display. Remove presets in the computer's settings."
        let field = NSTextField(frame: NSRect(x: 0, y: 0, width: 320, height: 24))
        field.placeholderString = suggestedName
        alert.accessoryView = field
        alert.addButton(withTitle: "Save")
        alert.addButton(withTitle: "Cancel")
        alert.window.initialFirstResponder = field
        alert.beginSheetModal(for: window) { [weak self] response in
            guard response == .alertFirstButtonReturn, let self else { return }
            let preset = DisplayPreset(name: field.stringValue.isEmpty ? suggestedName : field.stringValue, displays: displays)
            var display = menuState.display
            display.presets = (display.presets ?? []) + [preset]
            display.resolution = .preset(preset)
            setDisplay(display)
        }
    }

    /// Why a session that asked for a virtual display shows the host's monitors.
    private static func explanation(of absence: VirtualDisplayAbsence) -> String {
        switch absence {
        case .notInstalled:
            "The remote computer has no virtual display driver, so the session shows its monitors."
        case .turnedOff:
            "The remote computer's settings turn virtual displays off, so the session shows its monitors."
        case .driverFailed:
            "The virtual display driver of the remote computer did not answer, so the session shows its monitors."
        }
    }

    /// The codec setting the session asks for. Computers sync between Macs,
    /// and a Mac without an AV1 decoder asks for Automatic in place of AV1.
    private static func codec(_ setting: CodecSetting) -> CodecSetting {
        setting.isAvailable ? setting : .automatic
    }

    /// The Mac's screens for the host's mode list, the window's screen first.
    private static func clientScreens(first: NSScreen?) -> [ClientScreenInfo] {
        let screens = NSScreen.screens
        let ordered = first.map { first in [first] + screens.filter { $0 != first } } ?? screens
        // Positions count down from the top of the main screen, as on the host.
        let top = screens[0].frame.maxY
        return ordered.map { screen in
            let scale = screen.backingScaleFactor
            return ClientScreenInfo(
                width: UInt32(screen.frame.width * scale),
                height: UInt32(screen.frame.height * scale),
                scalePercent: UInt32(scale * 100),
                refreshMhz: UInt32(screen.maximumFramesPerSecond * 1000),
                x: Int32(screen.frame.minX * scale),
                y: Int32((top - screen.frame.maxY) * scale),
                fullscreenWidth: UInt32(screen.frame.width * scale),
                fullscreenHeight: UInt32((screen.frame.height - screen.safeAreaInsets.top) * scale),
                hdrHeadroomPercent: UInt32((screen.maximumPotentialExtendedDynamicRangeColorComponentValue * 100).rounded())
            )
        }
    }

    /// Streams the host monitor after the shown one, or the first after the last.
    func showNextDisplay() {
        let monitors = menuState.monitors
        let position = monitors.firstIndex { $0.index == menuState.shownMonitors.first } ?? -1
        useHostDisplays([monitors[(position + 1) % monitors.count].index])
    }

    /// Shows the streamed displays in this window the way the host arranges
    /// its monitors or the session placed its virtual displays, or the
    /// first here and each further one in a window of its own, as the settings choose.
    private func placeDisplays(count: Int) {
        let separate = UserDefaults.standard.bool(forKey: AppSettings.displaysInSeparateWindows) && count > 1
        let rects = virtualDisplays.isEmpty
            ? menuState.shownMonitors.compactMap { index in
                menuState.monitors.first { $0.index == index }.map {
                    CGRect(x: Int($0.x), y: Int($0.y), width: Int($0.width), height: Int($0.height))
                }
            }
            : virtualDisplays.map {
                CGRect(x: Int($0.x), y: Int($0.y), width: Int($0.size.width), height: Int($0.size.height))
            }
        arrangementView.arrangement = separate ? [] : rects
        let windowCount = separate ? count - 1 : 0
        guard displayWindows.count != windowCount else { return }
        closeDisplayWindows()
        for position in arrangementView.videoViews.indices.dropFirst().prefix(windowCount) {
            displayWindows.append(DisplayWindowController(
                videoView: arrangementView.videoViews[position],
                title: "\(computer.name) – Display \(position + 1)",
                sessionWindow: self
            ))
        }
        menuState.hasDisplayWindows = !displayWindows.isEmpty
    }

    private func closeDisplayWindows() {
        for controller in displayWindows {
            controller.close()
            controller.videoView.handlesKeyboard = false
            arrangementView.reclaim(controller.videoView)
        }
        displayWindows = []
        menuState.hasDisplayWindows = false
        onDisplayWindowsClose?()
    }

    /// Puts this window and the display windows in full screen, each on
    /// its own Mac screen as far as there are screens, or takes them all out of it.
    func toggleFullScreenOnAllScreens() {
        let windows = [window!] + displayWindows.map { $0.window! }
        let entering = !windows.contains { $0.styleMask.contains(.fullScreen) } && !menuState.isFullScreen
        for (window, screen) in zip(windows, NSScreen.screens) {
            if entering {
                window.setFrame(screen.visibleFrame, display: false)
            }
            let isFullScreen = window === self.window ? menuState.isFullScreen : window.styleMask.contains(.fullScreen)
            if isFullScreen != entering {
                window.toggleFullScreen(nil)
            }
        }
    }

    @objc private func displayPopUpChanged(_ sender: NSPopUpButton) {
        let tag = sender.selectedTag()
        switch tag {
        case Self.virtualDisplayTag:
            var display = menuState.display
            display.mode = .virtualDisplay
            setDisplay(display)
        case Self.allDisplaysTag:
            useHostDisplays(menuState.allMonitorIndexes)
        default:
            useHostDisplays([UInt32(tag)])
        }
    }

    /// Streams host monitors, which also ends a virtual display and keeps
    /// host displays as the computer's mode.
    func useHostDisplays(_ monitorIndexes: [UInt32]) {
        guard selectDisplays(monitorIndexes) else { return }
        if menuState.display.mode == .virtualDisplay {
            var display = menuState.display
            display.mode = .hostDisplays
            menuState.display = display
            computer.display = display
            if menuState.isSaved {
                computers.update(computer.id) { $0.display = display }
            }
        }
        menuState.showsAllDisplays = monitorIndexes.count > 1
    }

    /// Sends a Send keys entry, which bypasses the keyboard profile.
    func send(_ action: SendKeysAction) {
        switch action {
        case .keys(let usages):
            session?.sendKeyCombination(usages: usages)
        case .secureAttention:
            session?.secureAttention()
        }
    }

    /// Sends the combinations of a Send keys entry of the user one after another.
    func send(_ entry: CustomSendKeys) {
        for step in entry.steps {
            session?.sendKeyCombination(usages: step)
        }
    }

    /// Asks for text and types it on the host as characters, whatever the
    /// host's keyboard layout. The text field also takes dictation and the
    /// characters of the Emoji & Symbols viewer.
    func typeText() {
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = "Type Text on \(computer.name)"
        alert.informativeText = "The text reaches the remote computer as typed characters."
        let field = NSTextField(frame: NSRect(x: 0, y: 0, width: 320, height: 24))
        alert.accessoryView = field
        alert.addButton(withTitle: "Type")
        alert.addButton(withTitle: "Cancel")
        alert.window.initialFirstResponder = field
        alert.beginSheetModal(for: window) { [weak self] response in
            guard response == .alertFirstButtonReturn, !field.stringValue.isEmpty else { return }
            self?.session?.sendText(text: field.stringValue)
        }
    }

    /// Types the Mac's clipboard text on the host, for fields that do not
    /// take pasted text.
    func typeClipboardText() {
        if let text = NSPasteboard.general.string(forType: .string) {
            session?.sendText(text: text)
        }
    }

    /// Asks the host to sign in an account at its sign-in screen or to
    /// unlock it at its lock screen, with the computer's user name and its
    /// saved password filled in.
    func signInOnHost() {
        guard let window else { return }
        let alert = NSAlert()
        alert.messageText = "Sign In on \(computer.name)"
        alert.informativeText = "Signs in the account at the remote computer's sign-in screen, or unlocks it at the lock screen, so you don't type the password into the session."
        let userField = NSTextField(frame: NSRect(x: 0, y: 32, width: 320, height: 24))
        userField.placeholderString = "User name"
        userField.stringValue = computer.userName
        let passwordField = NSSecureTextField(frame: NSRect(x: 0, y: 0, width: 320, height: 24))
        passwordField.placeholderString = "Password"
        if !computer.userName.isEmpty {
            do {
                passwordField.stringValue = try PasswordStore.password(for: computer.id) ?? ""
            } catch {
                Self.logger.error("The saved password could not be read: \(error)")
            }
        }
        let fields = NSView(frame: NSRect(x: 0, y: 0, width: 320, height: 56))
        fields.addSubview(userField)
        fields.addSubview(passwordField)
        alert.accessoryView = fields
        alert.addButton(withTitle: "Sign In")
        alert.addButton(withTitle: "Cancel")
        alert.window.initialFirstResponder = userField.stringValue.isEmpty ? userField : passwordField
        alert.beginSheetModal(for: window) { [weak self] response in
            guard response == .alertFirstButtonReturn, !userField.stringValue.isEmpty else { return }
            if self?.session?.consoleSignIn(userName: userField.stringValue, password: passwordField.stringValue) == false {
                self?.showMessage("Console sign-in requires control of the remote computer.")
            }
        }
    }

    fileprivate func showConsoleSignInResult(signedIn: Bool, message: String) {
        if !signedIn {
            showMessage("The remote computer did not sign in the account. \(message)")
        }
    }

    private func fillSendKeysMenu() {
        sendKeysToolbarMenu.removeAllItems()
        for group in menuState.sendKeys {
            sendKeysToolbarMenu.addItem(.sectionHeader(title: group.title))
            for entry in group.entries {
                let item = NSMenuItem(title: entry.title, action: #selector(sendKeysItemChosen), keyEquivalent: "")
                item.target = self
                item.representedObject = entry.action
                sendKeysToolbarMenu.addItem(item)
            }
        }
        let customEntries = menuState.keyboard?.customSendKeys ?? []
        if !customEntries.isEmpty {
            sendKeysToolbarMenu.addItem(.sectionHeader(title: "Custom"))
        }
        for entry in customEntries {
            let item = NSMenuItem(title: entry.title, action: #selector(customSendKeysItemChosen), keyEquivalent: "")
            item.target = self
            item.representedObject = entry
            sendKeysToolbarMenu.addItem(item)
        }
    }

    @objc private func sendKeysItemChosen(_ sender: NSMenuItem) {
        send(sender.representedObject as! SendKeysAction)
    }

    @objc private func customSendKeysItemChosen(_ sender: NSMenuItem) {
        send(sender.representedObject as! CustomSendKeys)
    }

    func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        switch menuItem.action {
        case #selector(sendKeysItemChosen), #selector(customSendKeysItemChosen):
            menuState.isStreaming
        default:
            true
        }
    }

    /// The People menu, whose Take Control depends on the session's state when it opens.
    func menuNeedsUpdate(_ menu: NSMenu) {
        for item in menu.items where item.action == #selector(takeControl) {
            item.isEnabled = menuState.canTakeControl
        }
    }

    private func applyKeyboard(_ settings: KeyboardSettings) {
        guard let hostPlatform = menuState.hostPlatform else { return }
        menuState.keyboard = settings
        fillSendKeysMenu()
        session?.setKeyboardProfile(profile: settings.profile(host: hostPlatform))
        setClickMappings(settings.clickMappings ?? [])
        updatePenInput()
        gameControllers.update()
    }

    /// Applies the settings of a saved computer that change outside the
    /// session, in its edit sheet, in the shared keyboard profile it uses,
    /// or through sync. Follows them for the window's life.
    private func followSavedSettings() {
        let id = computer.id
        let saved = withObservationTracking {
            computers.computers.first { $0.id == id }.map { (computer: $0, keyboard: computers.keyboardSettings(for: $0)) }
        } onChange: { [weak self] in
            Task { @MainActor in self?.followSavedSettings() }
        }
        guard let saved else { return }
        if menuState.keyboard != nil, saved.keyboard != menuState.keyboard {
            applyKeyboard(saved.keyboard)
        }
        let stream = saved.computer.stream ?? StreamSettings()
        if stream != menuState.stream {
            applyStream(stream)
        }
        let sound = saved.computer.sound ?? SoundSettings()
        if sound != menuState.sound {
            applySound(sound)
        }
        let display = saved.computer.display ?? DisplaySettings()
        if display != menuState.display {
            applyDisplay(display)
        }
        let clipboard = saved.computer.clipboard ?? ClipboardSettings()
        if clipboard != menuState.clipboard {
            applyClipboard(clipboard)
        }
        let fileTransfer = saved.computer.fileTransfer ?? FileTransferSettings()
        if fileTransfer != menuState.fileTransfer {
            applyFileTransfer(fileTransfer)
        }
    }

    private func setClickMappings(_ mappings: [ClickMapping]) {
        for view in arrangementView.videoViews {
            view.clickMappings = mappings
        }
    }

    /// Pens reach the host as pens while it takes them and the computer's
    /// settings do not send them as a mouse, design document 17.
    private func updatePenInput() {
        let sendsPen = menuState.hostTakesPen && menuState.keyboard?.sendsPenAsMouse != true
        for view in arrangementView.videoViews {
            view.sendsPen = sendsPen
        }
    }

    /// Keeps what the session learned about the host and the sign-in. The
    /// user may have edited the computer's other fields during the session.
    private func saveSignIn() {
        guard menuState.isSaved else { return }
        let computer = computer
        computers.update(computer.id) { saved in
            saved.userName = computer.userName
            saved.isPaired = computer.isPaired
            saved.pinnedFingerprint = computer.pinnedFingerprint
            saved.hostID = computer.hostID
            saved.platform = computer.platform
            saved.macAddresses = computer.macAddresses
            saved.lastConnected = computer.lastConnected
            saved.hostChoosesCodec = computer.hostChoosesCodec
        }
    }

    /// Adds a computer from Quick Connect to the computer list.
    func addToComputers() {
        menuState.isSaved = true
        computers.save(computer)
        restoreFrame()
    }

    /// Asks for the Accessibility permission, which the event tap needs,
    /// when system shortcuts are turned on and when a session starts with
    /// them on.
    func setCapturesSystemShortcuts(_ captures: Bool) {
        if captures {
            SystemShortcutTap.requestPermission()
        }
        menuState.capturesSystemShortcuts = captures
        videoView.capturesSystemShortcuts = captures
    }

    private func showStatus(_ text: String) {
        statusLabel.stringValue = text
        statusPanel.isHidden = false
    }

    private func hideStatus() {
        statusPanel.isHidden = true
    }

    /// Nothing arrives from the host for a moment, or something arrives
    /// again. The last frame stays under the message. When the silence
    /// lasts, the Reconnecting state replaces the message.
    fileprivate func showConnectionInterrupted(_ interrupted: Bool) {
        Self.logger.notice("Connection interrupted: \(interrupted)")
        if interrupted {
            showStatus("The connection to \(computer.name) is interrupted. Waiting for it to answer…")
        } else {
            hideStatus()
        }
    }

    // MARK: - Window

    func windowDidBecomeKey(_ notification: Notification) {
        if desktopFullScreen != nil {
            NSApp.presentationOptions = FullScreenMode.barOptions
        }
        if menuState.isStreaming {
            sendFocusCapsLock()
        }
        videoView.updateSystemShortcutTap()
        captureMouseIfGameAsks()
    }

    func windowDidResignKey(_ notification: Notification) {
        // Other windows of the app show the menu bar and the Dock.
        if desktopFullScreen != nil {
            NSApp.presentationOptions = []
        }
        // The host must not keep keys or buttons down that the Mac released
        // while another window had focus.
        videoView.releaseAll()
        videoView.updateSystemShortcutTap()
        videoView.setCapturesMouse(false)
    }

    /// Enters or leaves full screen in the way the settings choose. A window
    /// in full screen leaves it in the way it entered.
    func toggleFullScreen() {
        let window = window as! SessionWindow
        if let windowed = desktopFullScreen {
            desktopFullScreen = nil
            window.styleMask = windowed.style
            window.setFrame(windowed.frame, display: true)
            window.toolbar?.isVisible = true
            NSApp.presentationOptions = []
            menuState.isFullScreen = false
        } else if window.styleMask.contains(.fullScreen) || FullScreenMode.current == .space {
            window.toggleSpaceFullScreen()
        } else if let screen = window.screen {
            desktopFullScreen = (window.frame, window.styleMask)
            window.toolbar?.isVisible = false
            window.styleMask = .borderless
            window.setFrame(screen.frame, display: true)
            NSApp.presentationOptions = FullScreenMode.barOptions
            enteredFullScreen()
        }
    }

    func window(
        _ window: NSWindow,
        willUseFullScreenPresentationOptions proposedOptions: NSApplication.PresentationOptions = []
    ) -> NSApplication.PresentationOptions {
        let options = FullScreenMode.barOptions.union(.fullScreen)
        // The toolbar comes and goes with the menu bar.
        return options.contains(.autoHideMenuBar) ? options.union(.autoHideToolbar) : options
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        if FullScreenMode.barOptions.contains(.hideMenuBar) {
            window?.toolbar?.isVisible = false
        }
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        enteredFullScreen()
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        window?.toolbar?.isVisible = true
        menuState.isFullScreen = false
    }

    private func enteredFullScreen() {
        menuState.isFullScreen = true
        if UserDefaults.standard.bool(forKey: AppSettings.fullScreenShowsName) {
            showNameOverlay()
        }
    }

    func windowDidChangeScreen(_ notification: Notification) {
        applyVideoSettings()
        // Another screen may have another scale or refresh rate.
        if followsMacScreens {
            requestVirtualDisplay()
        }
    }

    /// Virtual displays that match Mac screens follow their sizes and number.
    @objc private func screensDidChange(_ notification: Notification) {
        if followsMacScreens {
            requestVirtualDisplay()
        }
    }

    /// A virtual display that matches the window follows its size once the
    /// resize settles or the user lets go of the window's edge, at a size
    /// the host already runs where one fits.
    func windowDidResize(_ notification: Notification) {
        guard followsWindowSize else { return }
        pendingResize?.cancel()
        pendingResize = Task { [weak self] in
            do {
                try await Task.sleep(for: Self.resizeDelay)
            } catch {
                return
            }
            self?.requestVirtualDisplay(fitsRunningModes: true)
        }
    }

    func windowDidEndLiveResize(_ notification: Notification) {
        guard followsWindowSize else { return }
        pendingResize?.cancel()
        pendingResize = nil
        requestVirtualDisplay(fitsRunningModes: true)
    }

    private var followsWindowSize: Bool {
        followsMacScreens && menuState.display.resolution == .matchWindow
    }

    /// Virtual displays follow the window and the Mac's screens unless the
    /// settings keep the session's resolution or an app on the host set it.
    private var followsMacScreens: Bool {
        menuState.showsVirtualDisplay
            && !menuState.display.keepsSessionResolution
            && !hostAppSetsResolution
    }

    /// Tells the user when an app on the host takes over the resolution,
    /// and sizes the virtual displays for the window and screens again once
    /// the app gives it back. The host refuses fitted requests while the app
    /// holds the mode, so the request goes out even when the window kept its size.
    private func followAppResolution(_ displays: [StreamedDisplayInfo]) {
        let appDisplay = displays.first(where: \.resolutionSetByApp)
        let wasSetByApp = hostAppSetsResolution
        hostAppSetsResolution = appDisplay != nil
        let adjustsResolution = menuState.showsVirtualDisplay && !menuState.display.keepsSessionResolution
        if let appDisplay, !wasSetByApp, adjustsResolution {
            let app = appDisplay.resolutionAppName.isEmpty ? "An app on \(computer.name)" : appDisplay.resolutionAppName
            showMessage("\(app) set the resolution. The picture scales to the window until the app changes it back.")
        }
        if appDisplay == nil, wasSetByApp, followsMacScreens, let current = currentVirtualDisplays() {
            showVirtualDisplays(current, fitsRunningModes: true)
        }
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        updateVideoPause()
    }

    /// Shows the computer's name for a moment at the top of the screen, so
    /// the user sees which computer fills it.
    private func showNameOverlay() {
        showOverlay(computer.name, fontSize: 24)
    }

    /// Shows a line of text for a moment at the top of the window.
    private func showOverlay(_ text: String, fontSize: CGFloat) {
        let label = NSTextField(labelWithString: text)
        label.font = .systemFont(ofSize: fontSize, weight: .semibold)
        removeBanner(addBanner(with: label), after: .seconds(2))
    }

    /// Adds a banner with the label below the banners the window shows.
    private func addBanner(with label: NSTextField) -> OverlayView {
        label.preferredMaxLayoutWidth = 480
        return addBanner(containing: label)
    }

    /// Adds a banner with the view below the banners the window shows.
    private func addBanner(containing content: NSView) -> OverlayView {
        content.translatesAutoresizingMaskIntoConstraints = false
        let banner = OverlayView(cornerRadius: 12)
        banner.addSubview(content)
        NSLayoutConstraint.activate([
            content.leadingAnchor.constraint(equalTo: banner.leadingAnchor, constant: 20),
            content.trailingAnchor.constraint(equalTo: banner.trailingAnchor, constant: -20),
            content.topAnchor.constraint(equalTo: banner.topAnchor, constant: 12),
            content.bottomAnchor.constraint(equalTo: banner.bottomAnchor, constant: -12),
        ])
        banners.addArrangedSubview(banner)
        return banner
    }

    /// Fades the banner out after the delay and removes it.
    private func removeBanner(_ banner: OverlayView, after delay: Duration) {
        Task {
            try await Task.sleep(for: delay)
            await NSAnimationContext.runAnimationGroup { _ in
                banner.animator().alphaValue = 0
            }
            banner.removeFromSuperview()
        }
    }

    /// Closing the window ends the session, which cancels its transfers, so
    /// the user confirms that while transfers run.
    func windowShouldClose(_ sender: NSWindow) -> Bool {
        guard transfers?.hasRunning == true else { return true }
        let alert = NSAlert()
        alert.messageText = "End the session with \(computer.name)?"
        alert.informativeText = "File transfers with \(computer.name) are still running, and ending the session cancels them."
        alert.addButton(withTitle: "End Session")
        alert.addButton(withTitle: "Keep Session")
        alert.beginSheetModal(for: sender) { [weak self] response in
            if response == .alertFirstButtonReturn {
                self?.close()
            }
        }
        return false
    }

    func windowWillClose(_ notification: Notification) {
        wakeRetry?.cancel()
        pendingResize?.cancel()
        closeDisplayWindows()
        hideSessionEndWarning()
        if let session {
            // No frame reaches the decoder once this returns.
            arc_client_set_video_sink(session.id, nil, nil)
            session.disconnect()
        }
        // Ignore queued callbacks from this attempt after the window closes.
        sessionEvents = nil
        session = nil
        gameControllers.update()
        stopClipboard()
        stopSessionAudio()
        endDisplaySleepActivity()
        onClose?()
    }

    // MARK: - Toolbar

    private func configureToolbar(of window: NSWindow) {
        displayPopUp.target = self
        displayPopUp.action = #selector(displayPopUpChanged)
        displayPopUp.isEnabled = false
        let toolbar = NSToolbar(identifier: "session")
        toolbar.delegate = self
        toolbar.displayMode = .iconOnly
        toolbar.allowsUserCustomization = true
        toolbar.autosavesConfiguration = true
        window.toolbar = toolbar
        window.toolbarStyle = .unifiedCompact
    }

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.flexibleSpace, .people, .display, .scaling, .sendKeys, .mute]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.people, .display, .scaling, .sendKeys, .sendFiles, .observe, .mute, .fullScreen, .space, .flexibleSpace]
    }

    /// Enables the toolbar items that need a session, and shows the settings of their buttons.
    @objc func validateToolbarItem(_ item: NSToolbarItem) -> Bool {
        switch item.itemIdentifier {
        case .sendFiles:
            return menuState.canSendFiles
        case .observe:
            (item.view as! NSButton).state = menuState.isObserving ? .on : .off
            return session != nil
        case .mute:
            showSound(menuState.sound, in: item)
            return session != nil && menuState.sound.playsOnMac
        case .fullScreen:
            return session != nil
        default:
            return true
        }
    }

    func toolbar(
        _ toolbar: NSToolbar,
        itemForItemIdentifier itemIdentifier: NSToolbarItem.Identifier,
        willBeInsertedIntoToolbar flag: Bool
    ) -> NSToolbarItem? {
        switch itemIdentifier {
        case .display:
            let item = NSToolbarItem(itemIdentifier: itemIdentifier)
            item.label = "Display"
            item.view = displayPopUp
            return item
        case .scaling:
            let item = NSMenuToolbarItem(itemIdentifier: itemIdentifier)
            item.label = "Scale"
            item.toolTip = "Show the host display at its actual size or fit it in the window"
            item.image = NSImage(systemSymbolName: "plus.magnifyingglass", accessibilityDescription: "Scale")
            item.menu = makeScalingMenu()
            item.showsIndicator = true
            return item
        case .sendKeys:
            let item = NSMenuToolbarItem(itemIdentifier: itemIdentifier)
            item.label = "Send Keys"
            item.toolTip = "Send keys and shortcuts that the Mac keyboard lacks or keeps for itself"
            item.image = NSImage(systemSymbolName: "keyboard", accessibilityDescription: "Send Keys")
            item.menu = sendKeysToolbarMenu
            item.showsIndicator = true
            return item
        case .people:
            let item = NSMenuToolbarItem(itemIdentifier: itemIdentifier)
            item.label = "People"
            item.toolTip = "The people in this session and who has control"
            item.image = NSImage(systemSymbolName: "person.2", accessibilityDescription: "People")
            item.showsIndicator = true
            item.isHidden = !menuState.isShared
            return item
        case .sendFiles:
            let item = NSToolbarItem(itemIdentifier: itemIdentifier)
            item.label = "Send Files"
            item.toolTip = "Send files and folders to the remote computer"
            item.image = NSImage(systemSymbolName: "arrow.up.doc", accessibilityDescription: "Send Files")
            item.target = self
            item.action = #selector(sendFilesFromToolbar)
            return item
        case .observe:
            // The button stays pressed while the session only observes.
            let item = makeButtonItem(
                itemIdentifier,
                type: .pushOnPushOff,
                label: "Observe Only",
                symbol: "eye",
                action: #selector(toggleObservingFromToolbar)
            )
            item.toolTip = "Show the remote computer without sending keys, clicks, or the clipboard"
            return item
        case .mute:
            let item = makeButtonItem(
                itemIdentifier,
                type: .momentaryPushIn,
                label: "Sound",
                symbol: "speaker.wave.2",
                action: #selector(toggleMuteFromToolbar)
            )
            // The symbol for no sound is narrower. The other toolbar items keep their places.
            let button = item.view as! NSButton
            button.widthAnchor.constraint(equalToConstant: button.intrinsicContentSize.width).isActive = true
            showSound(menuState.sound, in: item)
            return item
        case .fullScreen:
            let item = NSToolbarItem(itemIdentifier: itemIdentifier)
            item.label = "Full Screen"
            item.image = NSImage(systemSymbolName: "arrow.up.left.and.arrow.down.right", accessibilityDescription: "Full Screen")
            item.target = self
            item.action = #selector(toggleFullScreenFromToolbar)
            return item
        default:
            return nil
        }
    }

    /// Shows whether this Mac plays the host's sound, and says what a click does.
    private func showSound(_ sound: SoundSettings, in item: NSToolbarItem) {
        let isAudible = sound.playsOnMac && !sound.isMuted
        (item.view as! NSButton).image = NSImage(
            systemSymbolName: isAudible ? "speaker.wave.2" : "speaker.slash",
            accessibilityDescription: isAudible ? "Sound On" : "Sound Off"
        )
        item.toolTip = if !sound.playsOnMac {
            "The sound of the remote computer does not play on this Mac"
        } else if sound.isMuted {
            "Turn on the sound of the remote computer"
        } else {
            "Mute the sound of the remote computer"
        }
    }

    private func makeButtonItem(
        _ identifier: NSToolbarItem.Identifier,
        type: NSButton.ButtonType,
        label: String,
        symbol: String,
        action: Selector
    ) -> NSToolbarItem {
        let button = NSButton(
            image: NSImage(systemSymbolName: symbol, accessibilityDescription: label)!,
            target: self,
            action: action
        )
        button.setButtonType(type)
        button.bezelStyle = .toolbar
        let item = ButtonToolbarItem(itemIdentifier: identifier)
        item.label = label
        item.view = button
        return item
    }

    @objc private func sendFilesFromToolbar(_ sender: Any?) { chooseFilesToSend() }
    @objc private func toggleObservingFromToolbar(_ sender: Any?) { setObserving(!menuState.isObserving) }

    @objc private func toggleMuteFromToolbar(_ sender: Any?) {
        var sound = menuState.sound
        sound.isMuted.toggle()
        setSound(sound)
    }

    @objc private func toggleFullScreenFromToolbar(_ sender: Any?) { toggleFullScreen() }

    private func makeScalingMenu() -> NSMenu {
        let menu = NSMenu(title: "Scale")
        let items: [(String, Selector)] = [
            ("Actual Size", #selector(showActualSize)),
            ("Fit in Window", #selector(fitInWindow)),
            ("Zoom In", #selector(zoomIn)),
            ("Zoom Out", #selector(zoomOut)),
        ]
        for (title, action) in items {
            let item = NSMenuItem(title: title, action: action, keyEquivalent: "")
            item.target = self
            menu.addItem(item)
        }
        return menu
    }

    @objc private func showActualSize(_ sender: Any?) { videoView.scaling = .zoom(1) }
    @objc private func fitInWindow(_ sender: Any?) { videoView.scaling = .fit }
    @objc private func zoomIn(_ sender: Any?) { videoView.zoomIn() }
    @objc private func zoomOut(_ sender: Any?) { videoView.zoomOut() }
}

private extension NSToolbarItem.Identifier {
    static let display = NSToolbarItem.Identifier("display")
    static let scaling = NSToolbarItem.Identifier("scaling")
    static let sendKeys = NSToolbarItem.Identifier("sendKeys")
    static let people = NSToolbarItem.Identifier("people")
    static let sendFiles = NSToolbarItem.Identifier("sendFiles")
    static let observe = NSToolbarItem.Identifier("observe")
    static let mute = NSToolbarItem.Identifier("mute")
    static let fullScreen = NSToolbarItem.Identifier("fullScreen")
}

/// A toolbar item with a button. AppKit validates only toolbar items without
/// a view, so this one asks the session window and enables its button.
private final class ButtonToolbarItem: NSToolbarItem {
    override func validate() {
        let session = toolbar!.delegate as! SessionWindowController
        (view as! NSButton).isEnabled = session.validateToolbarItem(self)
    }
}

/// The decoders of a session window, one per display number of the stream.
private final class DisplayDecoders: Sendable {
    let decoders: [VideoDecoder]

    init(decoders: [VideoDecoder]) {
        self.decoders = decoders
    }

    func connectionStarts() {
        for decoder in decoders {
            decoder.presenter.connectionStarts()
        }
    }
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
    let decoders = Unmanaged<DisplayDecoders>.fromOpaque(context!).takeUnretainedValue()
    let data = UnsafeRawBufferPointer(start: data, count: length)
    // The host numbers at most four displays, by their place in the request.
    let decoder = decoders.decoders[Int(display)]
    if codec == AV1.codecID {
        decoder.decodeAV1(data, keyframe: keyframe, captureMicroseconds: captureMicroseconds)
    } else {
        decoder.decode(data, codec: VideoCodecID(rawValue: codec)!, keyframe: keyframe, captureMicroseconds: captureMicroseconds)
    }
}

/// Receives session callbacks on the session's thread and moves them to the
/// main thread in order. It holds the window controller weakly, because the
/// session it belongs to holds it strongly. Clipboard data stays on the
/// session's thread, because a paste waits for it on the main thread.
fileprivate final class SessionEvents: SharingDelegate {
    private weak let controller: SessionWindowController?
    private let decoders: DisplayDecoders
    let hostClipboard: HostClipboard
    let transfers: SessionTransfers

    init(controller: SessionWindowController, decoders: DisplayDecoders, hostClipboard: HostClipboard, transfers: SessionTransfers) {
        self.controller = controller
        self.decoders = decoders
        self.hostClipboard = hostClipboard
        self.transfers = transfers
    }

    func onState(_ state: StreamEvent) {
        // The core reports these states on this thread before it opens the
        // connection whose frames follow, so the presenters forget the old
        // connection's timing before the first new frame. The main thread
        // would handle the state too late.
        switch state {
        case .connecting, .reconnecting:
            decoders.connectionStarts()
        default:
            break
        }
        deliver { $0.apply(state) }
    }

    func deliverSharing(_ action: @escaping @MainActor (any SharingTarget) -> Void) {
        deliver { action($0) }
    }

    private func deliver(_ action: @escaping @MainActor (SessionWindowController) -> Void) {
        DispatchQueue.main.async { [self] in
            guard let controller, controller.sessionEvents === self else { return }
            action(controller)
        }
    }
}
