// SPDX-License-Identifier: MPL-2.0

import AppKit
import UniformTypeIdentifiers

/// The computer list as a JSON file, for another Mac or as a backup.
/// Passwords stay in the keychain of this Mac.
struct ComputerFile: Codable {
    var version = 1
    var computers: [Computer]
}

extension ComputerStore {
    /// Pairings belong to this Mac's device key, and connection and presence dates to its own use.
    func exportedFile() -> ComputerFile {
        ComputerFile(computers: computers.map { computer in
            var exported = computer
            exported.isPaired = false
            exported.lastConnected = nil
            exported.lastSeen = nil
            return exported
        })
    }

    /// Adds the file's computers. A computer that is already in the list,
    /// for example from an earlier import, takes the file's settings and
    /// keeps its pairing, last connection, and last presence on this Mac.
    func importFile(_ file: ComputerFile) {
        for var computer in file.computers {
            if let existing = computers.first(where: { $0.id == computer.id }) {
                computer.isPaired = existing.isPaired
                computer.lastConnected = existing.lastConnected
                computer.lastSeen = existing.lastSeen
            }
            save(computer)
        }
    }

    func exportToFile() {
        let panel = NSSavePanel()
        panel.nameFieldStringValue = "DesktopArc Computers.json"
        panel.allowedContentTypes = [.json]
        guard panel.runModal() == .OK, let url = panel.url else { return }
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        do {
            try encoder.encode(exportedFile()).write(to: url, options: .atomic)
        } catch {
            NSAlert(error: error).runModal()
        }
    }

    func importFromFile() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.json]
        guard panel.runModal() == .OK, let url = panel.url else { return }
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        do {
            importFile(try decoder.decode(ComputerFile.self, from: Data(contentsOf: url)))
        } catch {
            NSAlert(error: error).runModal()
        }
    }
}
