// SPDX-License-Identifier: MPL-2.0

import CoreMedia
import os

/// AV1 temporal units as the core delivers them, OBUs that carry their
/// sizes, and the `av1C` record that VideoToolbox needs from the sequence
/// header. The fields follow sections 5.3 and 5.5 of the AV1 specification
/// and section 2.3 of the AV1 ISOBMFF binding.
enum AV1 {
    /// Codec number of the core's media ABI.
    static let codecID: UInt32 = 3

    struct OBU {
        let type: UInt8
        /// The whole OBU with its header and size.
        let range: Range<Int>

        var isSequenceHeader: Bool { type == 1 }

        /// Temporal delimiters, tile lists, and padding stay out of the
        /// decoder's samples, as the ISOBMFF binding asks.
        var belongsInSample: Bool { ![2, 8, 15].contains(type) }
    }

    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "video")

    /// The OBUs of a temporal unit, nil when one lacks its size or runs past the end.
    static func obus(in data: UnsafeRawBufferPointer) -> [OBU]? {
        var obus: [OBU] = []
        var offset = 0
        while offset < data.count {
            let start = offset
            let header = data[offset]
            guard header & 0x02 != 0 else { return nil }
            offset += header & 0x04 != 0 ? 2 : 1
            guard let (size, length) = leb128(in: data, at: offset), size <= data.count - offset - length else {
                return nil
            }
            offset += length + size
            obus.append(OBU(type: (header >> 3) & 0x0F, range: start..<offset))
        }
        return obus
    }

    /// A format description for the stream that starts with this sequence header OBU.
    static func formatDescription(sequenceHeader obu: UnsafeRawBufferPointer) -> CMVideoFormatDescription? {
        let headerLength = obu[0] & 0x04 != 0 ? 2 : 1
        guard let (_, sizeLength) = leb128(in: obu, at: headerLength),
              let header = SequenceHeader(UnsafeRawBufferPointer(rebasing: obu[(headerLength + sizeLength)...]))
        else {
            logger.error("A sequence header did not parse")
            return nil
        }
        var record = Data([
            0x81,
            header.profile << 5 | header.level,
            header.tier << 7 | header.highBitDepth << 6 | header.twelveBit << 5 | header.monochrome << 4
                | header.subsamplingX << 3 | header.subsamplingY << 2 | header.chromaSamplePosition,
            0,
        ])
        record.append(contentsOf: obu)
        let atoms: [CFString: Any] = [kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: ["av1C": record]]
        var formatDescription: CMVideoFormatDescription?
        let status = CMVideoFormatDescriptionCreate(
            allocator: kCFAllocatorDefault,
            codecType: kCMVideoCodecType_AV1,
            width: header.width,
            height: header.height,
            extensions: atoms as CFDictionary,
            formatDescriptionOut: &formatDescription
        )
        guard status == noErr else {
            logger.error("The sequence header was rejected: \(status)")
            return nil
        }
        return formatDescription
    }

    /// A LEB128 value and its length in bytes.
    private static func leb128(in data: UnsafeRawBufferPointer, at offset: Int) -> (Int, Int)? {
        var value = 0
        for index in 0..<8 where offset + index < data.count {
            let byte = data[offset + index]
            value |= Int(byte & 0x7F) << (7 * index)
            if byte & 0x80 == 0 {
                return (value, index + 1)
            }
        }
        return nil
    }
}

/// The fields of a sequence header that the `av1C` record and the frame size need.
private struct SequenceHeader {
    var profile: UInt8 = 0
    var level: UInt8 = 0
    var tier: UInt8 = 0
    var highBitDepth: UInt8 = 0
    var twelveBit: UInt8 = 0
    var monochrome: UInt8 = 0
    var subsamplingX: UInt8 = 1
    var subsamplingY: UInt8 = 1
    var chromaSamplePosition: UInt8 = 0
    var width: Int32 = 0
    var height: Int32 = 0

    /// Parses the payload of a sequence header OBU, nil when it ends early.
    init?(_ payload: UnsafeRawBufferPointer) {
        var bits = BitReader(data: payload)
        profile = UInt8(bits.read(3))
        bits.skip(1)
        let reducedStillPictureHeader = bits.flag()
        if reducedStillPictureHeader {
            level = UInt8(bits.read(5))
        } else {
            readOperatingPoints(&bits)
        }
        let widthBits = Int(bits.read(4)) + 1
        let heightBits = Int(bits.read(4)) + 1
        width = Int32(bits.read(widthBits) + 1)
        height = Int32(bits.read(heightBits) + 1)
        if !reducedStillPictureHeader, bits.flag() {
            bits.skip(4 + 3)
        }
        // 128x128 superblocks, filter intra, and intra edge filter.
        bits.skip(3)
        if !reducedStillPictureHeader {
            skipToolFlags(&bits)
        }
        // Superres, CDEF, and loop restoration.
        bits.skip(3)
        readColorConfig(&bits)
        guard !bits.overran else { return nil }
    }

