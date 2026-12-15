// SPDX-License-Identifier: MPL-2.0

import Sparkle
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
        case .continuous: "With the pointer"
        case .edges: "At the window edges"
        }
    }
}

/// The size of the host cursor in sessions.
enum CursorSize: String, CaseIterable {
    /// The cursor scales with the video, so it keeps its size relative to
    /// the host's screen content.
    case scalesWithVideo
    /// The cursor has the size the host draws it at its own display scale,
    /// in points, whatever the video's scale in the window.
    case normal

    static var current: CursorSize {
        CursorSize(rawValue: UserDefaults.standard.string(forKey: AppSettings.cursorSize)!)!
    }

    var title: String {
        switch self {
        case .scalesWithVideo: "Scale with video"
        case .normal: "Normal size"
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
    /// Raw value of a `CursorSize`.
    static let cursorSize = "cursorSize"
    /// New sessions show the statistics overlay, as the user left it last.
    static let showsStatistics = "showsStatistics"
    /// Items that arrived from another device through Universal Clipboard go to remote computers too.
    static let sharesUniversalClipboard = "sharesUniversalClipboard"
    /// UID of the output device for host sound, empty for the system's default output.
    static let soundOutputDevice = "soundOutputDevice"
    /// UID of the input device for the microphone, empty for the system's default input.
    static let microphoneInputDevice = "microphoneInputDevice"
    /// Raw value of a `FullScreenMode`.
    static let fullScreenMode = "fullScreenMode"
    /// Full screen hides the menu bar and the Dock for as long as it lasts,
    /// instead of showing them when the pointer reaches them.
    static let fullScreenHidesMenuBar = "fullScreenHidesMenuBar"
    /// Entering full screen shows the computer's name for a moment.
    static let fullScreenShowsName = "fullScreenShowsName"
    /// Frames reach the screen without waiting for the next refresh, which
    /// lowers latency and may tear.
    static let presentsWithoutVerticalSync = "presentsWithoutVerticalSync"
    /// New frames wait so that the times between them on the screen follow
    /// the times between their captures on the host.
    static let spacesFramesEvenly = "spacesFramesEvenly"
    /// A short trail follows the pointer over sessions.
    static let showsInputTrail = "showsInputTrail"
    /// Six hexadecimal digits of the trail's color in sRGB.
    static let inputTrailColor = "inputTrailColor"
    /// Width of the trail in points.
    static let inputTrailWidth = "inputTrailWidth"
    /// How long the trail lasts, 0 to follow the round trip to the host.
    static let inputTrailMilliseconds = "inputTrailMilliseconds"
    /// Raw value of a `SyncLocation`.
    static let syncLocation = "syncLocation"
    /// Path of the folder for `SyncLocation.folder`, empty until the user chooses one.
    static let syncFolder = "syncFolder"
    /// Crash reports from macOS are kept for diagnostic logs.
    static let keepsCrashReports = "keepsCrashReports"
    /// A session that streams several host displays shows each after the
    /// first in a window of its own.
    static let displaysInSeparateWindows = "displaysInSeparateWindows"
    /// Path of the folder that receives files from remote computers, empty for the Downloads folder.
    static let fileReceiveFolder = "fileReceiveFolder"
    /// Address of the broker of the account, with an optional #sha256= certificate fingerprint.
    static let brokerURL = "brokerURL"
    /// This Mac enrolled in the broker's account and connects at launch.
    static let isSignedInToAccount = "isSignedInToAccount"
    /// Raw value of an `AccountConnectionMode`.
    static let accountConnectionMode = "accountConnectionMode"
    /// HTTP proxy for the broker and for relays over TCP, empty for the system's proxy.
    static let accountProxy = "accountProxy"
    /// Update checks offer beta versions too.
    static let includesBetaUpdates = "includesBetaUpdates"

    /// The folder that receives files from remote computers.
    static var fileReceiveFolderURL: URL {
        let path = UserDefaults.standard.string(forKey: fileReceiveFolder)!
        return path.isEmpty ? URL.downloadsDirectory : URL(fileURLWithPath: path, isDirectory: true)
    }

    static func registerDefaults() {
        UserDefaults.standard.register(defaults: [
            appShortcutsInSessions: true,
            systemShortcutsInSessions: false,
            panning: PanningMode.continuous.rawValue,
            showsNearbyComputers: true,
            pinchSensitivity: 1.0,
            cursorSize: CursorSize.scalesWithVideo.rawValue,
            sharesUniversalClipboard: false,
            soundOutputDevice: "",
            microphoneInputDevice: "",
            fullScreenMode: FullScreenMode.space.rawValue,
            fullScreenHidesMenuBar: false,
            fullScreenShowsName: true,
            presentsWithoutVerticalSync: false,
            spacesFramesEvenly: false,
            showsInputTrail: false,
            inputTrailColor: "FF9500",
            inputTrailWidth: 3.0,
            inputTrailMilliseconds: 0,
            syncLocation: SyncLocation.off.rawValue,
            syncFolder: "",
            keepsCrashReports: false,
            displaysInSeparateWindows: false,
            fileReceiveFolder: "",
            brokerURL: "",
            isSignedInToAccount: false,
            accountConnectionMode: AccountConnectionMode.automatic.rawValue,
            accountProxy: "",
            includesBetaUpdates: false,
        ])
    }
}

/// Where a session window goes in full screen.
enum FullScreenMode: String, CaseIterable {
    /// The system's full screen, which gives the window a Space of its own.
    case space
    /// The window covers its screen on the current desktop, so switching to
    /// other windows needs no Space change.
    case desktop

    static var current: FullScreenMode {
        FullScreenMode(rawValue: UserDefaults.standard.string(forKey: AppSettings.fullScreenMode)!)!
    }

    var title: String {
        switch self {
        case .space: "In a separate Space"
        case .desktop: "On the current desktop"
        }
    }

    /// How the menu bar and the Dock behave over a session in full screen.
    static var barOptions: NSApplication.PresentationOptions {
        UserDefaults.standard.bool(forKey: AppSettings.fullScreenHidesMenuBar)
            ? [.hideDock, .hideMenuBar]
            : [.autoHideDock, .autoHideMenuBar]
    }
}

struct SettingsView: View {
    let computers: ComputerStore
    let sync: ComputerSync
    let account: AccountModel
    let updates: AppUpdates

    var body: some View {
        TabView {
            Tab("General", systemImage: "gearshape") {
                GeneralSettings(sync: sync)
            }
            Tab("Account", systemImage: "person.crop.circle") {
                AccountSettings(account: account)
            }
            Tab("Viewing", systemImage: "macwindow") {
                ViewingSettings()
            }
            Tab("Keyboard & Mouse", systemImage: "keyboard") {
                KeyboardAndMouseSettings(computers: computers)
            }
            Tab("Sound", systemImage: "speaker.wave.2") {
                SoundDeviceSettings()
            }
            Tab("Advanced", systemImage: "gearshape.2") {
                AdvancedSettings(updates: updates)
            }
        }
    }
}

extension View {
    /// A Settings pane as tall as its content, so the window takes each
    /// tab's height as Settings windows on the Mac do.
    func settingsPane() -> some View {
        formStyle(.grouped)
            .scrollDisabled(true)
            .frame(width: 540)
            .fixedSize()
    }

    /// The footer of a grouped form section, aligned with the section's
    /// leading edge as on the Mac.
    func formFooter() -> some View {
        multilineTextAlignment(.leading)
            .frame(maxWidth: .infinity, alignment: .leading)
    }
}

private struct GeneralSettings: View {
    let sync: ComputerSync
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true
    @AppStorage(AppSettings.sharesUniversalClipboard) private var sharesUniversalClipboard = false
    @AppStorage(AppSettings.fileReceiveFolder) private var fileReceiveFolder = ""
    @AppStorage(AppSettings.syncLocation) private var syncLocation = SyncLocation.off.rawValue
    @AppStorage(AppSettings.syncFolder) private var syncFolder = ""

    var body: some View {
        Form {
            Section {
                Toggle("Show computers on the local network", isOn: $showsNearbyComputers)
                Picker("Save received files to", selection: receiveFolderChoice) {
                    Label("Downloads", systemImage: "arrow.down.circle").tag(FolderChoice.downloads)
                    if !fileReceiveFolder.isEmpty {
                        Label((fileReceiveFolder as NSString).lastPathComponent, systemImage: "folder").tag(FolderChoice.chosen)
                    }
                    Divider()
                    Text("Other…").tag(FolderChoice.other)
                }
            } footer: {
                Text("A received file never replaces a file of the same name.")
                    .formFooter()
            }
            Section {
                Toggle("Include items from Universal Clipboard", isOn: $sharesUniversalClipboard)
                LabeledContent("Paste from other apps") {
                    HStack {
                        Text(pasteAccessTitle)
                        Button("Privacy & Security…") {
                            NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension")!)
                        }
                    }
                }
            } header: {
                Text("Clipboard")
            } footer: {
                Text(pasteAccessExplanation)
                    .formFooter()
            }
            Section {
                Picker("Sync computers using", selection: $syncLocation) {
                    ForEach(SyncLocation.allCases, id: \.self) { location in
                        Text(location.title).tag(location.rawValue)
                    }
                }
                if syncLocation == SyncLocation.folder.rawValue {
                    LabeledContent("Folder") {
                        HStack {
                            Text(syncFolder.isEmpty ? "None" : (syncFolder as NSString).abbreviatingWithTildeInPath)
                                .truncationMode(.middle)
                            Button("Choose…", action: chooseSyncFolder)
                        }
                    }
                }
            } header: {
                Text("Sync")
            } footer: {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Computers, their settings, and keyboard profiles sync to your other Macs. Passwords and pairings stay on this Mac.")
                    if let problem = sync.problem {
                        Text("The last sync failed: \(problem)")
                            .foregroundStyle(.red)
                    } else if let lastSync = sync.lastSync {
                        Text("Last synced at \(lastSync.formatted(date: .omitted, time: .shortened)).")
                    }
                }
                    .formFooter()
            }
        }
        .settingsPane()
        .onChange(of: syncLocation) { sync.restart() }
        .onChange(of: syncFolder) { sync.restart() }
    }

    private enum FolderChoice: Hashable {
        case downloads
        case chosen
        case other
    }

    /// Other… opens a folder panel, and the menu keeps showing the folder in use.
    private var receiveFolderChoice: Binding<FolderChoice> {
        Binding(
            get: { fileReceiveFolder.isEmpty ? .downloads : .chosen },
            set: { choice in
                switch choice {
                case .downloads: fileReceiveFolder = ""
                case .chosen: break
                case .other: Task { chooseFileReceiveFolder() }
                }
            }
        )
    }

    private func chooseFileReceiveFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Choose"
        panel.message = "Choose the folder for files from remote computers."
        guard panel.runModal() == .OK, let url = panel.url else { return }
        fileReceiveFolder = url.path(percentEncoded: false)
    }

