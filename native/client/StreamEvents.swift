// SPDX-License-Identifier: MPL-2.0
import Foundation

enum AccessRole: Sendable { case owner, controller, viewer }
enum VideoCodecKind: UInt32, Sendable { case h264 = 1, hevc, av1 }
enum ColorFormat: Sendable { case yuv420Bit8, yuv444Bit8, yuv420Bit10, yuv444Bit10 }
enum VirtualDisplayAbsence: Sendable { case notInstalled, turnedOff, driverFailed }

struct HostMonitorInfo: Hashable, Sendable {
    let index: UInt32
    let name: String
    let width, height, refreshMhz, scalePercent: UInt32
    let x, y: Int32
    let primary, isVirtual: Bool

    fileprivate init(_ value: ArcHostMonitor) {
        index = value.index
        name = String(cString: value.name)
        width = value.width
        height = value.height
        refreshMhz = value.refresh_mhz
        scalePercent = value.scale_percent
        x = value.x
        y = value.y
        primary = value.primary
        isVirtual = value.is_virtual
    }
}

struct VirtualDisplayOffer: Hashable, Sendable {
    let maxDisplays, maxWidth, maxHeight, defaultScalePercent: UInt32
    let keepsAfterDisconnect: Bool
}

struct StreamedDisplayInfo: Hashable, Sendable {
    let display, monitorIndex: UInt32
    let codec: VideoCodecKind
    let width, height, refreshMhz: UInt32
    let isVirtual: Bool
    let encoder: String
    let colorFormat: ColorFormat
    let hdr, resolutionSetByApp: Bool
    let resolutionAppName: String

    fileprivate init(_ value: ArcStreamedDisplay) {
        display = value.display
        monitorIndex = value.monitor_index
        codec = VideoCodecKind(rawValue: value.codec)!
        width = value.width
        height = value.height
        refreshMhz = value.refresh_mhz
        isVirtual = value.is_virtual
        encoder = String(cString: value.encoder)
        colorFormat = switch (value.chroma_444, value.ten_bit) {
        case (false, false): .yuv420Bit8
        case (false, true): .yuv420Bit10
        case (true, false): .yuv444Bit8
        case (true, true): .yuv444Bit10
        }
        hdr = value.hdr
        resolutionSetByApp = value.resolution_set_by_app
        resolutionAppName = String(cString: value.resolution_app_name)
    }
}

struct LockKeyState: Hashable, Sendable {
    let capsLock, numLock, scrollLock: Bool
}

struct CaptureHint: Hashable, Sendable {
    let capture, cursorConfined, cursorHidden, fullscreenWindow: Bool
}

/// Ordered state changes for a stream. Media uses the separate sink.
enum StreamEvent: Sendable {
    case participants([SessionParticipant])
    case partnerPointer(ParticipantPlacement)
    case cursor(CursorShape)
    case cursorHash(UInt64)
    case cursorPosition(CursorPlacement)
    case hostLog(name: String, size: UInt64, text: String)
    case endWarning(reason: SessionEndWarningReason, secondsLeft: UInt32, withdrawn: Bool)
    case statistics(StreamStatistics)
    case interrupted(Bool)
    case hostError(String)
    case consoleSignInResult(signedIn: Bool, message: String)
    case sharing(SharingEvent)
    case connecting
    case compareHostKey(HostKey)
    case awaitingSignIn(host: HostIdentity, options: [SignInOption])
    case awaitingApproval
    case signInFailed(failure: SignInFailure, message: String, retryAfterSeconds: UInt32)
    case signedIn(account: String, role: AccessRole, monitors: [HostMonitorInfo], macAddresses: [String],
                  virtualDisplay: VirtualDisplayOffer?, virtualDisplayAbsence: VirtualDisplayAbsence?,
                  penInput: Bool, touchInput: Bool, gamepadInput: Bool, hostChoosesCodec: Bool, consoleSignIn: Bool)
    case displayOffer(monitors: [HostMonitorInfo], virtualDisplay: VirtualDisplayOffer?,
                      virtualDisplayAbsence: VirtualDisplayAbsence?)
    case streaming(displays: [StreamedDisplayInfo], monitors: [HostMonitorInfo], virtualDisplays: Bool, notice: String)
    case audioEndpoints([HostAudioEndpoint], HostMicrophoneCable?)
    case inputOwnership(Bool)
    case gamepadStatus(index: UInt32, attached: Bool, emulated: GamepadKind, message: String)
    case gamepadFeedback(GamepadFeedback)
    case lockKeys(LockKeyState)
    case captureHint(CaptureHint)
    case microphoneSending(Bool)
    case microphoneUnavailable(String)
    case reconnecting(attempt: UInt32, reason: String)
    case closed(end: SessionEnd, error: String?)
}

