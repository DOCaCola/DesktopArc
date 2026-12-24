// SPDX-License-Identifier: MPL-2.0

enum Bandwidth: Hashable, Sendable {
    case automatic
    case automaticWithLimit(kbps: UInt32)
    case fixed(kbps: UInt32)
}
enum QualityPreference: Hashable, Sendable { case balanced, smoothness, sharpness }
enum CodecPreference: UInt32, Hashable, Sendable { case automatic, h264, hevc, av1 }

struct VideoSettings: Hashable, Sendable {
    let bandwidth: Bandwidth
    let quality: QualityPreference
    let frameRateLimit: UInt32
}

struct DecoderFormat: Hashable, Sendable {
    let codec: VideoCodecKind
    let format: ColorFormat
}

struct AudioSettings: Hashable, Sendable {
    let enabled, highQuality: Bool
    let endpointId: String?
    let syncDelayMs: UInt32
    let lowLatency: Bool
}

struct HostAudioEndpoint: Hashable, Sendable {
    let id, name: String
    let isDefault: Bool
}

struct HostMicrophoneCable: Hashable, Sendable {
    let renderName, captureName: String
}

enum SpeakerLayout: UInt32, Sendable {
    case stereo = 2
    case surround51 = 6
    case surround71 = 8
}

struct VirtualDisplaySize: Sendable, Hashable {
    let width, height, refreshMhz, scalePercent: UInt32

    var native: ArcVirtualSize {
        ArcVirtualSize(width: width, height: height, refresh_mhz: refreshMhz, scale_percent: scalePercent)
    }
}

struct PlacedVirtualDisplay: Sendable, Hashable {
    let size: VirtualDisplaySize
    let x, y: Int32
}

struct ClientScreenInfo: Hashable, Sendable {
    let width, height, scalePercent, refreshMhz: UInt32
    let x, y: Int32
    let fullscreenWidth, fullscreenHeight, hdrHeadroomPercent: UInt32

    var native: ArcClientScreen {
        ArcClientScreen(width: width, height: height, scale_percent: scalePercent, refresh_mhz: refreshMhz,
                        x: x, y: y, fullscreen_width: fullscreenWidth, fullscreen_height: fullscreenHeight,
                        hdr_headroom_percent: hdrHeadroomPercent)
    }
}

extension ColorFormat {
    var native: ArcColorFormat {
        switch self {
        case .yuv420Bit8: ARC_420_8
        case .yuv444Bit8: ARC_444_8
        case .yuv420Bit10: ARC_420_10
        case .yuv444Bit10: ARC_444_10
        }
    }
}
