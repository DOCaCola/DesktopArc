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

    static func registerDefaults() {
        UserDefaults.standard.register(defaults: [
            appShortcutsInSessions: true,
            systemShortcutsInSessions: false,
            panning: PanningMode.continuous.rawValue,
            showsNearbyComputers: true,
        ])
    }
}

struct SettingsView: View {
    @AppStorage(AppSettings.appShortcutsInSessions) private var appShortcutsInSessions = true
    @AppStorage(AppSettings.systemShortcutsInSessions) private var systemShortcutsInSessions = false
    @AppStorage(AppSettings.panning) private var panning = PanningMode.continuous
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true

    var body: some View {
        Form {
            Section("Computers") {
                Toggle("Show computers on the local network", isOn: $showsNearbyComputers)
            }
            Section("Keyboard") {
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
            Section("Zoom") {
                Picker("Pan a zoomed session", selection: $panning) {
                    ForEach(PanningMode.allCases, id: \.self) { mode in
                        Text(mode.title).tag(mode)
                    }
                }
            }
        }
        .formStyle(.grouped)
        .frame(width: 460)
    }
}
