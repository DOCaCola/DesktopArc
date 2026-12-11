// SPDX-License-Identifier: MPL-2.0

import AVFoundation
import CoreMedia
import os
import Synchronization

/// Turns access units in Annex B format into sample buffers in AVCC format
/// and hands them to a display layer's renderer, which decodes them with
/// VideoToolbox and shows each frame as soon as it is decoded.
///
/// The core calls `decode` on its own thread, so the decoder keeps its state
/// behind a lock and reports to the main actor.
final class VideoDecoder: Sendable {
    private struct State {
        var formatDescription: CMVideoFormatDescription?
        var waitingForKeyframe = true
    }

    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "video")

    /// Only touched while `state` is locked.
    nonisolated(unsafe) private let renderer: AVSampleBufferVideoRenderer
    private let onVideoSize: @MainActor @Sendable (CGSize) -> Void
    private let onKeyframeNeeded: @MainActor @Sendable () -> Void
    private let state = Mutex(State())

    init(
        renderer: AVSampleBufferVideoRenderer,
        onVideoSize: @escaping @MainActor @Sendable (CGSize) -> Void,
        onKeyframeNeeded: @escaping @MainActor @Sendable () -> Void
    ) {
        self.renderer = renderer
        self.onVideoSize = onVideoSize
        self.onKeyframeNeeded = onKeyframeNeeded
    }

    /// Decodes one complete access unit. The buffer only needs to stay valid
    /// for the duration of the call, because the NAL units are copied once
    /// into the sample buffer.
    func decode(_ accessUnit: UnsafeRawBufferPointer, codec: VideoCodecID, keyframe: Bool, captureMicroseconds: UInt64) {
        state.withLock { state in
            if renderer.status == .failed || renderer.requiresFlushToResumeDecoding {
                Self.logger.error("Decoding failed: \(String(describing: self.renderer.error))")
                renderer.flush()
                state.waitingForKeyframe = true
                notifyMain { $0.onKeyframeNeeded() }
            }

            let units = AnnexB.nalUnits(in: accessUnit)
            let types = units.map { codec.nalUnitType(accessUnit[$0.lowerBound]) }
            if keyframe {
                let parameterSets = zip(units, types).filter { codec.isParameterSet($0.1) }.map(\.0)
                updateFormat(&state, codec: codec, parameterSets: parameterSets.map { UnsafeRawBufferPointer(rebasing: accessUnit[$0]) })
            }
            guard !state.waitingForKeyframe, let formatDescription = state.formatDescription else { return }

            let sampleUnits = zip(units, types)
                .filter { !codec.isParameterSet($0.1) && !codec.isAccessUnitDelimiter($0.1) }
                .map { UnsafeRawBufferPointer(rebasing: accessUnit[$0.0]) }
            guard let sampleBuffer = Self.makeSampleBuffer(
                units: sampleUnits,
                formatDescription: formatDescription,
                keyframe: keyframe,
                captureMicroseconds: captureMicroseconds
            ) else { return }
            renderer.enqueue(sampleBuffer)
        }
    }

    private func updateFormat(_ state: inout State, codec: VideoCodecID, parameterSets: [UnsafeRawBufferPointer]) {
        guard let formatDescription = Self.makeFormatDescription(codec: codec, parameterSets: parameterSets) else {
            return
        }
        let previous = state.formatDescription
        state.formatDescription = formatDescription
        state.waitingForKeyframe = false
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

    /// Copies the NAL units into one block buffer, each behind a four-byte
    /// big-endian length instead of its start code.
    private static func makeSampleBuffer(
        units: [UnsafeRawBufferPointer],
        formatDescription: CMVideoFormatDescription,
        keyframe: Bool,
        captureMicroseconds: UInt64
    ) -> CMSampleBuffer? {
        let length = units.reduce(0) { $0 + 4 + $1.count }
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
        for unit in units {
            destination.storeBytes(of: UInt32(unit.count).bigEndian, toByteOffset: offset, as: UInt32.self)
            (destination + offset + 4).copyMemory(from: unit.baseAddress!, byteCount: unit.count)
            offset += 4 + unit.count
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
        // Frames show as soon as they are decoded, without a jitter buffer.
        sampleAttachments[kCMSampleAttachmentKey_DisplayImmediately] = true
        sampleAttachments[kCMSampleAttachmentKey_NotSync] = !keyframe
        return sampleBuffer
    }
}
