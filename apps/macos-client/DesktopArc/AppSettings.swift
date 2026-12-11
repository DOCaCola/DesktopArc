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
    /// Items that arrived from another device through Universal Clipboard go to remote computers too.
    static let sharesUniversalClipboard = "sharesUniversalClipboard"
    /// UID of the output device for host sound, empty for the system's default output.
    static let soundOutputDevice = "soundOutputDevice"

    static func registerDefaults() {
        UserDefaults.standard.register(defaults: [
            appShortcutsInSessions: true,
            systemShortcutsInSessions: false,
            panning: PanningMode.continuous.rawValue,
            showsNearbyComputers: true,
            pinchSensitivity: 1.0,
            sharesUniversalClipboard: false,
            soundOutputDevice: "",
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
            Tab("Sound", systemImage: "speaker.wave.2") {
                SoundDeviceSettings()
            }
        }
        .formStyle(.grouped)
        .frame(width: 500)
    }
}

private struct GeneralSettings: View {
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true
    @AppStorage(AppSettings.sharesUniversalClipboard) private var sharesUniversalClipboard = false

    var body: some View {
        Form {
            Toggle("Show computers on the local network", isOn: $showsNearbyComputers)
            Section("Clipboard") {
                Toggle("Share items from other devices that arrive through Universal Clipboard", isOn: $sharesUniversalClipboard)
                LabeledContent("Paste from Other Apps", value: pasteAccessTitle)
                Text(pasteAccessExplanation)
                    .font(.callout)
                    .foregroundStyle(.secondary)
                Button("Open Privacy & Security…") {
                    NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension")!)
                }
            }
        }
    }

    private var pasteAccessTitle: String {
        switch PasteboardAccess.current {
        case .allowed: "Allowed"
        case .onPaste: "Ask"
        case .denied: "Denied"
        }
    }

    private var pasteAccessExplanation: String {
        switch PasteboardAccess.current {
        case .allowed:
            "Copies on the Mac reach remote computers right away."
        case .onPaste:
            "DesktopArc reads a copy from the Mac only when you paste it on the remote computer, and macOS may ask for permission then."
        case .denied:
            "Copies on the Mac stay on the Mac. Copies on remote computers still reach the Mac."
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

private struct SoundDeviceSettings: View {
    @AppStorage(AppSettings.soundOutputDevice) private var deviceUID = ""
    @State private var devices = OutputDevice.all()

    var body: some View {
        Form {
            Picker("Play sound from remote computers on", selection: $deviceUID) {
                Text("System Default").tag("")
                ForEach(devices, id: \.uid) { device in
                    Text(device.name).tag(device.uid)
                }
                if !deviceUID.isEmpty, !devices.contains(where: { $0.uid == deviceUID }) {
                    Text("Chosen device, not connected").tag(deviceUID)
                }
            }
            Text("Applies to new sessions. While the chosen device is not connected, sound plays on the system default.")
                .font(.callout)
                .foregroundStyle(.secondary)
        }
        .onAppear { devices = OutputDevice.all() }
    }
}
