// SPDX-License-Identifier: MPL-2.0

import AppKit
import Combine
import Observation
import Sparkle

/// Installs new versions of the app from the signed release feed through
/// Sparkle. A release build names the feed and the public key that checks
/// the signatures of the feed and of each update, and builds without them
/// do not update themselves.
@MainActor
@Observable
final class AppUpdates: NSObject, SPUUpdaterDelegate {
    /// The updater of builds that update themselves.
    @ObservationIgnored private(set) var updater: SPUUpdater?
    /// No check or installation is running, so the user may start a check.
    private(set) var canCheckForUpdates = false
    @ObservationIgnored private let windows: SessionWindows
    @ObservationIgnored private var controller: SPUStandardUpdaterController?
    @ObservationIgnored private var canCheckObservation: AnyCancellable?
    /// Finishes an update that waits for the last session to end.
    @ObservationIgnored private var postponedInstall: (() -> Void)?

    init(windows: SessionWindows) {
        self.windows = windows
        super.init()
        guard Self.isConfigured else { return }
        let controller = SPUStandardUpdaterController(startingUpdater: true, updaterDelegate: self, userDriverDelegate: nil)
        self.controller = controller
        updater = controller.updater
        canCheckObservation = controller.updater.publisher(for: \.canCheckForUpdates).sink { [weak self] canCheck in
            MainActor.assumeIsolated { self?.canCheckForUpdates = canCheck }
        }
    }

    /// The build carries a feed address and a public key, from the build
    /// settings UPDATE_FEED_URL and UPDATE_PUBLIC_KEY.
    private static var isConfigured: Bool {
        let info = Bundle.main.infoDictionary!
        return !(info["SUFeedURL"] as! String).isEmpty && !(info["SUPublicEDKey"] as! String).isEmpty
    }

    func checkForUpdates() {
        updater!.checkForUpdates()
    }

    func allowedChannels(for updater: SPUUpdater) -> Set<String> {
        UserDefaults.standard.bool(forKey: AppSettings.includesBetaUpdates) ? ["beta"] : []
    }

    /// An update the user installs restarts the app, so it waits until no session is open.
    func updater(
        _ updater: SPUUpdater,
        shouldPostponeRelaunchForUpdate item: SUAppcastItem,
        untilInvokingBlock installHandler: @escaping () -> Void
    ) -> Bool {
        guard !windows.sessionComputerIDs.isEmpty else { return false }
        let alert = NSAlert()
        alert.messageText = "DesktopArc \(item.displayVersionString) installs when the last session ends"
        alert.informativeText = "Installing restarts DesktopArc, which would end the open sessions."
        alert.runModal()
        postponedInstall = installHandler
        installWhenSessionsEnd()
        return true
    }

    private func installWhenSessionsEnd() {
        guard windows.sessionComputerIDs.isEmpty else {
            withObservationTracking {
                _ = windows.sessionComputerIDs
            } onChange: { [weak self] in
                Task { @MainActor in self?.installWhenSessionsEnd() }
            }
            return
        }
        postponedInstall!()
        postponedInstall = nil
    }
}
