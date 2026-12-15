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
/// screen. The frame waits in a single slot, and a serial queue draws the
/// frame in the slot as soon as the layer has a free drawable. A frame that
/// a newer one replaces in the slot is never drawn. The layer has two
/// drawables, one on the screen and one on its way there, so frames that
/// the screen has no time for give way to newer ones instead of queueing
/// in Core Animation and delaying every later frame. With three drawables
/// a stream of 120 frames per second reached a 120 Hz screen about 10 ms
/// later. Drawing at a display link's refresh callbacks added another
/// 10 ms, and drawing only after Core Animation reported the previous
/// frame on the screen showed about 40 of the 120 frames. With vertical
/// sync off the frame reaches the screen without waiting for the next
/// refresh, which may tear.
///
/// The reports of frames on the screen only feed the statistics, because
/// they sometimes never come for a visible window.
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

    /// A new frame from the host, as opposed to one drawn again.
    private struct NewFrame: @unchecked Sendable {
        /// When the host captured it, in seconds on the host's clock.
        let capture: CFTimeInterval
        let onScreen: @Sendable (CFTimeInterval) -> Void
    }

    /// A frame waiting to be drawn. A frame drawn again for a new placement
    /// has no `new` part and reports no time on screen.
    private struct PendingFrame: @unchecked Sendable {
        let pixelBuffer: CVPixelBuffer
        let new: NewFrame?
    }

    /// A frame taken from the slot to be drawn.
    private struct TakenFrame: @unchecked Sendable {
        let frame: PendingFrame
        /// For a new frame, the capture time of the first new frame that
        /// arrived since the last new frame was taken.
        let firstArrival: CFTimeInterval?
        let placement: VideoPlacement
    }

    /// When a new frame reached the screen and when the host captured it.
    private struct ShownFrame {
        let presented: CFTimeInterval
        let capture: CFTimeInterval
    }

    /// How new frames reached the screen since the last report.
    ///
    /// The host sends nothing while its screen stays the same, so a gap
    /// between two frames on the screen only counts when the host captured
    /// new content within `motion` after the earlier frame. Frames that a
    /// newer one replaced count as such content. A frame captured before the
    /// one on the screen brings no new content, such as the frame the host
    /// held while the video was paused. Frames lost on the network look like
    /// an idle host, because the first one to arrive was captured late.
    private struct Delivery {
        var shown = 0
        /// New frames that a newer one replaced before they were drawn.
        var replaced = 0
        /// New frames that Core Animation discarded without showing them,
        /// or that found no drawable.
        var notShown = 0
        /// Times between two frames on the screen while the host had new
        /// content.
        var gaps: [CFTimeInterval] = []
        /// For the same frames, how much longer each gap was than the time
        /// from the earlier frame's capture to the capture of the first new
        /// frame after it.
        var delays: [CFTimeInterval] = []
    }

    /// How new frames reached the screen since the last report.
    struct Presentation {
        var shown = 0
        var replaced = 0
        var notShown = 0
        /// Median and 99th percentile of the times between frames on the
        /// screen while the host had new content, nil without two such gaps.
        var gaps: (median: CFTimeInterval, p99: CFTimeInterval)?
        /// Such gaps of `freeze` or longer.
        var freezes = 0
        /// Screen refreshes that showed an older frame although the host's
        /// capture times called for a newer one.
        var missedRefreshes = 0
    }

    /// The host captured new content within this time after the frame on the
    /// screen, so the screen should have changed about as quickly.
    private static let motion: CFTimeInterval = 0.1
    /// A frame stays on the screen this long or longer although the host had
    /// new content, the freeze threshold of common remote desktop benchmarks.
    private static let freeze: CFTimeInterval = 0.18

    /// The newest decoded frame that waits to be drawn, whether the queue
    /// draws frames, and where frames go.
    private struct Slot: @unchecked Sendable {
        var pending: PendingFrame?
        var drawing = false
        /// The capture time of the first new frame that arrived since the
        /// last new frame was taken.
        var firstArrival: CFTimeInterval?
        /// The last new frame on the screen.
        var lastShown: ShownFrame?
        var delivery = Delivery()
        /// The newest decoded frame, drawn again when the placement changes.
        var newest: CVPixelBuffer?
        var placement = VideoPlacement(source: CGRect(x: 0, y: 0, width: 1, height: 1), pixelSize: .zero)

        /// Marks frames as being drawn and tells whether the caller starts
        /// the queue. A queue that already draws takes the pending frame up.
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
    private let pipelines: [MTLPixelFormat: MTLRenderPipelineState]
    nonisolated(unsafe) private let textureCache: CVMetalTextureCache
    private let colorState = Mutex(ColorState())
    private let slot = Mutex(Slot())
    private let drawingQueue = DispatchQueue(label: "org.desktoparc.client.video-presenter", qos: .userInteractive)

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
        layer.maximumDrawableCount = 2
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
    /// `capture` is when the host captured the frame, in seconds on the
    /// host's clock.
    func present(
        _ pixelBuffer: CVPixelBuffer,
        capture: CFTimeInterval,
        onScreen: @escaping @Sendable (CFTimeInterval) -> Void
    ) {
        startDrawing { slot in
            if slot.pending?.new != nil {
                slot.delivery.replaced += 1
            }
            if slot.firstArrival == nil {
                slot.firstArrival = capture
            }
            slot.pending = PendingFrame(pixelBuffer: pixelBuffer, new: NewFrame(capture: capture, onScreen: onScreen))
            slot.newest = pixelBuffer
            return true
        }
    }

    /// Moves the frames to a new part of the video or a new size, and draws
    /// the newest frame again there unless a newer one already waits.
    func place(_ placement: VideoPlacement) {
        startDrawing { slot in
            guard slot.placement != placement else { return false }
            slot.placement = placement
            guard let newest = slot.newest else { return false }
            if slot.pending == nil {
                slot.pending = PendingFrame(pixelBuffer: newest, new: nil)
            }
            return true
        }
    }

    /// Updates the slot with `update`, which tells whether it left a frame
    /// to draw, and starts the drawing queue unless it runs.
    private func startDrawing(_ update: (inout Slot) -> Bool) {
        let starts = slot.withLock { slot in
            update(&slot) && slot.startDrawing()
        }
        guard starts else { return }
        drawingQueue.async { [self] in
            while let taken = take() {
                draw(taken)
            }
        }
    }

    /// How new frames reached the screen since the last call. A screen
    /// refresh takes `refreshInterval`.
    func takePresentation(refreshInterval: CFTimeInterval) -> Presentation {
        let delivery = slot.withLock { slot in
            defer { slot.delivery = Delivery() }
            return slot.delivery
        }
        let gaps = delivery.gaps.sorted()
        return Presentation(
            shown: delivery.shown,
            replaced: delivery.replaced,
            notShown: delivery.notShown,
            gaps: gaps.count < 2 ? nil : (gaps[gaps.count / 2], gaps[gaps.count * 99 / 100]),
            freezes: gaps.count { $0 >= Self.freeze },
            missedRefreshes: delivery.delays.reduce(0) { $0 + max(0, Int($1 / refreshInterval)) }
        )
    }

    /// The video resumes after the client paused it. The time until the next
    /// frame reaches the screen is the pause, so it counts as no gap.
    func resumeAfterPause() {
        slot.withLock { $0.lastShown = nil }
    }

    /// Takes the pending frame to draw it. Without one, the queue stops
    /// drawing.
    private func take() -> TakenFrame? {
        slot.withLock { slot in
            guard let frame = slot.pending.take() else {
                slot.drawing = false
                return nil
            }
            let firstArrival = frame.new == nil ? nil : slot.firstArrival.take()
            return TakenFrame(frame: frame, firstArrival: firstArrival, placement: slot.placement)
        }
    }

    /// Counts a new frame that reached the screen at `presented`, or that
    /// never will at nil.
    private func newFrameFinished(_ frame: NewFrame, firstArrival: CFTimeInterval, presented: CFTimeInterval?) {
        slot.withLock { slot in
            guard let presented else {
                // The frames that arrived since take its place on the screen.
                slot.firstArrival = min(slot.firstArrival ?? firstArrival, firstArrival)
                slot.delivery.notShown += 1
                return
            }
            slot.delivery.shown += 1
            if let last = slot.lastShown, (0...Self.motion).contains(firstArrival - last.capture) {
                let gap = presented - last.presented
                slot.delivery.gaps.append(gap)
                slot.delivery.delays.append(gap - (firstArrival - last.capture))
            }
            slot.lastShown = ShownFrame(presented: presented, capture: frame.capture)
        }
        if let presented {
            frame.onScreen(presented)
        }
    }

    /// The drawn frame reached the screen at `presented`, or will not at
    /// nil.
    private func drawingFinished(_ taken: TakenFrame, presented: CFTimeInterval?) {
        if let new = taken.frame.new {
            newFrameFinished(new, firstArrival: taken.firstArrival!, presented: presented)
        }
    }

    /// Runs on the drawing queue. Waits for a free drawable, which Core
    /// Animation returns once the screen shows the next one, or after a
    /// second without one.
    private func draw(_ taken: TakenFrame) {
        let placement = taken.placement
        // A view without area has no drawable.
        guard placement.pixelSize.width > 0, placement.pixelSize.height > 0 else {
            drawingFinished(taken, presented: nil)
            return
        }
        let pixelBuffer = taken.frame.pixelBuffer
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
            drawingFinished(taken, presented: nil)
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
        drawable.addPresentedHandler { [self] drawable in
            drawingFinished(taken, presented: drawable.presentedTime > 0 ? drawable.presentedTime : nil)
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
