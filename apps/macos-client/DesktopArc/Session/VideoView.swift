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

/// Hosts the video layer at the place of the video in a `VideoView`,
/// which handles all mouse events itself.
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
    /// The host sends a shape's pixels once, so the view keeps the last 64 shapes.
    private static let cursorCacheSize = 64
    /// Zoom levels that Zoom In and Zoom Out step through.
    private static let zoomLevels: [CGFloat] = [0.25, 0.33, 0.5, 0.67, 0.75, 1, 1.25, 1.5, 2, 3, 4]

    let presenter = VideoPresenter()

    /// Receives input while it is set.
    var session: ClientSession? {
        didSet {
            hostModifierKeys = []
            updateKeyMonitor()
            updateSystemShortcutTap()
        }
    }
    /// System shortcuts such as Command-Tab go to the host while the window is key.
    var capturesSystemShortcuts = false {
        didSet { updateSystemShortcutTap() }
    }
    /// Clicks with one of these modifiers held reach the host as another button.
    var clickMappings: [ClickMapping] = []
    /// Display index of the shown host display in input records.
    var display: UInt32 = 0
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
    /// Where the pointer is in the view, from 0 to 1 on each axis. A zoomed
    /// video larger than the view shows the same fraction of itself there,
    /// so moving the pointer pans across the whole video.
    private var panAnchor = CGPoint(x: 0.5, y: 0.5)
    private var keyMonitor: Any?
    private var systemShortcutTap: SystemShortcutTap?
    /// The button that the current press of the left button sends, and the
    /// modifier that the host does not see while it is down.
    private var leftPress: (button: UInt16, hiddenModifier: NSEvent.ModifierFlags) = (1, [])
    /// Key codes of the modifier keys the host holds down.
    private var hostModifierKeys: Set<UInt16> = []
    private var trackingArea: NSTrackingArea?
    /// Wheel motion below one unit, kept for the next scroll event.
    private var wheelRemainder = CGVector.zero
    /// Pinch motion below one wheel unit, kept for the next magnify event.
    private var pinchRemainder: CGFloat = 0
    /// Runs while edge panning moves the video.
    private var edgePanTimer: Timer?
    private var cursorShapes: [UInt64: CursorShape] = [:]
    /// Hashes of the cached shapes, oldest first.
    private var cursorHashes: [UInt64] = []
    private var cursorShape: CursorShape?
    private var cursorVisible = true
    private var hostCursor = NSCursor.arrow

    override init(frame frameRect: NSRect) {
        videoLayerView = VideoLayerView(videoLayer: presenter.layer)
        super.init(frame: frameRect)
        presenter.waitsForVerticalSync = !UserDefaults.standard.bool(forKey: AppSettings.presentsWithoutVerticalSync)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor
        addSubview(videoLayerView)
        addSubview(inputTrail)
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
        layoutVideo()
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        layoutVideo()
    }

    private func layoutVideo() {
        placeVideo()
        updateHostCursor()
    }

    /// Moves the video without animation, because it follows the pointer while panning.
    private func placeVideo() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        videoLayerView.frame = videoRect
        CATransaction.commit()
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

    /// Releases every key and button on the host.
    func releaseAll() {
        session?.releaseAll()
        hostModifierKeys = []
    }

    // MARK: - Cursor

    func addCursorShape(_ shape: CursorShape) {
        if cursorShapes.updateValue(shape, forKey: shape.hash) == nil {
            cursorHashes.append(shape.hash)
        }
        if cursorHashes.count > Self.cursorCacheSize {
            cursorShapes[cursorHashes.removeFirst()] = nil
        }
        cursorShape = shape
        updateHostCursor()
    }

    func showCachedCursorShape(hash: UInt64) {
        cursorShape = cursorShapes[hash]
        updateHostCursor()
    }

    func setCursorVisible(_ visible: Bool) {
        guard visible != cursorVisible else { return }
        cursorVisible = visible
        updateHostCursor()
    }

    /// Builds the cursor at the scale of the video, so it keeps its size
    /// relative to the host's screen content.
    private func updateHostCursor() {
        hostCursor = if !cursorVisible {
            Self.hiddenCursor
        } else if let cursorShape, videoSize.width > 0 {
            cursorShape.makeCursor(pointsPerPixel: videoRect.width / videoSize.width)
        } else {
            NSCursor.arrow
        }
        window?.invalidateCursorRects(for: self)
        if let window, window.isKeyWindow, videoRect.contains(convert(window.mouseLocationOutsideOfEventStream, from: nil)) {
            hostCursor.set()
        }
    }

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
        guard session != nil else { return }
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .keyUp, .flagsChanged]) { [weak self] event in
            let handled = MainActor.assumeIsolated {
                guard let self, event.window === self.window else { return false }
                return self.handleKeyEvent(event)
            }
            return handled ? nil : event
        }
    }

    /// Installs the event tap for system shortcuts while a session runs in
    /// the key window, and removes it otherwise. The window's controller
    /// calls this when the window becomes or stops being key.
    func updateSystemShortcutTap() {
        let capturesNow = capturesSystemShortcuts && session != nil && window?.isKeyWindow == true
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
        guard let session, let window, window.isKeyWindow, window.attachedSheet == nil else {
            return false
        }
        if event.type == .keyDown, performAppShortcut(event) {
            // The host saw the shortcut's modifiers go down. Releasing them
            // there now, and ignoring them until the user lifts them, keeps a
            // Command key released on its own from reaching a Windows host
            // as the Windows key.
            session.releaseAll()
            hostModifierKeys = Self.heldModifierKeys(in: event.modifierFlags)
            return true
        }
        switch event.type {
        case .keyDown, .keyUp:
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
    private func performAppShortcut(_ event: NSEvent) -> Bool {
        let modifiers = event.modifierFlags.intersection([.control, .option, .command, .shift])
        guard UserDefaults.standard.bool(forKey: AppSettings.appShortcutsInSessions),
              modifiers == [.control, .option, .command]
        else {
            return false
        }
        return NSApp.mainMenu?.performKeyEquivalent(with: event) == true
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
    private func syncModifiers(_ flags: NSEvent.ModifierFlags, to session: ClientSession) {
        let keysDown = Self.heldModifierKeys(in: flags)
        for keyCode in hostModifierKeys.subtracting(keysDown) {
            sendKey(keyCode, down: false, to: session)
        }
        for keyCode in keysDown.subtracting(hostModifierKeys) {
            sendKey(keyCode, down: true, to: session)
        }
        hostModifierKeys = keysDown
    }

    private func sendKey(_ keyCode: UInt16, down: Bool, to session: ClientSession) {
        if let usage = MacKeyboard.usage(forKeyCode: keyCode) {
            session.sendKey(usage: usage, down: down)
        }
    }

    // MARK: - Mouse and trackpad

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingArea {
            removeTrackingArea(trackingArea)
        }
        let trackingArea = NSTrackingArea(rect: .zero, options: [.mouseMoved, .activeInKeyWindow, .inVisibleRect], owner: self)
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
        let point = convert(event.locationInWindow, from: nil)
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
        sendPointer(at: point)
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
        // The host's pointer moves with the video under the Mac's pointer.
        sendPointer(at: point)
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

    override func mouseMoved(with event: NSEvent) { movePointer(event) }
    override func mouseDragged(with event: NSEvent) { movePointer(event) }
    override func rightMouseDragged(with event: NSEvent) { movePointer(event) }
    override func otherMouseDragged(with event: NSEvent) { movePointer(event) }

    override func mouseDown(with event: NSEvent) {
        window?.makeFirstResponder(self)
        let modifiers = event.modifierFlags.intersection([.control, .option, .command, .shift])
        let mapping = clickMappings.first { Self.flag(of: $0.modifier) == modifiers }
        leftPress = mapping.map { ($0.button, Self.flag(of: $0.modifier)) } ?? (1, [])
        sendButton(leftPress.button, down: true, event, hiding: leftPress.hiddenModifier)
    }

    override func mouseUp(with event: NSEvent) {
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

    override func rightMouseDown(with event: NSEvent) { sendButton(2, down: true, event) }
    override func rightMouseUp(with event: NSEvent) { sendButton(2, down: false, event) }

    override func otherMouseDown(with event: NSEvent) {
        if let button = Self.recordButton(forOtherMouseButton: event.buttonNumber) {
            sendButton(button, down: true, event)
        }
    }

    override func otherMouseUp(with event: NSEvent) {
        if let button = Self.recordButton(forOtherMouseButton: event.buttonNumber) {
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
        wheelRemainder.dy += event.scrollingDeltaY * unitsPerDelta
        wheelRemainder.dx -= event.scrollingDeltaX * unitsPerDelta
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
