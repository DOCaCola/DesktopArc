// SPDX-License-Identifier: MPL-2.0

import Foundation
import Observation
import os

/// A host's platform, and the key layout of that platform's keyboards.
enum Platform: String, Codable {
    case mac
    case windows

    init(_ platform: HostPlatform) {
        self = switch platform {
        case .mac: .mac
        case .windows: .windows
        }
    }

    init(_ layout: KeyLayout) {
        self = switch layout {
        case .mac: .mac
        case .windows: .windows
        }
    }

    var keyLayout: KeyLayout {
        switch self {
        case .mac: .mac
        case .windows: .windows
        }
    }

    var hostPlatform: HostPlatform {
        switch self {
        case .mac: .mac
        case .windows: .windows
        }
    }
}

/// Sends a physical key of the Mac as other keys, pressed in order. All are HID keyboard usages.
struct KeyMapping: Codable, Hashable, Identifiable {
    var id = UUID()
    var from: UInt16
    var to: [UInt16]
}

/// A Send Keys entry the user defines, a sequence of key combinations sent
/// one after another. Each combination holds HID keyboard usages, modifiers
/// first and the key last.
struct CustomSendKeys: Codable, Hashable, Identifiable {
    /// Keys that run an entry with Control, Option, and Command, as the app's
    /// other shortcuts during sessions do.
    static let shortcutKeys = (1...8).map(String.init)

    var id = UUID()
    var title: String
    var steps: [[UInt16]]
    /// One of `shortcutKeys`, nil for an entry without a shortcut.
    var shortcut: String?
}

/// A modifier that turns a click into another button.
enum ClickModifier: String, Codable, CaseIterable {
    case control
    case option
    case command

    var title: String {
        switch self {
        case .control: "Control"
        case .option: "Option"
        case .command: "Command"
        }
    }
}

/// A click with a modifier held, which the host gets as another button
/// without the modifier.
struct ClickMapping: Codable, Hashable {
    var modifier: ClickModifier
    /// 2 for the right button, 3 for the middle button, as in button records.
    var button: UInt16
}

/// Keyboard settings of a computer, applied as the session's keyboard profile.
struct KeyboardSettings: Codable, Hashable {
    /// Places the keys beside the space bar where this platform's keyboards
    /// have them. Without it, the layout follows the host's platform.
    var layout: Platform?
    /// Converts Mac shortcuts such as Command+C for Windows hosts. Applies with the Mac layout.
    var convertsShortcuts = true
    var mappings: [KeyMapping] = []
    /// Nil for settings saved before click mappings existed, which have none.
    var clickMappings: [ClickMapping]?
    /// Option and Command reach the host only with the next key or click, or
    /// as a tap when released on their own. Nil means true.
    var delaysModifiers: Bool?
    /// Captures the mouse while the host's foreground app asks for relative
    /// motion, as games do. Nil means false.
    var capturesMouseAutomatically: Bool?
    /// Pens and tablets reach the host as a mouse, also when the host takes
    /// pen input. Nil means false.
    var sendsPenAsMouse: Bool?
    /// Game controllers reach hosts that create virtual controllers while
    /// the session window is the last one the user worked in. Nil means true.
    var sendsGameControllers: Bool?
    /// Entries of the Send Keys menu that the user added. Nil means none.
    var customSendKeys: [CustomSendKeys]?

    func layout(host: HostPlatform) -> Platform {
        layout ?? Platform(defaultKeyboardProfile(host: host).layout)
    }

    func profile(host: HostPlatform) -> KeyboardProfile {
        KeyboardProfile(
            layout: layout(host: host).keyLayout,
            shortcutConversions: convertsShortcuts,
            delaysModifiers: delaysModifiers ?? true,
            remaps: mappings.map { KeyRemap(from: $0.from, to: $0.to) }
        )
    }
}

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
    /// Computers without settings use the defaults of `KeyboardSettings`.
    var keyboard: KeyboardSettings?
    /// A shared keyboard profile that replaces `keyboard` while it exists.
    var keyboardProfileID: UUID?
    /// The `id` key of the host's local network advertisement, learned at
    /// the first sign-in, which matches a nearby host to this computer.
    var hostID: String?
    /// The host's platform, learned at the first sign-in.
    var platform: Platform?
    /// The host's adapter addresses for Wake-on-LAN, as six colon-separated
    /// hex bytes, newest first, from its sign-ins and its local network advertisement.
    var macAddresses: [String]?
    var lastConnected: Date?
    /// When the host last answered on the local network, as far as this Mac saw it.
    var lastSeen: Date?
    /// Shown under Favorites in the sidebar. Nil means false.
    var isFavorite: Bool?
    /// Tags such as "Home" or "Work/Servers", where a slash nests a tag in another.
    var tags: [String]?
    /// Computers without settings use the defaults of `StreamSettings`.
    var stream: StreamSettings?
    /// Computers without settings use the defaults of `ClipboardSettings`.
    var clipboard: ClipboardSettings?
    /// Computers without settings use the defaults of `FileTransferSettings`.
    var fileTransfer: FileTransferSettings?
    /// Computers without settings use the defaults of `SoundSettings`.
    var sound: SoundSettings?
    /// Computers without settings use the defaults of `DisplaySettings`.
    var display: DisplaySettings?
    /// Sessions start in observe mode, without sending input. Nil means false.
    var startsObserving: Bool?
    /// SF Symbol of the computer in the computer list, nil for the symbol of its platform.
    var icon: String?
    /// When the fields that other Macs share last changed, for the sync of
    /// the computer list. Nil for computers no change touched since sync existed.
    var modified: Date?

    init(name: String, address: String, port: UInt16) {
        self.name = name
        self.address = address
        self.port = port
        userName = ""
        isPaired = false
    }

    /// The computer without what belongs to this Mac alone, its pairing,
    /// its last connection, and its last presence on this Mac's network.
    var sharedFields: Computer {
        var shared = self
        shared.isPaired = false
        shared.lastConnected = nil
        shared.lastSeen = nil
        return shared
    }
}

