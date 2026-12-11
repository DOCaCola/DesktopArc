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
        DisplaySettingsPickers(settings: display, hostKeepsDisplays: state?.virtualDisplayOffer?.keepsAfterDisconnect == true)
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
        Picker(state?.hostChoosesCodec == true ? "Codec Chosen by the Host" : "Codec for Next Connection", selection: codec) {
            ForEach(CodecSetting.allCases, id: \.self) { codec in
                Text(codec.title).tag(codec)
                    .disabled(!codec.isAvailable)
            }
        }
        .disabled(session == nil || state?.hostChoosesCodec == true)
        Picker("Color for Next Connection", selection: colorFormat) {
            ForEach(ColorFormatSetting.allCases, id: \.self) { format in
                Text(format.title).tag(format)
                    .disabled(!format.isAvailable)
            }
        }
        .disabled(session == nil)
        Divider()
        Menu("Clipboard") {
            ClipboardSettingsPickers(settings: clipboard)
            Divider()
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
        FileTransferSettingsPickers(settings: fileTransfer)
            .disabled(session == nil)
        Divider()
        Menu("Sound") {
            SoundSettingsPickers(settings: sound, hostOutputs: state?.hostAudioEndpoints)
            Divider()
            Toggle("Microphone Echo Cancellation", isOn: Binding(
                get: { state?.sound.cancelsEcho ?? true },
                set: { cancelsEcho in
                    guard let session else { return }
                    var sound = session.menuState.sound
                    sound.cancelsEcho = cancelsEcho
                    session.setSound(sound)
                }
            ))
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
        Toggle("Capture Mouse", isOn: Binding(
            get: { state?.capturesMouse ?? false },
            set: { session?.videoView.setCapturesMouse($0) }
        ))
        .keyboardShortcut("g", modifiers: appShortcutModifiers)
        .disabled(!isStreaming || state?.ownsInput != true)
        Toggle("Capture Mouse When Games Ask", isOn: capturesMouseAutomatically)
            .disabled(state?.keyboard == nil)
        Toggle("Send Pen as Mouse", isOn: sendsPenAsMouse)
            .disabled(state?.keyboard == nil || state?.hostTakesPen != true)
        Toggle("Send Game Controllers", isOn: sendsGameControllers)
            .disabled(state?.keyboard == nil || state?.hostTakesGameControllers != true)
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

    private var capturesMouseAutomatically: Binding<Bool> {
        Binding(
            get: { state?.keyboard?.capturesMouseAutomatically ?? false },
            set: { captures in
                guard let session, var keyboard = session.menuState.keyboard else { return }
                keyboard.capturesMouseAutomatically = captures
                session.setKeyboard(keyboard)
            }
        )
    }

    private var sendsPenAsMouse: Binding<Bool> {
        Binding(
            get: { state?.keyboard?.sendsPenAsMouse ?? false },
            set: { sendsPenAsMouse in
                guard let session, var keyboard = session.menuState.keyboard else { return }
                keyboard.sendsPenAsMouse = sendsPenAsMouse
                session.setKeyboard(keyboard)
            }
        )
    }

    private var sendsGameControllers: Binding<Bool> {
        Binding(
            get: { state?.keyboard?.sendsGameControllers ?? true },
            set: { sendsGameControllers in
                guard let session, var keyboard = session.menuState.keyboard else { return }
                keyboard.sendsGameControllers = sendsGameControllers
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

    private var codec: Binding<CodecSetting> {
        Binding(
            get: { state?.stream.codec ?? .automatic },
            set: { codec in
                guard let session else { return }
                var stream = session.menuState.stream
                stream.codec = codec
                session.setStream(stream)
            }
        )
    }

    private var colorFormat: Binding<ColorFormatSetting> {
        Binding(
            get: { state?.stream.colorFormat ?? .yuv420 },
            set: { format in
                guard let session else { return }
                var stream = session.menuState.stream
                stream.colorFormat = format
                session.setStream(stream)
            }
        )
    }

    private var clipboard: Binding<ClipboardSettings> {
        Binding(
            get: { state?.clipboard ?? ClipboardSettings() },
            set: { session?.setClipboard($0) }
        )
    }

    private var fileTransfer: Binding<FileTransferSettings> {
        Binding(
            get: { state?.fileTransfer ?? FileTransferSettings() },
            set: { session?.setFileTransfer($0) }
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
