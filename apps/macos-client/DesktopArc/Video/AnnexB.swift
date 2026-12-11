// SPDX-License-Identifier: MPL-2.0

/// Codec numbers of the core's media ABI.
enum VideoCodecID: UInt32, Sendable {
    case h264 = 1
    case hevc = 2

    func nalUnitType(_ header: UInt8) -> UInt8 {
        switch self {
        case .h264: header & 0x1F
        case .hevc: (header >> 1) & 0x3F
        }
    }

    /// SPS and PPS, plus VPS for HEVC.
    func isParameterSet(_ type: UInt8) -> Bool {
        switch self {
        case .h264: type == 7 || type == 8
        case .hevc: (32...34).contains(type)
        }
    }

    func isAccessUnitDelimiter(_ type: UInt8) -> Bool {
        switch self {
        case .h264: type == 9
        case .hevc: type == 35
        }
    }

    /// Slices of coded pictures.
    func isPicture(_ type: UInt8) -> Bool {
        switch self {
        case .h264: (1...5).contains(type)
        case .hevc: type <= 31
        }
    }

    /// IDR slices for H.264, IRAP slices for HEVC.
    func isKeyframe(_ type: UInt8) -> Bool {
        switch self {
        case .h264: type == 5
        case .hevc: (16...21).contains(type)
        }
    }

    /// Supplemental enhancement information that precedes the pictures of an access unit.
    func isPrefixSEI(_ type: UInt8) -> Bool {
        switch self {
        case .h264: type == 6
        case .hevc: type == 39
        }
    }

    /// Length of the NAL unit header. The slice header that follows starts with
    /// a bit that is set in the first slice of a picture: first_mb_in_slice
    /// coded as ue(v) with the value 0 for H.264, and
    /// first_slice_segment_in_pic_flag for HEVC.
    var nalHeaderLength: Int {
        switch self {
        case .h264: 1
        case .hevc: 2
        }
    }
}

enum AnnexB {
    /// Returns the byte ranges of the NAL units in an Annex B buffer, without
    /// their start codes.
    static func nalUnits(in buffer: UnsafeRawBufferPointer) -> [Range<Int>] {
        var units: [Range<Int>] = []
        var unitStart: Int?
        var index = 0
        while index + 2 < buffer.count {
            guard buffer[index] == 0, buffer[index + 1] == 0, buffer[index + 2] == 1 else {
                index += 1
                continue
            }
            if let unitStart {
                units.append(unitStart..<unitEnd(in: buffer, from: unitStart, before: index))
            }
            index += 3
            unitStart = index
        }
        if let unitStart {
            units.append(unitStart..<unitEnd(in: buffer, from: unitStart, before: buffer.count))
        }
        return units.filter { !$0.isEmpty }
    }

    /// NAL units never end in a zero byte, so zeros before a start code belong
    /// to the start code, as in the four-byte form 00 00 00 01.
    private static func unitEnd(in buffer: UnsafeRawBufferPointer, from start: Int, before end: Int) -> Int {
        var unitEnd = end
        while unitEnd > start, buffer[unitEnd - 1] == 0 {
            unitEnd -= 1
        }
        return unitEnd
    }
}
