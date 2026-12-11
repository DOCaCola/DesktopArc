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
/// pulls the samples from the core on its render thread.
@MainActor
final class SoundOutput {
    private static let logger = Logger(subsystem: "org.desktoparc.client", category: "sound")

    private let engine = AVAudioEngine()
    private var configurationObserver: NSObjectProtocol?

    /// Plays on the device with this UID, or on the system's default output when the UID is empty.
    init(sessionID: UInt64, deviceUID: String) {
        let format = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2)!
        let source = AVAudioSourceNode(format: format, renderBlock: hostSoundRenderBlock(SoundPull(sessionID: sessionID)))
        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: format)
        if !deviceUID.isEmpty {
            select(deviceUID)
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

    func setVolume(_ volume: Double, muted: Bool) {
        engine.mainMixerNode.outputVolume = muted ? 0 : Float(volume)
    }

    func stop() {
        if let configurationObserver {
            NotificationCenter.default.removeObserver(configurationObserver)
        }
        configurationObserver = nil
        engine.stop()
    }

    /// A chosen device that is not connected leaves the sound on the system's default output.
    private func select(_ uid: String) {
        guard let device = OutputDevice.all().first(where: { $0.uid == uid }) else {
            Self.logger.notice("The chosen output device is not connected, so sound plays on the default output")
            return
        }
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
