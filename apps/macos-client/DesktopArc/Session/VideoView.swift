// SPDX-License-Identifier: MPL-2.0

import AppKit
import AVFoundation
import Carbon.HIToolbox

/// A left or right modifier key.
private struct ModifierKey {
    let keyCode: UInt16
    let deviceMask: UInt
}

/// How the video fills the view.
enum VideoScaling: Equatable {
    /// The whole video fits the view, keeping its aspect ratio.
    case fit
    /// Host pixels per Mac screen pixel, so 1 shows the video at its actual size.
    case zoom(CGFloat)
}

/// Hosts the video layer at the visible part of the video in a
/// `VideoView`, which handles all mouse events itself.
private final class VideoLayerView: NSView {
    init(videoLayer: CALayer) {
        super.init(frame: .zero)
        layer = videoLayer
        wantsLayer = true
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

/// Shows a host display, draws the host's cursor, and sends keyboard, mouse,
/// and trackpad input to the session.
@MainActor
final class VideoView: NSView {
    /// One wheel notch in the units of wheel records.
    private static let wheelNotch: CGFloat = 120
    /// Windows scrolls three lines of text per notch, about 40 points.
    private static let wheelUnitsPerPoint: CGFloat = 3
    /// A pinch that doubles the size sends four notches, which zooms Windows
    /// apps that change their zoom by 25 percent per notch about as much.
    private static let wheelUnitsPerMagnification: CGFloat = 480
    /// Width of the band along the edges of the view where edge panning works.
    private static let panEdgeWidth: CGFloat = 48
    /// Points the video moves per tick with the pointer at the very edge.
    private static let panEdgeSpeed: CGFloat = 24
    private static let capsLockKeyCode: UInt16 = 0x39
    /// Key codes of the left and right modifier keys, each with the
    /// device-dependent flag from IOLLEvent.h that tells whether it is down.
    private static let modifierKeys: [(flag: NSEvent.ModifierFlags, left: ModifierKey, right: ModifierKey)] = [
        (.control, ModifierKey(keyCode: 0x3B, deviceMask: 0x0000_0001), ModifierKey(keyCode: 0x3E, deviceMask: 0x0000_2000)),
        (.shift, ModifierKey(keyCode: 0x38, deviceMask: 0x0000_0002), ModifierKey(keyCode: 0x3C, deviceMask: 0x0000_0004)),
        (.command, ModifierKey(keyCode: 0x37, deviceMask: 0x0000_0008), ModifierKey(keyCode: 0x36, deviceMask: 0x0000_0010)),
        (.option, ModifierKey(keyCode: 0x3A, deviceMask: 0x0000_0020), ModifierKey(keyCode: 0x3D, deviceMask: 0x0000_0040)),
    ]
    private static let hiddenCursor = NSCursor(image: NSImage(size: NSSize(width: 1, height: 1)), hotSpot: .zero)
    /// Zoom levels that Zoom In and Zoom Out step through.
    private static let zoomLevels: [CGFloat] = [0.25, 0.33, 0.5, 0.67, 0.75, 1, 1.25, 1.5, 2, 3, 4]
    /// Pointer motion from events counts only while no mouse reported raw
    /// counts for this long, so a trackpad works next to a mouse.
    private static let rawMotionQuietTime = Duration.milliseconds(100)

    let presenter = VideoPresenter()

    /// Receives input while it is set.
    var session: StreamSession? {
        didSet {
            if session == nil {
                setCapturesMouse(false)
            }
            updateKeyMonitor()
            updateSystemShortcutTap()
            updateHostCursor()
        }
    }
    /// System shortcuts such as Command-Tab go to the host while the window is key.
    var capturesSystemShortcuts = false {
        didSet { updateSystemShortcutTap() }
    }
    /// Clicks with one of these modifiers held reach the host as another button.
    var clickMappings: [ClickMapping] = []
    /// The window's first video view sends the keyboard, and so does a view
    /// in a window of its own. Further views in the same window send only the mouse.
    var handlesKeyboard = true {
        didSet {
            updateKeyMonitor()
            updateSystemShortcutTap()
        }
    }
    /// The pointer stays in place and hidden on the Mac, and its motion
    /// reaches the host as relative counts, for games that turn the view
    /// with the mouse.
    private(set) var capturesMouse = false
    /// Called after the mouse was captured or released.
    var onMouseCaptureChange: ((Bool) -> Void)?
    /// Display index of the shown host display in input records.
    var display: UInt32 = 0
    /// This Mac has the host's input. Otherwise the Mac's pointer stays a Mac
    /// pointer and the host cursor shows as a drawing over the video.
    var ownsInput = false {
        didSet { updateHostCursor() }
    }
    /// The other person in a shared session who has control, whose name the
    /// host cursor carries. Nil while this Mac or nobody in the session has it.
    var controller: SessionParticipant? {
        didSet { showHostCursorPosition() }
    }
    /// Pens and tablets reach the host as pen samples while this is set, and
    /// as a mouse otherwise, design document 17.
    var sendsPen = false {
        didSet {
            if oldValue, !sendsPen {
                session?.sendPenLeave(display: display)
                lastPenSample = nil
            }
        }
    }
    /// The eraser end of the pen points at the tablet, from the last proximity event.
    private var penInverted = false
    /// The last pen sample while the pen is in range, which edge panning
    /// sends again at the pen's new place on the host.
    private var lastPenSample: PenSample?
    /// Size of the video in host pixels.
    var videoSize = CGSize.zero {
        didSet { layoutVideo() }
    }
    var scaling = VideoScaling.fit {
        didSet { layoutVideo() }
    }

    private let videoLayerView: VideoLayerView
    /// Draws the local pointer trail over the video.
    let inputTrail = InputTrailView()
    private let sharedPointers = SharedPointersView()
    /// Where the pointer is in the view, from 0 to 1 on each axis. A zoomed
    /// video larger than the view shows the same fraction of itself there,
    /// so moving the pointer pans across the whole video.
    private var panAnchor = CGPoint(x: 0.5, y: 0.5)
    private var keyMonitor: Any?
    private var systemShortcutTap: SystemShortcutTap?
    /// An open menu has the keyboard, although its window stays key.
    private var isMenuOpen = false
    /// The button that the current press of the left button sends, and the
    /// modifier that the host does not see while it is down.
    private var leftPress: (button: UInt16, hiddenModifier: NSEvent.ModifierFlags) = (1, [])
    private var trackingArea: NSTrackingArea?
    /// Wheel motion below one unit, kept for the next scroll event.
    private var wheelRemainder = CGVector.zero
    /// Whether the running trackpad or Magic Mouse scroll gesture scrolls
    /// vertically. Its first motion decides, and its momentum keeps the
    /// choice, as scroll views on the Mac do. Fingers that drift sideways
    /// would otherwise send small horizontal deltas with every vertical one,
    /// and Windows apps that reset their wheel count when the direction
    /// changes, such as Blender, then never complete a notch. Nil until the
    /// gesture moves.
    private var gestureScrollsVertically: Bool?
    /// Pinch motion below one wheel unit, kept for the next magnify event.
    private var pinchRemainder: CGFloat = 0
    /// Runs while edge panning moves the video.
    private var edgePanTimer: Timer?
    /// The host cursor's current shape, nil until the host sent one.
    var cursorShape: CursorShape? {
        didSet { updateHostCursor() }
    }
    var cursorSize = CursorSize.current {
        didSet { updateHostCursor() }
    }
    private var cursorVisible = true
    /// The cursor of the view's cursor rectangle over the video.
    private var hostCursor = NSCursor.arrow {
        didSet {
            if hostCursor !== oldValue {
                window?.invalidateCursorRects(for: self)
            }
        }
    }
    /// Cursors built from host shapes, by shape hash, with the points per
    /// pixel each was built for. A shape the host shows again, such as a
    /// frame of an animated cursor, gets the same NSCursor back, so the
    /// cursor rectangle stays as it is.
    private var builtCursors: [UInt64: (pointsPerPixel: CGFloat, cursor: NSCursor)] = [:]
    /// Where the host cursor is on this display, from 0 to 1 across and down
    /// the video. Nil while it is on another display.
    private var hostCursorPosition: CGPoint?
    /// When a mouse last reported raw counts.
    private var lastRawMotion: ContinuousClock.Instant?
    /// Relative motion below one count, kept for the next motion.
    private var motionRemainder = CGVector.zero
    /// Set when capture moved the pointer onto the video, because the next
    /// mouse event reports that move as its motion.
    private var skipsNextEventMotion = false
    /// Turns keys into text while the Mac's input source is an input method,
    /// as for Japanese or Chinese. Other input sources send keys.
    private lazy var textInputContext = NSTextInputContext(client: self)
    private var usesInputMethod = VideoView.inputSourceIsInputMethod
    /// Text the input method is composing, shown over the video until the
    /// input method commits it.
    private var markedText = ""
    private let markedTextLabel = NSTextField(labelWithString: "")
    private let markedTextOverlay = OverlayView(cornerRadius: 8)
    /// Keys that went to the input method, whose key-up events stay on the Mac.
    private var inputMethodKeys: Set<UInt16> = []
    /// Follows the keyboard layout from key to key, dead keys included, to
    /// tell posted text from typed keys.
    private var keyTranslator = MacKeyTranslator()
    /// Keys whose key-down went to the host as text, whose key-up events
    /// stay on the Mac.
    private var postedTextKeys: Set<UInt16> = []
    /// The key event the input method handles at the moment. It reaches the
    /// host as a key when the input method leaves it alone.
    private var keyEventForInputMethod: NSEvent?

    override init(frame frameRect: NSRect) {
        videoLayerView = VideoLayerView(videoLayer: presenter.layer)
        super.init(frame: frameRect)
        presenter.waitsForVerticalSync = !UserDefaults.standard.bool(forKey: AppSettings.presentsWithoutVerticalSync)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor
        addSubview(videoLayerView)
        addSubview(inputTrail)
        addSubview(sharedPointers)
        configureMarkedTextOverlay()
        NotificationCenter.default.addObserver(self, selector: #selector(menuOpened), name: NSMenu.didBeginTrackingNotification, object: nil)
        NotificationCenter.default.addObserver(self, selector: #selector(menuClosed), name: NSMenu.didEndTrackingNotification, object: nil)
        DistributedNotificationCenter.default().addObserver(
            self,
            selector: #selector(inputSourceChanged),
            name: NSNotification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
            object: nil
        )
        for name in [NSWindow.didChangeScreenNotification, NSApplication.didChangeScreenParametersNotification] {
            NotificationCenter.default.addObserver(self, selector: #selector(followScreen), name: name, object: nil)
        }
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override var isFlipped: Bool { true }
    override var acceptsFirstResponder: Bool { true }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    /// Area of the view the video fills. It can reach past the view's edges
    /// while the video is zoomed.
    private var videoRect: CGRect {
        guard videoSize != .zero else { return bounds }
        switch scaling {
        case .fit:
            return backingAlignedRect(AVMakeRect(aspectRatio: videoSize, insideRect: bounds), options: .alignAllEdgesNearest)
        case .zoom(let factor):
            let pointsPerPixel = factor / (window?.backingScaleFactor ?? 1)
            let size = CGSize(width: videoSize.width * pointsPerPixel, height: videoSize.height * pointsPerPixel)
            let origin = CGPoint(
                x: Self.videoOrigin(length: size.width, viewLength: bounds.width, anchor: panAnchor.x),
                y: Self.videoOrigin(length: size.height, viewLength: bounds.height, anchor: panAnchor.y)
            )
            return backingAlignedRect(CGRect(origin: origin, size: size), options: .alignAllEdgesNearest)
        }
    }

    /// A video shorter than the view stays centered. A longer one moves so
    /// that the anchor's fraction of the view shows the same fraction of the video.
    private static func videoOrigin(length: CGFloat, viewLength: CGFloat, anchor: CGFloat) -> CGFloat {
        length <= viewLength ? (viewLength - length) / 2 : -anchor * (length - viewLength)
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        inputTrail.frame = bounds
        sharedPointers.frame = bounds
        layoutVideo()
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        layoutVideo()
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        followScreen()
    }

    /// The window may be on another screen, or its screen may have another refresh rate.
    @objc private func followScreen() {
        if let screen = window?.screen {
            presenter.refreshInterval = screen.minimumRefreshInterval
        }
    }

    private func layoutVideo() {
        placeVideo()
        updateHostCursor()
    }

    /// Moves the video without animation, because it follows the pointer
    /// while panning. The layer covers only the visible part of the video,
    /// in which the presenter draws at the screen's pixel size.
    private func placeVideo() {
        let rect = videoRect
        let visible = rect.intersection(bounds)
        let scale = window?.backingScaleFactor ?? 1
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        videoLayerView.frame = visible
        presenter.layer.contentsScale = scale
        CATransaction.commit()
        if !visible.isEmpty {
            presenter.place(VideoPlacement(
                source: CGRect(
                    x: (visible.minX - rect.minX) / rect.width,
                    y: (visible.minY - rect.minY) / rect.height,
                    width: visible.width / rect.width,
                    height: visible.height / rect.height
                ),
                pixelSize: CGSize(width: (visible.width * scale).rounded(), height: (visible.height * scale).rounded())
            ))
        }
        sharedPointers.videoRect = rect
        window?.invalidateCursorRects(for: self)
    }

    /// Host pixels per Mac screen pixel at the current size of the video.
    private var zoomFactor: CGFloat {
        videoRect.width / videoSize.width * (window?.backingScaleFactor ?? 1)
    }

    func zoomIn() {
        let factor = zoomFactor
        scaling = .zoom(Self.zoomLevels.first { $0 > factor + 0.01 } ?? Self.zoomLevels.last!)
    }

    func zoomOut() {
        let factor = zoomFactor
        scaling = .zoom(Self.zoomLevels.last { $0 < factor - 0.01 } ?? Self.zoomLevels.first!)
    }

    func requestKeyframe() {
        session?.requestKeyframe(display: display)
    }

    /// Releases every key and button on the host. The Mac may report the
    /// release of keys held now to another window or not at all.
    func releaseAll() {
        session?.releaseAll()
        session?.heldModifierKeys = []
        inputMethodKeys = []
        postedTextKeys = []
    }

    // MARK: - Cursor

    /// Moves the host cursor while this Mac does not have control, and shows
    /// or hides it. Each host display reports its own visibility, which is
    /// off while the cursor is on another display, so only this view's
    /// display decides whether it shows the cursor.
    func setCursorPosition(_ position: CursorPlacement) {
        let isOnThisDisplay = position.display == display
        hostCursorPosition = isOnThisDisplay ? Self.fraction(x: position.x, y: position.y) : nil
        showHostCursorPosition()
        if isOnThisDisplay, position.visible != cursorVisible {
            cursorVisible = position.visible
            updateHostCursor()
        }
    }

    private func showHostCursorPosition() {
        sharedPointers.hostCursor = hostCursorPosition.map { position in
            SharedPointersView.Pointer(position: position, name: controller?.name ?? "", participant: controller?.id ?? 0)
        }
    }

    /// Shows or moves the pointer of another person without control, or
    /// hides it when it left this display.
    func showPartnerPointer(_ pointer: ParticipantPlacement, name: String) {
        sharedPointers.partners[pointer.participant] = if pointer.visible, pointer.display == display {
            SharedPointersView.Pointer(position: Self.fraction(x: pointer.x, y: pointer.y), name: name, participant: pointer.participant)
        } else {
            nil
        }
    }

    /// Hides the pointers of people who left the session or took control.
    func keepPartnerPointers(of participants: Set<UInt32>) {
        sharedPointers.partners = sharedPointers.partners.filter { participants.contains($0.key) }
    }

    /// A position from 0 to 65535 as a fraction of the video.
    private static func fraction(x: UInt32, y: UInt32) -> CGPoint {
        CGPoint(x: CGFloat(x) / 65535, y: CGFloat(y) / 65535)
    }

    /// Builds the cursor in the size the cursor size setting chooses.
    /// Without control the Mac keeps its arrow, and the host cursor shows
    /// over the video, as it does while the captured mouse hides the Mac's
    /// pointer, for games that show a cursor.
    private func updateHostCursor() {
        let shape: NSCursor? = if !cursorVisible {
            nil
        } else if let cursorShape, videoSize.width > 0 {
            cursor(for: cursorShape)
        } else {
            NSCursor.arrow
        }
        // The Mac's arrow shows while the view sends no input to the host.
        hostCursor = ownsInput && session != nil ? shape ?? Self.hiddenCursor : NSCursor.arrow
        sharedPointers.hostCursorShape = !ownsInput || capturesMouse ? shape : nil
    }

    private func cursor(for shape: CursorShape) -> NSCursor {
        let pointsPerPixel = cursorPointsPerPixel(of: shape)
        if let built = builtCursors[shape.hash], built.pointsPerPixel == pointsPerPixel {
            return built.cursor
        }
        let cursor = shape.makeCursor(pointsPerPixel: pointsPerPixel)
        builtCursors[shape.hash] = (pointsPerPixel, cursor)
        return cursor
    }

    /// Drops the cursor built from a shape the session no longer keeps.
    func forgetCursor(hash: UInt64) {
        builtCursors[hash] = nil
    }

    private func cursorPointsPerPixel(of shape: CursorShape) -> CGFloat {
        switch cursorSize {
        case .scalesWithVideo: videoRect.width / videoSize.width
        case .normal: 100 / CGFloat(shape.scalePercent)
        }
    }

    /// AppKit shows the host cursor over the video and the Mac's arrow over
    /// the bars around it. The view never sets the cursor itself, because
    /// macOS puts its arrow back after a cursor that a view set outside a
    /// cursor rectangle, and AppKit hands a cursor built from an image to the
    /// window server again at every set.
    override func resetCursorRects() {
        addCursorRect(videoRect.intersection(bounds), cursor: hostCursor)
    }

    // MARK: - Keyboard

    /// A local monitor sees key events before the menu bar does, including
    /// Command shortcuts and the key-up events AppKit drops while Command is
    /// held, so every key reaches the host.
    private func updateKeyMonitor() {
        if let keyMonitor {
            NSEvent.removeMonitor(keyMonitor)
            self.keyMonitor = nil
        }
        guard session != nil, handlesKeyboard else { return }
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .keyUp, .flagsChanged]) { [weak self] event in
            let handled = MainActor.assumeIsolated {
                guard let self, event.window === self.window else { return false }
                return self.handleKeyEvent(event)
            }
            return handled ? nil : event
        }
    }

    /// The menu takes the key-up events of keys that the host holds down.
    @objc private func menuOpened(_ notification: Notification) {
        isMenuOpen = true
        if handlesKeyboard, window?.isKeyWindow == true {
            releaseAll()
        }
    }

    @objc private func menuClosed(_ notification: Notification) {
        isMenuOpen = false
    }

    /// Installs the event tap for system shortcuts while a session runs in
    /// the key window, and removes it otherwise. The window's controller
    /// calls this when the window becomes or stops being key.
    func updateSystemShortcutTap() {
        let capturesNow = capturesSystemShortcuts && handlesKeyboard && session != nil && window?.isKeyWindow == true
        if capturesNow, systemShortcutTap == nil {
            // Without the Accessibility permission there is no tap, and the
            // local monitor still sends all other keys.
            systemShortcutTap = SystemShortcutTap { [weak self] event in
                self?.handleKeyEvent(event) ?? false
            }
        } else if !capturesNow {
            systemShortcutTap?.invalidate()
            systemShortcutTap = nil
        }
    }

    /// Sends a key event from the local monitor or the event tap to the
    /// host, and returns whether it did.
    private func handleKeyEvent(_ event: NSEvent) -> Bool {
        guard let session, let window, window.isKeyWindow, window.attachedSheet == nil, !isMenuOpen else {
            return false
        }
        if event.type == .keyDown, performAppShortcut(event) {
            // The host saw the shortcut's modifiers go down. Releasing them
            // there now, and ignoring them until the user lifts them, keeps a
            // Command key released on its own from reaching a Windows host
            // as the Windows key.
            session.releaseAll()
            session.heldModifierKeys = Self.heldModifierKeys(in: event.modifierFlags)
            return true
        }
        switch event.type {
        case .keyDown, .keyUp:
            if sendPostedText(event, to: session) {
                return true
            }
            if handOverToInputMethod(event) {
                return true
            }
            syncModifiers(event.modifierFlags, to: session)
            sendKey(event.keyCode, down: event.type == .keyDown, to: session)
        case .flagsChanged where event.keyCode == Self.capsLockKeyCode:
            // macOS reports Caps Lock once per press, as a change of its lock
            // state, so the host gets a whole press to toggle its own state.
            sendKey(event.keyCode, down: true, to: session)
            sendKey(event.keyCode, down: false, to: session)
        case .flagsChanged:
            // Fn is not among the modifier keys and stays on the Mac.
            syncModifiers(event.modifierFlags, to: session)
        default:
            return false
        }
        return true
    }

    /// Runs the menu item for an app shortcut, which uses Control, Option,
    /// and Command together so that the usual shortcuts still reach the host.
    /// Control-Option-Command-G always releases a captured mouse, also with
    /// app shortcuts off, so a capture never traps the pointer.
    private func performAppShortcut(_ event: NSEvent) -> Bool {
        let modifiers = event.modifierFlags.intersection([.control, .option, .command, .shift])
        guard modifiers == [.control, .option, .command] else { return false }
        if capturesMouse, event.charactersIgnoringModifiers == "g" {
            setCapturesMouse(false)
            return true
        }
        guard UserDefaults.standard.bool(forKey: AppSettings.appShortcutsInSessions) else {
            return false
        }
        return NSApp.mainMenu?.performKeyEquivalent(with: event) == true
    }

    /// Sends the characters of a key-down whose key does not type them with
    /// the current layout as text, and returns whether it did. Text expanders
    /// and password managers post text this way, often with one key code for
    /// every character or several characters in one event, which as a key
    /// would type the key's own character on the host.
    private func sendPostedText(_ event: NSEvent, to session: StreamSession) -> Bool {
        if event.type == .keyUp {
            return postedTextKeys.remove(event.keyCode) != nil
        }
        guard markedText.isEmpty,
              event.modifierFlags.isDisjoint(with: [.control, .command]),
              let characters = event.characters
        else {
            return false
        }
        // The translator sees every key-down to follow dead keys.
        let typedByKey = keyTranslator.keyTypes(characters, keyCode: event.keyCode, flags: event.modifierFlags)
        guard !typedByKey, !characters.isEmpty,
              !characters.unicodeScalars.contains(where: { $0.value < 0x20 || $0.value == 0x7F || (0xF700...0xF8FF).contains($0.value) })
        else {
            return false
        }
        session.sendText(text: characters)
        postedTextKeys.insert(event.keyCode)
        return true
    }

    /// Key codes of the modifier keys that the flags of an event hold down.
    private static func heldModifierKeys(in flags: NSEvent.ModifierFlags) -> Set<UInt16> {
        var keysDown: Set<UInt16> = []
        for modifier in modifierKeys where flags.contains(modifier.flag) {
            let rightDown = flags.rawValue & modifier.right.deviceMask != 0
            if rightDown {
                keysDown.insert(modifier.right.keyCode)
            }
            // Events that other software posts may carry only the
            // device-independent flag, which stands for the left key.
            if !rightDown || flags.rawValue & modifier.left.deviceMask != 0 {
                keysDown.insert(modifier.left.keyCode)
            }
        }
        return keysDown
    }

    /// Presses and releases modifier keys on the host until they match the
    /// flags of an event. Every input event carries the flags, so the host
    /// also learns about modifiers held down while the window became key,
    /// which sent no flagsChanged event to this window.
    private func syncModifiers(_ flags: NSEvent.ModifierFlags, to session: StreamSession) {
        let keysDown = Self.heldModifierKeys(in: flags)
        for keyCode in session.heldModifierKeys.subtracting(keysDown) {
            sendKey(keyCode, down: false, to: session)
        }
        for keyCode in keysDown.subtracting(session.heldModifierKeys) {
            sendKey(keyCode, down: true, to: session)
        }
        session.heldModifierKeys = keysDown
    }

    private func sendKey(_ keyCode: UInt16, down: Bool, to session: StreamSession) {
        if let usage = MacKeyboard.usage(forKeyCode: keyCode) {
            session.sendKey(usage: usage, down: down)
        }
    }

    // MARK: - Text input

    /// The input context exists only while an input method is selected. A
    /// view with an input context counts as a text field for macOS, which
    /// then shows its Caps Lock indicator over the video.
    override var inputContext: NSTextInputContext? {
        usesInputMethod && handlesKeyboard ? textInputContext : nil
    }

    private static var inputSourceIsInputMethod: Bool {
        let source = TISCopyCurrentKeyboardInputSource().takeRetainedValue()
        guard let type = TISGetInputSourceProperty(source, kTISPropertyInputSourceType) else { return false }
        return Unmanaged<CFString>.fromOpaque(type).takeUnretainedValue() == kTISTypeKeyboardInputMode
    }

    @objc private func inputSourceChanged(_ notification: Notification) {
        let usesInputMethod = Self.inputSourceIsInputMethod
        guard usesInputMethod != self.usesInputMethod else { return }
        if !usesInputMethod {
            textInputContext.discardMarkedText()
            unmarkText()
            textInputContext.deactivate()
        }
        self.usesInputMethod = usesInputMethod
        if usesInputMethod, window?.isKeyWindow == true, window?.firstResponder === self {
            textInputContext.activate()
        }
    }

    /// Gives a key to the input method while one is selected and returns
    /// whether it took the key. Shortcuts with Control or Command reach the
    /// host as keys unless the input method is composing.
    private func handOverToInputMethod(_ event: NSEvent) -> Bool {
        if event.type == .keyUp {
            return inputMethodKeys.remove(event.keyCode) != nil
        }
        guard usesInputMethod, !markedText.isEmpty || event.modifierFlags.isDisjoint(with: [.control, .command]) else {
            return false
        }
        inputMethodKeys.insert(event.keyCode)
        keyEventForInputMethod = event
        if !textInputContext.handleEvent(event) {
            sendInputMethodKeyAsKey()
        }
        keyEventForInputMethod = nil
        return true
    }

    /// Sends the key the input method left alone, such as an arrow key or
    /// Return with nothing composed. Its key-up follows as usual.
    private func sendInputMethodKeyAsKey() {
        guard let event = keyEventForInputMethod, let session else { return }
        keyEventForInputMethod = nil
        inputMethodKeys.remove(event.keyCode)
        syncModifiers(event.modifierFlags, to: session)
        sendKey(event.keyCode, down: true, to: session)
    }

    private func configureMarkedTextOverlay() {
        markedTextLabel.font = .systemFont(ofSize: 18)
        markedTextLabel.translatesAutoresizingMaskIntoConstraints = false
        markedTextOverlay.translatesAutoresizingMaskIntoConstraints = false
        markedTextOverlay.isHidden = true
        markedTextOverlay.addSubview(markedTextLabel)
        addSubview(markedTextOverlay)
        NSLayoutConstraint.activate([
            markedTextLabel.leadingAnchor.constraint(equalTo: markedTextOverlay.leadingAnchor, constant: 12),
            markedTextLabel.trailingAnchor.constraint(equalTo: markedTextOverlay.trailingAnchor, constant: -12),
            markedTextLabel.topAnchor.constraint(equalTo: markedTextOverlay.topAnchor, constant: 6),
            markedTextLabel.bottomAnchor.constraint(equalTo: markedTextOverlay.bottomAnchor, constant: -6),
            markedTextOverlay.centerXAnchor.constraint(equalTo: centerXAnchor),
            markedTextOverlay.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -40),
        ])
    }

    private func showMarkedText(_ text: String) {
        markedText = text
        markedTextLabel.attributedStringValue = NSAttributedString(
            string: text,
            attributes: [.underlineStyle: NSUnderlineStyle.single.rawValue, .font: markedTextLabel.font as Any]
        )
        markedTextOverlay.isHidden = text.isEmpty
    }

    /// Input methods hand over a String or an NSAttributedString.
    private static func plainText(_ string: Any) -> String {
        (string as? NSAttributedString)?.string ?? string as! String
    }

    // MARK: - Mouse and trackpad

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingArea {
            removeTrackingArea(trackingArea)
        }
        let trackingArea = NSTrackingArea(
            rect: .zero,
            options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
            owner: self
        )
        addTrackingArea(trackingArea)
        self.trackingArea = trackingArea
    }

    /// Position on the host display from 0 to 65535 on each axis, clamped to
    /// the edges of the video.
    private func hostPosition(at point: CGPoint) -> (x: UInt16, y: UInt16) {
        let rect = videoRect
        let x = min(max((point.x - rect.minX) / rect.width, 0), 1)
        let y = min(max((point.y - rect.minY) / rect.height, 0), 1)
        return (UInt16((x * 65535).rounded()), UInt16((y * 65535).rounded()))
    }

    private func hostPosition(of event: NSEvent) -> (x: UInt16, y: UInt16) {
        hostPosition(at: convert(event.locationInWindow, from: nil))
    }

    private func sendPointer(at point: CGPoint) {
        let position = hostPosition(at: point)
        session?.sendPointer(display: display, x: position.x, y: position.y)
    }

    /// Pans a zoomed video, then sends the pointer's position.
    private func movePointer(_ event: NSEvent) {
        if capturesMouse {
            moveCapturedPointer(event)
            return
        }
        let point = convert(event.locationInWindow, from: nil)
        follow(point)
        sendPointer(at: point)
    }

    /// Adds the point to the input trail and pans a zoomed video toward it.
    private func follow(_ point: CGPoint) {
        if session != nil {
            inputTrail.add(point)
        }
        switch PanningMode.current {
        case .continuous:
            panAnchor = CGPoint(
                x: min(max(point.x / bounds.width, 0), 1),
                y: min(max(point.y / bounds.height, 0), 1)
            )
            if case .zoom = scaling {
                // Panning moves the video only along the axes where it is larger
                // than the view, so the cursor's size and area stay the same.
                placeVideo()
            }
        case .edges:
            let isAtEdge = !bounds.insetBy(dx: Self.panEdgeWidth, dy: Self.panEdgeWidth).contains(point)
            if case .zoom = scaling, isAtEdge, edgePanTimer == nil {
                edgePanTimer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60, repeats: true) { [weak self] _ in
                    MainActor.assumeIsolated { self?.panAtEdges() }
                }
            }
        }
    }

    /// Moves a zoomed video one step while the pointer rests near an edge of
    /// the view, and stops the timer once the pointer leaves the edges or the
    /// video reaches its end.
    private func panAtEdges() {
        guard let window else { return }
        let point = convert(window.mouseLocationOutsideOfEventStream, from: nil)
        let rect = videoRect
        let anchor = CGPoint(
            x: Self.edgePanAnchor(panAnchor.x, pointer: point.x, viewLength: bounds.width, videoLength: rect.width),
            y: Self.edgePanAnchor(panAnchor.y, pointer: point.y, viewLength: bounds.height, videoLength: rect.height)
        )
        guard case .zoom = scaling, bounds.contains(point), anchor != panAnchor else {
            edgePanTimer?.invalidate()
            edgePanTimer = nil
            return
        }
        panAnchor = anchor
        placeVideo()
        // The host's pointer or pen moves with the video under the Mac's pointer.
        if var sample = lastPenSample {
            let position = hostPosition(at: point)
            (sample.x, sample.y) = (position.x, position.y)
            session?.sendPen(sample: sample)
            lastPenSample = sample
        } else {
            sendPointer(at: point)
        }
    }

    /// The anchor on one axis after one step of edge panning, which moves
    /// faster the closer the pointer is to the edge.
    private static func edgePanAnchor(_ anchor: CGFloat, pointer: CGFloat, viewLength: CGFloat, videoLength: CGFloat) -> CGFloat {
        guard videoLength > viewLength else { return anchor }
        let depth = if pointer < panEdgeWidth {
            -(1 - max(pointer, 0) / panEdgeWidth)
        } else if pointer > viewLength - panEdgeWidth {
            1 - max(viewLength - pointer, 0) / panEdgeWidth
        } else {
            CGFloat(0)
        }
        return min(max(anchor + depth * panEdgeSpeed / (videoLength - viewLength), 0), 1)
    }

    // MARK: - Mouse capture

    /// Captures the mouse while a session runs in the key window, or releases
    /// it where the host cursor is, so the pointer continues where the host
    /// left it.
    func setCapturesMouse(_ captures: Bool) {
        guard captures != capturesMouse else { return }
        if captures {
            guard session != nil, let window, window.isKeyWindow else { return }
            // The pointer rests over the video, so clicks reach this view.
            // A pointer already there stays, so a drag that gets captured
            // continues from where it is.
            let pointer = convert(window.convertPoint(fromScreen: NSEvent.mouseLocation), from: nil)
            if !videoRect.intersection(bounds).contains(pointer) {
                moveCursor(to: CGPoint(x: videoRect.midX, y: videoRect.midY))
                skipsNextEventMotion = true
            }
            CGAssociateMouseAndMouseCursorPosition(0)
            NSCursor.hide()
            RawMouseMotion.shared.onMotion = { [weak self] dx, dy in
                guard let self else { return }
                lastRawMotion = .now
                sendRelativeMotion(dx: dx, dy: dy)
            }
        } else {
            RawMouseMotion.shared.onMotion = nil
            // The host cursor is on another display when its position is nil.
            if let hostCursorPosition {
                let rect = videoRect
                moveCursor(to: CGPoint(x: rect.minX + hostCursorPosition.x * rect.width, y: rect.minY + hostCursorPosition.y * rect.height))
            }
            CGAssociateMouseAndMouseCursorPosition(1)
            NSCursor.unhide()
            motionRemainder = .zero
            lastRawMotion = nil
            skipsNextEventMotion = false
        }
        capturesMouse = captures
        updateHostCursor()
        onMouseCaptureChange?(captures)
    }

    /// Moves the Mac's pointer to a point in this view.
    private func moveCursor(to point: CGPoint) {
        guard let window else { return }
        let screenPoint = window.convertPoint(toScreen: convert(point, to: nil))
        let screenHeight = NSScreen.screens[0].frame.maxY
        CGWarpMouseCursorPosition(CGPoint(x: screenPoint.x, y: screenHeight - screenPoint.y))
    }

    /// Sends the motion of an event, which macOS has accelerated, only when
    /// no mouse reports raw counts, as for a trackpad.
    private func moveCapturedPointer(_ event: NSEvent) {
        if skipsNextEventMotion {
            skipsNextEventMotion = false
            return
        }
        if let lastRawMotion, ContinuousClock.now - lastRawMotion < Self.rawMotionQuietTime {
            return
        }
        sendRelativeMotion(dx: event.deltaX, dy: event.deltaY)
    }

    private func sendRelativeMotion(dx: CGFloat, dy: CGFloat) {
        motionRemainder.dx += dx
        motionRemainder.dy += dy
        let countsX = motionRemainder.dx.rounded(.towardZero)
        let countsY = motionRemainder.dy.rounded(.towardZero)
        motionRemainder.dx -= countsX
        motionRemainder.dy -= countsY
        if countsX != 0 || countsY != 0 {
            session?.sendRelativeMotion(display: display, dx: Int32(countsX), dy: Int32(countsY))
        }
    }

    /// Buttons as numbered in button records: 1 left, 2 right, 3 middle, 4 back, 5 forward.
    private func sendButton(_ button: UInt16, down: Bool, _ event: NSEvent, hiding hiddenModifier: NSEvent.ModifierFlags = []) {
        guard let session else { return }
        // Clicks such as Ctrl+click and Shift+click depend on the modifiers.
        syncModifiers(event.modifierFlags.subtracting(hiddenModifier), to: session)
        let position = hostPosition(of: event)
        session.sendButton(display: display, button: button, down: down, x: position.x, y: position.y)
    }

    private static func recordButton(forOtherMouseButton buttonNumber: Int) -> UInt16? {
        switch buttonNumber {
        case 2: 3
        case 3: 4
        case 4: 5
        default: nil
        }
    }

    // MARK: - Pen

    override func tabletProximity(with event: NSEvent) {
        penInverted = event.pointingDeviceType == .eraser
        guard !event.isEnteringProximity else { return }
        lastPenSample = nil
        if sendsPen {
            session?.sendPenLeave(display: display)
        }
    }

    override func tabletPoint(with event: NSEvent) {
        _ = sendPen(event)
    }

    /// Sends a tablet event as a pen sample while the view sends pens, and
    /// returns whether it took the event. Tablet drivers deliver pen motion
    /// as mouse events with a tablet subtype, with tilt from -1 to 1 and the
    /// rotation counterclockwise.
    private func sendPen(_ event: NSEvent) -> Bool {
        guard sendsPen, let session else { return false }
        if event.type != .tabletPoint, event.subtype == .tabletProximity {
            tabletProximity(with: event)
            return true
        }
        guard event.type == .tabletPoint || event.subtype == .tabletPoint else { return false }
        syncModifiers(event.modifierFlags, to: session)
        let point = convert(event.locationInWindow, from: nil)
        follow(point)
        let position = hostPosition(at: point)
        let buttons = event.buttonMask
        let touching = buttons.contains(.penTip)
        let counterclockwise = Double(event.rotation).truncatingRemainder(dividingBy: 360)
        let clockwise = (360 - counterclockwise).truncatingRemainder(dividingBy: 360)
        let sample = PenSample(
            display: display,
            x: position.x,
            y: position.y,
            pressure: touching ? UInt16((Double(event.pressure) * 1024).rounded()) : 0,
            tiltX: Int8((event.tilt.x * 90).rounded()),
            tiltY: Int8((event.tilt.y * 90).rounded()),
            rotation: UInt16(clockwise),
            touching: touching,
            barrel: !buttons.isDisjoint(with: [.penLowerSide, .penUpperSide]),
            inverted: penInverted
        )
        session.sendPen(sample: sample)
        lastPenSample = sample
        return true
    }

    // MARK: - Mouse

    override func mouseMoved(with event: NSEvent) {
        if !sendPen(event) { movePointer(event) }
    }

    /// The other people in a shared session stop seeing this Mac's pointer.
    override func mouseExited(with event: NSEvent) {
        session?.pointerLeft(display: display)
    }

    override func mouseDragged(with event: NSEvent) {
        if !sendPen(event) { movePointer(event) }
    }

    override func rightMouseDragged(with event: NSEvent) {
        if !sendPen(event) { movePointer(event) }
    }

    override func otherMouseDragged(with event: NSEvent) {
        if !sendPen(event) { movePointer(event) }
    }

    override func mouseDown(with event: NSEvent) {
        if handlesKeyboard {
            window?.makeFirstResponder(self)
        }
        guard !sendPen(event) else { return }
        let modifiers = event.modifierFlags.intersection([.control, .option, .command, .shift])
        let mapping = clickMappings.first { Self.flag(of: $0.modifier) == modifiers }
        leftPress = mapping.map { ($0.button, Self.flag(of: $0.modifier)) } ?? (1, [])
        sendButton(leftPress.button, down: true, event, hiding: leftPress.hiddenModifier)
    }

    override func mouseUp(with event: NSEvent) {
        guard !sendPen(event) else { return }
        sendButton(leftPress.button, down: false, event, hiding: leftPress.hiddenModifier)
        leftPress = (1, [])
    }

    private static func flag(of modifier: ClickModifier) -> NSEvent.ModifierFlags {
        switch modifier {
        case .control: .control
        case .option: .option
        case .command: .command
        }
    }

    override func rightMouseDown(with event: NSEvent) {
        if !sendPen(event) { sendButton(2, down: true, event) }
    }

    override func rightMouseUp(with event: NSEvent) {
        if !sendPen(event) { sendButton(2, down: false, event) }
    }

    override func otherMouseDown(with event: NSEvent) {
        if !sendPen(event), let button = Self.recordButton(forOtherMouseButton: event.buttonNumber) {
            sendButton(button, down: true, event)
        }
    }

    override func otherMouseUp(with event: NSEvent) {
        if !sendPen(event), let button = Self.recordButton(forOtherMouseButton: event.buttonNumber) {
            sendButton(button, down: false, event)
        }
    }

    /// Sends wheel records in 1/120 notch. Trackpads and Magic Mice report
    /// precise deltas in points, including momentum after the fingers lift,
    /// and wheel mice report lines. Positive vertical values scroll up and
    /// positive horizontal values scroll right on Windows, which is the
    /// opposite of scrollingDeltaX.
    override func scrollWheel(with event: NSEvent) {
        guard let session else { return }
        // Ctrl+wheel zooms on Windows.
        syncModifiers(event.modifierFlags, to: session)
        let unitsPerDelta = event.hasPreciseScrollingDeltas ? Self.wheelUnitsPerPoint : Self.wheelNotch
        var deltaX = event.scrollingDeltaX
        var deltaY = event.scrollingDeltaY
        // Wheel mice report no phases and scroll both axes freely.
        if !event.phase.isEmpty || !event.momentumPhase.isEmpty {
            if !event.phase.isDisjoint(with: [.mayBegin, .began]) {
                gestureScrollsVertically = nil
            }
            if gestureScrollsVertically == nil, deltaX != 0 || deltaY != 0 {
                gestureScrollsVertically = abs(deltaY) >= abs(deltaX)
            }
            switch gestureScrollsVertically {
            case true?:
                deltaX = 0
                wheelRemainder.dx = 0
            case false?:
                deltaY = 0
                wheelRemainder.dy = 0
            case nil:
                break
            }
        }
        wheelRemainder.dy += deltaY * unitsPerDelta
        wheelRemainder.dx -= deltaX * unitsPerDelta
        let vertical = wheelRemainder.dy.rounded(.towardZero)
        let horizontal = wheelRemainder.dx.rounded(.towardZero)
        wheelRemainder.dy -= vertical
        wheelRemainder.dx -= horizontal
        if vertical != 0 {
            session.sendWheel(display: display, axis: 0, delta: Int32(vertical))
        }
        if horizontal != 0 {
            session.sendWheel(display: display, axis: 1, delta: Int32(horizontal))
        }
    }

    /// A pinch becomes Ctrl plus wheel, which Windows apps treat as zoom.
    /// Ctrl stays down on the host until the gesture ends.
    override func magnify(with event: NSEvent) {
        guard let session else { return }
        if event.phase == .ended || event.phase == .cancelled {
            syncModifiers(event.modifierFlags, to: session)
            pinchRemainder = 0
            return
        }
        syncModifiers(event.modifierFlags.union(.control), to: session)
        let sensitivity = UserDefaults.standard.double(forKey: AppSettings.pinchSensitivity)
        pinchRemainder += event.magnification * Self.wheelUnitsPerMagnification * sensitivity
        let delta = pinchRemainder.rounded(.towardZero)
        pinchRemainder -= delta
        if delta != 0 {
            session.sendWheel(display: display, axis: 0, delta: Int32(delta))
        }
    }
}

extension VideoView: @MainActor NSTextInputClient {
    /// Committed text from the input method, dictation, or the character
    /// viewer reaches the host as typed characters.
    func insertText(_ string: Any, replacementRange: NSRange) {
        keyEventForInputMethod = nil
        showMarkedText("")
        let text = Self.plainText(string)
        if !text.isEmpty {
            session?.sendText(text: text)
        }
    }

