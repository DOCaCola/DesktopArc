// SPDX-License-Identifier: MPL-2.0

import AVFoundation
import arc_clientFFI
import CoreAudio
import os

/// An audio device of the Mac. The UID stays the same across restarts.
struct AudioDevice: Hashable {
    let id: AudioDeviceID
    let uid: String
    let name: String

    /// Every device with output channels, in the order Core Audio lists them.
    static func outputs() -> [AudioDevice] {
        all(withStreamsIn: kAudioObjectPropertyScopeOutput)
    }

    /// Every device with input channels, in the order Core Audio lists them.
    static func inputs() -> [AudioDevice] {
        all(withStreamsIn: kAudioObjectPropertyScopeInput)
    }

    private static func all(withStreamsIn scope: AudioObjectPropertyScope) -> [AudioDevice] {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let system = AudioObjectID(kAudioObjectSystemObject)
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(system, &address, 0, nil, &size) == noErr else { return [] }
        var ids = [AudioDeviceID](repeating: 0, count: Int(size) / MemoryLayout<AudioDeviceID>.size)
        guard AudioObjectGetPropertyData(system, &address, 0, nil, &size, &ids) == noErr else { return [] }
        return ids.filter { hasStreams($0, in: scope) }.compactMap { id in
            guard let uid = string(kAudioDevicePropertyDeviceUID, of: id),
                  let name = string(kAudioObjectPropertyName, of: id)
            else {
                return nil
            }
            return AudioDevice(id: id, uid: uid, name: name)
        }
    }

    private static func hasStreams(_ id: AudioDeviceID, in scope: AudioObjectPropertyScope) -> Bool {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreams,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        return AudioObjectGetPropertyDataSize(id, &address, 0, nil, &size) == noErr && size > 0
    }

    /// The system's default output device.
    static func defaultOutputID() -> AudioDeviceID? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var id = AudioDeviceID(0)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        let status = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &id)
        return status == noErr && id != kAudioObjectUnknown ? id : nil
    }

    /// The speakers set up for a device in Audio MIDI Setup, which macOS
    /// reports as the device's preferred channel layout. Channels without a
    /// speaker position do not count, and devices without a layout play stereo.
    static func speakers(of id: AudioDeviceID) -> SpeakerLayout {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyPreferredChannelLayout,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(id, &address, 0, nil, &size) == noErr, size > 0 else { return .stereo }
        let storage = UnsafeMutableRawPointer.allocate(byteCount: Int(size), alignment: MemoryLayout<AudioChannelLayout>.alignment)
        defer { storage.deallocate() }
        guard AudioObjectGetPropertyData(id, &address, 0, nil, &size, storage) == noErr else { return .stereo }
        let layout = storage.assumingMemoryBound(to: AudioChannelLayout.self)
        let positioned: Int
        if layout.pointee.mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions {
            // The descriptions run past the end of the struct, one per channel.
            let descriptions = UnsafeBufferPointer(
                start: (storage + MemoryLayout<AudioChannelLayout>.offset(of: \.mChannelDescriptions)!)
                    .assumingMemoryBound(to: AudioChannelDescription.self),
                count: Int(layout.pointee.mNumberChannelDescriptions)
            )
            let unplaced: Set<AudioChannelLabel> = [kAudioChannelLabel_Unknown, kAudioChannelLabel_Unused]
            positioned = descriptions.filter { !unplaced.contains($0.mChannelLabel) }.count
        } else {
            positioned = Int(AVAudioChannelLayout(layout: layout).channelCount)
        }
        return switch positioned {
        case 8...: .surround71
        case 6...: .surround51
        default: .stereo
        }
    }

    private static func string(_ selector: AudioObjectPropertySelector, of id: AudioDeviceID) -> String? {
        var address = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(id, &address, 0, nil, &size, &value) == noErr, let value else { return nil }
        return value.takeRetainedValue() as String
    }
}

