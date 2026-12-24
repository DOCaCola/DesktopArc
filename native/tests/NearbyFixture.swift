// SPDX-License-Identifier: MPL-2.0
import Foundation

@MainActor
enum NearbyFixture {
    static func check() async throws {
        var delegates: [any NearbyDelegate] = []
        let model = NearbyComputers { delegate in
            delegates.append(delegate)
            return NearbyBrowser(handle: nearby_fixture(delegates.count > 1)!, delegate: delegate)
        }
        model.start()
        model.start()
        precondition(delegates.count == 1)
        while model.hosts.count < 2 { try await Task.sleep(for: .milliseconds(5)) }
        let first = model.hosts[0]
        let desk = model.hosts[1]
        precondition(first.name == "Desk 2" && first.connectAddress == "second.local")
        precondition(first.platform == nil && first.id == nil && !first.needsNewerClient)
        precondition(desk.id == "device" && desk.platform == .windows && desk.needsNewerClient)
        precondition(desk.connectAddress == "192.0.2.2" && desk.addresses.last == "2001:db8::1")
        precondition(desk.macAddresses == ["00:1a:2b:3c:4d:ef"])
        model.stop()
        precondition(model.hosts.isEmpty)
        model.start()
        while model.hosts.isEmpty { try await Task.sleep(for: .milliseconds(5)) }
        precondition(model.hosts.count == 1 && model.hosts[0].port == 40401)
        // Ignore an old callback after restart, then replace the name
        // case-insensitively and remove it via the current delegate.
        delegates[0].onHostFound(host: first)
        delegates[1].onHostUpdated(host: desk)
        while model.hosts.first?.port != 40400 { try await Task.sleep(for: .milliseconds(5)) }
        precondition(model.hosts == [desk])
        delegates[1].onHostLost(host: desk)
        while !model.hosts.isEmpty { try await Task.sleep(for: .milliseconds(5)) }
        model.stop()
        do {
            try wakeHost(macAddresses: ["invalid"])
            preconditionFailure("Accepted an invalid adapter address")
        } catch ClientError.Wake(let message) {
            precondition(!message.isEmpty)
        }
    }
}
