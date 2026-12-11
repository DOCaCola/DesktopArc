// SPDX-License-Identifier: MPL-2.0

import SwiftUI
import VideoToolbox

/// How the host sets the video bitrate. Rates are in Mbps.
enum BandwidthSetting: Codable, Hashable {
    case automatic
    case automaticWithLimit(mbps: Int)
    case fixed(mbps: Int)

    var title: String {
        switch self {
        case .automatic: "Automatic"
        case .automaticWithLimit(let mbps): "Automatic up to \(mbps) Mbps"
        case .fixed(let mbps): "Fixed \(mbps) Mbps"
        }
    }
}

/// What the encoder gives up first when bandwidth runs short.
enum QualitySetting: String, Codable, CaseIterable {
    case balanced
    case smoothness
    case sharpness

    var title: String {
        switch self {
        case .balanced: "Balanced"
        case .smoothness: "Smooth Motion"
        case .sharpness: "Sharp Image"
        }
    }

    var preference: QualityPreference {
        switch self {
        case .balanced: .balanced
        case .smoothness: .smoothness
        case .sharpness: .sharpness
        }
    }
}

/// The video codec a session asks the host for.
enum CodecSetting: String, Codable, CaseIterable {
    /// AV1 where this Mac decodes it in hardware and the host encodes it,
    /// else HEVC where the host encodes it, else H.264.
    case automatic
    case h264
    case hevc
    case av1

    /// This Mac decodes AV1 in hardware, which Apple silicon does from the M3 on.
    static let decodesAV1 = VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1)

    var title: String {
        switch self {
        case .automatic: "Automatic"
        case .h264: "H.264"
        case .hevc: "HEVC"
        case .av1: "AV1"
        }
    }

    /// AV1 needs a hardware decoder on this Mac.
    var isAvailable: Bool {
        self != .av1 || Self.decodesAV1
    }

    var preference: CodecPreference {
        switch self {
        case .automatic: .automatic
        case .h264: .h264
        case .hevc: .hevc
        case .av1: .av1
        }
    }
}

/// The chroma subsampling and bit depth a session asks the host for. Hosts
/// that cannot encode the format stream 4:2:0 8-bit.
enum ColorFormatSetting: String, Codable, CaseIterable {
    case yuv420
    case yuv444
    case yuv420TenBit
    case yuv444TenBit

    var title: String {
        switch self {
        case .yuv420: "4:2:0 8-bit"
        case .yuv444: "4:4:4 8-bit (Sharp Text)"
        case .yuv420TenBit: "4:2:0 10-bit"
        case .yuv444TenBit: "4:4:4 10-bit"
        }
    }

    var format: ColorFormat {
        switch self {
        case .yuv420: .yuv420Bit8
        case .yuv444: .yuv444Bit8
        case .yuv420TenBit: .yuv420Bit10
        case .yuv444TenBit: .yuv444Bit10
        }
    }

    /// This Mac decodes the format in hardware with at least one codec.
    var isAvailable: Bool {
        DecoderFormats.supported.contains { $0.format == format }
    }
}

/// The video settings of a computer, design document 13.
struct StreamSettings: Codable, Hashable {
    var bandwidth = BandwidthSetting.automatic
    var quality = QualitySetting.balanced
    /// Frames per second at most, nil to match the refresh rate of the Mac's screen.
    var frameRateLimit: Int?
    /// Nil means automatic. A change applies at the next connection.
    var codec: CodecSetting?
    /// Nil means 4:2:0 8-bit. A change applies at the next connection.
    var colorFormat: ColorFormatSetting?
    /// Shows the host's colors without converting them for the Mac's
    /// screen. Nil means off. A change applies at once.
    var colorPassthrough: Bool?

    /// The settings for a session on a screen with this refresh rate.
    func videoSettings(screenRate: Int) -> VideoSettings {
        let bandwidth: Bandwidth = switch self.bandwidth {
        case .automatic: .automatic
        case .automaticWithLimit(let mbps): .automaticWithLimit(kbps: UInt32(mbps * 1000))
        case .fixed(let mbps): .fixed(kbps: UInt32(mbps * 1000))
        }
        return VideoSettings(bandwidth: bandwidth, quality: quality.preference, frameRateLimit: UInt32(frameRateLimit ?? screenRate))
    }
}

/// Pickers for the stream settings. They show as submenus in a menu and
/// as pop-up buttons in a form.
struct StreamSettingsPickers: View {
    private static let limits = [5, 10, 20, 50]
    private static let fixedRates = [5, 10, 20, 50, 100, 150]
    private static let frameRates = [30, 60, 90, 120, 144]

    @Binding var settings: StreamSettings
    /// The refresh rate of the Mac's screen, which caps the frame rates on offer.
    let screenRate: Int

    var body: some View {
        Picker("Bandwidth", selection: $settings.bandwidth) {
            ForEach(bandwidthChoices, id: \.self) { choice in
                Text(choice.title).tag(choice)
            }
        }
        Picker("Quality", selection: $settings.quality) {
            ForEach(QualitySetting.allCases, id: \.self) { quality in
                Text(quality.title).tag(quality)
            }
        }
        Picker("Frame Rate", selection: $settings.frameRateLimit) {
            Text("Match Display (\(screenRate) fps)").tag(Int?.none)
            ForEach(frameRateChoices, id: \.self) { rate in
                Text("\(rate) fps").tag(Int?.some(rate))
            }
        }
        Toggle("Color Passthrough", isOn: colorPassthrough)
            .help("Shows the remote computer's colors on this Mac's display without converting them. Use it when the remote computer manages color with this display's profile.")
    }

    private var colorPassthrough: Binding<Bool> {
        Binding(
            get: { settings.colorPassthrough ?? false },
            set: { settings.colorPassthrough = $0 }
        )
    }

    /// The usual choices, and the current one if it is another, for example from an imported file.
    private var bandwidthChoices: [BandwidthSetting] {
        let choices = [.automatic]
            + Self.limits.map { BandwidthSetting.automaticWithLimit(mbps: $0) }
            + Self.fixedRates.map { BandwidthSetting.fixed(mbps: $0) }
        return choices.contains(settings.bandwidth) ? choices : choices + [settings.bandwidth]
    }

    /// Rates up to the screen's refresh rate, and the current limit, which
    /// may come from a faster screen.
    private var frameRateChoices: [Int] {
        let rates = Self.frameRates.filter { $0 <= screenRate }
        guard let limit = settings.frameRateLimit, !rates.contains(limit) else { return rates }
        return (rates + [limit]).sorted()
    }
}