/// What the audio engine of a session does.
struct SessionAudioRole: Equatable {
    /// Plays the host's sound.
    var plays: Bool
    /// Records the microphone for the host.
    var records: Bool
    /// Records through the voice processing unit, which removes the host's
    /// sound that the engine plays from the recording.
    var cancelsEcho: Bool
}

/// Plays the host's sound of one session and records the microphone for
/// it, design document 13. Both run in one engine, so the echo canceller
/// knows the sound it has to remove. The engine pulls host sound from the
/// core on its render thread in the session's speaker layout, which the
/// mixer maps to the output device, and the microphone tap passes mono at
/// 48 kHz to the core. The engine uses the devices of the app's settings,
/// and moves when the user picks another device or when the chosen device
/// connects or goes away.
@MainActor
final class SessionAudio {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "sound")
    private static var devicesAddress = AudioObjectPropertyAddress(
        mSelector: kAudioHardwarePropertyDevices,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain
    )

    private let sessionID: UInt64
    /// Host sound as the core delivers it, in the session's speaker layout.
    private let soundFormat: AVAudioFormat
    private var role: SessionAudioRole
    private var engine = AVAudioEngine()
    /// UID of the device the engine plays on, empty for the system's default output.
    private var outputUID = ""
    /// UID of the device the engine records from, empty for the system's
    /// default input or while it does not record.
    private var inputUID = ""
    private var volume: Float = 1
    private var configurationObserver: NSObjectProtocol?
    private var settingsObserver: NSObjectProtocol?
    private var devicesListener: AudioObjectPropertyListenerBlock?

    init(sessionID: UInt64, role: SessionAudioRole, speakers: SpeakerLayout) {
        self.sessionID = sessionID
        self.role = role
        let tag = switch speakers {
        case .stereo: kAudioChannelLayoutTag_Stereo
        // Front left, front right, center, LFE, rear left, rear right.
        case .surround51: kAudioChannelLayoutTag_WAVE_5_1_A
        // The same, followed by side left and side right.
        case .surround71: kAudioChannelLayoutTag_WAVE_7_1
        }
        soundFormat = AVAudioFormat(standardFormatWithSampleRate: 48_000, channelLayout: AVAudioChannelLayout(layoutTag: tag)!)
        startEngine()
        settingsObserver = NotificationCenter.default.addObserver(
            forName: UserDefaults.didChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.followChosenDevices() }
        }
        let devicesListener: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            MainActor.assumeIsolated { self?.followChosenDevices() }
        }
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &Self.devicesAddress, .main, devicesListener)
        self.devicesListener = devicesListener
    }

    /// The speakers of the device that plays sound for the output setting,
    /// the chosen device while it is connected, else the system's default output.
    static func speakers() -> SpeakerLayout {
        let chosen = chosenDevice(AppSettings.soundOutputDevice, among: AudioDevice.outputs())?.id
        guard let device = chosen ?? AudioDevice.defaultOutputID() else { return .stereo }
        return AudioDevice.speakers(of: device)
    }

    /// Starts the engine over when the role changes.
    func setRole(_ role: SessionAudioRole) {
        guard role != self.role else { return }
        self.role = role
        restartEngine()
    }

    func setVolume(_ volume: Double, muted: Bool) {
        self.volume = muted ? 0 : Float(volume)
        if role.plays {
            engine.mainMixerNode.outputVolume = self.volume
        }
    }

    func stop() {
        if let settingsObserver {
            NotificationCenter.default.removeObserver(settingsObserver)
        }
        settingsObserver = nil
        if let devicesListener {
            AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &Self.devicesAddress, .main, devicesListener)
        }
        devicesListener = nil
        stopEngine()
    }

    /// The device with the UID of this setting when it is connected, nil
    /// for the system's default device or a chosen one that is not connected.
    private static func chosenDevice(_ setting: String, among devices: [AudioDevice]) -> AudioDevice? {
        let chosen = UserDefaults.standard.string(forKey: setting)!
        guard !chosen.isEmpty else { return nil }
        return devices.first { $0.uid == chosen }
    }

    private func followChosenDevices() {
        let output = Self.chosenDevice(AppSettings.soundOutputDevice, among: AudioDevice.outputs())?.uid ?? ""
        let input = role.records ? Self.chosenDevice(AppSettings.microphoneInputDevice, among: AudioDevice.inputs())?.uid ?? "" : ""
        guard output != outputUID || input != inputUID else { return }
        restartEngine()
    }

    private func restartEngine() {
        stopEngine()
        engine = AVAudioEngine()
        startEngine()
    }

    private func startEngine() {
        let output = Self.chosenDevice(AppSettings.soundOutputDevice, among: AudioDevice.outputs())
        outputUID = output?.uid ?? ""
        inputUID = ""
        if role.records {
            recordMicrophone()
        }
        if role.plays {
            playHostSound()
        }
        if let output {
            select(output, for: engine.outputNode, purpose: "Output")
        } else if !UserDefaults.standard.string(forKey: AppSettings.soundOutputDevice)!.isEmpty {
            Self.logger.notice("The chosen output device is not connected, so sound plays on the default output")
        }
        start()
        // A device that changes its format or goes away stops the engine.
        // The microphone's format may change with it, so a recording engine starts over.
        configurationObserver = NotificationCenter.default.addObserver(
            forName: .AVAudioEngineConfigurationChange,
            object: engine,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                if self.role.records {
                    self.restartEngine()
                } else {
                    self.start()
                }
            }
        }
    }

    private func playHostSound() {
        let pull = SoundPull(sessionID: sessionID, channels: Int(soundFormat.channelCount))
        let source = AVAudioSourceNode(format: soundFormat, renderBlock: hostSoundRenderBlock(pull))
        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: soundFormat)
        engine.mainMixerNode.outputVolume = volume
    }

    /// Taps the input node, after turning on voice processing when the role
    /// asks for echo cancellation. Voice processing covers the output node
    /// too, so it has to start before anything connects.
    private func recordMicrophone() {
        let input = engine.inputNode
        if role.cancelsEcho {
            do {
                try input.setVoiceProcessingEnabled(true)
                // Other apps' sound keeps its volume while the microphone runs.
                input.voiceProcessingOtherAudioDuckingConfiguration = AVAudioVoiceProcessingOtherAudioDuckingConfiguration(
                    enableAdvancedDucking: false,
                    duckingLevel: .min
                )
            } catch {
                Self.logger.error("Echo cancellation did not start: \(error)")
            }
        }
        if let device = Self.chosenDevice(AppSettings.microphoneInputDevice, among: AudioDevice.inputs()) {
            inputUID = device.uid
            select(device, for: input, purpose: "Input")
        } else if !UserDefaults.standard.string(forKey: AppSettings.microphoneInputDevice)!.isEmpty {
            Self.logger.notice("The chosen input device is not connected, so the microphone records from the default input")
        }
        let format = input.outputFormat(forBus: 0)
        guard format.sampleRate > 0, format.channelCount > 0 else {
            Self.logger.error("The Mac has no audio input to record the microphone from")
            return
        }
        Self.logger.notice("Microphone records at \(format.sampleRate) Hz with \(format.channelCount) channels, echo cancellation \(self.role.cancelsEcho)")
        let tap = MicrophoneTap(sessionID: sessionID, inputFormat: format)
        input.installTap(onBus: 0, bufferSize: AVAudioFrameCount(format.sampleRate / 100), format: format, block: microphoneTapBlock(tap))
    }

    private func stopEngine() {
        if let configurationObserver {
            NotificationCenter.default.removeObserver(configurationObserver)
        }
        configurationObserver = nil
        engine.stop()
    }

    private func select(_ device: AudioDevice, for node: AVAudioIONode, purpose: String) {
        do {
            try node.auAudioUnit.setDeviceID(device.id)
        } catch {
            Self.logger.error("\(purpose, privacy: .public) device \(device.name, privacy: .public) could not be selected: \(error)")
        }
    }

    private func start() {
        do {
            try engine.start()
        } catch {
            Self.logger.error("The audio engine did not start: \(error)")
        }
    }
}

