// SPDX-License-Identifier: MPL-2.0

import SwiftUI

@main
struct DesktopArcApp: App {
    @State private var computers = ComputerStore()
    @State private var windows = SessionWindows()
    @State private var computerList = ComputerListState()

    init() {
        AppSettings.registerDefaults()
    }

    var body: some Scene {
        Window("DesktopArc", id: "computers") {
            ComputerListView(computers: computers, windows: windows, state: computerList)
        }
        .commands {
            CommandGroup(after: .newItem) {
                ConnectToAddressCommand(state: computerList)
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

/// Opens the computer list with the Connect to Address sheet.
private struct ConnectToAddressCommand: View {
    let state: ComputerListState
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        Button("Connect to Address…") {
            openWindow(id: "computers")
            state.isConnectingToAddress = true
        }
        .keyboardShortcut("k")
    }
}
