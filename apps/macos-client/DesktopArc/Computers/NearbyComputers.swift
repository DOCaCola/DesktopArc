// SPDX-License-Identifier: MPL-2.0

import AppKit
import Observation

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
    /// Where a session connects, the address on this Mac's own subnet when there is one.
    var connectAddress: String {
        addresses.first ?? hostName
    }

    /// The host speaks a newer protocol version than this app.
    var needsNewerClient: Bool {
        (protocolVersion ?? 0) > protocolMajor()
    }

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

/// DesktopArc hosts that answer on the local network, kept up to date while
/// the computer list is visible.
@MainActor
@Observable
final class NearbyComputers {
    /// Sorted by name.
    private(set) var hosts: [NearbyHostInfo] = []
    @ObservationIgnored private var browser: NearbyBrowser?
    /// Receives the events of the running browser. Events still on their
    /// way from a stopped browser carry another receiver and are dropped.
    @ObservationIgnored private var events: NearbyEvents?

    func start() {
        guard browser == nil else { return }
        let events = NearbyEvents(model: self)
        self.events = events
        browser = NearbyBrowser.start(delegate: events)
    }

    func stop() {
        browser?.stop()
        browser = nil
        events = nil
        hosts = []
    }

    /// The nearby host with the key of a saved computer.
    func host(matching computer: Computer) -> NearbyHostInfo? {
        guard let hostID = computer.hostID else { return nil }
        return hosts.first { $0.id == hostID }
    }

    fileprivate func found(_ host: NearbyHostInfo, from sender: NearbyEvents) {
        guard sender === events else { return }
        hosts.removeAll { $0.name == host.name }
        let index = hosts.firstIndex { $0.name.localizedStandardCompare(host.name) == .orderedDescending } ?? hosts.endIndex
        hosts.insert(host, at: index)
    }

    fileprivate func lost(_ host: NearbyHostInfo, from sender: NearbyEvents) {
        guard sender === events else { return }
        hosts.removeAll { $0.name == host.name }
    }
}

/// Hands the browser's events from its thread to the main thread.
private final class NearbyEvents: NearbyDelegate {
    private weak let model: NearbyComputers?

    init(model: NearbyComputers) {
        self.model = model
    }

    func onHostFound(host: NearbyHostInfo) {
        deliver { $0.found(host, from: self) }
    }

    /// An update replaces the host's entry.
    func onHostUpdated(host: NearbyHostInfo) {
        deliver { $0.found(host, from: self) }
    }

    func onHostLost(host: NearbyHostInfo) {
        deliver { $0.lost(host, from: self) }
    }

    private func deliver(_ action: @escaping @MainActor (NearbyComputers) -> Void) {
        DispatchQueue.main.async { [model] in
            MainActor.assumeIsolated {
                if let model {
                    action(model)
                }
            }
        }
    }
}
