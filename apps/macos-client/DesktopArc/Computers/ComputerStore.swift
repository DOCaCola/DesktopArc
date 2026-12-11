// SPDX-License-Identifier: MPL-2.0

import Foundation
import Observation
import os

/// A host the user saved, reached by IP address or host name.
struct Computer: Identifiable, Codable, Hashable {
    var id = UUID()
    var name: String
    var address: String
    var port: UInt16
    /// User name of the last successful sign-in.
    var userName: String
    /// Hex fingerprint of the host key, pinned at the first successful sign-in.
    var pinnedFingerprint: String?
    /// The host remembers this Mac and lets it sign in without a password.
    var isPaired: Bool
}

/// Saved computers, kept in the user defaults.
@MainActor
@Observable
final class ComputerStore {
    private static let defaultsKey = "computers"
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "computers")

    private(set) var computers: [Computer] = []

    init() {
        guard let data = UserDefaults.standard.data(forKey: Self.defaultsKey) else { return }
        do {
            computers = try JSONDecoder().decode([Computer].self, from: data)
        } catch {
            Self.logger.error("Saved computers could not be read: \(error)")
        }
    }

    func save(_ computer: Computer) {
        if let index = computers.firstIndex(where: { $0.id == computer.id }) {
            computers[index] = computer
        } else {
            computers.append(computer)
        }
        persist()
    }

    func remove(_ computer: Computer) {
        computers.removeAll { $0.id == computer.id }
        persist()
    }

    private func persist() {
        // Encoding plain strings and numbers cannot fail.
        UserDefaults.standard.set(try! JSONEncoder().encode(computers), forKey: Self.defaultsKey)
    }
}
