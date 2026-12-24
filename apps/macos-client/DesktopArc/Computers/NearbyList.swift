// SPDX-License-Identifier: MPL-2.0

import Foundation
import Observation

extension NearbyHostInfo {
    /// Where a session connects, the address on this Mac's own subnet when there is one.
    var connectAddress: String {
        addresses.first ?? hostName
    }

    /// The host speaks a newer protocol version than this app.
    var needsNewerClient: Bool {
        (protocolVersion ?? 0) > protocolMajor()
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

    private let startBrowser: (any NearbyDelegate) -> NearbyBrowser

    init(startBrowser: @escaping (any NearbyDelegate) -> NearbyBrowser = NearbyBrowser.start(delegate:)) {
        self.startBrowser = startBrowser
    }

    func start() {
        guard browser == nil else { return }
        let events = NearbyEvents(model: self)
        self.events = events
        browser = startBrowser(events)
    }

    func stop() {
        browser?.stop()
        browser = nil
        events = nil
        hosts = []
    }

    fileprivate func found(_ host: NearbyHostInfo, from sender: NearbyEvents) {
        guard sender === events else { return }
        hosts.removeAll { $0.name.caseInsensitiveCompare(host.name) == .orderedSame }
        let index = hosts.firstIndex { $0.name.localizedStandardCompare(host.name) == .orderedDescending } ?? hosts.endIndex
        hosts.insert(host, at: index)
    }

    fileprivate func lost(_ host: NearbyHostInfo, from sender: NearbyEvents) {
        guard sender === events else { return }
        hosts.removeAll { $0.name.caseInsensitiveCompare(host.name) == .orderedSame }
    }
}

/// Hands the browser's events from its thread to the main thread.
@MainActor
private final class NearbyEvents: NearbyDelegate {
    private weak var model: NearbyComputers?

    init(model: NearbyComputers) {
        self.model = model
    }

    nonisolated func onHostFound(host: NearbyHostInfo) {
        DispatchQueue.main.async { self.model?.found(host, from: self) }
    }

    nonisolated func onHostUpdated(host: NearbyHostInfo) {
        onHostFound(host: host)
    }

    nonisolated func onHostLost(host: NearbyHostInfo) {
        DispatchQueue.main.async { self.model?.lost(host, from: self) }
    }
}
