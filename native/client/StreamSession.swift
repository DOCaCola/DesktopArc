// SPDX-License-Identifier: MPL-2.0
import Foundation

/// A stream of the selected host displays. The same handle survives temporary
/// transport loss. A stopped or rejected session cannot be reused.
/// Calls into the blocking transport run
/// on a dedicated queue. The native stop request is safe from any thread.
final class StreamSession: GameControllerSession, @unchecked Sendable {
    enum Failure: Error {
        case initialization
        case connection(String)
    }

    enum Authentication: Sendable { case paired, interactive }

    enum Destination: Sendable {
        case direct(host: String, port: UInt16, fingerprint: String?, keyPath: String)
        case brokered(account: BrokerAccount, deviceID: String, fingerprint: String, bind: String? = nil)
    }

    let handle: OpaquePointer
    private let events: StreamEvents
    let id: UInt64
    /// Key codes of the modifier keys the host holds down. All displays of
    /// the session share the host's keyboard.
    @MainActor var heldModifierKeys: Set<UInt16> = []
    var feedbackStats: ArcFeedbackStats { arc_stream_feedback_stats(handle) }

    init(deviceName: String = ProcessInfo.processInfo.hostName,
         codec: CodecPreference = .automatic, colorFormat: ColorFormat = .yuv420Bit8,
         decoders: [DecoderFormat] = DecoderFormats.supported, speakers: SpeakerLayout = .stereo,
         screens: [ClientScreenInfo] = [], sharing: (any SharingDelegate)? = nil,
         authentication: Authentication = .paired, chooseDisplays: Bool = false,
         onState: @escaping @Sendable (StreamEvent) -> Void) throws {
        let events = StreamEvents { event in
            if case let .sharing(update) = event, let sharing {
                update.deliver(to: sharing)
            } else {
                onState(event)
            }
        }
        var callbacks = events.callbacks()
        var signIn = events.signInCallbacks()
        let formats = decoders.map { ArcDecoderFormat(codec: $0.codec.rawValue, format: $0.format.native) }
        let created = deviceName.withCString { name in
            formats.withUnsafeBufferPointer { formats in
                screens.map(\.native).withUnsafeBufferPointer { displays in
                    var profile = ArcStreamProfile(
                        device_name: name, preferred_codec: codec.rawValue, color_format: colorFormat.native,
                        audio_channels: speakers.rawValue, decoders: formats.baseAddress, decoder_count: formats.count,
                        screens: displays.baseAddress, screen_count: displays.count, client_platform: ARC_KEY_MAC,
                        sign_in: nil, choose_displays: chooseDisplays)
                    return withUnsafePointer(to: &signIn) { methods in
                        profile.sign_in = authentication == .interactive ? methods : nil
                        return arc_stream_create(&profile, &callbacks)
                    }
                }
            }
        }
        guard let session = created else { throw Failure.initialization }
        self.events = events
        handle = session
        id = arc_stream_id(session)
    }

    deinit {
        arc_stream_destroy(handle)
    }

    @discardableResult
    func setVideoSettings(settings: VideoSettings) -> Bool {
        let rate: (ArcBandwidthMode, UInt32) = switch settings.bandwidth {
        case .automatic: (ARC_RATE_AUTOMATIC, 0)
        case .automaticWithLimit(let kbps): (ARC_RATE_LIMITED, kbps)
        case .fixed(let kbps): (ARC_RATE_FIXED, kbps)
        }
        let quality: ArcQuality = switch settings.quality {
        case .balanced: ARC_BALANCED
        case .smoothness: ARC_SMOOTHNESS
        case .sharpness: ARC_SHARPNESS
        }
        return arc_stream_video_settings(handle, rate.0, rate.1, quality, settings.frameRateLimit)
    }

    @discardableResult
    func setAudioSettings(settings: AudioSettings) -> Bool {
        arc_stream_audio_settings(handle, settings.enabled, settings.highQuality, settings.endpointId ?? "",
                                  settings.syncDelayMs, settings.lowLatency)
    }

    @discardableResult
    func requestHostDisplays(monitorIndexes: [UInt32]) -> Bool {
        monitorIndexes.withUnsafeBufferPointer {
            arc_stream_host_displays(handle, $0.baseAddress, $0.count)
        }
    }

    @discardableResult
    func requestVirtualDisplays(displays: [PlacedVirtualDisplay], anticipatedSizes: [VirtualDisplaySize],
                                keepAfterDisconnect: Bool, fitRunningModes: Bool) -> Bool {
        let placed = displays.map { ArcVirtualDisplay(size: $0.size.native, x: $0.x, y: $0.y) }
        return placed.withUnsafeBufferPointer { items in
            anticipatedSizes.map(\.native).withUnsafeBufferPointer { anticipated in
                arc_stream_virtual_displays(handle, items.baseAddress, items.count, anticipated.baseAddress,
                                            anticipated.count, keepAfterDisconnect, fitRunningModes)
            }
        }
    }

    /// The caller checks system permission first. The sending event
    /// controls when to install or remove the microphone tap.
    func setMicrophone(on: Bool) {
        arc_stream_microphone(handle, on)
    }

    func gamepadConnected(info: GamepadInfo) {
        _ = info.connect(to: handle)
    }

    func gamepadDisconnected(index: UInt32) {
        _ = arc_stream_gamepad_disconnected(handle, index)
    }

    func sendGamepad(input: GamepadInput) {
        _ = input.send(to: handle)
    }

    func setObserving(observing: Bool) {
        arc_stream_observe(handle, observing)
    }

