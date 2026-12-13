// SPDX-License-Identifier: MPL-2.0

import CoreVideo
import Metal
import QuartzCore
import Synchronization

/// The part of the video that the layer shows, and the layer's size in
/// screen pixels.
struct VideoPlacement: Equatable {
    /// The shown part of the video, in fractions of its width and height
    /// from its top left corner.
    var source: CGRect
    var pixelSize: CGSize
}

/// Shows decoded frames in a Metal layer. The presenter scales each frame
/// into a drawable of the layer's size in screen pixels, so Core Animation
/// and the display show the drawable's pixels unchanged. macOS scales a
/// layer of another size either in the window server or in the display
/// hardware, and their filters differ. It switches between the two as
/// frames arrive irregularly, which made text in a full screen window
/// flicker in brightness and position.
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

    /// A frame waiting to be drawn. A frame drawn again for a new placement
    /// reports no time on screen.
    private struct PendingFrame: @unchecked Sendable {
        let pixelBuffer: CVPixelBuffer
        let onScreen: (@Sendable (CFTimeInterval) -> Void)?
    }

    /// The newest decoded frame that waits to be drawn, whether a drawn
    /// frame has yet to reach the screen, and where frames go.
    private struct Slot: @unchecked Sendable {
        var pending: PendingFrame?
        var drawing = false
        /// The newest decoded frame, drawn again when the placement changes.
        var newest: CVPixelBuffer?
        var placement = VideoPlacement(source: CGRect(x: 0, y: 0, width: 1, height: 1), pixelSize: .zero)

        /// Marks a frame as on its way and tells whether the caller starts
        /// drawing it. A frame still on its way to the screen takes the
        /// pending one up once it is there.
        mutating func startDrawing() -> Bool {
            let idle = !drawing
            drawing = true
            return idle
        }
    }

    /// The view sets up the layer on the main thread, and the drawing queue
    /// takes drawables from it, which Core Animation allows from any thread.
    nonisolated(unsafe) let layer: CAMetalLayer
    private let queue: MTLCommandQueue
    /// Scaling pipelines for the drawable's 8-bit and 10-bit pixel formats.
    nonisolated(unsafe) private let pipelines: [MTLPixelFormat: MTLRenderPipelineState]
    nonisolated(unsafe) private let textureCache: CVMetalTextureCache
    private let colorState = Mutex(ColorState())
    private let slot = Mutex(Slot())
    private let drawing = DispatchQueue(label: "org.desktoparc.client.video-presenter", qos: .userInteractive)

    init() {
        let device = MTLCreateSystemDefaultDevice()!
        queue = device.makeCommandQueue()!
        let library = device.makeDefaultLibrary()!
        let pipeline = MTLRenderPipelineDescriptor()
        pipeline.vertexFunction = library.makeFunction(name: "videoVertex")
        pipeline.fragmentFunction = library.makeFunction(name: "videoFragment")
        pipelines = Dictionary(uniqueKeysWithValues: [MTLPixelFormat.bgra8Unorm, .bgr10a2Unorm].map { format in
            pipeline.colorAttachments[0].pixelFormat = format
            return (format, try! device.makeRenderPipelineState(descriptor: pipeline))
        })
        var cache: CVMetalTextureCache?
        CVMetalTextureCacheCreate(kCFAllocatorDefault, nil, device, nil, &cache)
        textureCache = cache!
        layer = CAMetalLayer()
        layer.device = device
        layer.pixelFormat = .bgra8Unorm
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
    /// 10-bit frames keep their extra steps.
    /// `onScreen` receives the time on the clock of `CACurrentMediaTime` when
    /// the frame reached the screen. A frame that a newer one replaced before
    /// the screen showed it never calls it.
    func present(_ pixelBuffer: CVPixelBuffer, onScreen: @escaping @Sendable (CFTimeInterval) -> Void) {
        let startsDrawing = slot.withLock { slot in
            slot.pending = PendingFrame(pixelBuffer: pixelBuffer, onScreen: onScreen)
            slot.newest = pixelBuffer
            return slot.startDrawing()
        }
        if startsDrawing {
            drawNext()
        }
    }

    /// Moves the frames to a new part of the video or a new size, and draws
    /// the newest frame again there unless a newer one already waits.
    func place(_ placement: VideoPlacement) {
        let startsDrawing = slot.withLock { slot in
            guard slot.placement != placement else { return false }
            slot.placement = placement
            guard let newest = slot.newest else { return false }
            if slot.pending == nil {
                slot.pending = PendingFrame(pixelBuffer: newest, onScreen: nil)
            }
            return slot.startDrawing()
        }
        if startsDrawing {
            drawNext()
        }
    }

    /// Draws the frame in the slot on the drawing queue. Called while
    /// `drawing` is set and the slot holds a frame.
    private func drawNext() {
        drawing.async { [self] in
            let (frame, placement) = slot.withLock { ($0.pending.take()!, $0.placement) }
            draw(frame, at: placement)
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
    private func draw(_ frame: PendingFrame, at placement: VideoPlacement) {
        // A view without area has no drawable.
        guard placement.pixelSize.width > 0, placement.pixelSize.height > 0 else {
            drawingFinished()
            return
        }
        let pixelBuffer = frame.pixelBuffer
        let width = CVPixelBufferGetWidth(pixelBuffer)
        let height = CVPixelBufferGetHeight(pixelBuffer)
        if layer.drawableSize != placement.pixelSize {
            layer.drawableSize = placement.pixelSize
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
              let commandBuffer = queue.makeCommandBuffer()
        else {
            drawingFinished()
            return
        }
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .dontCare
        pass.colorAttachments[0].storeAction = .store
        let encoder = commandBuffer.makeRenderCommandEncoder(descriptor: pass)!
        encoder.setRenderPipelineState(pipelines[pixelFormat]!)
        var source = SIMD4<Float>(
            Float(placement.source.minX), Float(placement.source.minY),
            Float(placement.source.width), Float(placement.source.height)
        )
        encoder.setVertexBytes(&source, length: MemoryLayout<SIMD4<Float>>.stride, index: 0)
        encoder.setFragmentTexture(texture, index: 0)
        encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        encoder.endEncoding()
        let onScreen = frame.onScreen
        drawable.addPresentedHandler { [self] drawable in
            if let onScreen, drawable.presentedTime > 0 {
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
