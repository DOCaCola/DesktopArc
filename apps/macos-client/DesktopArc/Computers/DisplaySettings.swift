// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// What a session shows of the host, design document 03.
enum DisplayModeSetting: String, Codable, CaseIterable {
    /// The host's own monitors, one or all of them.
    case hostDisplays
    /// One virtual display sized for this Mac, while the host's monitors
    /// stay dark, which keeps the session private.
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

    var title: String {
        switch self {
        case .matchWindow: "Match Window"
        case .matchScreen: "Match Screen"
        case .fixed(let width, let height): "\(width) × \(height)"
        }
    }
}

/// The display settings of a computer. They apply when the host offers
/// virtual displays, and sessions use the host's monitors otherwise.
struct DisplaySettings: Codable, Hashable {
    var mode = DisplayModeSetting.hostDisplays
    var resolution = VirtualResolution.matchWindow
    /// The host's scale for text and apps in percent, nil for the scale the host suggests.
    var scalePercent: Int?

    static let scales = [100, 125, 150, 175, 200, 225, 250, 300]
}

/// Controls for the display settings, in a menu and in a form.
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
            Divider()
            ForEach(resolutionChoices, id: \.self) { resolution in
                Text(resolution.title).tag(resolution)
            }
        }
        .disabled(settings.mode != .virtualDisplay)
        Picker("Desktop Scale", selection: $settings.scalePercent) {
            Text("Suggested by the Host").tag(Int?.none)
            Divider()
            ForEach(DisplaySettings.scales, id: \.self) { scale in
                Text("\(scale)%").tag(Int?.some(scale))
            }
        }
        .disabled(settings.mode != .virtualDisplay)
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
