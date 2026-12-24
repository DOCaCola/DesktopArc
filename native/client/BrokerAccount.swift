// SPDX-License-Identifier: MPL-2.0
import Foundation

enum AccountStatus: Equatable, Sendable {
    case connecting
    case connected(account: AccountInfo)
    case removed
}

enum HostPlatform: Hashable, Sendable { case mac, windows }

struct AccountHost: Equatable, Sendable {
    let deviceId: String
    let name: String
    let platform: HostPlatform?
    let fingerprint: String
    let fingerprintDisplay: String
    let shortId: String
    let online: Bool
    let lastSeen: UInt64?
    let users: [String]
    let userCount: UInt32

    fileprivate init(_ value: ArcAccountHost) {
        deviceId = String(cString: value.device_id)
        name = String(cString: value.name)
        platform = switch String(cString: value.platform) {
        case "macos": .mac
        case "windows": .windows
        default: nil
        }
        fingerprint = String(cString: value.fingerprint)
        fingerprintDisplay = String(cString: value.fingerprint_display)
        shortId = String(cString: value.short_id)
        online = value.online
        lastSeen = value.has_last_seen ? value.last_seen : nil
        users = UnsafeBufferPointer(start: value.users, count: value.names_count).map { String(cString: $0!) }
        userCount = value.user_count
    }
}

protocol AccountDelegate: Sendable {
    func onStatus(status: AccountStatus)
    func onHosts(hosts: [AccountHost])
    func onFailed(message: String)
}

/// A single authenticated connection carries the directory and all streams
/// for this identity. A running StreamSession retains its account.
final class BrokerAccount: Sendable {
    private final class Events: Sendable {
        let delegate: any AccountDelegate
        init(_ delegate: any AccountDelegate) { self.delegate = delegate }
    }

    private final class Owner: @unchecked Sendable {
        let handle: OpaquePointer
        let events: Events
        init(_ settings: BrokerSettings, _ delegate: any AccountDelegate) throws {
            let context = Events(delegate)
            events = context
            var error = [CChar](repeating: 0, count: 512)
            let result = error.withUnsafeMutableBufferPointer { buffer in
                arc_account_connect(
                    settings.brokerUrl.trimmingCharacters(in: .whitespacesAndNewlines),
                    settings.proxy, settings.keyPath, settings.deviceName, settings.connectionMode.native,
                    Unmanaged.passUnretained(context).toOpaque(),
                    { raw, phase, id, email, name, message in
                        let events = Unmanaged<Events>.fromOpaque(raw!).takeUnretainedValue()
                        let status: AccountStatus
                        switch phase {
                        case ARC_ACCOUNT_CONNECTING: status = .connecting
                        case ARC_ACCOUNT_CONNECTED:
                            status = .connected(account: AccountInfo(
                                deviceId: String(cString: id!), email: String(cString: email!),
                                displayName: String(cString: name!)))
                        case ARC_ACCOUNT_REMOVED: status = .removed
                        case ARC_ACCOUNT_FAILED:
                            events.delegate.onFailed(message: String(cString: message!))
                            return
                        default: preconditionFailure("Unknown account status")
                        }
                        events.delegate.onStatus(status: status)
                    }, { raw, hosts, count in
                        let events = Unmanaged<Events>.fromOpaque(raw!).takeUnretainedValue()
                        let snapshot = UnsafeBufferPointer(start: hosts, count: count).map(AccountHost.init)
                        events.delegate.onHosts(hosts: snapshot)
                    }, buffer.baseAddress, buffer.count)
            }
            guard let result else {
                throw ClientError.Broker(message: error.withUnsafeBufferPointer { String(cString: $0.baseAddress!) })
            }
            handle = result
        }
    }

    private let owner: Owner
    var handle: OpaquePointer { owner.handle }

    private init(_ owner: Owner) { self.owner = owner }

    static func connect(settings: BrokerSettings, delegate: any AccountDelegate) throws -> BrokerAccount {
        BrokerAccount(try Owner(settings, delegate))
    }

    deinit {
        // Joining the account thread is blocking. The callback context remains
        // alive until the join completes, including release from a callback.
        DispatchQueue.global(qos: .utility).async { [owner] in
            withExtendedLifetime(owner) { arc_account_destroy(owner.handle) }
        }
    }

    func setNetwork(connectionMode: BrokerConnectionMode, proxy: String?) {
        if !arc_account_set_network(handle, connectionMode.native, proxy) {
            owner.events.delegate.onFailed(message: "Could not apply broker network settings")
        }
    }

    func signOut() {
        if !arc_account_sign_out(handle) {
            owner.events.delegate.onFailed(message: "Could not request broker sign-out")
        }
    }
}