/// Pulls interleaved frames from the core and splits them into the engine's
/// channel buffers. The scratch buffer exists before the render thread runs,
/// because the render thread must not allocate.
private final class SoundPull: @unchecked Sendable {
    private static let scratchFrames = 1024
    private let sessionID: UInt64
    private let channels: Int
    private let scratch: UnsafeMutablePointer<Float>

    init(sessionID: UInt64, channels: Int) {
        self.sessionID = sessionID
        self.channels = channels
        scratch = UnsafeMutablePointer<Float>.allocate(capacity: Self.scratchFrames * channels)
    }

    deinit {
        scratch.deallocate()
    }

    func render(frames: Int, into buffers: UnsafeMutableAudioBufferListPointer) {
        var done = 0
        while done < frames {
            let count = min(Self.scratchFrames, frames - done)
            arc_client_read_audio(sessionID, scratch, count, channels)
            for channel in 0..<channels {
                let output = buffers[channel].mData!.assumingMemoryBound(to: Float.self)
                for frame in 0..<count {
                    output[done + frame] = scratch[channels * frame + channel]
                }
            }
            done += count
        }
    }
}

/// A top-level function, because a closure written inside the main actor
/// class would inherit its isolation, and the render thread is not the main thread.
private func hostSoundRenderBlock(_ pull: SoundPull) -> AVAudioSourceNodeRenderBlock {
    { _, _, frameCount, audioBufferList in
        pull.render(frames: Int(frameCount), into: UnsafeMutableAudioBufferListPointer(audioBufferList))
        return noErr
    }
}