    private func chooseSyncFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Sync Here"
        if panel.runModal() == .OK, let url = panel.url {
            syncFolder = url.path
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
            "What you copy on this Mac reaches remote computers right away."
        case .onPaste:
            "DesktopArc reads what you copied on this Mac when you paste on a remote computer, and macOS may ask for permission."
        case .denied:
            "What you copy on this Mac stays on this Mac. What you copy on remote computers still reaches it."
        }
    }
}

private struct ViewingSettings: View {
    @AppStorage(AppSettings.fullScreenMode) private var fullScreenMode = FullScreenMode.space
    @AppStorage(AppSettings.fullScreenHidesMenuBar) private var hidesMenuBar = false
    @AppStorage(AppSettings.fullScreenShowsName) private var showsName = true
    @AppStorage(AppSettings.panning) private var panning = PanningMode.continuous
    @AppStorage(AppSettings.displaysInSeparateWindows) private var displaysInSeparateWindows = false
    @AppStorage(AppSettings.showsInputTrail) private var showsInputTrail = false
    @AppStorage(AppSettings.inputTrailColor) private var inputTrailColor = "FF9500"
    @AppStorage(AppSettings.inputTrailWidth) private var inputTrailWidth = 3.0
    @AppStorage(AppSettings.inputTrailMilliseconds) private var inputTrailMilliseconds = 0

