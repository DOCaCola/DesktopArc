// SPDX-License-Identifier: MPL-2.0

import SwiftUI
import UniformTypeIdentifiers

/// The computer list as a JSON file, for another Mac or as a backup.
/// Passwords stay in the keychain of this Mac.
struct ComputerFile: Codable {
    var version = 1
    var computers: [Computer]
    /// Nil in files from before shared keyboard profiles.
    var keyboardProfiles: [SharedKeyboardProfile]?

    init(computers: [Computer], keyboardProfiles: [SharedKeyboardProfile]) {
        self.computers = computers
        self.keyboardProfiles = keyboardProfiles
    }

    init(data: Data) throws {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        self = try decoder.decode(ComputerFile.self, from: data)
    }
}

extension ComputerStore {
    /// Pairings belong to this Mac's device key, and connection and presence dates to its own use.
    func exportedFile() -> ComputerFile {
        let exported = computers.map { computer in
            var exported = computer
            exported.isPaired = false
            exported.lastConnected = nil
            exported.lastSeen = nil
            return exported
        }
        return ComputerFile(computers: exported, keyboardProfiles: keyboardProfiles)
    }

    /// Adds the file's computers. A computer that is already in the list,
    /// for example from an earlier import, takes the file's settings and
    /// keeps its pairing, last connection, and last presence on this Mac.
    func importFile(_ file: ComputerFile) {
        for profile in file.keyboardProfiles ?? [] {
            saveKeyboardProfile(profile)
        }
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
        do {
            importFile(try ComputerFile(data: Data(contentsOf: url)))
        } catch {
            NSAlert(error: error).runModal()
        }
    }

    /// Downloads a computer file, for example one that an administrator
    /// publishes for a team, and adds its computers.
    func importFile(from url: URL) async throws {
        let (data, response) = try await URLSession.shared.data(from: url)
        if let response = response as? HTTPURLResponse, !(200..<300).contains(response.statusCode) {
            throw URLError(.badServerResponse, userInfo: [
                NSLocalizedDescriptionKey: "The server answered with status \(response.statusCode).",
            ])
        }
        importFile(try ComputerFile(data: data))
    }
}

/// Imports the computer list from a web address.
struct ImportFromURLView: View {
    let computers: ComputerStore

    @State private var text = ""
    @State private var isImporting = false
    @State private var failure: String?
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Import Computers from URL")
                .font(.headline)
            TextField("URL", text: $text, prompt: Text("https://example.com/computers.json"))
                .textFieldStyle(.roundedBorder)
                .onSubmit(startImport)
            Text("The address must serve a file from File > Export Computers. Its computers join your list, and computers already in the list take the file's settings.")
                .font(.callout)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
            if let failure {
                Label(failure, systemImage: "exclamationmark.triangle")
                    .foregroundStyle(.red)
                    .fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                if isImporting {
                    ProgressView()
                        .controlSize(.small)
                }
                Spacer()
                Button("Cancel", role: .cancel) { dismiss() }
                    .keyboardShortcut(.cancelAction)
                Button("Import", action: startImport)
                    .keyboardShortcut(.defaultAction)
                    .disabled(url == nil || isImporting)
            }
        }
        .padding(20)
        .frame(width: 440)
    }

    /// The typed address when it is a web address.
    private var url: URL? {
        guard let url = URL(string: text.trimmingCharacters(in: .whitespacesAndNewlines)),
              url.scheme == "https" || url.scheme == "http", url.host() != nil
        else {
            return nil
        }
        return url
    }

    private func startImport() {
        guard let url, !isImporting else { return }
        isImporting = true
        failure = nil
        Task {
            do {
                try await computers.importFile(from: url)
                dismiss()
            } catch {
                failure = error.localizedDescription
            }
            isImporting = false
        }
    }
}
