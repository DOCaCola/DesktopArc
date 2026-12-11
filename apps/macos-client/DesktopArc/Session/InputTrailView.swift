// SPDX-License-Identifier: MPL-2.0

import AppKit
import SwiftUI

/// Draws a short trail behind the pointer from the Mac's own mouse events.
/// Movements show at once, while the host's cursor follows a round trip
/// later, which makes fast drawing and pointing easier over slow networks.
final class InputTrailView: NSView {
    private struct Point {
        let location: CGPoint
        let time: CFTimeInterval
    }

    /// The round trip to the host, which sets the trail's length in the
    /// automatic setting. Nil until the session measured it.
    var roundTrip: Duration?

    private var points: [Point] = []
    private var displayLink: CADisplayLink?
    private var color = NSColor.systemOrange
    private var width: CGFloat = 3
    private var duration: CFTimeInterval = 0.15

    override var isFlipped: Bool { true }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    /// Adds a pointer position in the view's coordinates. A trail that
    /// starts takes the current settings.
    func add(_ location: CGPoint) {
        guard UserDefaults.standard.bool(forKey: AppSettings.showsInputTrail) else { return }
        if points.isEmpty {
            applySettings()
        }
        points.append(Point(location: location, time: CACurrentMediaTime()))
        if displayLink == nil {
            let link = displayLink(target: self, selector: #selector(step))
            link.add(to: .main, forMode: .common)
            displayLink = link
        }
        needsDisplay = true
    }

    private func applySettings() {
        let defaults = UserDefaults.standard
        color = NSColor(hex: defaults.string(forKey: AppSettings.inputTrailColor)!) ?? .systemOrange
        width = defaults.double(forKey: AppSettings.inputTrailWidth)
        let milliseconds = defaults.integer(forKey: AppSettings.inputTrailMilliseconds)
        if milliseconds > 0 {
            duration = Double(milliseconds) / 1000
        } else {
            // The trail lasts until the host's cursor caught up, with a margin for decoding and display.
            let roundTripSeconds = roundTrip.map { Double($0.components.attoseconds) / 1e18 + Double($0.components.seconds) } ?? 0.1
            duration = roundTripSeconds + 0.05
        }
    }

    @objc private func step(_ link: CADisplayLink) {
        let oldest = CACurrentMediaTime() - duration
        points.removeAll { $0.time < oldest }
        if points.isEmpty {
            link.invalidate()
            displayLink = nil
        }
        needsDisplay = true
    }

    /// Segments fade and thin out with their age.
    override func draw(_ dirtyRect: NSRect) {
        let now = CACurrentMediaTime()
        for (start, end) in zip(points, points.dropFirst()) {
            let freshness = CGFloat(max(0, 1 - (now - end.time) / duration))
            let path = NSBezierPath()
            path.lineWidth = width * (0.4 + 0.6 * freshness)
            path.lineCapStyle = .round
            path.move(to: start.location)
            path.line(to: end.location)
            color.withAlphaComponent(freshness).setStroke()
            path.stroke()
        }
    }
}

extension NSColor {
    /// A color from six hexadecimal digits, such as "FF9500".
    convenience init?(hex: String) {
        guard hex.count == 6, let value = UInt32(hex, radix: 16) else { return nil }
        self.init(
            srgbRed: CGFloat((value >> 16) & 0xFF) / 255,
            green: CGFloat((value >> 8) & 0xFF) / 255,
            blue: CGFloat(value & 0xFF) / 255,
            alpha: 1
        )
    }

    /// Six hexadecimal digits of the color in sRGB.
    var hex: String {
        let color = usingColorSpace(.sRGB) ?? self
        return String(
            format: "%02X%02X%02X",
            Int(round(color.redComponent * 255)),
            Int(round(color.greenComponent * 255)),
            Int(round(color.blueComponent * 255))
        )
    }
}