    var body: some View {
        Form {
            Section {
                Picker("Full screen", selection: $fullScreenMode) {
                    ForEach(FullScreenMode.allCases, id: \.self) { mode in
                        Text(mode.title).tag(mode)
                    }
                }
                Picker("Menu bar and Dock", selection: $hidesMenuBar) {
                    Text("Show when pointer reaches them").tag(false)
                    Text("Always hide").tag(true)
                }
                Toggle("Show computer name when entering full screen", isOn: $showsName)
            } footer: {
                Text("Press Control-Option-Command-F to enter or leave full screen.")
                    .formFooter()
            }
            Section("Windows") {
                Picker("Pan zoomed sessions", selection: $panning) {
                    ForEach(PanningMode.allCases, id: \.self) { mode in
                        Text(mode.title).tag(mode)
                    }
                }
                Toggle("Show each remote display in its own window", isOn: $displaysInSeparateWindows)
            }
            Section {
                Toggle("Show a trail behind the pointer", isOn: $showsInputTrail)
                ColorPicker("Color", selection: trailColor, supportsOpacity: false)
                    .disabled(!showsInputTrail)
                Slider(value: $inputTrailWidth, in: 1...8) {
                    Text("Thickness")
                }
                .disabled(!showsInputTrail)
                Picker("Fade after", selection: $inputTrailMilliseconds) {
                    Text("Network delay").tag(0)
                    ForEach([100, 250, 500, 1000], id: \.self) { milliseconds in
                        Text("\(milliseconds) ms").tag(milliseconds)
                    }
                }
                .disabled(!showsInputTrail)
            } header: {
                Text("Pointer Trail")
            } footer: {
                Text("The trail follows your movements at once, while the remote cursor follows after the network delay.")
                    .formFooter()
            }
        }
        .settingsPane()
    }

