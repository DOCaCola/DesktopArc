// SPDX-License-Identifier: MPL-2.0
import Foundation

enum ClientError: LocalizedError {
    case Broker(message: String)
    case DeviceKey(message: String)
    case Wake(message: String)

    var errorDescription: String? {
        switch self {
        case let .Broker(message), let .DeviceKey(message), let .Wake(message): message
        }
    }
}

enum BrokerConnectionMode: Sendable {
    case automatic, directOnly, relayOnly

    var native: ArcRouteMode {
        switch self {
        case .automatic: ARC_ROUTE_AUTOMATIC
        case .directOnly: ARC_ROUTE_DIRECT
        case .relayOnly: ARC_ROUTE_RELAY
        }
    }
}

struct BrokerSettings: Sendable {
    let brokerUrl: String
    let proxy: String?
    let keyPath: String
    let deviceName: String
    let connectionMode: BrokerConnectionMode
}

struct AccountInfo: Equatable, Sendable {
    let deviceId: String
    let email: String
    let displayName: String
}

struct EnrollmentCode: Equatable, Sendable {
    let userCode: String
    let verificationUri: String
    let verificationUriComplete: String
    let expiresIn: UInt32
}

protocol EnrollmentDelegate: Sendable {
    func onCode(code: EnrollmentCode)
    func onEnrolled(account: AccountInfo)
    func onFailed(message: String)
}

/// The worker retains the operation while it borrows its callback context.
/// Releasing the UI's enrollment object cancels pending network I/O or polling.
final class BrokerEnrollment: Sendable {
    private final class Operation: @unchecked Sendable {
        let handle: OpaquePointer
        let delegate: any EnrollmentDelegate

        init(_ delegate: any EnrollmentDelegate) throws {
            guard let job = arc_enrollment_create() else { throw ClientError.Broker(message: "Could not start device enrollment") }
            handle = job
            self.delegate = delegate
        }

        deinit { arc_enrollment_destroy(handle) }

        func run(_ settings: BrokerSettings) {
            defer { withExtendedLifetime(self) {} }
            let error = arc_enrollment_run(
                handle, settings.brokerUrl.trimmingCharacters(in: .whitespacesAndNewlines),
                settings.proxy, settings.keyPath, settings.deviceName,
                Unmanaged.passUnretained(self).toOpaque(),
                { context, origin, code, duration in
                    let job = Unmanaged<Operation>.fromOpaque(context!).takeUnretainedValue()
                    let page = String(cString: origin!) + "/device"
                    let value = String(cString: code!)
                    job.delegate.onCode(code: EnrollmentCode(
                        userCode: value, verificationUri: page,
                        verificationUriComplete: page + "?code=" + value, expiresIn: duration))
                }, { context, id, email, name in
                    let job = Unmanaged<Operation>.fromOpaque(context!).takeUnretainedValue()
                    job.delegate.onEnrolled(account: AccountInfo(
                        deviceId: String(cString: id!), email: String(cString: email!),
                        displayName: String(cString: name!)))
                })
            if let error {
                delegate.onFailed(message: String(cString: error))
            }
        }
    }

    private let operation: Operation
    private init(_ operation: Operation) { self.operation = operation }

    static func start(settings: BrokerSettings, delegate: any EnrollmentDelegate) throws -> BrokerEnrollment {
        let operation = try Operation(delegate)
        DispatchQueue(label: "DesktopArc.Enrollment", qos: .userInitiated).async {
            operation.run(settings)
        }
        return BrokerEnrollment(operation)
    }

    deinit { arc_enrollment_cancel(operation.handle) }
}
