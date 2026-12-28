// SPDX-License-Identifier: MPL-2.0

import SwiftUI

extension HostMonitorInfo {
    /// The display number comes first, which tells identical monitors apart
    /// and keeps the titles unique, as the toolbar's pop-up button needs them.
    var title: String {
        let number = "Display \(index + 1)"
        let label = name.isEmpty ? number : "\(number) – \(name)"
        return "\(label) (\(width) × \(height))"
    }
}

extension SessionParticipant {
    /// The person and the device, as the People menus list them.
    var title: String {
        var title = deviceName.isEmpty ? name : "\(name) on \(deviceName)"
        if isYou {
            title += " (this Mac)"
        }
        if ownsInput {
            title += ", has control"
        }
        return title
    }
}

/// Modifiers of the app's shortcuts, which reach the app during sessions.
private let appShortcutModifiers: EventModifiers = [.control, .option, .command]

/// View and Session menu items for the main video window. SwiftUI keeps the
/// actions of menu items from earlier updates, so the actions look up the
/// main window when they run and keep no closed session window alive.
struct SessionCommands: Commands {
    let windows: SessionWindows

    var body: some Commands {
        CommandGroup(after: .toolbar) {
            Group {
                Button("Actual Size") { windows.mainVideoWindow?.videoView.scaling = .zoom(1) }
                    .keyboardShortcut("0", modifiers: appShortcutModifiers)
                Button("Fit in Window") { windows.mainVideoWindow?.videoView.scaling = .fit }
                    .keyboardShortcut("9", modifiers: appShortcutModifiers)
                Button("Zoom In") { windows.mainVideoWindow?.videoView.zoomIn() }
                    .keyboardShortcut("=", modifiers: appShortcutModifiers)
                Button("Zoom Out") { windows.mainVideoWindow?.videoView.zoomOut() }
                    .keyboardShortcut("-", modifiers: appShortcutModifiers)
            }
            .disabled(windows.mainVideoWindow == nil)
            Toggle("Show Statistics", isOn: Binding(
                get: { windows.mainSession?.menuState.showsStatistics ?? false },
                set: { windows.mainSession?.setShowsStatistics($0) }
            ))
            .keyboardShortcut("i", modifiers: appShortcutModifiers)
            .disabled(windows.mainSession == nil)
            Divider()
        }
        CommandMenu("Session") {
            SessionMenu(windows: windows)
        }
    }
}

private struct SessionMenu: View {
    let windows: SessionWindows

    private var session: SessionWindowController? { windows.mainSession }

    private var state: SessionMenuState? { session?.menuState }
    private var isStreaming: Bool { state?.isStreaming == true }

