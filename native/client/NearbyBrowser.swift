// SPDX-License-Identifier: MPL-2.0
import Foundation

func protocolMajor() -> UInt32 { arc_protocol_major() }

func wakeHost(macAddresses: [String]) throws {
    guard !macAddresses.contains(where: { $0.utf8.contains(0) }) else {
        throw ClientError.Wake(message: "Invalid hardware address")
    }
    let strings = macAddresses.map { $0 as NSString }
    var error = [CChar](repeating: 0, count: 512)
    let sent = withExtendedLifetime(strings) {
        let pointers = strings.map { $0.utf8String }
        return error.withUnsafeMutableBufferPointer { buffer in
            arc_wake_host(pointers, pointers.count, buffer.baseAddress, buffer.count)
        }
    }
    if !sent {
        throw ClientError.Wake(message: error.withUnsafeBufferPointer { String(cString: $0.baseAddress!) })
    }
}

struct NearbyHostInfo: Equatable, Hashable, Sendable {
    let name: String
    let id: String?
    let platform: HostPlatform?
    let protocolVersion: UInt32?
    let hostName: String
    let port: UInt16
    let addresses: [String]
    let macAddresses: [String]

    fileprivate init(_ value: ArcNearbyHost) {
        name = String(cString: value.name)
        id = value.id.map { String(cString: $0) }
        platform = switch value.platform {
        case ARC_NEARBY_WINDOWS: .windows
        case ARC_NEARBY_MAC: .mac
        default: nil
        }
        protocolVersion = value.has_version ? value.version : nil
        hostName = String(cString: value.hostname)
        port = value.port
        addresses = UnsafeBufferPointer(start: value.addresses, count: value.address_count).map { String(cString: $0!) }
        macAddresses = UnsafeBufferPointer(start: value.adapters, count: value.adapter_count).map { String(cString: $0!) }
    }
}

protocol NearbyDelegate: AnyObject, Sendable {
    func onHostFound(host: NearbyHostInfo)
    func onHostUpdated(host: NearbyHostInfo)
    func onHostLost(host: NearbyHostInfo)
}

final class NearbyBrowser: Sendable {
    private final class Operation: @unchecked Sendable {
        let handle: OpaquePointer
        let delegate: any NearbyDelegate

        init(_ handle: OpaquePointer, delegate: any NearbyDelegate) {
            self.handle = handle
            self.delegate = delegate
        }

        func run() {
            defer { withExtendedLifetime(self) {} }
            arc_nearby_run(handle, Unmanaged.passUnretained(self).toOpaque()) { raw, kind, value in
                let delegate = Unmanaged<Operation>.fromOpaque(raw!).takeUnretainedValue().delegate
                let host = NearbyHostInfo(value!.pointee)
                switch kind {
                case ARC_NEARBY_FOUND: delegate.onHostFound(host: host)
                case ARC_NEARBY_UPDATED: delegate.onHostUpdated(host: host)
                case ARC_NEARBY_LOST: delegate.onHostLost(host: host)
                default: preconditionFailure("Unknown nearby host event")
                }
            }
        }

        deinit { arc_nearby_destroy(handle) }
    }

    private let operation: Operation

    init(handle: OpaquePointer, delegate: any NearbyDelegate) {
        let job = Operation(handle, delegate: delegate)
        operation = job
        DispatchQueue.global(qos: .utility).async { job.run() }
    }

    static func start(delegate: any NearbyDelegate) -> NearbyBrowser {
        guard let handle = arc_nearby_create() else { preconditionFailure("Could not start local discovery") }
        return NearbyBrowser(handle: handle, delegate: delegate)
    }

    func stop() { arc_nearby_stop(operation.handle) }
    deinit { stop() }
}
