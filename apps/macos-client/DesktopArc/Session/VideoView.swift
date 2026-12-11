// SPDX-License-Identifier: MPL-2.0

import AppKit
import AVFoundation
import Carbon.HIToolbox

/// Shows a host display, draws the host's cursor, and sends keyboard, mouse,
/// and trackpad input to the session.
@MainActor
final class VideoView: NSView {
    /// One wheel notch in the units of wheel records.
    private static let wheelNotch: CGFloat = 120
    /// Windows scrolls three lines of text per notch, about 40 points.
    private static let wheelUnitsPerPoint: CGFloat = 3
    private static let capsLockKeyCode: UInt16 = 0x39
    /// Device-dependent flags from IOLLEvent.h that tell whether a modifier
    /// key is down, keyed by the modifier's key code.
    private static let modifierFlagMasks: [UInt16: UInt] = [
        0x3B: 0x0000_0001, // Left Control
        0x38: 0x0000_0002, // Left Shift
        0x3C: 0x0000_0004, // Right Shift
        0x37: 0x0000_0008, // Left Command
        0x36: 0x0000_0010, // Right Command
        0x3A: 0x0000_0020, // Left Option
        0x3D: 0x0000_0040, // Right Option
        0x3E: 0x0000_2000, // Right Control
    ]
    private static let hiddenCursor = NSCursor(image: NSImage(size: NSSize(width: 1, height: 1)), hotSpot: .zero)
    /// The host sends a shape's pixels once, so the view keeps the last 64 shapes.
    private static let cursorCacheSize = 64

    let displayLayer = AVSampleBufferDisplayLayer()

    /// Receives input while it is set.
    var session: ClientSession? {
        didSet { updateKeyMonitor() }
    }
    /// Display index of the shown host display in input records.
    var display: UInt32 = 0
    /// Size of the video in host pixels.
    var videoSize = CGSize.zero {
        didSet { updateHostCursor() }
    }

    private var keyMonitor: Any?
    private var trackingArea: NSTrackingArea?
    /// Wheel motion below one unit, kept for the next scroll event.
    private var wheelRemainder = CGVector.zero
    private var cursorShapes: [UInt64: CursorShape] = [:]
    /// Hashes of the cached shapes, oldest first.
    private var cursorHashes: [UInt64] = []
    private var cursorShape: CursorShape?
    private var cursorVisible = true
    private var hostCursor = NSCursor.arrow

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        displayLayer.videoGravity = .resizeAspect
        displayLayer.backgroundColor = NSColor.black.cgColor
        layer = displayLayer
        wantsLayer = true
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override var isFlipped: Bool { true }
    override var acceptsFirstResponder: Bool { true }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    /// Area of the view the video fills, letterboxed to its aspect ratio.
    private var videoRect: CGRect {
        videoSize == .zero ? bounds : AVMakeRect(aspectRatio: videoSize, insideRect: bounds)
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        updateHostCursor()
    }

    func requestKeyframe() {
        session?.requestKeyframe(display: display)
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
        addCursorRect(videoRect, cursor: hostCursor)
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
            let handled = MainActor.assumeIsolated { self?.handleKeyEvent(event) ?? false }
            return handled ? nil : event
        }
    }

    private func handleKeyEvent(_ event: NSEvent) -> Bool {
        guard let session, let window, event.window === window, window.isKeyWindow, window.attachedSheet == nil else {
            return false
        }
        switch event.type {
        case .keyDown, .keyUp:
            sendKey(event.keyCode, down: event.type == .keyDown, to: session)
        case .flagsChanged where event.keyCode == Self.capsLockKeyCode:
            // macOS reports Caps Lock once per press, as a change of its lock
            // state, so the host gets a whole press to toggle its own state.
            sendKey(event.keyCode, down: true, to: session)
            sendKey(event.keyCode, down: false, to: session)
        case .flagsChanged:
            // Fn has no usage and no device mask, and stays on the Mac.
            if let mask = Self.modifierFlagMasks[event.keyCode] {
                sendKey(event.keyCode, down: event.modifierFlags.rawValue & mask != 0, to: session)
            }
        default:
            return false
        }
        return true
    }

    private func sendKey(_ keyCode: UInt16, down: Bool, to session: ClientSession) {
        let isoKeyboard = KBGetLayoutType(Int16(LMGetKbdType())) == PhysicalKeyboardLayoutType(kKeyboardISO)
        if let usage = macKeyUsage(keyCode: keyCode, isoKeyboard: isoKeyboard) {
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
    private func hostPosition(of event: NSEvent) -> (x: UInt16, y: UInt16) {
        let point = convert(event.locationInWindow, from: nil)
        let rect = videoRect
        let x = min(max((point.x - rect.minX) / rect.width, 0), 1)
        let y = min(max((point.y - rect.minY) / rect.height, 0), 1)
        return (UInt16((x * 65535).rounded()), UInt16((y * 65535).rounded()))
    }

    private func sendPointer(_ event: NSEvent) {
        let position = hostPosition(of: event)
        session?.sendPointer(display: display, x: position.x, y: position.y)
    }

    /// Buttons as numbered in button records: 1 left, 2 right, 3 middle, 4 back, 5 forward.
    private func sendButton(_ button: UInt16, down: Bool, _ event: NSEvent) {
        let position = hostPosition(of: event)
        session?.sendButton(display: display, button: button, down: down, x: position.x, y: position.y)
    }

    private static func recordButton(forOtherMouseButton buttonNumber: Int) -> UInt16? {
        switch buttonNumber {
        case 2: 3
        case 3: 4
        case 4: 5
        default: nil
        }
    }

    override func mouseMoved(with event: NSEvent) { sendPointer(event) }
    override func mouseDragged(with event: NSEvent) { sendPointer(event) }
    override func rightMouseDragged(with event: NSEvent) { sendPointer(event) }
    override func otherMouseDragged(with event: NSEvent) { sendPointer(event) }

    override func mouseDown(with event: NSEvent) {
        window?.makeFirstResponder(self)
        sendButton(1, down: true, event)
    }

    override func mouseUp(with event: NSEvent) { sendButton(1, down: false, event) }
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
}
