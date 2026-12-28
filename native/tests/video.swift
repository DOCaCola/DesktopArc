// SPDX-License-Identifier: MPL-2.0
import Foundation
import Metal
import VideoToolbox

final class RecordedStates: @unchecked Sendable {
    private let lock = NSLock()
    private var values: [StreamEvent] = []
    func receive(_ state: StreamEvent) { lock.withLock { values.append(state) } }
    func snapshot() -> [StreamEvent] { lock.withLock { values } }
}

private final class Decoders: Sendable {
    let events: RecordedStates
    let displays: [VideoDecoder]
    let session: StreamSession?
    let expectedCodec: UInt32?
    let resume: Bool
    let expectedKey: String?
    let prompts: AsyncStream<StreamEvent>

    @MainActor
    init(expectedCodec: UInt32? = nil, resume: Bool = false, expectedKey: String? = nil) throws {
        self.expectedKey = expectedKey
        let (prompts, continuation) = AsyncStream<StreamEvent>.makeStream()
        self.prompts = prompts
        let record = RecordedStates()
        self.events = record
        self.resume = resume
        self.expectedCodec = expectedCodec
        let decoders = (0..<3).map { display in
            VideoDecoder(presenter: VideoPresenter(), onVideoSize: { size in
                precondition(size == CGSize(width: 320, height: 192))
            }, onKeyframeNeeded: {
                fatalError("Decoder requested a replacement frame for display \(display)")
            })
        }
        displays = decoders
        if expectedCodec != nil {
            session = try Self.fixtureSession(record, decoders, expectedKey == nil ? nil : continuation)
        } else {
            session = nil
        }
    }

    // A fixed capability set makes the greeting independent of this machine's GPU.
    static func fixtureSession(_ record: RecordedStates, _ decoders: [VideoDecoder],
                               _ prompts: AsyncStream<StreamEvent>.Continuation?) throws -> StreamSession {
        try StreamSession(codec: .hevc, colorFormat: .yuv444Bit10, decoders: [
            DecoderFormat(codec: .h264, format: .yuv420Bit8), DecoderFormat(codec: .av1, format: .yuv420Bit8),
            DecoderFormat(codec: .hevc, format: .yuv444Bit10), DecoderFormat(codec: .hevc, format: .yuv420Bit8),
            DecoderFormat(codec: .hevc, format: .yuv444Bit8)
        ], speakers: .surround51, screens: [
            ClientScreenInfo(width: 2560, height: 1600, scalePercent: 200, refreshMhz: 90000, x: -2560, y: 0,
                             fullscreenWidth: 2560, fullscreenHeight: 1560, hdrHeadroomPercent: 400)
        ], authentication: prompts == nil ? .paired : .interactive, chooseDisplays: prompts != nil, onState: { state in
            switch state {
            case .connecting, .reconnecting:
                for decoder in decoders { decoder.presenter.connectionStarts() }
            default:
                break
            }
            record.receive(state)
            switch state {
            case .compareHostKey, .awaitingSignIn, .signInFailed, .signedIn, .streaming:
                prompts?.yield(state)
            case .closed:
                prompts?.finish()
            default:
                break
            }
        })
    }

    private static let deliver: ArcVideoCallback = { context, display, codec, key, time, data, size in
        let client = Unmanaged<Decoders>.fromOpaque(context!).takeUnretainedValue()
        if client.session != nil {
            guard case .streaming? = client.events.snapshot().last else {
                preconditionFailure("Frame arrived before its layout")
            }
        }
        let decoder = client.displays[Int(display)]
        let bytes = UnsafeRawBufferPointer(start: data, count: size)
        precondition(key && codec == (client.expectedCodec ?? (display + 1)))
        if client.resume && (time == 100000 || time == 200000) {
            client.session!.requestKeyframe(display: 0)
            return
        }
        precondition(time == (client.resume ? 300000 : 100000))
        if codec == 3 {
            decoder.decodeAV1(bytes, keyframe: key, captureMicroseconds: time)
        } else {
            decoder.decode(bytes, codec: VideoCodecID(rawValue: codec)!, keyframe: key, captureMicroseconds: time)
        }
        client.session?.disconnect()
    }

