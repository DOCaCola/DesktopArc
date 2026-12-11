// SPDX-License-Identifier: MPL-2.0

import SwiftUI

extension HostMonitorInfo {
    var title: String {
        let name = name.isEmpty ? "Display \(index + 1)" : name
        return "\(name) (\(width) × \(height))"
    }
}

/// Modifiers of the app's shortcuts, which reach the app during sessions.
private let appShortcutModifiers: EventModifiers = [.control, .option, .command]

/// View and Session menu items for the key video window.
struct SessionCommands: Commands {
    let windows: SessionWindows

    var body: some Commands {
        CommandGroup(after: .toolbar) {
            let videoView = windows.keyVideoWindow?.videoView
            Group {
                Button("Actual Size") { videoView?.scaling = .zoom(1) }
                    .keyboardShortcut("0", modifiers: appShortcutModifiers)
                Button("Fit in Window") { videoView?.scaling = .fit }
                    .keyboardShortcut("9", modifiers: appShortcutModifiers)
                Button("Zoom In") { videoView?.zoomIn() }
                    .keyboardShortcut("=", modifiers: appShortcutModifiers)
                Button("Zoom Out") { videoView?.zoomOut() }
                    .keyboardShortcut("-", modifiers: appShortcutModifiers)
            }
            .disabled(videoView == nil)
            let session = windows.keySession
            Toggle("Show Statistics", isOn: Binding(
                get: { session?.menuState.showsStatistics ?? false },
                set: { session?.setShowsStatistics($0) }
            ))
            .keyboardShortcut("i", modifiers: appShortcutModifiers)
            .disabled(session == nil)
            Divider()
        }
        CommandMenu("Session") {
            SessionMenu(session: windows.keySession)
        }
    }
}

private struct SessionMenu: View {
    let session: SessionWindowController?

    private var state: SessionMenuState? { session?.menuState }
    private var isStreaming: Bool { state?.isStreaming == true }

    var body: some View {
        Picker("Display", selection: monitorIndex) {
            ForEach(state?.monitors ?? [], id: \.index) { monitor in
                Text(monitor.title).tag(monitor.index)
            }
        }
        .disabled(!isStreaming || (state?.monitors.count ?? 0) < 2)
        Menu("Send Keys") {
            ForEach(Array((state?.sendKeys ?? []).enumerated()), id: \.offset) { _, group in
                Section(group.title) {
                    ForEach(Array(group.entries.enumerated()), id: \.offset) { _, entry in
                        if let isOn = state?.lockKeys?.isOn(entry.action) {
                            // A toggle shows the host's lock key state as a checkmark.
                            Toggle(entry.title, isOn: Binding(get: { isOn }, set: { _ in session?.send(entry.action) }))
                        } else {
                            Button(entry.title) { session?.send(entry.action) }
                        }
                    }
                }
            }
        }
        .disabled(!isStreaming)
        Divider()
        StreamSettingsPickers(settings: stream, screenRate: state?.screenRate ?? 60)
            .disabled(session == nil)
        Divider()
        Picker("Key Layout", selection: keyLayout) {
            Text("Mac (Control, Option, Command)").tag(Platform.mac)
            Text("Windows (Ctrl, Win, Alt)").tag(Platform.windows)
        }
        .disabled(state?.keyLayout == nil)
        Toggle("Convert Mac Shortcuts", isOn: convertsShortcuts)
            .disabled(state?.keyLayout != .mac || state?.hostPlatform != .windows)
        Toggle("Send System Shortcuts", isOn: capturesSystemShortcuts)
            .keyboardShortcut("s", modifiers: appShortcutModifiers)
            .disabled(session == nil)
        Divider()
        Button("Add to Computers") { session?.addToComputers() }
            .disabled(!isStreaming || state?.isSaved != false)
        Button("Disconnect") { session?.close() }
            .keyboardShortcut("w", modifiers: appShortcutModifiers)
            .disabled(session == nil)
    }

    private var monitorIndex: Binding<UInt32> {
        Binding(
            get: { state?.monitorIndex ?? 0 },
            set: { session?.selectDisplay($0) }
        )
    }

    private var keyLayout: Binding<Platform> {
        Binding(
            get: { state?.keyLayout ?? .mac },
            set: { layout in
                guard let session, var keyboard = session.menuState.keyboard else { return }
                keyboard.layout = layout
                session.setKeyboard(keyboard)
            }
        )
    }

    private var convertsShortcuts: Binding<Bool> {
        Binding(
            get: { state?.keyboard?.convertsShortcuts ?? false },
            set: { converts in
                guard let session, var keyboard = session.menuState.keyboard else { return }
                keyboard.convertsShortcuts = converts
                session.setKeyboard(keyboard)
            }
        )
    }

    private var capturesSystemShortcuts: Binding<Bool> {
        Binding(
            get: { state?.capturesSystemShortcuts ?? false },
            set: { session?.setCapturesSystemShortcuts($0) }
        )
    }

    private var stream: Binding<StreamSettings> {
        Binding(
            get: { state?.stream ?? StreamSettings() },
            set: { session?.setStream($0) }
        )
    }
}