    @discardableResult
    func setKeyboardProfile(profile: KeyboardProfile) -> Bool {
        let settings = ArcKeyboardSettings(layout: profile.layout == .mac ? ARC_KEY_MAC : ARC_KEY_WINDOWS,
                                           convert_shortcuts: profile.shortcutConversions,
                                           delay_modifiers: profile.delaysModifiers)
        let remaps = profile.remaps.map { ArcKeyRemap(source: $0.from, target_count: $0.to.count) }
        return remaps.withUnsafeBufferPointer { entries in
            profile.remaps.flatMap(\.to).withUnsafeBufferPointer { keys in
                arc_stream_keyboard(handle, settings, entries.baseAddress, entries.count,
                                    ArcKeyList(keys: keys.baseAddress, count: keys.count))
            }
        }
    }

    @discardableResult
    func sendKey(usage: UInt16, down: Bool) -> Bool {
        arc_stream_key(handle, usage, down)
    }

    @discardableResult
    func sendKeyCombination(usages: [UInt16]) -> Bool {
        usages.withUnsafeBufferPointer {
            arc_stream_combination(handle, ArcKeyList(keys: $0.baseAddress, count: $0.count))
        }
    }

    @discardableResult
    func consoleSignIn(userName: String, password: String) -> Bool {
        guard !userName.utf8.contains(0), !password.utf8.contains(0) else { return false }
        return arc_stream_console_sign_in(handle, userName, password)
    }

    @discardableResult
    func secureAttention() -> Bool {
        arc_stream_secure_attention(handle)
    }

    @discardableResult
    func sendFocusCapsLock(capsLock: Bool) -> Bool {
        arc_stream_focus_caps_lock(handle, capsLock)
    }

    @discardableResult
    func sendText(text: String) -> Bool {
        text.unicodeScalars.map(\.value).withUnsafeBufferPointer {
            arc_stream_text(handle, $0.baseAddress, $0.count)
        }
    }

    @discardableResult
    func pointerLeft(display: UInt32) -> Bool {
        arc_stream_pointer_left(handle, display)
    }

    @discardableResult
    func removeMyAccess() -> Bool {
        arc_stream_remove_my_access(handle)
    }

    @discardableResult
    func requestHostLog() -> Bool {
        arc_stream_request_host_log(handle)
    }

    @discardableResult
    func sendPointer(display: UInt32, x: UInt16, y: UInt16) -> Bool {
        arc_stream_pointer(handle, display, x, y)
    }

    @discardableResult
    func sendRelativeMotion(display: UInt32, dx: Int32, dy: Int32) -> Bool {
        arc_stream_move(handle, display, dx, dy)
    }

    @discardableResult
    func sendButton(display: UInt32, button: UInt16, down: Bool, x: UInt16, y: UInt16) -> Bool {
        arc_stream_button(handle, display, x, y, button, down)
    }

    @discardableResult
    func sendWheel(display: UInt32, axis: UInt16, delta: Int32) -> Bool {
        arc_stream_wheel(handle, display, axis, delta)
    }

    @discardableResult
    func sendPen(sample: PenSample) -> Bool {
        arc_stream_pen(handle, ArcPenSample(display: sample.display, x: sample.x, y: sample.y,
                                           pressure: sample.pressure, rotation: sample.rotation,
                                           tilt_x: sample.tiltX, tilt_y: sample.tiltY,
                                           touching: sample.touching, barrel: sample.barrel,
                                           inverted: sample.inverted))
    }

    @discardableResult
    func sendPenLeave(display: UInt32) -> Bool {
        arc_stream_pen_leave(handle, display)
    }

    @discardableResult
    func sendTouch(contacts: [TouchContact]) -> Bool {
        contacts.map { ArcTouchContact(display: $0.display, x: $0.x, y: $0.y, id: $0.id) }
            .withUnsafeBufferPointer { arc_stream_touch(handle, $0.baseAddress, $0.count) }
    }

    @discardableResult
    func releaseAll() -> Bool {
        arc_stream_release_input(handle)
    }

    @discardableResult
    func setVideoPaused(display: UInt32, paused: Bool) -> Bool {
        arc_stream_video_paused(handle, display, paused)
    }

    func requestKeyframe(display: UInt32) {
        arc_stream_request_keyframe(handle, display)
    }

    func disconnect() {
        arc_stream_stop(handle)
    }

    /// Connections that still run, including those whose window has closed.
    private static let connections = DispatchGroup()

    /// Waits until every stopped session has told its host that it ends.
    /// Finishing a connection never needs the main thread.
    @discardableResult
    static func waitForConnections(timeout: DispatchTimeInterval) -> Bool {
        connections.wait(timeout: .now() + timeout) == .success
    }

    func run(_ destination: Destination) async throws {
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (reply: CheckedContinuation<Void, Error>) in
                let queue = DispatchQueue(label: "DesktopArc.Stream", qos: .userInitiated)
                queue.async(group: Self.connections) { [self] in
                    defer { withExtendedLifetime(self) {} }
                    let error: UnsafePointer<CChar>?
                    switch destination {
                    case let .direct(host, port, fingerprint, keyPath):
                        if let fingerprint {
                            error = arc_stream_run_direct(handle, host, port, fingerprint, keyPath)
                        } else {
                            error = arc_stream_run_direct(handle, host, port, nil, keyPath)
                        }
                    case let .brokered(account, deviceID, fingerprint, bind):
                        error = withExtendedLifetime(account) {
                            arc_stream_run_brokered(handle, account.handle, deviceID, bind, fingerprint)
                        }
                    }
                    if let error {
                        reply.resume(throwing: Failure.connection(String(cString: error)))
                    } else {
                        reply.resume()
                    }
                }
            }
        } onCancel: {
            self.disconnect()
        }
        try Task.checkCancellation()
    }
}
