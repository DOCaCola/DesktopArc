// SPDX-License-Identifier: MPL-2.0

import CoreVideo
import Metal
import QuartzCore
import Synchronization

/// Shows decoded frames in a Metal layer. Each frame is copied into a
/// drawable of the video's size, and Core Animation scales the layer to the
/// place of the video in the view.
///
/// The decoder hands over frames from its own thread and returns at once,
/// so neither the decoder nor the session that feeds it ever waits for the
/// screen. The frame waits in a single slot, and a serial queue draws one
/// frame at a time. It draws the next frame once the screen showed the
/// previous one, taking whatever frame the slot holds then. A frame that a
/// newer one replaces in the slot is never drawn. So at most one frame waits
/// for the screen, and frames that the screen has no time for give way to
/// newer ones instead of filling the layer's drawables and delaying every
/// later frame. With vertical sync off the frame reaches the screen without
/// waiting for the next refresh, which saves up to one refresh interval and
/// may tear.
///
/// Frames of an HDR stream carry the PQ or HLG transfer function, which
/// turns on extended dynamic range for the layer with the matching BT.2100
/// color space, so highlights use the headroom of the Mac's screen.
final class VideoPresenter: Sendable {
    private enum DynamicRange {
        case standard
        case perceptualQuantizer
        case hybridLogGamma

        init(of pixelBuffer: CVPixelBuffer) {
            let transfer = CVBufferCopyAttachment(pixelBuffer, kCVImageBufferTransferFunctionKey, nil) as? String
            self = if transfer == kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ as String {
                .perceptualQuantizer
            } else if transfer == kCVImageBufferTransferFunction_ITU_R_2100_HLG as String {
                .hybridLogGamma
            } else {
                .standard
            }
        }
    }

    /// What decides the layer's color space, changed from the main thread
    /// and the drawing queue.
    private struct ColorState {
        var matchesColors = true
        var range = DynamicRange.standard
    }

    /// A decoded frame waiting to be drawn.
    private struct PendingFrame: @unchecked Sendable {
        let pixelBuffer: CVPixelBuffer
        let onScreen: @Sendable (CFTimeInterval) -> Void
    }

    /// The newest decoded frame that waits to be drawn, and whether a drawn
    /// frame has yet to reach the screen.
    private struct Slot {
        var pending: PendingFrame?
        var drawing = false
    }

    /// The view sets up the layer on the main thread, and the drawing queue
    /// takes drawables from it, which Core Animation allows from any thread.
    nonisolated(unsafe) let layer: CAMetalLayer
    private let queue: MTLCommandQueue
    nonisolated(unsafe) private let textureCache: CVMetalTextureCache
    private let colorState = Mutex(ColorState())
    private let slot = Mutex(Slot())
    private let drawing = DispatchQueue(label: "org.desktoparc.client.video-presenter", qos: .userInteractive)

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
    /// values unchanged, for a host that manages color for this screen
    /// itself. HDR frames always show in their BT.2100 color space.
    var matchesColors: Bool {
        get { colorState.withLock(\.matchesColors) }
        set {
            colorState.withLock { state in
                state.matchesColors = newValue
                applyColorSpace(state)
            }
        }
    }

    private func applyColorSpace(_ state: ColorState) {
        let name: CFString? = switch state.range {
        case .standard: state.matchesColors ? CGColorSpace.itur_709 : nil
        case .perceptualQuantizer: CGColorSpace.itur_2100_PQ
        case .hybridLogGamma: CGColorSpace.itur_2100_HLG
        }
        layer.colorspace = name.flatMap(CGColorSpace.init(name:))
        layer.wantsExtendedDynamicRangeContent = state.range != .standard
    }

    /// Shows a frame that the decoder made Metal compatible, in BGRA or in
    /// 10 bits per component. The layer takes the frame's pixel format, so
    /// the blit copies 10-bit frames without losing their extra steps.
    /// `onScreen` receives the time on the clock of `CACurrentMediaTime` when
    /// the frame reached the screen. A frame that a newer one replaced before
    /// the screen showed it never calls it.
    func present(_ pixelBuffer: CVPixelBuffer, onScreen: @escaping @Sendable (CFTimeInterval) -> Void) {
        let startsDrawing = slot.withLock { slot in
            slot.pending = PendingFrame(pixelBuffer: pixelBuffer, onScreen: onScreen)
            // A frame on its way to the screen takes this one up once it is there.
            let idle = !slot.drawing
            slot.drawing = true
            return idle
        }
        if startsDrawing {
            drawNext()
        }
    }

    /// Draws the frame in the slot on the drawing queue. Called while
    /// `drawing` is set and the slot holds a frame.
    private func drawNext() {
        drawing.async { [self] in
            draw(slot.withLock { $0.pending.take() }!)
        }
    }

    /// The drawn frame reached the screen or will not. The newest frame that
    /// arrived meanwhile goes next.
    private func drawingFinished() {
        let drawsAgain = slot.withLock { slot in
            slot.drawing = slot.pending != nil
            return slot.drawing
        }
        if drawsAgain {
            drawNext()
        }
    }

    /// Runs on the drawing queue.
    private func draw(_ frame: PendingFrame) {
        let pixelBuffer = frame.pixelBuffer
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
        let range = DynamicRange(of: pixelBuffer)
        colorState.withLock { state in
            if state.range != range {
                state.range = range
                applyColorSpace(state)
            }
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
            drawingFinished()
            return
        }
        blit.copy(
            from: texture, sourceSlice: 0, sourceLevel: 0,
            sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0), sourceSize: MTLSize(width: width, height: height, depth: 1),
            to: drawable.texture, destinationSlice: 0, destinationLevel: 0,
            destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
        )
        blit.endEncoding()
        let onScreen = frame.onScreen
        drawable.addPresentedHandler { [self] drawable in
            if drawable.presentedTime > 0 {
                onScreen(drawable.presentedTime)
            }
            drawingFinished()
        }
        commandBuffer.present(drawable)
        // The frame's memory stays with the texture until the GPU copied it.
        nonisolated(unsafe) let frameTexture = cvTexture
        commandBuffer.addCompletedHandler { _ in
            withExtendedLifetime(frameTexture) {}
        }
        commandBuffer.commit()
    }
}