    var body: some View {
        Picker("Display", selection: shownMonitors) {
            ForEach(state?.monitors ?? [], id: \.index) { monitor in
                Text(monitor.title).tag([monitor.index])
            }
            if let state, state.monitors.count > 1 {
                Divider()
                Text("All Displays").tag(state.allMonitorIndexes)
            }
        }
        .disabled(!isStreaming || (state?.monitors.count ?? 0) < 2 && state?.showsVirtualDisplay != true)
        Button("Next Display") { session?.showNextDisplay() }
            .keyboardShortcut("]", modifiers: appShortcutModifiers)
            .disabled(!isStreaming || (state?.monitors.count ?? 0) < 2)
        DisplaySettingsPickers(settings: display)
            .disabled(state?.virtualDisplayOffer == nil)
        Button("Save Current Display Layout as Preset…") { session?.saveDisplayPreset() }
            .disabled(state?.showsVirtualDisplay != true)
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
            if let customEntries = state?.keyboard?.customSendKeys, !customEntries.isEmpty {
                Section("Custom") {
                    ForEach(customEntries) { entry in
                        Button(entry.title) { session?.send(entry) }
                            .keyboardShortcut(entry.shortcut.map { KeyboardShortcut(KeyEquivalent(Character($0)), modifiers: appShortcutModifiers) })
                    }
                }
            }
        }
        .disabled(!isStreaming)
        Group {
            Button("Type Text…") { session?.typeText() }
                .keyboardShortcut("t", modifiers: appShortcutModifiers)
            Button("Type Clipboard Text") { session?.typeClipboardText() }
                .keyboardShortcut("v", modifiers: appShortcutModifiers)
        }
        .disabled(!isStreaming || state?.ownsInput != true)
        Button("Sign In on Remote Computer…") { session?.signInOnHost() }
            .disabled(!isStreaming || state?.ownsInput != true || state?.hostSignsInAtConsole != true)
        Divider()
        StreamSettingsPickers(settings: stream, screenRate: state?.screenRate ?? 60)
            .disabled(session == nil)
        Divider()
        Menu("Clipboard") {
            Button("Send Clipboard to Remote Computer") { session?.sendClipboard() }
                .disabled(!isStreaming)
            Button("Get Clipboard from Remote Computer") { session?.getClipboard() }
                .disabled(!isStreaming)
            if PasteboardAccess.current == .denied {
                Text("Paste from Other Apps is off for DesktopArc, so the Mac's clipboard stays on the Mac")
            }
        }
        .disabled(session == nil)
        Divider()
        Button("Send Files…") { session?.chooseFilesToSend() }
            .keyboardShortcut("d", modifiers: appShortcutModifiers)
            .disabled(state?.canSendFiles != true)
        Divider()
        Menu("Sound") {
            SoundSettingsPickers(settings: sound, hostOutputs: state?.hostAudioEndpoints)
        }
        .disabled(session == nil)
        Toggle("Mute", isOn: muted)
            .keyboardShortcut("m", modifiers: appShortcutModifiers)
            .disabled(session == nil || state?.sound.playsOnMac != true)
        Toggle("Microphone", isOn: Binding(
            get: { state?.sound.usesMicrophone ?? false },
            set: { usesMicrophone in
                guard let session else { return }
                var sound = session.menuState.sound
                sound.usesMicrophone = usesMicrophone
                session.setSound(sound)
            }
        ))
        .keyboardShortcut("u", modifiers: appShortcutModifiers)
        // Without a cable on the host the microphone can only go off, design document 13.
        .disabled(session == nil || (state?.lacksMicrophoneCable == true && state?.sound.usesMicrophone != true))
        // The capture side is unknown for a cable that the host settings name by its render side.
        if let cable = state?.hostMicrophoneCable, cable.captureName.isEmpty {
            Text("The remote computer plays the microphone into \(cable.renderName)")
        } else if let cable = state?.hostMicrophoneCable {
            Text("Apps on the remote computer record the microphone from \(cable.captureName)")
        } else if state?.lacksMicrophoneCable == true {
            Text("The remote computer has no virtual audio cable for the microphone")
        }
        Divider()
        Toggle("Send System Shortcuts", isOn: capturesSystemShortcuts)
            .keyboardShortcut("s", modifiers: appShortcutModifiers)
            .disabled(session == nil)
        Toggle("Capture Mouse", isOn: Binding(
            get: { state?.capturesMouse ?? false },
            set: { session?.setCapturesMouse($0) }
        ))
        .keyboardShortcut("g", modifiers: appShortcutModifiers)
        .disabled(!isStreaming || state?.ownsInput != true)
        Toggle("Full Screen", isOn: Binding(
            get: { state?.isFullScreen ?? false },
            set: { _ in session?.toggleFullScreen() }
        ))
        .keyboardShortcut("f", modifiers: appShortcutModifiers)
        .disabled(session == nil)
        Button("Full Screen on All Mac Screens") { session?.toggleFullScreenOnAllScreens() }
            .disabled(state?.hasDisplayWindows != true)
        Toggle("Observe Only", isOn: Binding(
            get: { state?.isObserving ?? false },
            set: { session?.setObserving($0) }
        ))
        .keyboardShortcut("o", modifiers: appShortcutModifiers)
        .disabled(session == nil)
        if let state, state.isShared {
            Menu("People") {
                ForEach(state.participants, id: \.id) { participant in
                    Text(participant.title)
                }
                Divider()
                Button("Take Control") { session?.takeControl() }
                    .disabled(!state.canTakeControl)
            }
        }
        Divider()
        Button("Add to Computers") { session?.addToComputers() }
            .disabled(!isStreaming || state?.isSaved != false)
        Button("Remove My Access…") { session?.confirmRemoveMyAccess() }
            .disabled(!isStreaming || state?.isPaired != true)
        Button("Save Host Logs…") { session?.saveHostLogs() }
            .disabled(!isStreaming)
        Button("Disconnect") { session?.close() }
            .keyboardShortcut("w", modifiers: appShortcutModifiers)
            .disabled(session == nil)
    }

    private var shownMonitors: Binding<[UInt32]> {
        Binding(
            get: { state?.shownMonitors ?? [] },
            set: { session?.useHostDisplays($0) }
        )
    }

    private var display: Binding<DisplaySettings> {
        Binding(
            get: { state?.display ?? DisplaySettings() },
            set: { session?.setDisplay($0) }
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

    private var sound: Binding<SoundSettings> {
        Binding(
            get: { state?.sound ?? SoundSettings() },
            set: { session?.setSound($0) }
        )
    }

    private var muted: Binding<Bool> {
        Binding(
            get: { state?.sound.isMuted ?? false },
            set: { muted in
                guard let session else { return }
                var sound = session.menuState.sound
                sound.isMuted = muted
                session.setSound(sound)
            }
        )
    }
}