    private var trailColor: Binding<Color> {
        Binding(
            get: { Color(nsColor: NSColor(hex: inputTrailColor) ?? .systemOrange) },
            set: { inputTrailColor = NSColor($0).hex }
        )
    }
}

private struct KeyboardAndMouseSettings: View {
    let computers: ComputerStore
    @AppStorage(AppSettings.appShortcutsInSessions) private var appShortcutsInSessions = true
    @AppStorage(AppSettings.systemShortcutsInSessions) private var systemShortcutsInSessions = false
    @AppStorage(AppSettings.pinchSensitivity) private var pinchSensitivity = 1.0
    @AppStorage(AppSettings.cursorSize) private var cursorSize = CursorSize.scalesWithVideo

    var body: some View {
        Form {
            Section {
                Toggle("Use DesktopArc shortcuts during sessions", isOn: $appShortcutsInSessions)
                Toggle("Send system shortcuts to the remote computer", isOn: $systemShortcutsInSessions)
                    .onChange(of: systemShortcutsInSessions) { _, sends in
                        if sends {
                            SystemShortcutTap.requestPermission()
                        }
                    }
            } header: {
                Text("Shortcuts")
            } footer: {
                Text("DesktopArc shortcuts use Control-Option-Command, and all other keys go to the remote computer. Sending system shortcuts such as Command-Tab needs Accessibility permission.")
                    .formFooter()
            }
            Section("Pointer") {
                Picker("Remote cursor size", selection: $cursorSize) {
                    ForEach(CursorSize.allCases, id: \.self) { size in
                        Text(size.title).tag(size)
                    }
                }
                Slider(value: $pinchSensitivity, in: 0.5...2) {
                    Text("Pinch to zoom")
                } minimumValueLabel: {
                    Text("Slow")
                } maximumValueLabel: {
                    Text("Fast")
                }
            }
            Section {
                if computers.keyboardProfiles.isEmpty {
                    Text("No Keyboard Profiles")
                        .foregroundStyle(.secondary)
                }
                ForEach(computers.keyboardProfiles) { profile in
                    HStack {
                        TextField("Name", text: name(of: profile))
                            .labelsHidden()
                        Text(usage(of: profile))
                            .foregroundStyle(.secondary)
                        Button("Delete", systemImage: "minus.circle") { computers.removeKeyboardProfile(profile) }
                            .labelStyle(.iconOnly)
                            .buttonStyle(.borderless)
                            .help("Computers that use the profile keep its settings as their own")
                    }
                }
            } header: {
                Text("Keyboard Profiles")
            } footer: {
                Text("Share a computer's keyboard and mouse settings as a profile in its settings, so other computers can use them.")
                    .formFooter()
            }
        }
        .settingsPane()
    }

    private func name(of profile: SharedKeyboardProfile) -> Binding<String> {
        Binding(
            get: { profile.name },
            set: { name in
                var renamed = profile
                renamed.name = name
                computers.saveKeyboardProfile(renamed)
            }
        )
    }

    private func usage(of profile: SharedKeyboardProfile) -> String {
        let count = computers.computers.count { $0.keyboardProfileID == profile.id }
        return count == 1 ? "1 computer" : "\(count) computers"
    }
}