/// Converts the microphone's buffers to mono at 48 kHz and passes them to
/// the core. The engine calls the tap on one of its own threads, which may
/// allocate.
private final class MicrophoneTap: @unchecked Sendable {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "sound")
    private static let format = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 1)!
    private let sessionID: UInt64
    private let converter: AVAudioConverter
    /// The buffer the converter takes next, set only during a conversion.
    private var pending: AVAudioPCMBuffer?
    /// The first buffer's length goes to the log, because it adds to the microphone's latency.
    private var hasLoggedLength = false

    init(sessionID: UInt64, inputFormat: AVAudioFormat) {
        self.sessionID = sessionID
        converter = AVAudioConverter(from: inputFormat, to: Self.format)!
        converter.downmix = true
    }

    func receive(_ buffer: AVAudioPCMBuffer) {
        if !hasLoggedLength {
            hasLoggedLength = true
            Self.logger.notice("Microphone buffers hold \(buffer.frameLength) frames")
        }
        let capacity = (Double(buffer.frameLength) * Self.format.sampleRate / buffer.format.sampleRate).rounded(.up)
        let converted = AVAudioPCMBuffer(pcmFormat: Self.format, frameCapacity: AVAudioFrameCount(capacity) + 1)!
        // The converter keeps its resampler state between buffers when the
        // input block says that no more data is there for now.
        pending = buffer
        var error: NSError?
        converter.convert(to: converted, error: &error) { [self] _, status in
            guard let input = pending else {
                status.pointee = .noDataNow
                return nil
            }
            pending = nil
            status.pointee = .haveData
            return input
        }
        if let error {
            Self.logger.error("Microphone samples did not convert: \(error)")
            return
        }
        arc_client_write_microphone(sessionID, converted.floatChannelData![0], Int(converted.frameLength))
    }
}

/// A top-level function for the same reason as `hostSoundRenderBlock`.
private func microphoneTapBlock(_ tap: MicrophoneTap) -> AVAudioNodeTapBlock {
    { buffer, _ in
        tap.receive(buffer)
    }
}