/// Keyboard and mouse settings that several computers use, so a change
/// applies to all of them.
struct SharedKeyboardProfile: Identifiable, Codable, Hashable {
    var id = UUID()
    var name: String
    var settings: KeyboardSettings
    /// When the profile last changed, for the sync of the computer list.
    var modified: Date?
}

/// Saved computers, kept in the user defaults and synced to other Macs
/// through `ComputerSync`.
@MainActor
@Observable
final class ComputerStore {
    private static let defaultsKey = "computers"
    private static let keyboardProfilesKey = "keyboardProfiles"
    private static let deletionsKey = "computerDeletions"
    private static let recentAddressesKey = "recentAddresses"
    private static let recentAddressLimit = 10
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "computers")

    private(set) var computers: [Computer] = []
    private(set) var keyboardProfiles: [SharedKeyboardProfile] = []
    /// When computers and keyboard profiles were deleted, by their IDs, so
    /// the sync removes them on other Macs too.
    private(set) var deletions: [String: Date] = [:]
    /// Addresses of Quick Connect sessions, the latest first.
    private(set) var recentAddresses: [String]
    /// Called after every change of the computers, the profiles, or the deletions.
    @ObservationIgnored var onChange: (() -> Void)?

    init() {
        recentAddresses = UserDefaults.standard.stringArray(forKey: Self.recentAddressesKey) ?? []
        if let data = UserDefaults.standard.data(forKey: Self.deletionsKey) {
            do {
                deletions = try JSONDecoder().decode([String: Date].self, from: data)
            } catch {
                Self.logger.error("Deleted computers could not be read: \(error)")
            }
        }
        if let data = UserDefaults.standard.data(forKey: Self.keyboardProfilesKey) {
            do {
                keyboardProfiles = try JSONDecoder().decode([SharedKeyboardProfile].self, from: data)
            } catch {
                Self.logger.error("Keyboard profiles could not be read: \(error)")
            }
        }
        guard let data = UserDefaults.standard.data(forKey: Self.defaultsKey) else { return }
        do {
            computers = try JSONDecoder().decode([Computer].self, from: data)
        } catch {
            Self.logger.error("Saved computers could not be read: \(error)")
        }
        ComputerSpotlight.index(computers)
    }

    func save(_ computer: Computer) {
        if let index = computers.firstIndex(where: { $0.id == computer.id }) {
            let before = computers[index]
            computers[index] = computer
            stampIfShared(index, before: before)
        } else {
            computers.append(computer)
            computers[computers.count - 1].modified = .now
        }
        persist()
    }

    /// Changes a saved computer in place, so changes made elsewhere in the
    /// meantime stay. A computer the user deleted stays deleted.
    func update(_ id: Computer.ID, _ change: (inout Computer) -> Void) {
        guard let index = computers.firstIndex(where: { $0.id == id }) else { return }
        let before = computers[index]
        change(&computers[index])
        stampIfShared(index, before: before)
        persist()
    }

    /// Dates a change that other Macs see, so the sync prefers it.
    private func stampIfShared(_ index: Int, before: Computer) {
        var after = computers[index].sharedFields
        after.modified = before.modified
        if after != before.sharedFields {
            computers[index].modified = .now
        }
    }

    /// Saved computers by their last connection, the latest first.
    var recentComputers: [Computer] {
        computers.filter { $0.lastConnected != nil }.sorted { $0.lastConnected! > $1.lastConnected! }
    }

    /// Adds a copy with a new identity after the original.
    func duplicate(_ computer: Computer) {
        var copy = computer
        copy.id = UUID()
        copy.name = "\(computer.name) Copy"
        copy.lastConnected = nil
        copy.modified = .now
        let index = computers.firstIndex { $0.id == computer.id }!
        computers.insert(copy, at: index + 1)
        persist()
    }

    func remove(_ computer: Computer) {
        computers.removeAll { $0.id == computer.id }
        deletions[computer.id.uuidString] = .now
        persist()
        Self.deletePassword(of: computer.id)
    }

    private static func deletePassword(of id: Computer.ID) {
        do {
            try PasswordStore.deletePassword(for: id)
        } catch {
            logger.error("Password of a removed computer could not be deleted: \(error)")
        }
    }

    func addRecentAddress(_ address: HostAddress) {
        recentAddresses.removeAll { $0 == address.text }
        recentAddresses.insert(address.text, at: 0)
        recentAddresses = Array(recentAddresses.prefix(Self.recentAddressLimit))
        UserDefaults.standard.set(recentAddresses, forKey: Self.recentAddressesKey)
    }

    /// The keyboard settings a session of the computer applies.
    func keyboardSettings(for computer: Computer) -> KeyboardSettings {
        keyboardProfile(computer.keyboardProfileID)?.settings ?? computer.keyboard ?? KeyboardSettings()
    }

    func keyboardProfile(_ id: SharedKeyboardProfile.ID?) -> SharedKeyboardProfile? {
        keyboardProfiles.first { $0.id == id }
    }

    /// Keeps keyboard settings that a session changed, in the shared profile
    /// the saved computer uses now or else in the computer.
    func storeKeyboardSettings(_ settings: KeyboardSettings, of computerID: Computer.ID) {
        let profileID = computers.first { $0.id == computerID }?.keyboardProfileID
        if let index = keyboardProfiles.firstIndex(where: { $0.id == profileID }) {
            keyboardProfiles[index].settings = settings
            keyboardProfiles[index].modified = .now
            persistKeyboardProfiles()
        } else {
            update(computerID) { $0.keyboard = settings }
        }
    }

    func saveKeyboardProfile(_ profile: SharedKeyboardProfile) {
        var profile = profile
        profile.modified = .now
        if let index = keyboardProfiles.firstIndex(where: { $0.id == profile.id }) {
            keyboardProfiles[index] = profile
        } else {
            keyboardProfiles.append(profile)
        }
        persistKeyboardProfiles()
    }

    /// Computers that used the profile keep its settings as their own.
    func removeKeyboardProfile(_ profile: SharedKeyboardProfile) {
        for index in computers.indices where computers[index].keyboardProfileID == profile.id {
            computers[index].keyboard = profile.settings
            computers[index].keyboardProfileID = nil
        }
        keyboardProfiles.removeAll { $0.id == profile.id }
        deletions[profile.id.uuidString] = .now
        persist()
        persistKeyboardProfiles()
    }

    /// What the sync shares with other Macs.
    var synced: SyncedComputers {
        SyncedComputers(computers: computers.map(\.sharedFields), keyboardProfiles: keyboardProfiles, deletions: deletions)
    }

    /// Takes the list that the sync merged from this Mac's and the other
    /// Macs' changes. Computers keep what belongs to this Mac alone, and the
    /// passwords of computers that another Mac deleted go too.
    func applySynced(_ synced: SyncedComputers) {
        let merged = synced.computers.map { computer in
            var merged = computer
            let local = computers.first { $0.id == computer.id }
            merged.isPaired = local?.isPaired ?? false
            merged.lastConnected = local?.lastConnected
            merged.lastSeen = local?.lastSeen
            return merged
        }
        guard merged != computers || synced.keyboardProfiles != keyboardProfiles || synced.deletions != deletions else {
            return
        }
        let mergedIDs = Set(merged.map(\.id))
        for computer in computers where !mergedIDs.contains(computer.id) {
            Self.deletePassword(of: computer.id)
        }
        computers = merged
        keyboardProfiles = synced.keyboardProfiles
        deletions = synced.deletions
        writeComputers()
        writeKeyboardProfiles()
    }

    private func persistKeyboardProfiles() {
        writeKeyboardProfiles()
        onChange?()
    }

    private func persist() {
        writeComputers()
        onChange?()
    }

    private func writeKeyboardProfiles() {
        // Encoding plain strings and numbers cannot fail.
        UserDefaults.standard.set(try! JSONEncoder().encode(keyboardProfiles), forKey: Self.keyboardProfilesKey)
    }

    private func writeComputers() {
        // Encoding plain strings and numbers cannot fail.
        UserDefaults.standard.set(try! JSONEncoder().encode(computers), forKey: Self.defaultsKey)
        UserDefaults.standard.set(try! JSONEncoder().encode(deletions), forKey: Self.deletionsKey)
        ComputerSpotlight.index(computers)
    }
}
