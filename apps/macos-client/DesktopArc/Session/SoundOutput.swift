// SPDX-License-Identifier: MPL-2.0

import AVFoundation
import arc_clientFFI
import CoreAudio
import os

/// An output device of the Mac. The UID stays the same across restarts.
struct OutputDevice: Hashable {
    let id: AudioDeviceID
    let uid: String
    let name: String

    /// Every device with output channels, in the order Core Audio lists them.
    static func all() -> [OutputDevice] {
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
        return ids.filter(hasOutput).compactMap { id in
            guard let uid = string(kAudioDevicePropertyDeviceUID, of: id),
                  let name = string(kAudioObjectPropertyName, of: id)
            else {
                return nil
            }
            return OutputDevice(id: id, uid: uid, name: name)
        }
    }

    private static func hasOutput(_ id: AudioDeviceID) -> Bool {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreams,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        return AudioObjectGetPropertyDataSize(id, &address, 0, nil, &size) == noErr && size > 0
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

/// Plays the host's sound of one session, design document 13. The engine
/// pulls the samples from the core on its render thread. It plays on the
/// output device of the settings, and moves when the user picks another
/// device or when the chosen device connects or goes away.
@MainActor
final class SoundOutput {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "sound")
    private static let format = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2)!
    private static var devicesAddress = AudioObjectPropertyAddress(
        mSelector: kAudioHardwarePropertyDevices,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain
    )

    private let sessionID: UInt64
    private var engine = AVAudioEngine()
    /// UID of the device the engine plays on, empty for the system's default output.
    private var deviceUID = ""
    private var volume: Float = 1
    private var configurationObserver: NSObjectProtocol?
    private var settingsObserver: NSObjectProtocol?
    private var devicesListener: AudioObjectPropertyListenerBlock?

    init(sessionID: UInt64) {
        self.sessionID = sessionID
        startEngine(on: Self.chosenDevice())
        settingsObserver = NotificationCenter.default.addObserver(
            forName: UserDefaults.didChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.followChosenDevice() }
        }
        let devicesListener: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            MainActor.assumeIsolated { self?.followChosenDevice() }
        }
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &Self.devicesAddress, .main, devicesListener)
        self.devicesListener = devicesListener
    }

    func setVolume(_ volume: Double, muted: Bool) {
        self.volume = muted ? 0 : Float(volume)
        engine.mainMixerNode.outputVolume = self.volume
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

    /// The chosen device when it is connected, nil for the system's default output.
    private static func chosenDevice() -> OutputDevice? {
        let chosen = UserDefaults.standard.string(forKey: AppSettings.soundOutputDevice)!
        guard !chosen.isEmpty else { return nil }
        return OutputDevice.all().first { $0.uid == chosen }
    }

    private func followChosenDevice() {
        let device = Self.chosenDevice()
        guard (device?.uid ?? "") != deviceUID else { return }
        stopEngine()
        engine = AVAudioEngine()
        startEngine(on: device)
    }

    private func startEngine(on device: OutputDevice?) {
        deviceUID = device?.uid ?? ""
        let source = AVAudioSourceNode(format: Self.format, renderBlock: hostSoundRenderBlock(SoundPull(sessionID: sessionID)))
        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: Self.format)
        engine.mainMixerNode.outputVolume = volume
        if let device {
            select(device)
        } else if !UserDefaults.standard.string(forKey: AppSettings.soundOutputDevice)!.isEmpty {
            Self.logger.notice("The chosen output device is not connected, so sound plays on the default output")
        }
        start()
        // A device that changes its format or goes away stops the engine.
        configurationObserver = NotificationCenter.default.addObserver(
            forName: .AVAudioEngineConfigurationChange,
            object: engine,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.start() }
        }
    }

    private func stopEngine() {
        if let configurationObserver {
            NotificationCenter.default.removeObserver(configurationObserver)
        }
        configurationObserver = nil
        engine.stop()
    }

    private func select(_ device: OutputDevice) {
        do {
            try engine.outputNode.auAudioUnit.setDeviceID(device.id)
        } catch {
            Self.logger.error("Output device \(device.name, privacy: .public) could not be selected: \(error)")
        }
    }

    private func start() {
        do {
            try engine.start()
        } catch {
            Self.logger.error("Sound output did not start: \(error)")
        }
    }
}

/// Pulls interleaved stereo from the core and splits it into the engine's
/// two channel buffers. The scratch buffer exists before the render thread
/// runs, because the render thread must not allocate.
private final class SoundPull: @unchecked Sendable {
    private static let scratchFrames = 1024
    private let sessionID: UInt64
    private let scratch = UnsafeMutablePointer<Float>.allocate(capacity: scratchFrames * 2)

    init(sessionID: UInt64) {
        self.sessionID = sessionID
    }

    deinit {
        scratch.deallocate()
    }

    func render(frames: Int, into buffers: UnsafeMutableAudioBufferListPointer) {
        let left = buffers[0].mData!.assumingMemoryBound(to: Float.self)
        let right = buffers[1].mData!.assumingMemoryBound(to: Float.self)
        var done = 0
        while done < frames {
            let count = min(Self.scratchFrames, frames - done)
            arc_client_read_audio(sessionID, scratch, count)
            for frame in 0..<count {
                left[done + frame] = scratch[2 * frame]
                right[done + frame] = scratch[2 * frame + 1]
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
