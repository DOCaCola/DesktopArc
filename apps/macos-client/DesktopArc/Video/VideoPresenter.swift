// SPDX-License-Identifier: MPL-2.0

import CoreVideo
import Metal
import QuartzCore

/// Shows decoded frames in a Metal layer. Each frame is copied into a
/// drawable of the video's size, and Core Animation scales the layer to the
/// place of the video in the view.
///
/// The decoder presents from its own thread. With vertical sync off the
/// frame reaches the screen without waiting for the next refresh, which
/// saves up to one refresh interval and may tear.
final class VideoPresenter: Sendable {
    /// The view sets up the layer on the main thread, and the decoder's thread
    /// takes drawables from it, which Core Animation allows from any thread.
    nonisolated(unsafe) let layer: CAMetalLayer
    private let queue: MTLCommandQueue
    nonisolated(unsafe) private let textureCache: CVMetalTextureCache

    init() {
        let device = MTLCreateSystemDefaultDevice()!
        queue = device.makeCommandQueue()!
        var cache: CVMetalTextureCache?
        CVMetalTextureCacheCreate(kCFAllocatorDefault, nil, device, nil, &cache)
        textureCache = cache!
        layer = CAMetalLayer()
        layer.device = device
        layer.pixelFormat = .bgra8Unorm
        // The blit writes into the drawable's texture.
        layer.framebufferOnly = false
        layer.colorspace = CGColorSpace(name: CGColorSpace.itur_709)
        layer.contentsGravity = .resize
        layer.magnificationFilter = .linear
        layer.minificationFilter = .linear
    }

    var waitsForVerticalSync: Bool {
        get { layer.displaySyncEnabled }
        set { layer.displaySyncEnabled = newValue }
    }

    /// On, Core Animation converts the frames from Rec. 709 to the color
    /// space of the Mac's screen. Off, the screen shows the host's pixel
    /// values unchanged, for a host that manages color for this screen itself.
    var matchesColors: Bool {
        get { layer.colorspace != nil }
        set { layer.colorspace = newValue ? CGColorSpace(name: CGColorSpace.itur_709) : nil }
    }

    /// Shows a frame that the decoder made Metal compatible, in BGRA or in
    /// 10 bits per component. The layer takes the frame's pixel format, so
    /// the blit copies 10-bit frames without losing their extra steps.
    func present(_ pixelBuffer: CVPixelBuffer) {
        let width = CVPixelBufferGetWidth(pixelBuffer)
        let height = CVPixelBufferGetHeight(pixelBuffer)
        let size = CGSize(width: width, height: height)
        if layer.drawableSize != size {
            layer.drawableSize = size
        }
        let pixelFormat: MTLPixelFormat = CVPixelBufferGetPixelFormatType(pixelBuffer) == kCVPixelFormatType_ARGB2101010LEPacked
            ? .bgr10a2Unorm
            : .bgra8Unorm
        if layer.pixelFormat != pixelFormat {
            layer.pixelFormat = pixelFormat
        }
        var cvTexture: CVMetalTexture?
        CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, textureCache, pixelBuffer, nil, pixelFormat, width, height, 0, &cvTexture
        )
        guard let cvTexture, let texture = CVMetalTextureGetTexture(cvTexture),
              let drawable = layer.nextDrawable(),
              let commandBuffer = queue.makeCommandBuffer(),
              let blit = commandBuffer.makeBlitCommandEncoder()
        else {
            return
        }
        blit.copy(
            from: texture, sourceSlice: 0, sourceLevel: 0,
            sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0), sourceSize: MTLSize(width: width, height: height, depth: 1),
            to: drawable.texture, destinationSlice: 0, destinationLevel: 0,
            destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
        )
        blit.endEncoding()
        commandBuffer.present(drawable)
        // The frame's memory stays with the texture until the GPU copied it.
        nonisolated(unsafe) let frameTexture = cvTexture
        commandBuffer.addCompletedHandler { _ in
            withExtendedLifetime(frameTexture) {}
        }
        commandBuffer.commit()
    }
}
