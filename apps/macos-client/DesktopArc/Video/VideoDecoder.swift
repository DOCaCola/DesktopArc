// SPDX-License-Identifier: MPL-2.0

import AVFoundation
import CoreMedia
import os
import QuartzCore
import Synchronization
import VideoToolbox

/// Turns access units in Annex B format into sample buffers in AVCC format,
/// and AV1 temporal units into samples of their OBUs, decodes them with
/// VideoToolbox, and hands each frame to the presenter as soon as it is
/// decoded. It measures how long each frame takes from its arrival to the
/// end of decoding, and from there until it is on the screen, how long the
/// core's call that hands over a frame takes, and how many frames wait in
/// VideoToolbox.
///
/// The core calls `decode` on its own thread, so the decoder keeps its state
/// behind a lock and reports to the main actor. VideoToolbox returns frames
/// on a thread of its own, which touches only the presenter, the timings,
/// and the atomic counters.
///
/// Every keyframe starts a new chain of frames that reference each other.
/// A frame that fails to decode breaks its chain, and the frames after it
/// wait for the next keyframe. Only the first failure of a chain asks the
/// core for a keyframe, which repeats the request until one arrives. A
/// failure that VideoToolbox reports for a frame of an older chain, after a
/// keyframe already started a new one, changes nothing. A frame that
/// VideoToolbox drops without a picture breaks nothing, because a missing
/// reference shows as an error of a later frame.
final class VideoDecoder: Sendable {
    /// Only used while the lock holds it, so its Core Foundation objects
    /// never cross threads unguarded.
    private struct State: @unchecked Sendable {
        var formatDescription: CMVideoFormatDescription?
        var session: VTDecompressionSession?
    }

    /// The median and the largest of the values of the last second.
    struct Spread {
        let median: Double
        let largest: Double
    }

    /// How the decoder handled the frames of the last second.
    struct FrameTimes {
        /// Seconds the core's call that hands over a frame took.
        var handOver: Spread?
        /// Seconds from a frame's arrival until it was decoded.
        var decode: Spread?
        /// Seconds from decoding until the frame was on the screen.
        var present: Spread?
        /// Frames in VideoToolbox, counted as each frame went in.
        var inDecoder: Spread?
        /// Frames that VideoToolbox dropped without a picture.
        var dropped = 0
    }

    /// Samples of the last second, for the statistics, on the clock of
    /// `CACurrentMediaTime`, which also times when a frame reached the screen.
    private struct Timings {
        var handOvers: [(at: CFTimeInterval, value: Double)] = []
        var decodes: [(at: CFTimeInterval, value: Double)] = []
        var presents: [(at: CFTimeInterval, value: Double)] = []
        var inDecoder: [(at: CFTimeInterval, value: Double)] = []
        var drops: [CFTimeInterval] = []

