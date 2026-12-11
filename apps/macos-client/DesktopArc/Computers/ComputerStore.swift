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
    /// Computers without settings use the defaults of `SoundSettings`.
    var sound: SoundSettings?
    /// SF Symbol of the computer in the computer list, nil for the symbol of its platform.
    var icon: String?

    init(name: String, address: String, port: UInt16) {
        self.name = name
        self.address = address
        self.port = port
        userName = ""
        isPaired = false
    }
}

/// Keyboard and mouse settings that several computers use, so a change
/// applies to all of them.
struct SharedKeyboardProfile: Identifiable, Codable, Hashable {
    var id = UUID()
    var name: String
    var settings: KeyboardSettings
}

/// Saved computers, kept in the user defaults.
@MainActor
@Observable
final class ComputerStore {
    private static let defaultsKey = "computers"
    private static let keyboardProfilesKey = "keyboardProfiles"
    private static let recentAddressesKey = "recentAddresses"
    private static let recentAddressLimit = 10
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "computers")

    private(set) var computers: [Computer] = []
    private(set) var keyboardProfiles: [SharedKeyboardProfile] = []
    /// Addresses of Quick Connect sessions, the latest first.
    private(set) var recentAddresses: [String]

    init() {
        recentAddresses = UserDefaults.standard.stringArray(forKey: Self.recentAddressesKey) ?? []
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
            computers[index] = computer
        } else {
            computers.append(computer)
        }
        persist()
    }

    /// Changes a saved computer in place, so changes made elsewhere in the
    /// meantime stay. A computer the user deleted stays deleted.
    func update(_ id: Computer.ID, _ change: (inout Computer) -> Void) {
        guard let index = computers.firstIndex(where: { $0.id == id }) else { return }
        change(&computers[index])
        persist()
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
        let index = computers.firstIndex { $0.id == computer.id }!
        computers.insert(copy, at: index + 1)
        persist()
    }

    func remove(_ computer: Computer) {
        computers.removeAll { $0.id == computer.id }
        persist()
        do {
            try PasswordStore.deletePassword(for: computer.id)
        } catch {
            Self.logger.error("Password of a removed computer could not be deleted: \(error)")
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
            persistKeyboardProfiles()
        } else {
            update(computerID) { $0.keyboard = settings }
        }
    }

    func saveKeyboardProfile(_ profile: SharedKeyboardProfile) {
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
        persist()
        persistKeyboardProfiles()
    }

    private func persistKeyboardProfiles() {
        // Encoding plain strings and numbers cannot fail.
        UserDefaults.standard.set(try! JSONEncoder().encode(keyboardProfiles), forKey: Self.keyboardProfilesKey)
    }

    private func persist() {
        // Encoding plain strings and numbers cannot fail.
        UserDefaults.standard.set(try! JSONEncoder().encode(computers), forKey: Self.defaultsKey)
        ComputerSpotlight.index(computers)
    }
}
