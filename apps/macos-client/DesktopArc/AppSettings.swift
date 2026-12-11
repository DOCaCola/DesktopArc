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
        case .continuous: "Follow the pointer"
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
        case .scalesWithVideo: "Scale with the video"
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
    /// New sessions start as view only, without input to the host.
    static let startsObserving = "startsObserving"
    /// Frames reach the screen without waiting for the next refresh, which
    /// lowers latency and may tear.
    static let presentsWithoutVerticalSync = "presentsWithoutVerticalSync"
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
            startsObserving: false,
            presentsWithoutVerticalSync: false,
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
        case .space: "In its own Space"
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
                GeneralSettings(updates: updates)
            }
            Tab("Account", systemImage: "person.crop.circle") {
                AccountSettings(account: account)
            }
            Tab("Network", systemImage: "network") {
                NetworkSettings(account: account)
            }
            Tab("Keyboard and Mouse", systemImage: "keyboard") {
                KeyboardAndMouseSettings(computers: computers)
            }
            Tab("Zoom and Panning", systemImage: "plus.magnifyingglass") {
                ZoomSettings()
            }
            Tab("Full Screen", systemImage: "arrow.up.left.and.arrow.down.right") {
                FullScreenSettings()
            }
            Tab("Sound", systemImage: "speaker.wave.2") {
                SoundDeviceSettings()
            }
            Tab("Sync", systemImage: "arrow.triangle.2.circlepath") {
                SyncSettings(sync: sync)
            }
        }
        .formStyle(.grouped)
        .frame(width: 640)
    }
}

private struct GeneralSettings: View {
    let updates: AppUpdates
    @AppStorage(AppSettings.showsNearbyComputers) private var showsNearbyComputers = true
    @AppStorage(AppSettings.sharesUniversalClipboard) private var sharesUniversalClipboard = false
    @AppStorage(AppSettings.startsObserving) private var startsObserving = false
    @AppStorage(AppSettings.presentsWithoutVerticalSync) private var presentsWithoutVerticalSync = false
    @AppStorage(AppSettings.keepsCrashReports) private var keepsCrashReports = false
    @AppStorage(AppSettings.displaysInSeparateWindows) private var displaysInSeparateWindows = false
    @AppStorage(AppSettings.fileReceiveFolder) private var fileReceiveFolder = ""

