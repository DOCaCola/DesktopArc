// SPDX-License-Identifier: MPL-2.0

enum KeyLayout: Hashable, Sendable { case mac, windows }

struct KeyRemap: Hashable, Sendable {
    var from: UInt16
    var to: [UInt16]
}

struct KeyboardProfile: Hashable, Sendable {
    var layout: KeyLayout
    var shortcutConversions: Bool
    var delaysModifiers: Bool
    var remaps: [KeyRemap]
}

enum SendKeysAction: Hashable, Sendable {
    case keys(usages: [UInt16])
    case secureAttention
}

struct SendKeysEntry: Hashable, Sendable {
    let title: String
    let action: SendKeysAction
}

struct SendKeysGroup: Hashable, Sendable {
    let title: String
    let entries: [SendKeysEntry]
}

struct PenSample: Hashable, Sendable {
    var display: UInt32
    var x, y, pressure: UInt16
    var tiltX, tiltY: Int8
    var rotation: UInt16
    var touching, barrel, inverted: Bool
}

struct TouchContact: Hashable, Sendable {
    var id: UInt8
    var display: UInt32
    var x, y: UInt16
}

private extension HostPlatform {
    var keyboard: ArcKeyPlatform { self == .mac ? ARC_KEY_MAC : ARC_KEY_WINDOWS }
}

private extension ArcKeyList {
    var usages: [UInt16] { Array(UnsafeBufferPointer(start: keys, count: count)) }
}

func macKeyUsage(keyCode: UInt16, isoKeyboard: Bool) -> UInt16? {
    let usage = arc_mac_key_usage(keyCode, isoKeyboard)
    return usage == 0 ? nil : usage
}

func keyName(usage: UInt16, platform: HostPlatform) -> String? {
    guard let name = arc_key_name(usage, platform.keyboard) else { return nil }
    return String(cString: name)
}

func remapTargetKeys() -> [UInt16] {
    arc_remap_targets().usages
}

func defaultKeyboardProfile(host: HostPlatform) -> KeyboardProfile {
    let settings = arc_keyboard_defaults(ARC_KEY_MAC, host.keyboard)
    return KeyboardProfile(layout: settings.layout == ARC_KEY_MAC ? .mac : .windows,
                           shortcutConversions: settings.convert_shortcuts,
                           delaysModifiers: settings.delay_modifiers, remaps: [])
}

func sendKeysMenu(host: HostPlatform) -> [SendKeysGroup] {
    (0..<arc_key_group_count(host.keyboard)).map { groupIndex in
        let group = arc_key_group(host.keyboard, groupIndex)
        let entries = (0..<group.count).map { index in
            let entry = arc_key_entry(host.keyboard, groupIndex, index)
            let action: SendKeysAction = entry.secure_attention ? .secureAttention : .keys(usages: entry.usages.usages)
            return SendKeysEntry(title: String(cString: entry.title), action: action)
        }
        return SendKeysGroup(title: String(cString: group.title), entries: entries)
    }
}
