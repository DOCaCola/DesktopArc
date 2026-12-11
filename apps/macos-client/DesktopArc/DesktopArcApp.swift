// SPDX-License-Identifier: MPL-2.0

import SwiftUI

@main
struct DesktopArcApp: App {
    @State private var computers = ComputerStore()
    @State private var windows = SessionWindows()

    init() {
        AppSettings.registerDefaults()
    }

    var body: some Scene {
        Window("DesktopArc", id: "computers") {
            ComputerListView(computers: computers, windows: windows)
        }
        .commands {
            CommandGroup(after: .newItem) {
                Button("Play Stream Capture…") { windows.openStreamCapture() }
                    .keyboardShortcut("o")
            }
            SessionCommands(windows: windows)
        }
        Settings {
            SettingsView()
        }
    }
}
