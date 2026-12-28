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
/// screen. The frame waits in a single slot. A serial queue waits for a free
/// drawable and then draws the frame that is in the slot by that time. A
/// frame that a newer one replaces in the slot is never drawn.
///
/// The layer has two drawables, one on the screen and one on its way there,
/// so frames that the screen has no time for give way to newer ones instead
/// of queueing in Core Animation and delaying every later frame. In a
/// window, three drawables brought a stream of 120 frames per second to a
/// 120 Hz screen about 10 ms later. In full screen, macOS can keep each
/// drawable for several refreshes, and two then show only a part of the
/// frames. The layer gets the third drawable while that lasts. Drawing only
/// after Core Animation reported the previous frame on the screen showed
/// about 40 of 120 frames. With vertical sync off the frame reaches the
/// screen without waiting for the next refresh, which may tear.
///
/// The reports of frames on the screen only feed the statistics, because
/// they sometimes never come for a visible window.
///
/// With vertical sync, each new frame waits for a deadline that keeps the
/// times between frames on the screen as they were between their captures
/// on the host. Without the deadlines, a stream of 60 frames per second on
/// a 120 Hz screen showed frames for one, two or three refreshes, depending
/// on how the network and the decoder moved each frame against the
/// refreshes. The deadlines follow the measured arrival jitter, so frames
/// on a steady network barely wait.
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
        /// With vertical sync, when it should reach the screen, on the clock
        /// of `CACurrentMediaTime`.
        let deadline: CFTimeInterval?
        let onScreen: @Sendable (CFTimeInterval) -> Void
    }

    /// A frame waiting to be drawn. A frame drawn again for a new placement
    /// has no `new` part and reports no time on screen.
    private struct PendingFrame: @unchecked Sendable {
        let pixelBuffer: CVPixelBuffer
        let new: NewFrame?
    }

    /// The properties of the layer that a frame needs. They apply to the
    /// drawables that the layer gives out afterwards.
    private struct LayerFormat: Equatable {
        let size: CGSize
        let pixelFormat: MTLPixelFormat
        let range: DynamicRange

        init(of pixelBuffer: CVPixelBuffer, size: CGSize) {
            self.size = size
            pixelFormat = CVPixelBufferGetPixelFormatType(pixelBuffer) == kCVPixelFormatType_ARGB2101010LEPacked
                ? .bgr10a2Unorm
                : .bgra8Unorm
            range = DynamicRange(of: pixelBuffer)
        }
    }

    /// How many drawables the layer needs, from the times it gave them out.
    private struct DrawableDemand {
        private(set) var count = 2
        private var longCycles = 0
        private var lastReceived: CFTimeInterval = 0
        private var size = CGSize.zero

        /// Starts again with two drawables for another size, because the
        /// window may have entered or left full screen, and after a pause,
        /// when no earlier frame holds up the next one.
        mutating func startsDrawing(size: CGSize, at time: CFTimeInterval) {
            if size != self.size || time - lastReceived > VideoPresenter.motion {
                self = DrawableDemand()
                self.size = size
            }
        }

        /// The drawing queue asked for a drawable at `requested` and got it at `received`.
        mutating func gotDrawable(requested: CFTimeInterval, received: CFTimeInterval, refreshInterval: CFTimeInterval) {
            let isLong = received - lastReceived > VideoPresenter.longCycle * refreshInterval
                && received - requested > VideoPresenter.drawableWait * refreshInterval
            // The first drawable after a start ends no cycle.
            longCycles = isLong && lastReceived > 0 ? longCycles + 1 : 0
            lastReceived = received
            if longCycles == VideoPresenter.longCycles {
                count = 3
            }
        }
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
    /// While frames wait, two drawables become free one refresh apart. More
    /// than this many refreshes show that macOS keeps them longer.
    private static let longCycle = 1.5
    /// The drawing queue waited for a drawable when it took longer than this
    /// many refreshes to get one. Otherwise it waited for a frame.
    private static let drawableWait = 0.5
    /// The layer gets a third drawable after this many long cycles in a row,
    /// so a few late refreshes change nothing.
    private static let longCycles = 8
    /// Drawing a frame into a drawable takes less than this, so the drawing
    /// queue starts this long before a frame's deadline.
    private static let drawingTime: CFTimeInterval = 0.002

    /// Deadlines that space new frames on the screen as the host captured
    /// them. A frame's deadline is its capture time plus a delay that most
    /// recent frames met, measured from capture on the host to arrival here
    /// and so including the difference between the two clocks. Frames that
    /// arrive later go to the screen at once. A frame never waits longer
    /// than `maxWait` after it arrived.
    private struct Playout {
        /// The delays of the latest frames, oldest first.
        var delays: [CFTimeInterval] = []
        /// The delay that sets the deadlines, nil before the first frame.
        var delay: CFTimeInterval?
        /// The number of latest frames whose delays count.
        static let window = 64
        /// The deadline holds a frame at most this long beyond the median
        /// delay, so a burst of late frames on the network cannot add more
        /// latency than one refresh of a 60 Hz screen.
        static let maxHold: CFTimeInterval = 0.016
        /// The delay drops only when the latest frames allow a delay shorter
        /// by more than this. A delay that moved with every frame would show
        /// frames near a refresh alternately one refresh earlier or later.
        static let settle: CFTimeInterval = 0.002
        /// A frame that would wait longer than this arrived far earlier than
        /// the recent frames. Either the clocks moved apart, because the Mac
        /// slept or a new connection counts capture times from another
        /// origin, or a network queue drained. The recent delays then no
        /// longer describe the path.
        static let maxWait: CFTimeInterval = 0.05

        /// Counts a frame captured at `capture` that arrived at `arrival` and
        /// returns its deadline. When the frame would wait longer than
        /// `maxWait`, measuring starts again with it, and it goes to the
        /// screen at once.
        mutating func deadline(capture: CFTimeInterval, arrival: CFTimeInterval) -> CFTimeInterval {
            let sample = arrival - capture
            delays.append(sample)
            if delays.count > Self.window {
                delays.removeFirst()
            }
            let sorted = delays.sorted()
            let met = min(sorted[sorted.count * 9 / 10], sorted[sorted.count / 2] + Self.maxHold)
            var chosen = met
            if let current = delay, met <= current, met > current - Self.settle {
                chosen = current
            }
            guard chosen - sample <= Self.maxWait else {
                delays = [sample]
                delay = sample
                return arrival
            }
            delay = chosen
            return capture + chosen
        }
    }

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
        /// Nil without vertical sync, when new frames go to the screen as
        /// soon as they arrive.
        var playout: Playout? = Playout()
        /// The shortest time between two refreshes of the screen.
        var refreshInterval: CFTimeInterval = 1 / 60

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
    /// Only the drawing queue uses this.
    nonisolated(unsafe) private var demand = DrawableDemand()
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
        layer.maximumDrawableCount = demand.count
    }

    var waitsForVerticalSync: Bool {
        get { layer.displaySyncEnabled }
        set {
            layer.displaySyncEnabled = newValue
            slot.withLock { $0.playout = newValue ? Playout() : nil }
        }
    }

    /// The shortest time between two refreshes of the screen that shows the layer.
    var refreshInterval: CFTimeInterval {
        get { slot.withLock(\.refreshInterval) }
        set { slot.withLock { $0.refreshInterval = newValue } }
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
        let arrival = CACurrentMediaTime()
        startDrawing { slot in
            if slot.pending?.new != nil {
                slot.delivery.replaced += 1
            }
            if slot.firstArrival == nil {
                slot.firstArrival = capture
            }
            let deadline = slot.playout?.deadline(capture: capture, arrival: arrival)
            slot.pending = PendingFrame(
                pixelBuffer: pixelBuffer,
                new: NewFrame(capture: capture, deadline: deadline, onScreen: onScreen)
            )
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
            while let format = nextFormat() {
                // The layer gets a drawable back that shows no frame once
                // the pool releases it.
                autoreleasepool {
                    draw(in: format)
                }
            }
        }
    }

    /// How new frames reached the screen since the last call.
    func takePresentation() -> Presentation {
        let (delivery, refreshInterval) = slot.withLock { slot in
            defer { slot.delivery = Delivery() }
            return (slot.delivery, slot.refreshInterval)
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

    /// A new connection starts, whose capture times may count from another
    /// origin. The deadlines start measuring again, and the first frame on
    /// the screen counts as no gap. The last frame stays on the screen.
    func connectionStarts() {
        slot.withLock { slot in
            if slot.playout != nil {
                slot.playout = Playout()
            }
            slot.lastShown = nil
        }
    }

    /// The format for the pending frame, which stays in the slot. Without a
    /// frame, the queue stops drawing.
    private func nextFormat() -> LayerFormat? {
        slot.withLock { slot in
            guard let frame = slot.pending else {
                slot.drawing = false
                return nil
            }
            return LayerFormat(of: frame.pixelBuffer, size: slot.placement.pixelSize)
        }
    }

    /// Takes the pending frame to draw it. Returns nil and leaves the frame
    /// in the slot when it needs another format than `format`.
    private func take(in format: LayerFormat) -> TakenFrame? {
        slot.withLock { slot in
            guard LayerFormat(of: slot.pending!.pixelBuffer, size: slot.placement.pixelSize) == format else { return nil }
            let frame = slot.pending.take()!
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

    /// Prepares the layer for the next drawable.
    private func apply(_ format: LayerFormat) {
        if layer.maximumDrawableCount != demand.count {
            layer.maximumDrawableCount = demand.count
        }
        if layer.drawableSize != format.size {
            layer.drawableSize = format.size
        }
        if layer.pixelFormat != format.pixelFormat {
            layer.pixelFormat = format.pixelFormat
        }
        colorState.withLock { state in
            if state.range != format.range {
                state.range = format.range
                applyColorSpace(state)
            }
        }
    }

    /// Runs on the drawing queue. Waits for a free drawable, which Core
    /// Animation returns once the screen shows the next one, or after a
    /// second without one. Then takes the newest frame, so no frame gets old
    /// during that wait, and draws it shortly before its deadline, if it has
    /// one.
    private func draw(in format: LayerFormat) {
        // A view without area has no drawable.
        guard format.size.width > 0, format.size.height > 0 else {
            if let taken = take(in: format) {
                drawingFinished(taken, presented: nil)
            }
            return
        }
        let requested = CACurrentMediaTime()
        demand.startsDrawing(size: format.size, at: requested)
        apply(format)
        let drawable = layer.nextDrawable()
        demand.gotDrawable(requested: requested, received: CACurrentMediaTime(), refreshInterval: refreshInterval)
        // A frame that arrived with another format needs another drawable.
        guard let taken = take(in: format) else { return }
        let placement = taken.placement
        let pixelBuffer = taken.frame.pixelBuffer
        var cvTexture: CVMetalTexture?
        CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, textureCache, pixelBuffer, nil, format.pixelFormat,
            CVPixelBufferGetWidth(pixelBuffer), CVPixelBufferGetHeight(pixelBuffer), 0, &cvTexture
        )
        guard let drawable, let cvTexture, let texture = CVMetalTextureGetTexture(cvTexture),
              let commandBuffer = queue.makeCommandBuffer()
        else {
            drawingFinished(taken, presented: nil)
            return
        }
        let deadline = taken.frame.new?.deadline
        if let deadline {
            let wait = deadline - Self.drawingTime - CACurrentMediaTime()
            if wait > 0 {
                Thread.sleep(forTimeInterval: wait)
            }
        }
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .dontCare
        pass.colorAttachments[0].storeAction = .store
        let encoder = commandBuffer.makeRenderCommandEncoder(descriptor: pass)!
        encoder.setRenderPipelineState(pipelines[format.pixelFormat]!)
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
        if let deadline {
            commandBuffer.present(drawable, atTime: deadline)
        } else {
            commandBuffer.present(drawable)
        }
        // The frame's memory stays with the texture until the GPU copied it.
        nonisolated(unsafe) let frameTexture = cvTexture
        commandBuffer.addCompletedHandler { _ in
            withExtendedLifetime(frameTexture) {}
        }
        commandBuffer.commit()
    }
}
