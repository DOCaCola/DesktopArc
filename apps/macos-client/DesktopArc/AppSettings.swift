// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// Keys of the app's settings in the user defaults.
enum AppSettings {
    /// Shortcuts with Control, Option, and Command run the app's menu items during sessions.
    static let appShortcutsInSessions = "appShortcutsInSessions"

    static func registerDefaults() {
        UserDefaults.standard.register(defaults: [appShortcutsInSessions: true])
    }
}

struct SettingsView: View {
    @AppStorage(AppSettings.appShortcutsInSessions) private var appShortcutsInSessions = true

    var body: some View {
        Form {
            Section("Keyboard") {
                Toggle("Use DesktopArc shortcuts during sessions", isOn: $appShortcutsInSessions)
                Text("Shortcuts with Control-Option-Command, such as Control-Option-Command-0 for Actual Size, control DesktopArc. All other keys go to the remote computer.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .frame(width: 460)
    }
}
