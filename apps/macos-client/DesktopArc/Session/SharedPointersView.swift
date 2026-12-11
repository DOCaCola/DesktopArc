// SPDX-License-Identifier: MPL-2.0

import AppKit

/// Pointers drawn over the video, design document 18. One is the host
/// cursor while this Mac does not have control, because the Mac's own
/// pointer then stays a Mac pointer. It carries the name of the person in
/// the session who has control. The others belong to the people in a shared
/// session who point at things without control, each in its own color and
/// with its name.
final class SharedPointersView: NSView {
    /// A pointer from 0 to 1 across and down the video.
    struct Pointer: Equatable {
        var position: CGPoint
        var name: String
        /// Picks the color of the pointer and its name.
        var participant: UInt32
    }

    private static let colors: [NSColor] = [.systemBlue, .systemOrange, .systemGreen, .systemPink, .systemPurple, .systemTeal]
    private static let nameFont = NSFont.systemFont(ofSize: 11, weight: .semibold)

    /// The video's frame in this view. The pointers move with it when the video zooms or pans.
    var videoRect = CGRect.zero {
        didSet { needsDisplay = true }
    }
    /// The host cursor's shape while this Mac does not have control, nil while the host hides its cursor.
    var hostCursorShape: NSCursor? {
        didSet { needsDisplay = true }
    }
    /// The host cursor with the name of the person who has control, which is
    /// empty while nobody in the session has it. Nil while the cursor is on another display.
    var hostCursor: Pointer? {
        didSet { needsDisplay = true }
    }
    /// The pointers of the other people without control, by participant ID.
    var partners: [UInt32: Pointer] = [:] {
        didSet { needsDisplay = true }
    }

    override var isFlipped: Bool { true }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func draw(_ dirtyRect: NSRect) {
        if let hostCursorShape, let hostCursor {
            let point = location(of: hostCursor)
            let image = hostCursorShape.image
            let origin = CGPoint(x: point.x - hostCursorShape.hotSpot.x, y: point.y - hostCursorShape.hotSpot.y)
            image.draw(in: CGRect(origin: origin, size: image.size), from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
            if !hostCursor.name.isEmpty {
                drawName(of: hostCursor, at: CGPoint(x: origin.x + image.size.width, y: origin.y + image.size.height))
            }
        }
        for partner in partners.values {
            let point = location(of: partner)
            drawArrow(at: point, color: Self.color(of: partner))
            drawName(of: partner, at: CGPoint(x: point.x + 10, y: point.y + 18))
        }
    }

    private func location(of pointer: Pointer) -> CGPoint {
        CGPoint(
            x: videoRect.minX + pointer.position.x * videoRect.width,
            y: videoRect.minY + pointer.position.y * videoRect.height
        )
    }

    private static func color(of pointer: Pointer) -> NSColor {
        colors[Int(pointer.participant) % colors.count]
    }

    /// An arrow with its tip at the point and a white outline.
    private func drawArrow(at tip: CGPoint, color: NSColor) {
        let corners: [(x: CGFloat, y: CGFloat)] = [(0, 0), (0, 17), (4.5, 13), (7.5, 20), (10, 19), (7, 12.5), (12.5, 12.5)]
        let outline = corners.map { CGPoint(x: tip.x + $0.x, y: tip.y + $0.y) }
        let path = NSBezierPath()
        path.move(to: outline[0])
        for point in outline.dropFirst() {
            path.line(to: point)
        }
        path.close()
        path.lineWidth = 1.5
        path.lineJoinStyle = .round
        color.setFill()
        path.fill()
        NSColor.white.setStroke()
        path.stroke()
    }

    /// The name in a rounded box in the pointer's color, with its top left corner at the point.
    private func drawName(of pointer: Pointer, at origin: CGPoint) {
        let text = NSAttributedString(string: pointer.name, attributes: [.font: Self.nameFont, .foregroundColor: NSColor.white])
        let size = text.size()
        let box = CGRect(x: origin.x, y: origin.y, width: ceil(size.width) + 10, height: ceil(size.height) + 4)
        Self.color(of: pointer).setFill()
        NSBezierPath(roundedRect: box, xRadius: 4, yRadius: 4).fill()
        text.draw(at: CGPoint(x: box.minX + 5, y: box.minY + 2))
    }
}
