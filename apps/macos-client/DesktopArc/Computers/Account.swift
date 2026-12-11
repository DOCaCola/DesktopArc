// SPDX-License-Identifier: MPL-2.0

import Foundation
import Observation
import os

/// The candidates of sessions through the account, Settings > Network.
enum AccountConnectionMode: String, CaseIterable {
    /// Direct paths where they work, and a relay where they do not.
    case automatic
    /// Only direct paths, so the session fails where a relay is needed.
    case direct
    /// Only the broker's relays, which hides this Mac's addresses from the host.
    case relay

    static var current: AccountConnectionMode {
        AccountConnectionMode(rawValue: UserDefaults.standard.string(forKey: AppSettings.accountConnectionMode)!)!
    }

    var title: String {
        switch self {
        case .automatic: "Automatic"
        case .direct: "Direct only"
        case .relay: "Relay only"
        }
    }

    var core: BrokerConnectionMode {
        switch self {
        case .automatic: .automatic
        case .direct: .directOnly
        case .relay: .relayOnly
        }
    }
}

/// The key that identifies this Mac to hosts and to the broker.
enum DeviceIdentity {
    static func keyPath() throws -> String {
        let directory = try FileManager.default
            .url(for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
            .appending(path: "DesktopArc", directoryHint: .isDirectory)
        return directory.appending(path: "client-device-key").path(percentEncoded: false)
    }
}

/// This Mac's account on a DesktopArc broker, which lists the account's
/// hosts with their presence and reaches them across networks.
@MainActor
@Observable
final class AccountModel {
    enum Status: Equatable {
        case signedOut
        /// Waits for the user to approve this Mac with the code, which is
        /// nil until the broker sent it.
        case enrolling(EnrollmentCode?)
        case connecting
        case connected(AccountInfo)
        /// Waits for the broker to confirm that it removed this Mac.
        case signingOut
    }

    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "Account")
    /// Time the broker has to confirm a sign-out.
    private static let signOutTimeout = Duration.seconds(10)

    private(set) var status = Status.signedOut
    /// The account's hosts, sorted by name.
    private(set) var hosts: [AccountHost] = []
    /// Why the last sign-in, connection, or sign-out failed, nil after a success.
    private(set) var problem: String?
    /// The proxy that this Mac's network settings choose for the broker,
    /// nil for a direct connection.
    private(set) var systemProxy: String?
    /// The link that sessions through the account use, nil while signed out.
    @ObservationIgnored private(set) var account: BrokerAccount?
    @ObservationIgnored private var enrollment: BrokerEnrollment?
    /// Receives the events of the running enrollment or link. Events still
    /// on their way from a released one carry another receiver and are dropped.
    @ObservationIgnored private var events: AccountEvents?
    @ObservationIgnored private var pendingSignOut: Task<Void, Never>?
    /// Counts proxy lookups, so only the latest one sets `systemProxy`.
    @ObservationIgnored private var proxyLookups = 0

    /// Looks up the system's proxy, follows its changes, and connects to the
    /// account this Mac signed in to before.
    func start() {
        SystemProxy.watchChanges { [weak self] in
            Task {
                await self?.lookUpSystemProxy()
                self?.applyNetworkSettings()
            }
        }
        Task {
            await lookUpSystemProxy()
            if UserDefaults.standard.bool(forKey: AppSettings.isSignedInToAccount) {
                connect()
            }
        }
    }

    /// Asks the broker for a code that the user approves in a browser, after
    /// looking up the system's proxy for the broker address in Settings.
    func signIn() {
        problem = nil
        status = .enrolling(nil)
        Task {
            await lookUpSystemProxy()
            // The user may have cancelled, or signed in again, meanwhile.
            guard status == .enrolling(nil), enrollment == nil else { return }
            let events = AccountEvents(model: self)
            do {
                enrollment = try BrokerEnrollment.start(settings: settings(), delegate: events)
            } catch {
                status = .signedOut
                problem = Self.message(of: error)
                return
            }
            self.events = events
        }
    }

    func cancelSignIn() {
        enrollment = nil
        events = nil
        status = .signedOut
    }

    /// Removes this Mac from the account. The broker confirms by closing the
    /// link, and without a confirmation the Mac forgets the account after a
    /// while and the user removes it on the broker's website.
    func signOut() {
        guard let account else { return }
        account.signOut()
        status = .signingOut
        pendingSignOut = Task { [weak self] in
            do {
                try await Task.sleep(for: Self.signOutTimeout)
            } catch {
                return
            }
            self?.forget(problem: "The broker did not confirm the sign-out. Remove this Mac from the account on the broker's website.")
        }
    }

    /// Applies the Settings > Network choices to the account's link.
    func applyNetworkSettings() {
        account?.setNetwork(connectionMode: AccountConnectionMode.current.core, proxy: proxy)
    }