    override func doCommand(by selector: Selector) {
        sendInputMethodKeyAsKey()
    }

    func setMarkedText(_ string: Any, selectedRange: NSRange, replacementRange: NSRange) {
        keyEventForInputMethod = nil
        showMarkedText(Self.plainText(string))
    }

    func unmarkText() {
        showMarkedText("")
    }

    func selectedRange() -> NSRange {
        NSRange(location: markedText.utf16.count, length: 0)
    }

    func markedRange() -> NSRange {
        markedText.isEmpty ? NSRange(location: NSNotFound, length: 0) : NSRange(location: 0, length: markedText.utf16.count)
    }

    func hasMarkedText() -> Bool {
        !markedText.isEmpty
    }

    func attributedSubstring(forProposedRange range: NSRange, actualRange: NSRangePointer?) -> NSAttributedString? {
        let whole = NSRange(location: 0, length: markedText.utf16.count)
        let clamped = NSIntersectionRange(range, whole)
        actualRange?.pointee = clamped
        return NSAttributedString(string: (markedText as NSString).substring(with: clamped))
    }

    func validAttributesForMarkedText() -> [NSAttributedString.Key] {
        []
    }

    /// The candidate window opens below the composed text.
    func firstRect(forCharacterRange range: NSRange, actualRange: NSRangePointer?) -> NSRect {
        let rect = markedTextOverlay.isHidden
            ? CGRect(x: bounds.midX, y: bounds.maxY - 40, width: 0, height: 0)
            : markedTextOverlay.frame
        return window?.convertToScreen(convert(rect, to: nil)) ?? .zero
    }

    func characterIndex(for point: NSPoint) -> Int {
        NSNotFound
    }
}