        static func spread(of samples: inout [(at: CFTimeInterval, value: Double)], since oldest: CFTimeInterval) -> Spread? {
            samples.removeAll { $0.at < oldest }
            let values = samples.map(\.value).sorted()
            guard let largest = values.last else { return nil }
            return Spread(median: values[values.count / 2], largest: largest)
        }
    }

    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "video")

    let presenter: VideoPresenter
    private let onVideoSize: @MainActor @Sendable (CGSize) -> Void
    private let onKeyframeNeeded: @MainActor @Sendable () -> Void
    private let state = Mutex(State())
    private let timings = Mutex(Timings())
    /// The chain that the decoder decodes, counted up by every keyframe.
    /// Only the core's thread changes it.
    private let chain = Atomic<UInt64>(0)
    /// The newest chain that broke. The decoder starts in chain 0, which no
    /// keyframe started, so it waits for the first keyframe.
    private let brokenChain = Atomic<UInt64>(0)
    /// Frames handed to VideoToolbox whose callback has yet to come.
    private let framesInDecoder = Atomic<Int>(0)

    init(
        presenter: VideoPresenter,
        onVideoSize: @escaping @MainActor @Sendable (CGSize) -> Void,
        onKeyframeNeeded: @escaping @MainActor @Sendable () -> Void
    ) {
        self.presenter = presenter
        self.onVideoSize = onVideoSize
        self.onKeyframeNeeded = onKeyframeNeeded
    }

    deinit {
        state.withLock { state in
            if let session = state.session {
                VTDecompressionSessionInvalidate(session)
            }
        }
    }

    /// How the decoder handled the frames of the last second.
    func frameTimes() -> FrameTimes {
        let oldest = CACurrentMediaTime() - 1
        return timings.withLock { timings in
            timings.drops.removeAll { $0 < oldest }
            return FrameTimes(
                handOver: Timings.spread(of: &timings.handOvers, since: oldest),
                decode: Timings.spread(of: &timings.decodes, since: oldest),
                present: Timings.spread(of: &timings.presents, since: oldest),
                inDecoder: Timings.spread(of: &timings.inDecoder, since: oldest),
                dropped: timings.drops.count
            )
        }
    }

    /// Decodes one complete access unit in Annex B. The buffer only needs to
    /// stay valid for the duration of the call, because the NAL units are
    /// copied once into the sample buffer.
    func decode(_ accessUnit: UnsafeRawBufferPointer, codec: VideoCodecID, keyframe: Bool, captureMicroseconds: UInt64) {
        let arrived = CACurrentMediaTime()
        defer { handedOver(since: arrived) }
        state.withLock { state in
            guard let chain = chain(startedBy: keyframe) else { return }
            let units = AnnexB.nalUnits(in: accessUnit)
            let types = units.map { codec.nalUnitType(accessUnit[$0.lowerBound]) }
            if keyframe {
                let parameterSets = zip(units, types).filter { codec.isParameterSet($0.1) }.map(\.0)
                guard let formatDescription = Self.makeFormatDescription(
                    codec: codec,
                    parameterSets: parameterSets.map { UnsafeRawBufferPointer(rebasing: accessUnit[$0]) }
                ) else {
                    breakChain(chain)
                    return
                }
                updateFormat(&state, formatDescription: formatDescription)
            }
            let sampleUnits = zip(units, types)
                .filter { !codec.isParameterSet($0.1) && !codec.isAccessUnitDelimiter($0.1) }
                .map { UnsafeRawBufferPointer(rebasing: accessUnit[$0.0]) }
            submit(
                &state,
                parts: sampleUnits,
                lengthPrefixed: true,
                keyframe: keyframe,
                captureMicroseconds: captureMicroseconds,
                arrived: arrived,
                chain: chain
            )
        }
    }

    /// Decodes one AV1 temporal unit of OBUs with their sizes. Keyframes
    /// carry the sequence header, which describes the stream.
    func decodeAV1(_ temporalUnit: UnsafeRawBufferPointer, keyframe: Bool, captureMicroseconds: UInt64) {
        let arrived = CACurrentMediaTime()
        defer { handedOver(since: arrived) }
        state.withLock { state in
            guard let chain = chain(startedBy: keyframe) else { return }
            guard let obus = AV1.obus(in: temporalUnit) else {
                Self.logger.error("A temporal unit has a broken OBU")
                breakChain(chain)
                return
            }
            if keyframe, let sequenceHeader = obus.first(where: \.isSequenceHeader) {
                let header = UnsafeRawBufferPointer(rebasing: temporalUnit[sequenceHeader.range])
                guard let formatDescription = AV1.formatDescription(sequenceHeader: header) else {
                    breakChain(chain)
                    return
                }
                updateFormat(&state, formatDescription: formatDescription)
            }
            let sampleOBUs = obus.filter(\.belongsInSample).map { UnsafeRawBufferPointer(rebasing: temporalUnit[$0.range]) }
            submit(
                &state,
                parts: sampleOBUs,
                lengthPrefixed: false,
                keyframe: keyframe,
                captureMicroseconds: captureMicroseconds,
                arrived: arrived,
                chain: chain
            )
        }
    }

    /// The chain that a frame belongs to, a new one for a keyframe, or nil
    /// while the frame's chain is broken. Called with the lock held.
    private func chain(startedBy keyframe: Bool) -> UInt64? {
        let chain = keyframe ? self.chain.wrappingAdd(1, ordering: .relaxed).newValue : self.chain.load(ordering: .relaxed)
        return brokenChain.load(ordering: .relaxed) == chain ? nil : chain
    }

    /// Marks the chain as broken, so its later frames wait for a keyframe,
    /// and asks for one on the chain's first failure. Changes nothing for a
    /// chain that a keyframe already replaced.
    private func breakChain(_ chain: UInt64) {
        guard self.chain.load(ordering: .relaxed) == chain,
              brokenChain.exchange(chain, ordering: .relaxed) != chain
        else {
            return
        }
        notifyMain { $0.onKeyframeNeeded() }
    }

    private func handedOver(since arrived: CFTimeInterval) {
        let now = CACurrentMediaTime()
        timings.withLock { $0.handOvers.append((now, now - arrived)) }
    }

    /// Decodes a sample made of these parts once a keyframe described the
    /// stream. `arrived` is when the frame reached the decoder.
    private func submit(
        _ state: inout State,
        parts: [UnsafeRawBufferPointer],
        lengthPrefixed: Bool,
        keyframe: Bool,
        captureMicroseconds: UInt64,
        arrived: CFTimeInterval,
        chain: UInt64
    ) {
        guard let formatDescription = state.formatDescription,
              let session = state.session,
              let sampleBuffer = Self.makeSampleBuffer(
                  parts: parts,
                  lengthPrefixed: lengthPrefixed,
                  formatDescription: formatDescription,
                  keyframe: keyframe,
                  captureMicroseconds: captureMicroseconds
              )
        else {
            breakChain(chain)
            return
        }
        let waiting = framesInDecoder.wrappingAdd(1, ordering: .relaxed).newValue
        timings.withLock { $0.inDecoder.append((arrived, Double(waiting))) }
        let status = VTDecompressionSessionDecodeFrame(
            session,
            sampleBuffer: sampleBuffer,
            flags: ._EnableAsynchronousDecompression,
            infoFlagsOut: nil
        ) { [self] status, infoFlags, imageBuffer, captureTime, _ in
            framesInDecoder.wrappingSubtract(1, ordering: .relaxed)
            frameDecoded(
                status: status,
                dropped: infoFlags.contains(.frameDropped),
                imageBuffer: imageBuffer,
                capture: captureTime.seconds,
                arrived: arrived,
                chain: chain
            )
        }
        if status != noErr {
            // VideoToolbox calls no handler for a frame it refused.
            framesInDecoder.wrappingSubtract(1, ordering: .relaxed)
            Self.logger.error("A frame was not decoded: \(status)")
            breakChain(chain)
        }
    }

    /// Runs on a thread of VideoToolbox. `capture` is when the host captured
    /// the frame, the sample's presentation time.
    private func frameDecoded(
        status: OSStatus,
        dropped: Bool,
        imageBuffer: CVImageBuffer?,
        capture: CFTimeInterval,
        arrived: CFTimeInterval,
        chain: UInt64
    ) {
        if status == noErr, dropped {
            timings.withLock { $0.drops.append(CACurrentMediaTime()) }
            return
        }
        guard status == noErr, let imageBuffer else {
            Self.logger.error("Decoding failed: \(status)")
            breakChain(chain)
            return
        }
        let decoded = CACurrentMediaTime()
        timings.withLock { $0.decodes.append((decoded, decoded - arrived)) }
        presenter.present(imageBuffer, capture: capture) { [self] onScreen in
            timings.withLock { $0.presents.append((onScreen, onScreen - decoded)) }
        }
    }

    private func updateFormat(_ state: inout State, formatDescription: CMVideoFormatDescription) {
        let previous = state.formatDescription
        state.formatDescription = formatDescription
        let acceptsFormat = state.session.map { VTDecompressionSessionCanAcceptFormatDescription($0, formatDescription: formatDescription) } ?? false
        // A session puts out the pixel format it was created with, so a change of bit depth needs a new one.
        if !acceptsFormat || previous.map(Self.outputPixelFormat) != Self.outputPixelFormat(for: formatDescription) {
            if let session = state.session {
                VTDecompressionSessionInvalidate(session)
            }
            state.session = Self.makeSession(formatDescription: formatDescription)
            Self.logFormat(formatDescription)
        }
        let dimensions = CMVideoFormatDescriptionGetDimensions(formatDescription)
        if previous.map(CMVideoFormatDescriptionGetDimensions).map({ $0.width != dimensions.width || $0.height != dimensions.height }) ?? true {
            let size = CGSize(width: Int(dimensions.width), height: Int(dimensions.height))
            notifyMain { $0.onVideoSize(size) }
        }
    }

    private func notifyMain(_ action: @escaping @MainActor @Sendable (VideoDecoder) -> Void) {
        DispatchQueue.main.async { [self] in
            MainActor.assumeIsolated { action(self) }
        }
    }

    /// BGRA for 8-bit streams, and 10 bits per component for 10-bit streams,
    /// whose gradients would show bands in 8 bits.
    private static func outputPixelFormat(for formatDescription: CMVideoFormatDescription) -> OSType {
        let bits = CMFormatDescriptionGetExtension(formatDescription, extensionKey: kCMFormatDescriptionExtension_BitsPerComponent) as? Int
        return (bits ?? 8) > 8 ? kCVPixelFormatType_ARGB2101010LEPacked : kCVPixelFormatType_32BGRA
    }

    /// Logs the stream's codec, size, bit depth, and color tags whenever a new decoder starts.
    private static func logFormat(_ formatDescription: CMVideoFormatDescription) {
        func fourCharacterCode(_ code: FourCharCode) -> String {
            String(bytes: [24, 16, 8, 0].map { UInt8((code >> $0) & 0xff) }, encoding: .ascii) ?? String(code)
        }
        func tag(_ key: CFString) -> String {
            CMFormatDescriptionGetExtension(formatDescription, extensionKey: key).map { "\($0)" } ?? "none"
        }
        let dimensions = CMVideoFormatDescriptionGetDimensions(formatDescription)
        let codec = fourCharacterCode(CMFormatDescriptionGetMediaSubType(formatDescription))
        let output = fourCharacterCode(outputPixelFormat(for: formatDescription))
        logger.info(
            """
            Decoding \(codec, privacy: .public) \(dimensions.width)x\(dimensions.height), \
            \(tag(kCMFormatDescriptionExtension_BitsPerComponent), privacy: .public) bits, \
            transfer \(tag(kCMFormatDescriptionExtension_TransferFunction), privacy: .public), \
            primaries \(tag(kCMFormatDescriptionExtension_ColorPrimaries), privacy: .public), \
            matrix \(tag(kCMFormatDescriptionExtension_YCbCrMatrix), privacy: .public), \
            full range \(tag(kCMFormatDescriptionExtension_FullRangeVideo), privacy: .public), into \(output, privacy: .public)
            """
        )
    }

    /// A hardware decoder that puts out frames the presenter can copy with Metal.
    private static func makeSession(formatDescription: CMVideoFormatDescription) -> VTDecompressionSession? {
        let imageAttributes: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: outputPixelFormat(for: formatDescription),
            kCVPixelBufferMetalCompatibilityKey: true,
        ]
        let specification: [CFString: Any] = [kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: true]
        var session: VTDecompressionSession?
        let status = VTDecompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            formatDescription: formatDescription,
            decoderSpecification: specification as CFDictionary,
            imageBufferAttributes: imageAttributes as CFDictionary,
            outputCallback: nil,
            decompressionSessionOut: &session
        )
        guard status == noErr, let session else {
            logger.error("No decoder for the stream: \(status)")
            return nil
        }
        VTSessionSetProperty(session, key: kVTDecompressionPropertyKey_RealTime, value: kCFBooleanTrue)
        return session
    }

    private static func makeFormatDescription(
        codec: VideoCodecID,
        parameterSets: [UnsafeRawBufferPointer]
    ) -> CMVideoFormatDescription? {
        let pointers = parameterSets.map { $0.baseAddress!.assumingMemoryBound(to: UInt8.self) }
        let sizes = parameterSets.map(\.count)
        var formatDescription: CMVideoFormatDescription?
        let status = switch codec {
        case .h264:
            CMVideoFormatDescriptionCreateFromH264ParameterSets(
                allocator: kCFAllocatorDefault,
                parameterSetCount: pointers.count,
                parameterSetPointers: pointers,
                parameterSetSizes: sizes,
                nalUnitHeaderLength: 4,
                formatDescriptionOut: &formatDescription
            )
        case .hevc:
            CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                allocator: kCFAllocatorDefault,
                parameterSetCount: pointers.count,
                parameterSetPointers: pointers,
                parameterSetSizes: sizes,
                nalUnitHeaderLength: 4,
                extensions: nil,
                formatDescriptionOut: &formatDescription
            )
        }
        guard status == noErr else {
            logger.error("Parameter sets of a keyframe were rejected: \(status)")
            return nil
        }
        return formatDescription
    }

    /// Copies the parts into one block buffer. NAL units go behind a
    /// four-byte big-endian length instead of their start code, and AV1
    /// OBUs carry their sizes already.
    private static func makeSampleBuffer(
        parts: [UnsafeRawBufferPointer],
        lengthPrefixed: Bool,
        formatDescription: CMVideoFormatDescription,
        keyframe: Bool,
        captureMicroseconds: UInt64
    ) -> CMSampleBuffer? {
        let prefixLength = lengthPrefixed ? 4 : 0
        let length = parts.reduce(0) { $0 + prefixLength + $1.count }
        guard length > 0 else { return nil }

        var blockBuffer: CMBlockBuffer?
        var status = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: length,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: length,
            flags: kCMBlockBufferAssureMemoryNowFlag,
            blockBufferOut: &blockBuffer
        )
        guard status == kCMBlockBufferNoErr, let blockBuffer else {
            logger.error("No block buffer for an access unit: \(status)")
            return nil
        }
        var dataPointer: UnsafeMutablePointer<CChar>?
        CMBlockBufferGetDataPointer(
            blockBuffer, atOffset: 0, lengthAtOffsetOut: nil, totalLengthOut: nil, dataPointerOut: &dataPointer
        )
        let destination = UnsafeMutableRawPointer(dataPointer!)
        var offset = 0
        for part in parts {
            if lengthPrefixed {
                destination.storeBytes(of: UInt32(part.count).bigEndian, toByteOffset: offset, as: UInt32.self)
            }
            (destination + offset + prefixLength).copyMemory(from: part.baseAddress!, byteCount: part.count)
            offset += prefixLength + part.count
        }

        var timing = CMSampleTimingInfo(
            duration: .invalid,
            presentationTimeStamp: CMTime(value: CMTimeValue(captureMicroseconds), timescale: 1_000_000),
            decodeTimeStamp: .invalid
        )
        var sampleSize = length
        var sampleBuffer: CMSampleBuffer?
        status = CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault,
            dataBuffer: blockBuffer,
            formatDescription: formatDescription,
            sampleCount: 1,
            sampleTimingEntryCount: 1,
            sampleTimingArray: &timing,
            sampleSizeEntryCount: 1,
            sampleSizeArray: &sampleSize,
            sampleBufferOut: &sampleBuffer
        )
        guard status == noErr, let sampleBuffer else {
            logger.error("No sample buffer for an access unit: \(status)")
            return nil
        }

        let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: true)! as NSArray
        let sampleAttachments = attachments[0] as! NSMutableDictionary
        sampleAttachments[kCMSampleAttachmentKey_NotSync] = !keyframe
        return sampleBuffer
    }
}