final class StreamEvents: Sendable {
    // Presenters must reset timing before the next connection delivers a frame.
    // The delegate can dispatch UI work after performing this synchronous step.
    private let deliver: @Sendable (StreamEvent) -> Void

    init(deliver: @escaping @Sendable (StreamEvent) -> Void) {
        self.deliver = deliver
    }

    private static func owner(_ raw: UnsafeMutableRawPointer?) -> StreamEvents {
        Unmanaged<StreamEvents>.fromOpaque(raw!).takeUnretainedValue()
    }

    func signInCallbacks() -> ArcSignInCallbacks {
        ArcSignInCallbacks(
            context: Unmanaged.passUnretained(self).toOpaque(),
            compare_key: { raw, key in
                StreamEvents.owner(raw).deliver(.compareHostKey(HostKey(key!.pointee)))
            },
            ready: { raw, key, name, mac, options, count in
                let host = HostIdentity(name: String(cString: name!), platform: mac ? .mac : .windows,
                                        key: HostKey(key!.pointee))
                let methods = UnsafeBufferPointer(start: options, count: count).map(SignInOption.init)
                StreamEvents.owner(raw).deliver(.awaitingSignIn(host: host, options: methods))
            },
            awaiting_approval: { raw in
                StreamEvents.owner(raw).deliver(.awaitingApproval)
            },
            failed: { raw, failure, message, seconds in
                StreamEvents.owner(raw).deliver(.signInFailed(failure: SignInFailure(failure),
                    message: String(cString: message!), retryAfterSeconds: seconds))
            })
    }