    var body: some View {
        Form {
            Toggle("Show computers on the local network", isOn: $showsNearbyComputers)
            Section {
                Toggle("Start sessions in observe mode", isOn: $startsObserving)
                Text("In observe mode a session shows the remote computer without sending keys, clicks, or the clipboard. Session > Observe Only switches each session, also with Control-Option-Command-O.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section("Video") {
                Toggle("Show frames without waiting for the display refresh", isOn: $presentsWithoutVerticalSync)
                Text("Lowers latency by up to one refresh interval, mostly in full screen, and the picture may tear. Applies to new sessions.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                Toggle("Show each remote display in its own window", isOn: $displaysInSeparateWindows)
                Text("Applies when a session shows all displays of a remote computer. Session > Full Screen on All Mac Screens then puts each window in full screen on its own screen.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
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
            Section("File Transfer") {
                LabeledContent("Save files from remote computers in") {
                    HStack {
                        Text(fileReceiveFolder.isEmpty ? "Downloads" : (fileReceiveFolder as NSString).abbreviatingWithTildeInPath)
                            .truncationMode(.middle)
                        Button("Choose…", action: chooseFileReceiveFolder)
                        if !fileReceiveFolder.isEmpty {
                            Button("Use Downloads") { fileReceiveFolder = "" }
                        }
                    }
                }
                Text("Applies to new sessions. Names that already exist in the folder get a number, so a transfer never replaces a file. Each computer's settings choose the directions files may cross.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section("Crash Reports") {
                Toggle("Keep crash reports for diagnostic logs", isOn: $keepsCrashReports)
                Text("After a crash, macOS hands DesktopArc a report when it starts again. Help > Save Diagnostic Log adds the latest reports, and they leave this Mac only when you attach that log to a bug report.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section("Updates") {
                if let updater = updates.updater {
                    UpdateSettings(updates: updates, updater: updater)
                } else {
                    Text("This build of DesktopArc does not update itself, because it was built without the address and the key of a signed release feed.")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                }
            }
        }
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
        Button("Check Now") { updates.checkForUpdates() }
            .disabled(!updates.canCheckForUpdates)
        Text("Checks ask the DesktopArc release feed for a newer version and send the app's version with the request. DesktopArc installs only updates that carry the signature of the DesktopArc release key. A downloaded update installs when you quit DesktopArc, and an update you install from the update window waits until the last session ends. Beta versions come before each release, and turning them off keeps an installed beta until the next release.")
            .font(.callout)
            .foregroundStyle(.secondary)
    }
}

private struct KeyboardAndMouseSettings: View {
    let computers: ComputerStore
    @AppStorage(AppSettings.appShortcutsInSessions) private var appShortcutsInSessions = true
    @AppStorage(AppSettings.systemShortcutsInSessions) private var systemShortcutsInSessions = false
    @AppStorage(AppSettings.pinchSensitivity) private var pinchSensitivity = 1.0
    @AppStorage(AppSettings.cursorSize) private var cursorSize = CursorSize.scalesWithVideo
    @AppStorage(AppSettings.showsInputTrail) private var showsInputTrail = false
    @AppStorage(AppSettings.inputTrailColor) private var inputTrailColor = "FF9500"
    @AppStorage(AppSettings.inputTrailWidth) private var inputTrailWidth = 3.0
    @AppStorage(AppSettings.inputTrailMilliseconds) private var inputTrailMilliseconds = 0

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
            Section {
                Picker("Remote cursor size", selection: $cursorSize) {
                    ForEach(CursorSize.allCases, id: \.self) { size in
                        Text(size.title).tag(size)
                    }
                }
                Text("Normal size shows the remote computer's cursor as large as on its own screen, also when the session window shows its screen smaller or larger.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
            Section("Input Trail") {
                Toggle("Draw a trail behind the pointer", isOn: $showsInputTrail)
                Text("The trail shows your movements at once, while the remote computer's cursor follows after the network delay.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                ColorPicker("Color", selection: trailColor, supportsOpacity: false)
                    .disabled(!showsInputTrail)
                Slider(value: $inputTrailWidth, in: 1...8) {
                    Text("Thickness")
                }
                .disabled(!showsInputTrail)
                Picker("Fade after", selection: $inputTrailMilliseconds) {
                    Text("The network delay").tag(0)
                    ForEach([100, 250, 500, 1000], id: \.self) { milliseconds in
                        Text("\(milliseconds) ms").tag(milliseconds)
                    }
                }
                .disabled(!showsInputTrail)
            }
            Section("Shared Keyboard Profiles") {
                if computers.keyboardProfiles.isEmpty {
                    Text("Share as Profile in a computer's settings lets other computers use its keyboard and mouse settings.")
                        .font(.callout)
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
            }
        }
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

    private var trailColor: Binding<Color> {
        Binding(
            get: { Color(nsColor: NSColor(hex: inputTrailColor) ?? .systemOrange) },
            set: { inputTrailColor = NSColor($0).hex }
        )
    }

    private func usage(of profile: SharedKeyboardProfile) -> String {
        let count = computers.computers.count { $0.keyboardProfileID == profile.id }
        return count == 1 ? "1 computer" : "\(count) computers"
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

private struct FullScreenSettings: View {
    @AppStorage(AppSettings.fullScreenMode) private var mode = FullScreenMode.space
    @AppStorage(AppSettings.fullScreenHidesMenuBar) private var hidesMenuBar = false
    @AppStorage(AppSettings.fullScreenShowsName) private var showsName = true

    var body: some View {
        Form {
            Picker("Show sessions in full screen", selection: $mode) {
                ForEach(FullScreenMode.allCases, id: \.self) { mode in
                    Text(mode.title).tag(mode)
                }
            }
            Picker("Menu bar and Dock", selection: $hidesMenuBar) {
                Text("Show when the pointer reaches them").tag(false)
                Text("Keep hidden").tag(true)
            }
            Text("Control-Option-Command-F enters and leaves full screen, also while the menu bar is hidden.")
                .font(.callout)
                .foregroundStyle(.secondary)
            Toggle("Show the computer's name when entering full screen", isOn: $showsName)
        }
    }
}

private struct SoundDeviceSettings: View {
    @AppStorage(AppSettings.soundOutputDevice) private var deviceUID = ""
    @AppStorage(AppSettings.microphoneInputDevice) private var inputUID = ""
    @State private var devices = AudioDevice.outputs()
    @State private var inputs = AudioDevice.inputs()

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
            Picker("Record the microphone from", selection: $inputUID) {
                Text("System Default").tag("")
                ForEach(inputs, id: \.uid) { device in
                    Text(device.name).tag(device.uid)
                }
                if !inputUID.isEmpty, !inputs.contains(where: { $0.uid == inputUID }) {
                    Text("Chosen device, not connected").tag(inputUID)
                }
            }
            Text("While a chosen device is not connected, the system default takes its place until it connects.")
                .font(.callout)
                .foregroundStyle(.secondary)
        }
        .onAppear {
            devices = AudioDevice.outputs()
            inputs = AudioDevice.inputs()
        }
    }
}
private struct SyncSettings: View {
    let sync: ComputerSync
    @AppStorage(AppSettings.syncLocation) private var location = SyncLocation.off.rawValue
    @AppStorage(AppSettings.syncFolder) private var folder = ""

    var body: some View {
        Form {
            Picker("Sync the computer list through", selection: $location) {
                ForEach(SyncLocation.allCases, id: \.self) { location in
                    Text(location.title).tag(location.rawValue)
                }
            }
            if location == SyncLocation.folder.rawValue {
                LabeledContent("Folder") {
                    HStack {
                        Text(folder.isEmpty ? "None" : (folder as NSString).abbreviatingWithTildeInPath)
                            .truncationMode(.middle)
                        Button("Choose…", action: chooseFolder)
                    }
                }
            }
            if let problem = sync.problem {
                Text("The last sync failed: \(problem)")
                    .foregroundStyle(.red)
            } else if let lastSync = sync.lastSync {
                Text("Synced \(lastSync.formatted(date: .omitted, time: .standard)).")
                    .foregroundStyle(.secondary)
            }
            Text("Computers, their settings, tags, and shared keyboard profiles sync to the other Macs that use the same place. Pairings and passwords stay on each Mac, so each Mac signs in once.")
                .font(.callout)
                .foregroundStyle(.secondary)
        }
        .onChange(of: location) { sync.restart() }
        .onChange(of: folder) { sync.restart() }
    }

    private func chooseFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Sync Here"
        if panel.runModal() == .OK, let url = panel.url {
            folder = url.path
        }
    }
}
