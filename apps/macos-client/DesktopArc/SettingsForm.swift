// SPDX-License-Identifier: MPL-2.0

import SwiftUI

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
