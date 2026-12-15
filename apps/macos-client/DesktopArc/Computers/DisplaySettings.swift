// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// What a session shows of the host, design document 03.
enum DisplayModeSetting: String, Codable, CaseIterable {
    /// The host's own monitors, one or all of them.
    case hostDisplays
    /// Virtual displays sized for this Mac, while the host's monitors stay
    /// dark, which keeps the session private.
    case virtualDisplay

    var title: String {
        switch self {
        case .hostDisplays: "Host Displays"
        case .virtualDisplay: "Virtual Display"
        }
    }
}

/// The size of the virtual display.
enum VirtualResolution: Codable, Hashable {
    /// The video area of the session window in pixels, following the window.
    case matchWindow
    /// A full-screen window on the screen the session window is on.
    case matchScreen
    /// One display per Mac screen, each the size of a full-screen window
    /// there, as many as the host creates. The main screen's display
    /// becomes the host's primary display.
    case matchAllScreens
    /// A layout of virtual displays the user saved from a session, with
    /// each display's own refresh rate and scale.
    case preset(DisplayPreset)
    /// A size in pixels.
    case fixed(width: Int, height: Int)

    static let fixedSizes: [VirtualResolution] = [
        .fixed(width: 1280, height: 800),
        .fixed(width: 1920, height: 1080),
        .fixed(width: 1920, height: 1200),
        .fixed(width: 2560, height: 1440),
        .fixed(width: 2560, height: 1600),
        .fixed(width: 3840, height: 2160),
    ]
    /// The range of a custom width or height in pixels.
    static let customRange = 640...7680

    var title: String {
        switch self {
        case .matchWindow: "Match Window"
        case .matchScreen: "Match Screen"
        case .matchAllScreens: "One per Mac Screen"
        case .preset(let preset): preset.name
        case .fixed(let width, let height): "\(width) × \(height)"
        }
    }

    var isPreset: Bool {
        if case .preset = self { true } else { false }
    }

    /// The size follows the Mac's window or screens.
    var isMatched: Bool {
        switch self {
        case .matchWindow, .matchScreen, .matchAllScreens: true
        case .preset, .fixed: false
        }
    }
}

/// Virtual displays that a session showed, saved under a name, design document 03.
struct DisplayPreset: Codable, Hashable, Identifiable {
    var id = UUID()
    var name: String
    /// In the order of the display numbers, the first one primary on the host.
    var displays: [PresetDisplay]
}

/// A virtual display of a preset, with its position on the host's desktop, all in pixels.
struct PresetDisplay: Codable, Hashable {
    var width: Int
    var height: Int
    var x: Int
    var y: Int
    var refreshMhz: Int
    var scalePercent: Int
}

/// The display settings of a computer. They apply when the host offers
/// virtual displays, and sessions use the host's monitors otherwise.
struct DisplaySettings: Codable, Hashable {
    var mode = DisplayModeSetting.hostDisplays
    var resolution = VirtualResolution.matchWindow
    /// The host's scale for text and apps in percent, nil for the scale the host suggests.
    var scalePercent: Int?
    /// A size that follows the Mac counts the Mac screen's pixels, and the
    /// host's scale grows by the screen's backing scale, so the host draws
    /// with Retina sharpness. Off, the size counts points. Nil means on.
    var usesRetinaResolution: Bool?
    /// The virtual display's refresh rate in hertz, nil for the rate of the Mac screen the window is on.
    var refreshRate: Int?
    /// A virtual display that matches the window follows the window's size
    /// during the session. Off, the window's size at the start of the
    /// session stays, and the picture scales to the window. Nil means on.
    var updatesResolutionOnResize: Bool?
    /// The host keeps the virtual display and its monitors dark after the
    /// session ends. Nil, as in computers saved before the setting, is off.
    var keepsVirtualDisplay: Bool?
    /// Layouts saved from sessions. Nil, as in computers saved before presets, means none.
    var presets: [DisplayPreset]?

