// SPDX-License-Identifier: MPL-2.0

import Foundation

/// An H.264 or HEVC stream in Annex B format, such as a recording of a
/// host's encoder output, played through the decoding path of a session.
struct StreamCapture {
    struct AccessUnit {
        let data: Data
        let keyframe: Bool
    }

    enum CaptureError: LocalizedError {
        case unknownFileType(String)
        case noPictures

        var errorDescription: String? {
            switch self {
            case .unknownFileType(let fileExtension):
                "Files ending in .\(fileExtension) are not supported. Choose a .h264, .264, .h265, .265, or .hevc file."
            case .noPictures:
                "The file contains no coded pictures."
            }
        }
    }

    /// Captures carry no timing, so they play at the frame rate a host aims for.
    private static let frameInterval = Duration.nanoseconds(1_000_000_000 / 60)

    let codec: VideoCodecID
    let accessUnits: [AccessUnit]

    init(url: URL) throws {
        switch url.pathExtension.lowercased() {
        case "h264", "264": codec = .h264
        case "h265", "265", "hevc": codec = .hevc
        default: throw CaptureError.unknownFileType(url.pathExtension)
        }
        let data = try Data(contentsOf: url)
        accessUnits = data.withUnsafeBytes { [codec] in Self.accessUnits(in: $0, codec: codec) }
        guard !accessUnits.isEmpty else { throw CaptureError.noPictures }
    }

    /// Feeds the access units to the decoder in a loop until the task is cancelled.
    func play(into decoder: VideoDecoder) async {
        let clock = ContinuousClock()
        var deadline = clock.now
        var captureMicroseconds: UInt64 = 0
        while !Task.isCancelled {
            for accessUnit in accessUnits where !Task.isCancelled {
                accessUnit.data.withUnsafeBytes {
                    decoder.decode($0, codec: codec, keyframe: accessUnit.keyframe, captureMicroseconds: captureMicroseconds)
                }
                deadline += Self.frameInterval
                captureMicroseconds += UInt64(Self.frameInterval / .microseconds(1))
                try? await Task.sleep(until: deadline, clock: clock)
            }
        }
    }

    /// Splits a stream at the access unit boundaries of H.264 section 7.4.1.2.3
    /// and HEVC section 7.4.2.4.4. A new access unit starts at a delimiter,
    /// a parameter set, or prefix SEI after a picture, or at the first slice
    /// of the next picture. Every unit keeps four-byte start codes.
    private static func accessUnits(in stream: UnsafeRawBufferPointer, codec: VideoCodecID) -> [AccessUnit] {
        var accessUnits: [AccessUnit] = []
        var current = Data()
        var hasPicture = false
        var keyframe = false
        for unit in AnnexB.nalUnits(in: stream) {
            let type = codec.nalUnitType(stream[unit.lowerBound])
            let isPicture = codec.isPicture(type)
            let firstSliceOffset = unit.lowerBound + codec.nalHeaderLength
            let startsPicture = isPicture && firstSliceOffset < unit.upperBound && stream[firstSliceOffset] & 0x80 != 0
            let startsAccessUnit = codec.isAccessUnitDelimiter(type) || codec.isParameterSet(type)
                || codec.isPrefixSEI(type) || startsPicture
            if hasPicture && startsAccessUnit {
                accessUnits.append(AccessUnit(data: current, keyframe: keyframe))
                current = Data()
                hasPicture = false
                keyframe = false
            }
            current.append(contentsOf: [0, 0, 0, 1])
            current.append(contentsOf: UnsafeRawBufferPointer(rebasing: stream[unit]))
            hasPicture = hasPicture || isPicture
            keyframe = keyframe || codec.isKeyframe(type)
        }
        if hasPicture {
            accessUnits.append(AccessUnit(data: current, keyframe: keyframe))
        }
        return accessUnits
    }
}
