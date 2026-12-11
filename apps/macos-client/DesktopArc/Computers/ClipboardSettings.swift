// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// Which way clipboard content or files cross between the Mac and a computer.
enum SharingDirection: String, Codable, CaseIterable {
    case both
    case toHost
    case fromHost
    case off

    var title: String {
        switch self {
        case .both: "Both directions"
        case .toHost: "Only from this Mac"
        case .fromHost: "Only to this Mac"
        case .off: "Off"
        }
    }

    var sendsToHost: Bool { self == .both || self == .toHost }
    var receivesFromHost: Bool { self == .both || self == .fromHost }
}

/// The clipboard settings of a computer, design document 12. The host
/// owner's settings can restrict them further.
struct ClipboardSettings: Codable, Hashable {
    var direction = SharingDirection.both
    /// Content that password managers mark as sensitive crosses too.
    var syncsSensitive = false
    /// Formats above this size stay on their side.
    var sizeLimitMegabytes = 32

    var options: ClipboardOptions {
        ClipboardOptions(
            sendToHost: direction.sendsToHost,
            receiveFromHost: direction.receivesFromHost,
            maxFormatBytes: UInt64(sizeLimitMegabytes) * 1024 * 1024,
            syncSensitive: syncsSensitive
        )
    }
}

/// Controls for the clipboard settings. They show as submenus in a menu
/// and as pop-up buttons in a form.
struct ClipboardSettingsPickers: View {
    private static let sizeLimits = [1, 8, 32, 128]

    @Binding var settings: ClipboardSettings

    var body: some View {
        Picker("Clipboard Sharing", selection: $settings.direction) {
            ForEach(SharingDirection.allCases, id: \.self) { direction in
                Text(direction.title).tag(direction)
            }
        }
        Picker("Size Limit", selection: $settings.sizeLimitMegabytes) {
            ForEach(sizeLimitChoices, id: \.self) { megabytes in
                Text("\(megabytes) MB per format").tag(megabytes)
            }
        }
        .disabled(settings.direction == .off)
        Toggle("Share Passwords and Other Concealed Items", isOn: $settings.syncsSensitive)
            .disabled(settings.direction == .off)
    }

    /// The usual limits, and the current one if it is another, for example from an imported file.
    private var sizeLimitChoices: [Int] {
        let limits = Self.sizeLimits
        return limits.contains(settings.sizeLimitMegabytes) ? limits : (limits + [settings.sizeLimitMegabytes]).sorted()
    }
}