    static let scales = [100, 125, 150, 175, 200, 225, 250, 300]
    static let refreshRates = [30, 60, 75, 90, 120, 144, 165, 240]

    /// The virtual display matches the window but keeps the size it got at
    /// the start of the session.
    var keepsSessionResolution: Bool {
        resolution == .matchWindow && updatesResolutionOnResize == false
    }

    /// Removes a preset, and a size that used it goes back to Match Window.
    mutating func removePreset(_ preset: DisplayPreset) {
        presets?.removeAll { $0.id == preset.id }
        if resolution == .preset(preset) {
            resolution = .matchWindow
        }
    }
}

/// Controls for the display settings that a session changes on the fly, in a menu and in a form.
struct DisplaySettingsPickers: View {
    @Binding var settings: DisplaySettings

    var body: some View {
        Picker("Display Mode", selection: $settings.mode) {
            ForEach(DisplayModeSetting.allCases, id: \.self) { mode in
                Text(mode.title).tag(mode)
            }
        }
        Picker("Virtual Display Size", selection: $settings.resolution) {
            Text(VirtualResolution.matchWindow.title).tag(VirtualResolution.matchWindow)
            Text(VirtualResolution.matchScreen.title).tag(VirtualResolution.matchScreen)
            Text(VirtualResolution.matchAllScreens.title).tag(VirtualResolution.matchAllScreens)
            Divider()
            ForEach(resolutionChoices, id: \.self) { resolution in
                Text(resolution.title).tag(resolution)
            }
            if let presets = settings.presets, !presets.isEmpty {
                Divider()
                ForEach(presets) { preset in
                    Text(preset.name).tag(VirtualResolution.preset(preset))
                }
            }
        }
        .disabled(settings.mode != .virtualDisplay)
        Toggle("Update Session Resolution on Resize", isOn: updatesResolutionOnResize)
            .disabled(settings.mode != .virtualDisplay || settings.resolution != .matchWindow)
            .help("The virtual display takes the window's new size after you resize the window or move it to another screen. Turned off, it keeps the size the window had when the session started, and the picture scales to the window.")
        Toggle("Retina Resolution", isOn: usesRetinaResolution)
            .disabled(settings.mode != .virtualDisplay || !settings.resolution.isMatched)
            .help("A virtual display that matches the window or a screen gets this Mac's full pixel resolution in HiDPI mode, with the desktop scale doubled on a Retina screen. Turned off, it gets one pixel per point, which looks less sharp and needs less bandwidth.")
        Picker("Desktop Scale", selection: $settings.scalePercent) {
            Text("Suggested by the Host").tag(Int?.none)
            Divider()
            ForEach(DisplaySettings.scales, id: \.self) { scale in
                Text("\(scale)%").tag(Int?.some(scale))
            }
        }
        .disabled(settings.mode != .virtualDisplay || settings.resolution.isPreset)
    }

    private var usesRetinaResolution: Binding<Bool> {
        Binding(
            get: { settings.usesRetinaResolution ?? true },
            set: { settings.usesRetinaResolution = $0 }
        )
    }

    private var updatesResolutionOnResize: Binding<Bool> {
        Binding(
            get: { settings.updatesResolutionOnResize ?? true },
            set: { settings.updatesResolutionOnResize = $0 }
        )
    }

    /// The usual sizes, and the current one if it is another, for example from an imported file.
    private var resolutionChoices: [VirtualResolution] {
        switch settings.resolution {
        case .fixed where !VirtualResolution.fixedSizes.contains(settings.resolution):
            VirtualResolution.fixedSizes + [settings.resolution]
        default:
            VirtualResolution.fixedSizes
        }
    }
}

/// Display settings that the computer's settings keep, in a form.
struct VirtualDisplayOptions: View {
    @Binding var settings: DisplaySettings

