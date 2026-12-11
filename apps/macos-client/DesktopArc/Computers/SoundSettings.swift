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
    /// The host's sound output that the host captures. Nil follows the
    /// host's default output.
    var hostOutputID: String?
    /// The name of that output, shown while the host does not list it.
    var hostOutputName: String?
    /// The Mac's microphone goes to the host while this Mac controls it. Nil means off.
    var usesMicrophone: Bool?
    /// The microphone records through the voice processing unit, which
    /// keeps the host's sound from the Mac's speakers out of it. Users with
    /// headsets can turn it off. Nil means on.
    var cancelsEcho: Bool?

    var audioSettings: AudioSettings {
        AudioSettings(
            enabled: playsOnMac,
            highQuality: highQuality,
            endpointId: hostOutputID,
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
    /// The host's sound outputs, nil while no session reported them.
    var hostOutputs: [HostAudioEndpoint]?

    var body: some View {
        Toggle("Play Sound on This Mac", isOn: $settings.playsOnMac)
        Toggle("High Quality Sound", isOn: $settings.highQuality)
            .disabled(!settings.playsOnMac)
        Picker("Remote Sound Output", selection: hostOutput) {
            Text(defaultOutputTitle).tag(String?.none)
            ForEach(hostOutputs ?? [], id: \.id) { output in
                Text(output.name).tag(String?.some(output.id))
            }
            if let id = settings.hostOutputID, hostOutputs?.contains(where: { $0.id == id }) != true {
                Text(missingOutputTitle).tag(String?.some(id))
            }
        }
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

    private var defaultOutputTitle: String {
        guard let output = hostOutputs?.first(where: \.isDefault) else { return "Default Output" }
        return "Default Output (\(output.name))"
    }

    /// The chosen output while the host does not list it. The host keeps
    /// trying it, and the sound stays silent until it returns.
    private var missingOutputTitle: String {
        let name = settings.hostOutputName ?? "Chosen Output"
        return hostOutputs == nil ? name : "\(name) (Unavailable)"
    }

    private var hostOutput: Binding<String?> {
        Binding(
            get: { settings.hostOutputID },
            set: { id in
                settings.hostOutputID = id
                if let output = hostOutputs?.first(where: { $0.id == id }) {
                    settings.hostOutputName = output.name
                } else if id == nil {
                    settings.hostOutputName = nil
                }
            }
        )
    }
}

/// Controls for the microphone settings, design document 13.
struct MicrophoneSettingsPickers: View {
    @Binding var settings: SoundSettings

    var body: some View {
        Toggle("Use Microphone", isOn: usesMicrophone)
        Toggle("Echo Cancellation", isOn: cancelsEcho)
            .help("Keeps the remote computer's sound from this Mac's speakers out of the microphone. Turn it off with a headset.")
    }

    private var usesMicrophone: Binding<Bool> {
        Binding(get: { settings.usesMicrophone ?? false }, set: { settings.usesMicrophone = $0 })
    }

    private var cancelsEcho: Binding<Bool> {
        Binding(get: { settings.cancelsEcho ?? true }, set: { settings.cancelsEcho = $0 })
    }
}
