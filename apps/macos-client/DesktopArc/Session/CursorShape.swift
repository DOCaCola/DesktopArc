// SPDX-License-Identifier: MPL-2.0

import AppKit

/// A host cursor shape in ARGB with an optional inversion mask.
struct CursorShape: Sendable {
    /// Stable for the same pixels, size, and hotspot, so the host sends a
    /// shape's pixels once and its hash afterwards.
    let hash: UInt64
    let width: Int
    let height: Int
    let hotspot: CGPoint
    /// The host display's scale the shape was drawn for, times 100.
    let scalePercent: Int
    /// Width times height pixels, 4 bytes each, in A, R, G, B order with
    /// premultiplied alpha.
    let argb: [UInt8]
    /// One bit per pixel, most significant bit first, rows padded to whole
    /// bytes. Set bits invert the screen. Empty when nothing inverts.
    let inversionMask: [UInt8]

    /// `NSCursor` takes images only, so inverting pixels turn black with a
    /// one-pixel white outline, which keeps the I-beam of Windows text fields
    /// readable on dark and light backgrounds.
    func makeCursor(pointsPerPixel: CGFloat) -> NSCursor {
        let bitmap = NSBitmapImageRep(
            bitmapDataPlanes: nil,
            pixelsWide: width,
            pixelsHigh: height,
            bitsPerSample: 8,
            samplesPerPixel: 4,
            hasAlpha: true,
            isPlanar: false,
            colorSpaceName: .deviceRGB,
            bitmapFormat: [],
            bytesPerRow: width * 4,
            bitsPerPixel: 32
        )!
        let rgba = bitmap.bitmapData!
        for y in 0..<height {
            for x in 0..<width {
                let pixel = (y * width + x) * 4
                let rgbaPixel: (UInt8, UInt8, UInt8, UInt8) = if inverts(x, y) {
                    (0, 0, 0, 255)
                } else if argb[pixel] == 0 && (inverts(x - 1, y) || inverts(x + 1, y) || inverts(x, y - 1) || inverts(x, y + 1)) {
                    (255, 255, 255, 255)
                } else {
                    (argb[pixel + 1], argb[pixel + 2], argb[pixel + 3], argb[pixel])
                }
                (rgba[pixel], rgba[pixel + 1], rgba[pixel + 2], rgba[pixel + 3]) = rgbaPixel
            }
        }
        let image = NSImage(size: NSSize(width: CGFloat(width) * pointsPerPixel, height: CGFloat(height) * pointsPerPixel))
        image.addRepresentation(bitmap)
        return NSCursor(image: image, hotSpot: NSPoint(x: hotspot.x * pointsPerPixel, y: hotspot.y * pointsPerPixel))
    }

    private func inverts(_ x: Int, _ y: Int) -> Bool {
        guard !inversionMask.isEmpty, (0..<width).contains(x), (0..<height).contains(y) else { return false }
        let bytesPerRow = (width + 7) / 8
        return inversionMask[y * bytesPerRow + x / 8] & (0x80 >> (x % 8)) != 0
    }
}

/// The host can reuse the last 64 shapes on this connection by hash.
/// Only a fresh copy of the pixels moves a shape to the end of the list.
struct CursorShapeCache {
    private var shapes: [UInt64: CursorShape] = [:]
    private var order: [UInt64] = []

    var hashes: [UInt64] { order }

    subscript(hash: UInt64) -> CursorShape? { shapes[hash] }

    mutating func insert(_ shape: CursorShape) -> UInt64? {
        order.removeAll { $0 == shape.hash }
        order.append(shape.hash)
        shapes[shape.hash] = shape
        guard order.count > 64 else { return nil }
        let evicted = order.removeFirst()
        shapes[evicted] = nil
        return evicted
    }
}