    var body: some View {
        Picker("Refresh Rate", selection: $settings.refreshRate) {
            Text("Match This Mac").tag(Int?.none)
            Divider()
            ForEach(refreshRateChoices, id: \.self) { rate in
                Text("\(rate) Hz").tag(Int?.some(rate))
            }
        }
        .disabled(settings.mode != .virtualDisplay || settings.resolution.isPreset)
        Toggle("Keep Virtual Display After Disconnecting", isOn: keepsVirtualDisplay)
            .disabled(settings.mode != .virtualDisplay)
            .help("The remote computer's monitors stay dark until the next session asks for another display or someone there presses the restore shortcut. Applies when the session asks for the virtual display, at the next connection or the next size change.")
    }

    private var keepsVirtualDisplay: Binding<Bool> {
        Binding(
            get: { settings.keepsVirtualDisplay ?? false },
            set: { settings.keepsVirtualDisplay = $0 }
        )
    }

    /// The usual rates, and the current one if it is another, for example from an imported file.
    private var refreshRateChoices: [Int] {
        guard let rate = settings.refreshRate, !DisplaySettings.refreshRates.contains(rate) else {
            return DisplaySettings.refreshRates
        }
        return (DisplaySettings.refreshRates + [rate]).sorted()
    }
}

/// Width and height fields for a virtual display size of the user's own, in a form.
struct CustomVirtualSizeFields: View {
    @Binding var settings: DisplaySettings

    var body: some View {
        LabeledContent("Custom Size") {
            HStack(spacing: 4) {
                TextField("Width", value: width, format: .number.grouping(.never), prompt: Text(verbatim: "1920"))
                    .multilineTextAlignment(.trailing)
                    .frame(width: 64)
                Text("×")
                TextField("Height", value: height, format: .number.grouping(.never), prompt: Text(verbatim: "1080"))
                    .multilineTextAlignment(.trailing)
                    .frame(width: 64)
                Text("pixels")
                    .foregroundStyle(.secondary)
            }
            .textFieldStyle(.roundedBorder)
            .labelsHidden()
        }
        .help("From \(VirtualResolution.customRange.lowerBound) to \(VirtualResolution.customRange.upperBound) pixels on each side")
        .disabled(settings.mode != .virtualDisplay)
    }

    /// The fixed size, nil while the size follows the window or the screen.
    private var fixedSize: (width: Int, height: Int)? {
        guard case .fixed(let width, let height) = settings.resolution else { return nil }
        return (width, height)
    }

    /// Typing one side while the size follows the window or the screen
    /// picks a fixed size with the other side of 1920 × 1080.
    private var width: Binding<Int?> {
        Binding(
            get: { fixedSize?.width },
            set: { width in
                guard let width else { return }
                settings.resolution = .fixed(width: Self.clamped(width), height: fixedSize?.height ?? 1080)
            }
        )
    }

    private var height: Binding<Int?> {
        Binding(
            get: { fixedSize?.height },
            set: { height in
                guard let height else { return }
                settings.resolution = .fixed(width: fixedSize?.width ?? 1920, height: Self.clamped(height))
            }
        )
    }

    private static func clamped(_ side: Int) -> Int {
        min(max(side, VirtualResolution.customRange.lowerBound), VirtualResolution.customRange.upperBound)
    }
}

/// The computer's saved display layouts with their displays, each with a remove button, in a form.
struct DisplayPresetList: View {
    @Binding var settings: DisplaySettings

    var body: some View {
        if settings.presets?.isEmpty ?? true {
            Text("No Presets")
                .foregroundStyle(.secondary)
        }
        ForEach(settings.presets ?? []) { preset in
            LabeledContent(preset.name) {
                HStack {
                    Text(preset.displays.map { "\($0.width) × \($0.height)" }.joined(separator: ", "))
                        .foregroundStyle(.secondary)
                    Button("Remove") { settings.removePreset(preset) }
                }
            }
        }
    }
}
