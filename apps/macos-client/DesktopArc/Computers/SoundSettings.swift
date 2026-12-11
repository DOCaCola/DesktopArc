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
    /// Holds the host's sound back by this many milliseconds, from 0 to 500,
    /// for a picture that trails the sound. Nil means 0.
    var syncDelayMs: Int?
    /// A smaller sound buffer for networks with little jitter. Nil means off.
    var lowLatency: Bool?

    var audioSettings: AudioSettings {
        AudioSettings(
            enabled: playsOnMac,
            highQuality: highQuality,
            syncDelayMs: UInt32(syncDelayMs ?? 0),
            lowLatency: lowLatency ?? false
        )
    }
}

/// Controls for the sound settings. They show as submenus and toggles in a
/// menu and as controls in a form.
struct SoundSettingsPickers: View {
    private static let volumes = [1.0, 0.75, 0.5, 0.25]
    private static let syncDelays = [0, 20, 40, 60, 80, 100, 150, 200, 300, 500]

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
        Toggle("Low-Latency Sound", isOn: lowLatency)
            .disabled(!settings.playsOnMac)
        Picker("Sound Delay", selection: syncDelay) {
            ForEach(syncDelayChoices, id: \.self) { delay in
                Text(delay == 0 ? "None" : "\(delay) ms").tag(delay)
            }
        }
        .disabled(!settings.playsOnMac)
    }

    /// The usual volumes, and the current one if it is another, for example from an imported file.
    private var volumeChoices: [Double] {
        Self.volumes.contains(settings.volume) ? Self.volumes : (Self.volumes + [settings.volume]).sorted(by: >)
    }

    /// The usual delays, and the current one if it is another, for example a custom value.
    private var syncDelayChoices: [Int] {
        let delay = settings.syncDelayMs ?? 0
        return Self.syncDelays.contains(delay) ? Self.syncDelays : (Self.syncDelays + [delay]).sorted()
    }

    private var lowLatency: Binding<Bool> {
        Binding(get: { settings.lowLatency ?? false }, set: { settings.lowLatency = $0 })
    }

    private var syncDelay: Binding<Int> {
        Binding(get: { settings.syncDelayMs ?? 0 }, set: { settings.syncDelayMs = $0 })
    }
}