    func callbacks() -> ArcStreamCallbacks {
        ArcStreamCallbacks(
            context: Unmanaged.passUnretained(self).toOpaque(),
            connecting: { raw in
                StreamEvents.owner(raw).deliver(.connecting)
            },
            signed_in: { raw, info in
                StreamEvents.owner(raw).login(info!.pointee)
            },
            streaming: { raw, info in
                let value = info!.pointee
                let displays = UnsafeBufferPointer(start: value.displays, count: value.display_count)
                let monitors = UnsafeBufferPointer(start: value.monitors, count: value.monitor_count)
                StreamEvents.owner(raw).deliver(.streaming(
                    displays: displays.map(StreamedDisplayInfo.init), monitors: monitors.map(HostMonitorInfo.init),
                    virtualDisplays: value.virtual_displays, notice: String(cString: value.notice)))
            },
            audio_endpoints: { raw, items, count, cable in
                let endpoints = UnsafeBufferPointer(start: items, count: count).map {
                    HostAudioEndpoint(id: String(cString: $0.id), name: String(cString: $0.name),
                                      isDefault: $0.is_default)
                }
                let microphone = cable.map {
                    HostMicrophoneCable(renderName: String(cString: $0.pointee.render_name),
                                        captureName: String(cString: $0.pointee.capture_name))
                }
                StreamEvents.owner(raw).deliver(.audioEndpoints(endpoints, microphone))
            },
            input_ownership: { raw, granted in
                StreamEvents.owner(raw).deliver(.inputOwnership(granted))
            },
            lock_keys: { raw, caps, num, scroll in
                StreamEvents.owner(raw).deliver(.lockKeys(LockKeyState(capsLock: caps, numLock: num, scrollLock: scroll)))
            },
            capture_hint: { raw, capture, confined, hidden, fullscreen in
                StreamEvents.owner(raw).deliver(.captureHint(CaptureHint(
                    capture: capture, cursorConfined: confined, cursorHidden: hidden, fullscreenWindow: fullscreen)))
            },
            gamepad_status: { raw, index, attached, kind, message in
                StreamEvents.owner(raw).deliver(.gamepadStatus(index: index, attached: attached,
                    emulated: GamepadKind(kind), message: String(cString: message!)))
            },
            gamepad_feedback: { raw, feedback in
                StreamEvents.owner(raw).deliver(.gamepadFeedback(GamepadFeedback(feedback!.pointee)))
            },
            microphone_sending: { raw, sending in
                StreamEvents.owner(raw).deliver(.microphoneSending(sending))
            },
            microphone_unavailable: { raw, reason in
                StreamEvents.owner(raw).deliver(.microphoneUnavailable(String(cString: reason!)))
            },
            reconnecting: { raw, attempt, reason in
                StreamEvents.owner(raw).deliver(
                    .reconnecting(attempt: attempt, reason: String(cString: reason!)))
            },
            closed: { raw, reason, error, pinned, presented in
                let end = SessionEnd(reason, pinned: pinned, presented: presented)
                StreamEvents.owner(raw).deliver(.closed(end: end, error: error.map { String(cString: $0) }))
            },
            sharing: { raw, info in
                StreamEvents.owner(raw).deliver(.sharing(SharingEvent(info!.pointee)))
            },
            participants: { raw, entries, count in
                let list = UnsafeBufferPointer(start: entries, count: count).map(SessionParticipant.init)
                StreamEvents.owner(raw).deliver(.participants(list))
            },
            partner_pointer: { raw, participant, display, x, y, visible in
                StreamEvents.owner(raw).deliver(.partnerPointer(ParticipantPlacement(
                    participant: participant, display: display, x: x, y: y, visible: visible)))
            },
            cursor: { raw, hash, image in
                let event = image.map { StreamEvent.cursor(CursorShape(hash: hash, image: $0.pointee)) }
                StreamEvents.owner(raw).deliver(event ?? .cursorHash(hash))
            },
            cursor_position: { raw, display, x, y, visible in
                StreamEvents.owner(raw).deliver(.cursorPosition(
                    CursorPlacement(display: display, x: x, y: y, visible: visible)))
            },
            host_log: { raw, name, size, bytes, count in
                let text = String(decoding: UnsafeBufferPointer(start: bytes, count: count), as: UTF8.self)
                StreamEvents.owner(raw).deliver(.hostLog(name: String(cString: name!), size: size, text: text))
            },
            end_warning: { raw, reason, seconds, withdrawn in
                StreamEvents.owner(raw).deliver(.endWarning(
                    reason: reason == ARC_IDLE_TIMEOUT ? .idleTimeout : .timeLimit,
                    secondsLeft: seconds, withdrawn: withdrawn))
            },
            statistics: { raw, report in
                StreamEvents.owner(raw).deliver(.statistics(StreamStatistics(report!.pointee)))
            },
            interrupted: { raw, silent in
                StreamEvents.owner(raw).deliver(.interrupted(silent))
            },
            host_error: { raw, message in
                StreamEvents.owner(raw).deliver(.hostError(String(cString: message!)))
            },
            console_result: { raw, signedIn, message in
                StreamEvents.owner(raw).deliver(.consoleSignInResult(signedIn: signedIn, message: String(cString: message!)))
            })
    }

    private func login(_ value: ArcLogin) {
        let role = AccessRole(value.role)
        let absence: VirtualDisplayAbsence? = switch value.absence {
        case ARC_VIRTUAL_NOT_INSTALLED: .notInstalled
        case ARC_VIRTUAL_TURNED_OFF: .turnedOff
        case ARC_VIRTUAL_DRIVER_FAILED: .driverFailed
        default: nil
        }
        let offer = value.max_virtual_displays == 0 ? nil : VirtualDisplayOffer(
            maxDisplays: value.max_virtual_displays, maxWidth: value.max_width, maxHeight: value.max_height,
            defaultScalePercent: value.default_scale_percent, keepsAfterDisconnect: value.keeps_after_disconnect)
        let monitors = UnsafeBufferPointer(start: value.monitors, count: value.monitor_count)
        if value.renewed_offer {
            deliver(.displayOffer(monitors: monitors.map(HostMonitorInfo.init), virtualDisplay: offer,
                                  virtualDisplayAbsence: absence))
            return
        }
        let macs = UnsafeBufferPointer(start: value.adapters, count: value.adapter_count)
        deliver(.signedIn(
            account: String(cString: value.account), role: role, monitors: monitors.map(HostMonitorInfo.init),
            macAddresses: macs.map { String(cString: $0!) }, virtualDisplay: offer, virtualDisplayAbsence: absence,
            penInput: value.pen_input, touchInput: value.touch_input, gamepadInput: value.gamepad_input,
            hostChoosesCodec: value.host_chooses_codec, consoleSignIn: value.console_sign_in))
    }
}