    /// Timing, decoder model, and operating points, keeping the first
    /// operating point's level and tier.
    private mutating func readOperatingPoints(_ bits: inout BitReader) {
        var bufferDelayBits = 0
        var decoderModelInfoPresent = false
        if bits.flag() {
            bits.skip(32 + 32)
            if bits.flag() {
                bits.skipUVLC()
            }
            decoderModelInfoPresent = bits.flag()
            if decoderModelInfoPresent {
                bufferDelayBits = Int(bits.read(5)) + 1
                bits.skip(32 + 5 + 5)
            }
        }
        let initialDisplayDelayPresent = bits.flag()
        let operatingPoints = Int(bits.read(5)) + 1
        for point in 0..<operatingPoints {
            bits.skip(12)
            let pointLevel = UInt8(bits.read(5))
            let pointTier = pointLevel > 7 ? UInt8(bits.read(1)) : 0
            if point == 0 {
                level = pointLevel
                tier = pointTier
            }
            if decoderModelInfoPresent, bits.flag() {
                bits.skip(2 * bufferDelayBits + 1)
            }
            if initialDisplayDelayPresent, bits.flag() {
                bits.skip(4)
            }
        }
    }

    /// Compound tools, order hints, screen content tools, and integer motion vectors.
    private func skipToolFlags(_ bits: inout BitReader) {
        // Interintra compound, masked compound, warped motion, and dual filter.
        bits.skip(4)
        let orderHint = bits.flag()
        if orderHint {
            bits.skip(2)
        }
        let screenContentTools: UInt32 = bits.flag() ? 2 : bits.read(1)
        if screenContentTools > 0, !bits.flag() {
            bits.skip(1)
        }
        if orderHint {
            bits.skip(3)
        }
    }

    private mutating func readColorConfig(_ bits: inout BitReader) {
        highBitDepth = UInt8(bits.read(1))
        if profile == 2, highBitDepth == 1 {
            twelveBit = UInt8(bits.read(1))
        }
        monochrome = profile == 1 ? 0 : UInt8(bits.read(1))
        var primaries: UInt32 = 2
        var transfer: UInt32 = 2
        var matrix: UInt32 = 2
        if bits.flag() {
            primaries = bits.read(8)
            transfer = bits.read(8)
            matrix = bits.read(8)
        }
        if monochrome == 1 {
            return
        }
        // BT.709 primaries with the sRGB transfer and the identity matrix are 4:4:4.
        if primaries == 1, transfer == 13, matrix == 0 {
            subsamplingX = 0
            subsamplingY = 0
            return
        }
        bits.skip(1)
        switch profile {
        case 0:
            break
        case 1:
            subsamplingX = 0
            subsamplingY = 0
        default:
            if twelveBit == 1 {
                subsamplingX = UInt8(bits.read(1))
                subsamplingY = subsamplingX == 1 ? UInt8(bits.read(1)) : 0
            } else {
                subsamplingY = 0
            }
        }
        if subsamplingX == 1, subsamplingY == 1 {
            chromaSamplePosition = UInt8(bits.read(2))
        }
    }
}

/// Reads bits from the most significant end. Reads past the end give zeros
/// and set `overran`.
private struct BitReader {
    let data: UnsafeRawBufferPointer
    private var position = 0
    private(set) var overran = false

    init(data: UnsafeRawBufferPointer) {
        self.data = data
    }

    mutating func read(_ count: Int) -> UInt32 {
        var value: UInt32 = 0
        for _ in 0..<count {
            value = value << 1 | UInt32(bit())
        }
        return value
    }

    mutating func flag() -> Bool {
        bit() == 1
    }

    mutating func skip(_ count: Int) {
        position += count
        overran = overran || position > data.count * 8
    }

    /// Skips a variable length unsigned value, section 4.10.3.
    mutating func skipUVLC() {
        var leadingZeros = 0
        while !flag(), !overran {
            leadingZeros += 1
        }
        skip(leadingZeros)
    }

    private mutating func bit() -> UInt8 {
        guard position < data.count * 8 else {
            overran = true
            return 0
        }
        let byte = data[position / 8]
        position += 1
        return (byte >> (7 - UInt8((position - 1) % 8))) & 1
    }
}
