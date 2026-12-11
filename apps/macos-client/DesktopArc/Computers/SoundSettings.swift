// SPDX-License-Identifier: MPL-2.0

import SwiftUI

/// The sound settings of a computer, design document 13.
struct SoundSettings: Codable, Hashable {
    /// The host sends its sound and the Mac plays it.
    var playsOnMac = true
    /// 256 kbps in place of 128 kbps.
    var highQuality = false
    /// From 0 to 1.
    var volume = 1.0
    var isMuted = false

    var audioSettings: AudioSettings {
        AudioSettings(enabled: playsOnMac, highQuality: highQuality)
    }
}

/// Controls for the sound settings. They show as submenus and toggles in a
/// menu and as controls in a form.
struct SoundSettingsPickers: View {
    private static let volumes = [1.0, 0.75, 0.5, 0.25]

    @Binding var settings: SoundSettings

    var body: some View {
        Toggle("Play Sound on This Mac", isOn: $settings.playsOnMac)
        Toggle("High Quality Sound", isOn: $settings.highQuality)
            .disabled(!settings.playsOnMac)
        Picker("Volume", selection: $settings.volume) {
            ForEach(volumeChoices, id: \.self) { volume in
                Text(volume.formatted(.percent.precision(.fractionLength(0)))).tag(volume)
            }
        }
        .disabled(!settings.playsOnMac)
    }

    /// The usual volumes, and the current one if it is another, for example from an imported file.
    private var volumeChoices: [Double] {
        Self.volumes.contains(settings.volume) ? Self.volumes : (Self.volumes + [settings.volume]).sorted(by: >)
    }
}