    func stream(directory: String) -> Bool {
        exercise_video(directory, Self.deliver, Unmanaged.passUnretained(self).toOpaque())
    }

    func stream(destination: StreamSession.Destination) async throws {
        defer { withExtendedLifetime(self) {} }
        let stream = session!
        var video = StreamSettings()
        video.bandwidth = .automaticWithLimit(mbps: 20)
        video.quality = .smoothness
        var sound = SoundSettings()
        sound.highQuality = true
        sound.hostOutputID = "speaker-1"
        sound.syncDelayMs = 40
        sound.lowLatency = true
        precondition(stream.setVideoSettings(settings: video.videoSettings(screenRate: 90)))
        precondition(stream.setAudioSettings(settings: sound.audioSettings))
        // This fixture signs in as a viewer. The request must never open the input ring.
        stream.setMicrophone(on: true)
        arc_client_set_video_sink(stream.id, Self.deliver, Unmanaged.passUnretained(self).toOpaque())
        if let expectedKey {
            // Answer from a different task, as a sign-in sheet would.
            let answers = Task {
                var resized = false
                func select(fit: Bool) {
                    let display = VirtualDisplaySize(width: fit ? 333 : 320, height: 192, refreshMhz: 60000,
                                                     scalePercent: 125)
                    let large = VirtualDisplaySize(width: 1920, height: 1080, refreshMhz: 120000, scalePercent: 150)
                    precondition(stream.requestVirtualDisplays(
                        displays: [PlacedVirtualDisplay(size: display, x: 0, y: 0)],
                        anticipatedSizes: [large], keepAfterDisconnect: true, fitRunningModes: fit))
                }
                for await prompt in prompts {
                    switch prompt {
                    case let .compareHostKey(key):
                        precondition(key.fingerprint == expectedKey && !key.fingerprintDisplay.isEmpty)
                        precondition(stream.confirmHostKey(key))
                    case let .awaitingSignIn(host, options):
                        precondition(host.key.fingerprint == expectedKey && !host.key.shortId.isEmpty)
                        precondition(host.name == "Test Host" && host.platform == .windows)
                        precondition(options == [.hostAccount, .pairedDevice])
                        precondition(stream.signIn(userName: "demo", password: "incorrect", pairDevice: true))
                    case let .signInFailed(failure, message, seconds):
                        precondition(failure == .wrongCredentials && message == "Wrong password" && seconds == 0)
                        precondition(stream.signIn(userName: "demo", password: "fixture", pairDevice: true))
                    case .signedIn:
                        select(fit: false)
                    case .streaming:
                        if !resized {
                            select(fit: true)
                            resized = true
                        }
                    default:
                        preconditionFailure("Unexpected sign-in prompt")
                    }
                }
            }
            defer { answers.cancel() }
            try await stream.run(destination)
            await answers.value
        } else {
            async let finished: Void = stream.run(destination)
            while events.snapshot().isEmpty { try await Task.sleep(for: .milliseconds(1)) }
            // The app blocks its main thread like this when it quits.
            let ended = await MainActor.run { StreamSession.waitForConnections(timeout: .seconds(20)) }
            precondition(ended)
            try await finished
        }
        var sequence = [String]()
        for state in events.snapshot() {
            switch state {
            case .connecting:
                sequence.append("connecting")
            case let .signedIn(account, role, monitors, macs, offer, absence, pen, touch, gamepad, codec, console):
                precondition(account == "Test" && role == .viewer && macs == ["00:1a:2b:3c:4d:ef"])
                precondition(monitors.count == 1 && monitors[0].name == "Fixture panel")
                precondition(monitors[0].x == -320 && monitors[0].scalePercent == 125 && monitors[0].primary)
                precondition(pen && touch && !gamepad && codec && !console)
                if expectedKey != nil {
                    precondition(offer?.maxDisplays == 1 && offer?.keepsAfterDisconnect == true && absence == nil)
                } else {
                    precondition(offer == nil && absence == .turnedOff)
                }
                sequence.append("login")
            case let .streaming(displays, monitors, virtual, notice):
                precondition(virtual == (expectedKey != nil) && notice == "Limited layout" && monitors.first?.index == 7)
                precondition(displays.first?.isVirtual == virtual && monitors.first?.isVirtual == virtual)
                precondition(displays.count == 1 && displays[0].monitorIndex == 7)
                precondition(displays[0].codec.rawValue == expectedCodec && displays[0].colorFormat == .yuv420Bit8)
                precondition(displays[0].encoder == "Fixture encoder" && displays[0].refreshMhz == 60000)
                sequence.append("layout")
            case let .audioEndpoints(outputs, cable):
                precondition(outputs == [HostAudioEndpoint(id: "speaker-1", name: "Speakers", isDefault: true)])
                precondition(cable?.renderName == "Cable in" && cable?.captureName == "Cable out")
                sequence.append("outputs")
            case let .inputOwnership(granted):
                precondition(!granted)
                sequence.append("viewer")
            case let .lockKeys(keys):
                precondition(keys == LockKeyState(capsLock: true, numLock: false, scrollLock: true))
                sequence.append("locks")
            case let .captureHint(hint):
                precondition(hint == CaptureHint(capture: true, cursorConfined: true, cursorHidden: false,
                                                 fullscreenWindow: true))
                sequence.append("capture")
            case .compareHostKey: sequence.append("compare")
            case .awaitingSignIn: sequence.append("options")
            case .signInFailed: sequence.append("retry")
            case .awaitingApproval:
                preconditionFailure("Unexpected sign-in result")
            case .displayOffer, .participants, .partnerPointer, .cursor, .cursorHash, .cursorPosition, .hostLog,
                 .endWarning, .statistics, .interrupted, .hostError, .consoleSignInResult:
                preconditionFailure("Unexpected session update during the single-frame fixture")
            case .sharing:
                preconditionFailure("A viewer must never receive clipboard or file content")
            case .gamepadStatus, .gamepadFeedback:
                preconditionFailure("A viewer must never receive gamepad events")
            case .microphoneSending, .microphoneUnavailable:
                preconditionFailure("A viewer must never negotiate microphone use")
            case let .reconnecting(attempt, reason):
                precondition(attempt > 0 && !reason.isEmpty)
                sequence.append("reconnect")
            case .closed(let end, let error):
                precondition(end == .disconnected && error == nil)
                sequence.append("closed")
            }
        }
        let active = ["outputs", "locks", "capture", "layout"]
        var expected = ["connecting"]
        if expectedKey != nil { expected += ["compare", "options", "retry"] }
        expected += ["viewer", "login"] + active
        if expectedKey != nil { expected.append("layout") }
        if resume {
            for _ in 0..<2 { expected += ["reconnect", "viewer"] + active }
        }
        expected.append("closed")
        precondition(sequence == expected, "Unexpected stream events: \(sequence)")
    }
}