private struct SoundDeviceSettings: View {
    @AppStorage(AppSettings.soundOutputDevice) private var deviceUID = ""
    @AppStorage(AppSettings.microphoneInputDevice) private var inputUID = ""
    @State private var devices = AudioDevice.outputs()
    @State private var inputs = AudioDevice.inputs()

    var body: some View {
        Form {
            Section {
                Picker("Play remote sound on", selection: $deviceUID) {
                    Text("System Default").tag("")
                    ForEach(devices, id: \.uid) { device in
                        Text(device.name).tag(device.uid)
                    }
                    if !deviceUID.isEmpty, !devices.contains(where: { $0.uid == deviceUID }) {
                        Text("Chosen device, not connected").tag(deviceUID)
                    }
                }
                Picker("Microphone", selection: $inputUID) {
                    Text("System Default").tag("")
                    ForEach(inputs, id: \.uid) { device in
                        Text(device.name).tag(device.uid)
                    }
                    if !inputUID.isEmpty, !inputs.contains(where: { $0.uid == inputUID }) {
                        Text("Chosen device, not connected").tag(inputUID)
                    }
                }
            } footer: {
                Text("A chosen device that is not connected is replaced by the system default until it connects.")
                    .formFooter()
            }
        }
        .settingsPane()
        .onAppear {
            devices = AudioDevice.outputs()
            inputs = AudioDevice.inputs()
        }
    }
}

private struct AdvancedSettings: View {
    let updates: AppUpdates
    @AppStorage(AppSettings.presentsWithoutVerticalSync) private var presentsWithoutVerticalSync = false
    @AppStorage(AppSettings.spacesFramesEvenly) private var spacesFramesEvenly = false
    @AppStorage(AppSettings.keepsCrashReports) private var keepsCrashReports = false

    var body: some View {
        Form {
            Section {
                Toggle("Show frames without waiting for the display", isOn: $presentsWithoutVerticalSync)
                Toggle("Space frames evenly", isOn: $spacesFramesEvenly)
            } header: {
                Text("Video")
            } footer: {
                Text("Showing frames without waiting lowers latency by up to one refresh of the display, and the picture may tear. Even spacing shows each frame for as long as the remote computer did, which smooths motion and adds up to 16 ms of latency. Both apply to new sessions.")
                    .formFooter()
            }
            Section {
                if let updater = updates.updater {
                    UpdateSettings(updates: updates, updater: updater)
                } else {
                    Text("This build of DesktopArc does not update itself.")
                        .foregroundStyle(.secondary)
                }
            } header: {
                Text("Updates")
            } footer: {
                Text("DesktopArc installs only updates signed with the DesktopArc release key.")
                    .formFooter()
            }
            Section {
                Toggle("Keep crash reports for diagnostic logs", isOn: $keepsCrashReports)
            } header: {
                Text("Diagnostics")
            } footer: {
                Text("Help > Save Diagnostic Log adds the latest reports. They leave this Mac only in a log you send.")
                    .formFooter()
            }
        }
        .settingsPane()
    }
}

/// The updater keeps the settings for automatic checks and installations in
/// the user defaults itself.
private struct UpdateSettings: View {
    let updates: AppUpdates
    let updater: SPUUpdater
    @State private var checksAutomatically: Bool
    @State private var installsAutomatically: Bool
    @AppStorage(AppSettings.includesBetaUpdates) private var includesBetaUpdates = false

    init(updates: AppUpdates, updater: SPUUpdater) {
        self.updates = updates
        self.updater = updater
        _checksAutomatically = State(initialValue: updater.automaticallyChecksForUpdates)
        _installsAutomatically = State(initialValue: updater.automaticallyDownloadsUpdates)
    }

    var body: some View {
        Toggle("Check for updates automatically", isOn: $checksAutomatically)
            .onChange(of: checksAutomatically) { updater.automaticallyChecksForUpdates = checksAutomatically }
        Toggle("Download and install updates automatically", isOn: $installsAutomatically)
            .onChange(of: installsAutomatically) { updater.automaticallyDownloadsUpdates = installsAutomatically }
            .disabled(!checksAutomatically)
        Toggle("Include beta versions", isOn: $includesBetaUpdates)
        LabeledContent("Version \(Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "")") {
            Button("Check Now") { updates.checkForUpdates() }
                .disabled(!updates.canCheckForUpdates)
        }
    }
}