    /// The account's host with the key of a computer, by the fingerprint
    /// pinned at a sign-in or by the short ID from the local network.
    func host(matching computer: Computer) -> AccountHost? {
        hosts.first { $0.fingerprint == computer.pinnedFingerprint || $0.shortId == computer.hostID }
    }

    /// The proxy from Settings > Network, or else the system's proxy for the broker.
    private var proxy: String? {
        let typed = UserDefaults.standard.string(forKey: AppSettings.accountProxy)!.trimmingCharacters(in: .whitespaces)
        return typed.isEmpty ? systemProxy : typed
    }

    /// Asks the network settings which proxy reaches the broker address in
    /// Settings. The relays' TCP connections take the same proxy.
    private func lookUpSystemProxy() async {
        proxyLookups += 1
        let lookup = proxyLookups
        let proxy = if let url = URL(string: UserDefaults.standard.string(forKey: AppSettings.brokerURL)!) {
            await SystemProxy.resolve(for: url)
        } else {
            nil as String?
        }
        if lookup == proxyLookups {
            systemProxy = proxy
        }
    }

    private func settings() throws -> BrokerSettings {
        BrokerSettings(
            brokerUrl: UserDefaults.standard.string(forKey: AppSettings.brokerURL)!,
            proxy: proxy,
            keyPath: try DeviceIdentity.keyPath(),
            deviceName: Host.current().localizedName ?? "Mac",
            connectionMode: AccountConnectionMode.current.core
        )
    }

    private func connect() {
        let events = AccountEvents(model: self)
        do {
            account = try BrokerAccount.connect(settings: settings(), delegate: events)
        } catch {
            problem = Self.message(of: error)
            return
        }
        self.events = events
        status = .connecting
    }

    /// Signs out locally and lets go of the link.
    private func forget(problem: String?) {
        pendingSignOut?.cancel()
        pendingSignOut = nil
        account = nil
        events = nil
        hosts = []
        status = .signedOut
        self.problem = problem
        UserDefaults.standard.set(false, forKey: AppSettings.isSignedInToAccount)
    }

    private static func message(of error: Error) -> String {
        switch error {
        case ClientError.Broker(let message), ClientError.DeviceKey(let message), ClientError.Wake(let message): message
        default: error.localizedDescription
        }
    }

    fileprivate func received(code: EnrollmentCode, from sender: AccountEvents) {
        guard sender === events else { return }
        status = .enrolling(code)
    }

    fileprivate func enrolled(_ info: AccountInfo, from sender: AccountEvents) {
        guard sender === events else { return }
        Self.logger.notice("Enrolled in the account as device \(info.deviceId, privacy: .public)")
        enrollment = nil
        UserDefaults.standard.set(true, forKey: AppSettings.isSignedInToAccount)
        connect()
    }

    fileprivate func enrollmentFailed(_ message: String, from sender: AccountEvents) {
        guard sender === events else { return }
        enrollment = nil
        events = nil
        status = .signedOut
        problem = message
    }

    fileprivate func changed(_ change: AccountStatus, from sender: AccountEvents) {
        guard sender === events else { return }
        switch change {
        case .connecting:
            if status != .signingOut {
                status = .connecting
            }
        case .connected(let info):
            if status != .signingOut {
                status = .connected(info)
                problem = nil
            }
        case .removed:
            let wasSigningOut = status == .signingOut
            Self.logger.notice("The broker removed this Mac from the account")
            forget(problem: wasSigningOut ? nil : "This Mac was removed from the account. Sign in again to add it.")
        }
    }

    fileprivate func changed(_ hosts: [AccountHost], from sender: AccountEvents) {
        guard sender === events else { return }
        self.hosts = hosts.sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }
}

extension AccountHost {
    /// A computer for a session or for the computer list, which connects
    /// through the account until the user gives it an address.
    var computer: Computer {
        var computer = Computer(name: name, address: "", port: HostAddress.defaultPort)
        computer.pinnedFingerprint = fingerprint
        computer.hostID = shortId
        computer.platform = platform.map(Platform.init)
        return computer
    }
}

/// Hands the core's account and enrollment events from its threads to the main thread.
private final class AccountEvents: AccountDelegate, EnrollmentDelegate {
    private weak let model: AccountModel?

    init(model: AccountModel) {
        self.model = model
    }

    func onStatus(status: AccountStatus) {
        deliver { $0.changed(status, from: self) }
    }

    func onHosts(hosts: [AccountHost]) {
        deliver { $0.changed(hosts, from: self) }
    }

    func onCode(code: EnrollmentCode) {
        deliver { $0.received(code: code, from: self) }
    }

    func onEnrolled(account: AccountInfo) {
        deliver { $0.enrolled(account, from: self) }
    }

    func onFailed(message: String) {
        deliver { $0.enrollmentFailed(message, from: self) }
    }

    private func deliver(_ action: @escaping @MainActor (AccountModel) -> Void) {
        DispatchQueue.main.async { [model] in
            MainActor.assumeIsolated {
                if let model {
                    action(model)
                }
            }
        }
    }
}
