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
/// end of decoding, and from there until it is on the screen.
///
/// The core calls `decode` on its own thread, so the decoder keeps its state
/// behind a lock and reports to the main actor. VideoToolbox returns frames
/// on a thread of its own, which touches only the presenter, the timings,
/// and the failure flag.
final class VideoDecoder: Sendable {
    /// Only used while the lock holds it, so its Core Foundation objects
    /// never cross threads unguarded.
    private struct State: @unchecked Sendable {
        var formatDescription: CMVideoFormatDescription?
        var session: VTDecompressionSession?
        var waitingForKeyframe = true
    }

    /// The median and the longest of the times of the last second, in seconds.
    struct Spread {
        let median: CFTimeInterval
        let longest: CFTimeInterval
    }

    /// Frame times of the last second, for the statistics, on the clock of
    /// `CACurrentMediaTime`, which also times when a frame reached the screen.
    private struct Timings {
        var decodes: [(at: CFTimeInterval, duration: CFTimeInterval)] = []
        var presents: [(at: CFTimeInterval, duration: CFTimeInterval)] = []

        static func spread(of samples: inout [(at: CFTimeInterval, duration: CFTimeInterval)]) -> Spread? {
            let oldest = CACurrentMediaTime() - 1
            samples.removeAll { $0.at < oldest }
            let durations = samples.map(\.duration).sorted()
            guard let longest = durations.last else { return nil }
            return Spread(median: durations[durations.count / 2], longest: longest)
        }
    }

    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "video")

    let presenter: VideoPresenter
    private let onVideoSize: @MainActor @Sendable (CGSize) -> Void
    private let onKeyframeNeeded: @MainActor @Sendable () -> Void
    private let state = Mutex(State())
    private let timings = Mutex(Timings())
    /// A frame failed to decode, so decoding waits for the next keyframe.
    private let decodingFailed = Atomic(false)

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

    /// Times of the frames of the last second from their arrival until they
    /// were decoded, and from there until they were on the screen.
    func frameTimes() -> (decode: Spread?, present: Spread?) {
        timings.withLock { timings in
            (Timings.spread(of: &timings.decodes), Timings.spread(of: &timings.presents))
        }
    }

    /// Decodes one complete access unit in Annex B. The buffer only needs to
    /// stay valid for the duration of the call, because the NAL units are
    /// copied once into the sample buffer.
    func decode(_ accessUnit: UnsafeRawBufferPointer, codec: VideoCodecID, keyframe: Bool, captureMicroseconds: UInt64) {
        let arrived = CACurrentMediaTime()
        state.withLock { state in
            if decodingFailed.exchange(false, ordering: .relaxed) {
                state.waitingForKeyframe = true
            }

            let units = AnnexB.nalUnits(in: accessUnit)
            let types = units.map { codec.nalUnitType(accessUnit[$0.lowerBound]) }
            if keyframe {
                let parameterSets = zip(units, types).filter { codec.isParameterSet($0.1) }.map(\.0)
                let formatDescription = Self.makeFormatDescription(
                    codec: codec,
                    parameterSets: parameterSets.map { UnsafeRawBufferPointer(rebasing: accessUnit[$0]) }
                )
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
                arrived: arrived
            )
        }
    }

    /// Decodes one AV1 temporal unit of OBUs with their sizes. Keyframes
    /// carry the sequence header, which describes the stream.
    func decodeAV1(_ temporalUnit: UnsafeRawBufferPointer, keyframe: Bool, captureMicroseconds: UInt64) {
        let arrived = CACurrentMediaTime()
        state.withLock { state in
            if decodingFailed.exchange(false, ordering: .relaxed) {
                state.waitingForKeyframe = true
            }
            guard let obus = AV1.obus(in: temporalUnit) else {
                Self.logger.error("A temporal unit has a broken OBU")
                state.waitingForKeyframe = true
                notifyMain { $0.onKeyframeNeeded() }
                return
            }
            if keyframe, let sequenceHeader = obus.first(where: \.isSequenceHeader) {
                let header = UnsafeRawBufferPointer(rebasing: temporalUnit[sequenceHeader.range])
                updateFormat(&state, formatDescription: AV1.formatDescription(sequenceHeader: header))
            }
            let sampleOBUs = obus.filter(\.belongsInSample).map { UnsafeRawBufferPointer(rebasing: temporalUnit[$0.range]) }
            submit(
                &state,
                parts: sampleOBUs,
                lengthPrefixed: false,
                keyframe: keyframe,
                captureMicroseconds: captureMicroseconds,
                arrived: arrived
            )
        }
    }

    /// Decodes a sample made of these parts once a keyframe described the
    /// stream. `arrived` is when the frame reached the decoder.
    private func submit(
        _ state: inout State,
        parts: [UnsafeRawBufferPointer],
        lengthPrefixed: Bool,
        keyframe: Bool,
        captureMicroseconds: UInt64,
        arrived: CFTimeInterval
    ) {
        guard !state.waitingForKeyframe, let formatDescription = state.formatDescription,
              let session = state.session,
              let sampleBuffer = Self.makeSampleBuffer(
                  parts: parts,
                  lengthPrefixed: lengthPrefixed,
                  formatDescription: formatDescription,
                  keyframe: keyframe,
                  captureMicroseconds: captureMicroseconds
              )
        else {
            return
        }
        let status = VTDecompressionSessionDecodeFrame(
            session,
            sampleBuffer: sampleBuffer,
            flags: ._EnableAsynchronousDecompression,
            infoFlagsOut: nil
        ) { [self] status, _, imageBuffer, captureTime, _ in
            frameDecoded(status: status, imageBuffer: imageBuffer, capture: captureTime.seconds, arrived: arrived)
        }
        if status != noErr {
            Self.logger.error("A frame was not decoded: \(status)")
            state.waitingForKeyframe = true
            notifyMain { $0.onKeyframeNeeded() }
        }
    }

    /// Runs on a thread of VideoToolbox. `capture` is when the host captured
    /// the frame, the sample's presentation time.
    private func frameDecoded(status: OSStatus, imageBuffer: CVImageBuffer?, capture: CFTimeInterval, arrived: CFTimeInterval) {
        guard status == noErr, let imageBuffer else {
            Self.logger.error("Decoding failed: \(status)")
            decodingFailed.store(true, ordering: .relaxed)
            notifyMain { $0.onKeyframeNeeded() }
            return
        }
        let decoded = CACurrentMediaTime()
        timings.withLock { $0.decodes.append((decoded, decoded - arrived)) }
        presenter.present(imageBuffer, capture: capture) { [self] onScreen in
            timings.withLock { $0.presents.append((onScreen, onScreen - decoded)) }
        }
    }

    private func updateFormat(_ state: inout State, formatDescription: CMVideoFormatDescription?) {
        guard let formatDescription else {
            return
        }
        let previous = state.formatDescription
        state.formatDescription = formatDescription
        state.waitingForKeyframe = false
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