private struct AccountCheck: AccountDelegate {
    enum Event: Sendable {
        case status(AccountStatus)
        case hosts([AccountHost])
    }
    let continuation: AsyncStream<Event>.Continuation
    func onStatus(status: AccountStatus) { continuation.yield(.status(status)) }
    func onHosts(hosts: [AccountHost]) { continuation.yield(.hosts(hosts)) }
    func onFailed(message: String) { fatalError(message) }

    @MainActor
    static func connect(_ settings: BrokerSettings, id: String, pin: String) async throws
        -> (BrokerAccount, AsyncStream<Event>.Iterator) {
        let (events, continuation) = AsyncStream<Event>.makeStream()
        var iterator = events.makeAsyncIterator()
        let account = try BrokerAccount.connect(settings: settings, delegate: Self(continuation: continuation))
        guard case .status(.connecting) = await iterator.next(isolation: #isolation),
              case let .status(.connected(info)) = await iterator.next(isolation: #isolation),
              case let .hosts(hosts) = await iterator.next(isolation: #isolation),
              hosts.count == 1, let host = hosts.first else {
            fatalError("Missing authenticated directory")
        }
        precondition(info.email == "demo@example.test" && info.displayName == "Demo")
        precondition(host.deviceId == id && host.name == "Probe Host" && host.fingerprint == pin)
        precondition(host.platform == .windows && !host.shortId.isEmpty && !host.fingerprintDisplay.isEmpty)
        precondition(host.online)
        return (account, iterator)
    }
}

@main
struct VideoCheck {
    @MainActor
    static func main() async throws {
        if CommandLine.arguments[1] == "status" {
            try StatusFixture.check()
            return
        }
        if CommandLine.arguments[1] == "sharing" {
            try SharingFixture.check()
            return
        }
        if CommandLine.arguments[1] == "keyboard" {
            try KeyboardFixture.check()
            return
        }
        if CommandLine.arguments[1] == "nearby" {
            try await NearbyFixture.check()
            return
        }
        if CommandLine.arguments[1] == "system-proxy" {
            await AccountFixture.checkProxySelection()
            return
        }
        guard MTLCreateSystemDefaultDevice() != nil else {
            print("This test needs a Metal device")
            exit(77)
        }
        let client: Decoders
        let formats = ["H.264", "HEVC", "AV1"]
        let args = CommandLine.arguments
        let names: [String]
        if args[1] == "enroll" {
            try await AccountFixture.enroll(url: args[2], proxy: args[3], key: args[4])
            return
        } else if args[1] == "signout" {
            try await AccountFixture.signOut(url: args[2], device: args[3], proxy: args[4], pin: args[5], key: args[6])
            return
        } else if args[1] == "broker" {
            names = [formats[0]]
            let settings = BrokerSettings(brokerUrl: args[2], proxy: args[4], keyPath: args[6],
                                          deviceName: "Swift client", connectionMode: .automatic)
            let (account, events) = try await AccountCheck.connect(
                settings, id: args[3], pin: args[5])
            var iterator = events
            account.setNetwork(connectionMode: .directOnly, proxy: args[4])
            do {
                let rejected = RecordedStates()
                try await StreamSession(onState: { rejected.receive($0) }).run(.brokered(account: account, deviceID: "Probe Host",
                                                        fingerprint: args[5], bind: "127.0.0.1"))
                fatalError("The session treated a name as a device ID")
            } catch StreamSession.Failure.connection(let error) {
                precondition(error.contains("no matching host"))
            }
            client = try Decoders(expectedCodec: 1, resume: true)
            try await client.stream(destination: .brokered(account: account, deviceID: args[3],
                                                          fingerprint: args[5], bind: "127.0.0.1"))
            guard case let .hosts(hosts) = await iterator.next(isolation: #isolation),
                  let host = hosts.first, host.users == ["demo"], host.userCount == 1 else {
                fatalError("Missing live host presence")
            }
            print("Swift shared directory and stream passed")
        } else if args[1] == "direct" {
            let codec = UInt32(args[5])!
            let prompt = args[6] == "auth-account"
            client = try Decoders(expectedCodec: codec, resume: args[6] == "resume" || prompt,
                                  expectedKey: prompt ? args[3] : nil)
            names = [formats[Int(codec) - 1]]
            try await client.stream(destination: .direct(host: "127.0.0.1", port: UInt16(args[2])!,
                                                       fingerprint: prompt ? nil : args[3], keyPath: args[4]))
        } else {
            client = try Decoders()
            names = formats
            let success = await Task.detached { client.stream(directory: args[1]) }.value
            guard success else { exit(1) }
        }
        var waiting = Set(names.indices)
        for _ in 0..<300 {
            for index in Array(waiting) {
                let times = client.displays[index].frameTimes()
                if let elapsed = times.decode, times.handOver != nil, times.dropped == 0 {
                    print("\(names[index]) decoded in \(elapsed.median * 1000) ms")
                    waiting.remove(index)
                }
            }
            if waiting.isEmpty { return }
            try await Task.sleep(for: .milliseconds(10))
        }
        print("No decoded picture for \(waiting.map { names[$0] })")
        exit(1)
    }
}
