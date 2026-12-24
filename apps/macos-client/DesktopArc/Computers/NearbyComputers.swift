// SPDX-License-Identifier: MPL-2.0

import AppKit

extension Computer {
    /// Up to this many adapter addresses stay saved, which covers a host's
    /// Ethernet and Wi-Fi adapters across a few changes.
    private static let macAddressLimit = 6

    /// The host reported adapter addresses, so a magic packet can wake it.
    var canWake: Bool {
        !(macAddresses ?? []).isEmpty
    }

    /// Adds the adapter addresses a host reported to the saved ones. A host
    /// reports only its connected adapters, and the Ethernet adapter of a
    /// laptop that is on Wi-Fi now may be the one that wakes it at night.
    mutating func addMACAddresses(_ reported: [String]) {
        let saved = (macAddresses ?? []).filter { !reported.contains($0) }
        macAddresses = Array((reported + saved).prefix(Self.macAddressLimit))
    }

    /// Sends magic packets to the saved adapter addresses, and shows an
    /// alert when none went out. Returns whether packets went out.
    @MainActor
    func wake() -> Bool {
        let reason: String
        do {
            try wakeHost(macAddresses: macAddresses ?? [])
            return true
        } catch ClientError.Wake(let message) {
            reason = message
        } catch {
            reason = error.localizedDescription
        }
        let alert = NSAlert()
        alert.messageText = "\(name) was not woken"
        alert.informativeText = reason
        alert.runModal()
        return false
    }
}

extension NearbyHostInfo {
    /// A computer for a session or for the computer list. Saved computers
    /// keep the `.local` host name, which still resolves after the host's
    /// address changes.
    func computer(saving: Bool) -> Computer {
        var computer = Computer(name: name, address: saving ? hostName : connectAddress, port: port)
        computer.hostID = id
        computer.platform = platform.map(Platform.init)
        computer.addMACAddresses(macAddresses)
        return computer
    }
}

extension NearbyComputers {
    /// The nearby host with the key of a saved computer.
    func host(matching computer: Computer) -> NearbyHostInfo? {
        guard let hostID = computer.hostID else { return nil }
        return hosts.first { $0.id == hostID }
    }
}
