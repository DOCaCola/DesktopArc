// SPDX-License-Identifier: MPL-2.0

import CoreMedia
import VideoToolbox

/// The codecs and color formats this Mac decodes, which sessions offer the
/// host. H.264 and HEVC decode 4:2:0 8-bit on every Mac. The other HEVC
/// formats count where VideoToolbox creates a hardware decoder for a sample
/// stream's parameter sets, and AV1 counts as 4:2:0 8-bit where hardware
/// decodes it.
enum DecoderFormats {
    static let supported: [DecoderFormat] = {
        var formats = [DecoderFormat(codec: .h264, format: .yuv420Bit8), DecoderFormat(codec: .hevc, format: .yuv420Bit8)]
        if CodecSetting.decodesAV1 {
            formats.append(DecoderFormat(codec: .av1, format: .yuv420Bit8))
        }
        for (format, parameterSets) in hevcSamples where decodesInHardware(hevcParameterSets: parameterSets) {
            formats.append(DecoderFormat(codec: .hevc, format: format))
        }
        return formats
    }()

    /// VPS, SPS, and PPS of 64x64 HEVC streams in the Main 10 and Range
    /// Extensions profiles, in hex.
    private static let hevcSamples: [(ColorFormat, [String])] = [
        (.yuv444Bit8, [
            "40010c01ffff0408000003009e0800000300001e959809",
            "4201010408000003009e0800000300001e90041020b2cacd24995e02d010000003001000000301e080",
            "4401c172860c4224",
        ]),
        (.yuv420Bit10, [
            "40010c01ffff02200000030090000003000003001e959809",
            "42010102200000030090000003000003001ea0208104d96566924caf016808000003000800000300f040",
            "4401c172b42240",
        ]),
        (.yuv444Bit10, [
            "40010c01ffff0408000003009c0800000300001e959809",
            "4201010408000003009c0800000300001e900410209b2cacd24995e02d010000030001000003001e08",
            "4401c172860c4224",
        ]),
    ]

    private static func decodesInHardware(hevcParameterSets: [String]) -> Bool {
        let parameterSets = hevcParameterSets.map { hex in
            stride(from: 0, to: hex.count, by: 2).map { offset in
                let start = hex.index(hex.startIndex, offsetBy: offset)
                return UInt8(hex[start..<hex.index(start, offsetBy: 2)], radix: 16)!
            }
        }
        var formatDescription: CMVideoFormatDescription?
        let status = withPointers(to: parameterSets) { pointers in
            CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                allocator: kCFAllocatorDefault,
                parameterSetCount: pointers.count,
                parameterSetPointers: pointers,
                parameterSetSizes: parameterSets.map(\.count),
                nalUnitHeaderLength: 4,
                extensions: nil,
                formatDescriptionOut: &formatDescription
            )
        }
        guard status == noErr, let formatDescription else { return false }
        let specification: [CFString: Any] = [kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: true]
        var session: VTDecompressionSession?
        let created = VTDecompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            formatDescription: formatDescription,
            decoderSpecification: specification as CFDictionary,
            imageBufferAttributes: nil,
            outputCallback: nil,
            decompressionSessionOut: &session
        )
        guard created == noErr, let session else { return false }
        VTDecompressionSessionInvalidate(session)
        return true
    }

    /// Calls the body with pointers to the bytes of each array, which stay valid during the call.
    private static func withPointers<Result>(
        to arrays: [[UInt8]],
        _ body: ([UnsafePointer<UInt8>]) -> Result
    ) -> Result {
        guard let first = arrays.first else { return body([]) }
        return first.withUnsafeBufferPointer { buffer in
            withPointers(to: Array(arrays.dropFirst())) { rest in body([buffer.baseAddress!] + rest) }
        }
    }
}
