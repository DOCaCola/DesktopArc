// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// How a zoomed video that is larger than its window follows the pointer.
enum PanningMode: String, CaseIterable {
    /// The video moves with every pointer movement, so the pointer's
    /// position in the window shows the same part of the video.
    case continuous
    /// The video moves only while the pointer rests near an edge of the window.
    case edges

    static var current: PanningMode {
        PanningMode(rawValue: UserDefaults.standard.string(forKey: AppSettings.panning)!)!
    }

    var title: String {
        switch self {
        case .continuous: "Follow the pointer"
        case .edges: "At the window edges"
        }
    }
}

/// Keys of the app's settings in the user defaults.
enum AppSettings {
    /// Shortcuts with Control, Option, and Command run the app's menu items during sessions.
    static let appShortcutsInSessions = "appShortcutsInSessions"
    /// New sessions send system shortcuts such as Command-Tab to the host.
    static let systemShortcutsInSessions = "systemShortcutsInSessions"
    /// Raw value of a `PanningMode`.
    static let panning = "panning"
    /// The computer list shows DesktopArc hosts on the local network.
    static let showsNearbyComputers = "showsNearbyComputers"
    /// Factor for the wheel motion a pinch sends, from 0.5 to 2.
    static let pinchSensitivity = "pinchSensitivity"
    /// New sessions show the statistics overlay, as the user left it last.
    static let showsStatistics = "showsStatistics"

    static func registerDefaults() {
        UserDefaults.standard.register(defaults: [
            appShortcutsInSessions: true,
            systemShortcutsInSessions: false,
            panning: PanningMode.continuous.rawValue,
            showsNearbyComputers: true,
            pinchSensitivity: 1.0,
        ])
    }
}

struct SettingsView: View {
    var body: some View {
        TabView {
            Tab("General", systemImage: "gearshape") {
                GeneralSettings()
            }
            Tab("Keyboard and Mouse", systemImage: "keyboard") {
                KeyboardAndMouseSettings()
            }
            Tab("Zoom and Panning", systemImage: "plus.magnifyingglass") {
                ZoomSettings()
            }
        }
        .formStyle(.grouped)
        .frame(width: 500)
    }
}

private struct GeneralSettings: View {
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true

    var body: some View {
        Form {
            Toggle("Show computers on the local network", isOn: $showsNearbyComputers)
        }
    }
}

private struct KeyboardAndMouseSettings: View {
    @AppStorage(AppSettings.appShortcutsInSessions) private var appShortcutsInSessions = true
    @AppStorage(AppSettings.systemShortcutsInSessions) private var systemShortcutsInSessions = false
    @AppStorage(AppSettings.pinchSensitivity) private var pinchSensitivity = 1.0

    var body: some View {
        Form {
            Section {
                Toggle("Use DesktopArc shortcuts during sessions", isOn: $appShortcutsInSessions)
                Text("Shortcuts with Control-Option-Command, such as Control-Option-Command-0 for Actual Size, control DesktopArc. All other keys go to the remote computer.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                Toggle("Send system shortcuts such as Command-Tab to the remote computer", isOn: $systemShortcutsInSessions)
                    .onChange(of: systemShortcutsInSessions) { _, sends in
                        if sends {
                            SystemShortcutTap.requestPermission()
                        }
                    }
                Text("Applies to new sessions. The Session menu turns it on and off for each session, also with Control-Option-Command-S. DesktopArc needs the Accessibility permission for it.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section {
                Slider(value: $pinchSensitivity, in: 0.5...2) {
                    Text("Pinch sensitivity")
                } minimumValueLabel: {
                    Text("Low")
                } maximumValueLabel: {
                    Text("High")
                }
                Text("A pinch on the trackpad zooms apps on the remote computer as Ctrl with the mouse wheel does.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
        }
    }
}

private struct ZoomSettings: View {
    @AppStorage(AppSettings.panning) private var panning = PanningMode.continuous

    var body: some View {
        Form {
            Picker("Pan a zoomed session", selection: $panning) {
                ForEach(PanningMode.allCases, id: \.self) { mode in
                    Text(mode.title).tag(mode)
                }
            }
        }
    }
}
