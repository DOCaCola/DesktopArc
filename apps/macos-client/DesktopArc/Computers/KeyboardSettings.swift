// SPDX-License-Identifier: MPL-2.0

import Foundation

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
    /// motion, as games do. Nil means true.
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
