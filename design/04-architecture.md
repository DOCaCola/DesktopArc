# 04 Architecture

## System context

```mermaid
flowchart LR
    subgraph clients["Clients"]
        MC["macOS client<br/>Swift, Phase 1"]
        WC["Windows client<br/>WinUI 3, Phase 2"]
    end
    subgraph cloud["DesktopArc cloud, Phase 2"]
        BR["Broker<br/>accounts, devices, presence, signaling"]
        TURN["coturn relays"]
    end
    subgraph whost["Windows host, Phase 1"]
        SVC["arc-host service<br/>LocalSystem, session 0"]
        AG["arc-agent<br/>LocalSystem token, console session"]
        VDD["VDD virtual monitors<br/>optional"]
        PHY["Physical monitors"]
    end
    subgraph mhost["Mac host, Phase 3"]
        MD["arc-hostd<br/>root launch daemon"]
        MA["DesktopArc Agent<br/>per-user launch agent"]
    end
    MC -->|signaling| BR
    WC -->|signaling| BR
    SVC -->|presence and signaling| BR
    MD -->|presence and signaling| BR
    MC <-->|WebRTC| SVC
    WC <-->|WebRTC| SVC
    MC <-->|WebRTC| MD
    WC <-->|WebRTC| MD
    MC -.->|relayed path| TURN
    TURN -.-> SVC
    SVC -->|settings and device state| VDD
    SVC <-->|frame ring and control pipe| AG
    AG -->|Desktop Duplication| VDD
    AG -->|Desktop Duplication| PHY
    MD <-->|frame ring and control socket| MA
```

## Portable core and platform layers

Every host and client links one Rust core that builds for Windows and macOS on x64 and ARM64. Platform layers handle the work that depends on operating system APIs, and each client has its own native interface.

Each component's language and the reasons for it are in [09 Languages](09-languages.md).

| Layer | Language | Contents |
| --- | --- | --- |
| Rust core | Rust | Protocol messages and input records, WebRTC transport on str0m, TURN client, session state machine, signaling for direct and brokered modes, capability negotiation, sign-in protocol, device identity and fingerprint signatures, frame admission and bitrate control, Opus encoding and decoding, key conversion profiles and HID tables, statistics and clock sync |
| Windows host | Rust with the `windows` crate | Service and session agent, VDD control, Desktop Duplication, NVENC, AMF, Intel VPL, Media Foundation, OpenH264, `SendInput`, synthetic pointer input, WASAPI, clipboard |
| macOS client | Swift with SwiftUI and AppKit | Computer list, settings, session windows, VideoToolbox decoding, presentation, keyboard, mouse, and trackpad capture, cursor, clipboard, audio output |
| Windows client | C# with WinUI 3, plus a Rust render engine | Computer list, settings, and session windows in WinUI 3, decoding and presentation with Direct3D 11 in Rust |
| macOS host | Rust daemon, Swift agent | Daemon around the Rust core, agent with CGVirtualDisplay, ScreenCaptureKit, VideoToolbox, and Quartz event injection ([08 macOS host](08-macos-host.md)) |
| Broker | Rust | Accounts, devices, presence, signaling relay, TURN credentials, sharing the protocol crate with the core |

Key storage differs per platform. The core defines a key store interface, and each platform layer implements it with the TPM or DPAPI on Windows and the Keychain or the Secure Enclave on macOS ([06 Security](06-security.md)).

### Boundary between the core and native code

```mermaid
flowchart TB
    subgraph swift["macOS client, Swift"]
        UI["SwiftUI and AppKit"]
        INP["Keyboard, mouse,<br/>trackpad capture"]
        DEC["VideoToolbox decoding<br/>and presentation"]
    end
    subgraph rust["Rust core"]
        API["Client API<br/>UniFFI bindings"]
        MEDIA["Media ABI<br/>C functions and callbacks"]
        SES["Session, signaling,<br/>sign-in, statistics"]
        TR["Transport on str0m"]
    end
    UI <--> API
    INP -->|"input events"| API
    MEDIA -->|"encoded frames, cursor shapes"| DEC
    DEC -->|"decode and present times"| MEDIA
    API --- SES
    MEDIA --- SES
    SES --- TR
```

- UniFFI generates the Swift bindings for the client API, and NordSecurity's uniffi-bindgen-cs generates the C# bindings. The API covers the computer list, connecting and disconnecting, sign-in, display requests, settings, input events, clipboard, and statistics. uniffi-bindgen-cs is still at major version 0, so the Windows client pins its version. ([UniFFI](https://github.com/mozilla/uniffi-rs), [uniffi-bindgen-cs](https://github.com/NordSecurity/uniffi-bindgen-cs))
- Encoded video and cursor shapes cross through a small hand-written C ABI. The core calls a registered callback with a pointer to each reassembled access unit, its display index, its codec, and its capture timestamp. The buffer stays valid until the callback returns, so the platform layer copies it once into its decoder's input buffer. UniFFI passes byte arrays through its own serialization buffer, which would add copies on the hottest path.
- Input crosses as platform-neutral events carrying HID usages, buttons, coordinates, and wheel deltas. The core applies the key conversion profile and encodes the input records ([05 Connectivity and protocol](05-connectivity-and-protocol.md)).
- The core runs its own threads for networking and invokes callbacks on them. Each platform layer moves the work to its decode queue or its main thread.

The Mac client links the core as an XCFramework built by Cargo. The Windows client loads one DLL that holds the core and the Rust render engine. The Windows host is a Rust program that links the core directly, and so is the Mac host's daemon, whose Swift agent reaches the core over local IPC ([08](08-macos-host.md)).

## Windows host

### Processes

| Process | Account and session | Responsibilities |
| --- | --- | --- |
| arc-host service | LocalSystem in session 0 | Direct-mode listener, local network advertising, and broker connection, signaling, WebRTC transport and UDP sockets, authentication, policy, VDD settings and device state, agent supervision, `SendSAS`, audit log |
| arc-agent | LocalSystem token in the active console session | Desktop tracking, display topology, capture, GPU color conversion, encoding, input injection, cursor, audio capture, clipboard |
| arc-user helper | The token of the user signed in at the console, in the console session | File transfer, copied files on the clipboard, the dialog for attended requests, and other operations that must respect the user's file permissions or appear on the user's desktop. The service starts it with `WTSQueryUserToken` and restarts it when another user signs in. Its pipes admit SYSTEM and that user |

The service owns the WebRTC session so a connection survives events in the console session. Windows switches desktops for UAC prompts, the lock screen, and sign-in, and fast user switching moves the console to another session. The agent re-attaches or restarts in those cases while the peer connection, the authentication state, and the bandwidth estimate stay intact in the service. Encoded frames cross from the agent to the service through a shared-memory ring with an event for wake-ups. Copying a 200 KB access unit takes microseconds, which is small against a frame interval of 7 to 17 ms.

The cost is a network-facing parser in a LocalSystem process. [06 Security](06-security.md) covers the mitigations and the Phase 5 move of the transport into a restricted process.

### Agent lifecycle

- The service starts the agent in the active console session. It duplicates its own token, sets the token's session ID, and calls `CreateProcessAsUser` with the `winsta0\default` desktop.
- On console session changes, the service starts a new agent in the new console session and stops the old one.
- The agent follows the input desktop. When Desktop Duplication returns `DXGI_ERROR_ACCESS_LOST` or input injection fails, it opens the current input desktop, attaches its threads with `SetThreadDesktop`, re-creates duplication, and requests a keyframe.
- The service restarts a crashed agent and requests a keyframe once frames flow again.

### Frame pipeline

```mermaid
flowchart LR
    DWM["DWM composes<br/>physical or virtual monitor"] --> DDA["AcquireNextFrame<br/>dirty and move rects"]
    DDA --> COPY["Copy to pool texture<br/>release frame"]
    COPY --> CSC["GPU color conversion<br/>NV12, P010, or 4:4:4"]
    CSC --> ENC["GPU encoder<br/>low-latency preset"]
    ENC --> RING["Shared-memory ring"]
    RING --> RTP["Packetize, pace, send<br/>in the service"]
    RTP --> NET["Network"]
    NET -.->|"TWCC, NACK, PLI"| RTP
    RTP -.->|"target bitrate, keyframe and admit signals"| ENC
```

1. Desktop Duplication through `IDXGIOutput5::DuplicateOutput1` waits for the next composed frame. Frame timing follows the captured monitor's refresh rate, so a 120 Hz virtual display shortens the wait. In host displays mode the physical monitor's refresh rate sets the pace, and spike S2 records the frame rate it allows.
2. The agent admits a frame only when the service reports room in the send window. A standing queue in the network pauses capture, following screen-relay's design.
3. The agent copies the frame into a texture from its pool and releases the duplication frame at once.
4. Dirty and move rectangles tell whether anything changed. An unchanged frame produces no output.
5. A D3D11 video processor or a compute shader converts BGRA to the encoder's input format on the GPU. Encoders that accept ARGB input convert internally.
6. The GPU encoder runs a low-latency preset with one frame in flight, no B-frames, and an infinite GOP. Loss recovery uses reference invalidation or long-term reference frames where the encoder supports them, and a keyframe otherwise.
7. The encoded access unit and its capture timestamp go into the shared-memory ring.
8. The service packetizes the frame into RTP, paces it, and sends it. Transport-wide congestion control feedback updates the bandwidth estimate, which the service hands to the encoder as its target bitrate.
9. Once the screen stays unchanged for a short time, the agent encodes the last picture again as one refinement frame so text turns sharp. Hardware encoders in constant bitrate mode ignore a quantizer set for a single frame, so the encoder raises its bitrate for that frame and restores it afterwards. A keyframe request while the screen stays unchanged encodes the last picture as a keyframe right away.

### Latency budget

Estimates for a LAN at 60 Hz and 2560 × 1440 with hardware encoding and decoding. Spikes S2, S3, and S5 replace them with measurements.

| Stage | Estimate |
| --- | --- |
| Composition to duplicated frame | 0 to 16.7 ms, about 8 ms on average |
| Copy and color conversion | Under 1 ms |
| Encode | 2 to 5 ms |
| Ring hand-off, packetization, pacing | Under 1 ms |
| Network | Under 1 ms |
| Jitter buffer | 0 ms |
| Decode | 2 to 4 ms |
| Present until scan-out | 0 to 16.7 ms, about 8 ms on average |
| Median total | About 25 ms |

At 120 Hz on both ends, the two refresh-bound stages shrink to about 4 ms each on average.

### Scheduling priority

A game or a renderer that saturates the CPU or the GPU must not delay capture, encoding, or input injection. The agent raises its own priority at start.

- The process runs in the above-normal CPU priority class. Capture and encode threads run above normal within it. The input injection thread and the thread of the agent's low-level keyboard hook run at the highest thread priority, because each injected key waits until every low-level keyboard hook has seen it.
- `D3DKMTSetProcessSchedulingPriorityClass` puts the agent's GPU work in the realtime class. On adapters with hardware-accelerated GPU scheduling, which `D3DKMTQueryAdapterInfo` reports in the WDDM 2.7 capabilities, the agent uses the high class, because the realtime class has frozen the desktop with some drivers there.
- `IDXGIDevice::SetGPUThreadPriority` gives each capture device the highest GPU thread priority.
- Each streaming thread requests 1 ms timer resolution with `timeBeginPeriod`, so timed waits under a frame rate limit end on time. The agent opts out of power throttling of its timer resolution, which Windows applies to processes without a visible window.

The agent's SYSTEM token holds the privilege to raise scheduling priority, so these calls succeed without further setup.

### Encoders

The service probes encoders at start for each GPU. The order of preference is NVENC, AMF, Intel VPL, a hardware H.264 encoder exposed through Media Foundation, and OpenH264. The codec for each display comes from the intersection of host encoders and client decoders ([05](05-connectivity-and-protocol.md)). A failing encoder hands over to the next one within the session, and the statistics overlay names the active encoder.

The agent creates its D3D11 device on the adapter that owns the captured output, and the encoder registers textures from that device. Frames never leave GPU memory between capture and the encoded bitstream.

### Display management

The service owns VDD's settings file and device state because both need administrator rights. The agent applies the display topology from inside the interactive session. [01 Scope and requirements](01-scope-and-requirements.md) defines the display modes, and [03 Virtual display driver](03-virtual-display-driver.md) describes the session lifecycle.

| Display mode | Topology during the session | Streamed outputs |
| --- | --- | --- |
| Host displays | Unchanged, with VDD disabled | Every active physical monitor, one at a time in Phase 1 |
| Host and virtual displays | Physical monitors as they were, virtual monitors added at the requested positions | Physical and virtual monitors |
| Virtual displays only | Virtual monitors only, physical monitors inactive | Virtual monitors |

| Virtual display sizing | Behavior |
| --- | --- |
| Matched | One virtual display per client window, sized in the window's physical pixels, at the refresh rate of the client screen |
| Fixed | Virtual displays from a saved layout |

The host tells the client after sign-in which modes it offers ([05](05-connectivity-and-protocol.md)). A host without VDD offers host displays only, and a host without an active physical monitor offers only the modes with virtual displays.

In host displays mode the client scales each host display into its window and keeps the aspect ratio. In Phase 1 it shows one host display at a time and switches between them from its Display menu. From Phase 2 it shows all of them in one window or each in its own window.

Retina Macs report a backing scale of 2. The panel of a 14-inch MacBook Pro has 3024 × 1964 pixels. With Retina resolution, on by default, a matched display gets the Mac's pixels and the desktop scale times the backing scale, which puts Windows in HiDPI mode. At the host's suggested 100 % that is 200 %, so Windows apps have the size they would have at 1512 × 982 and the sharpness of the Retina panel. With Retina resolution off, a matched display gets one pixel per point at the desktop scale, which needs less bandwidth and looks less sharp. The user picks the desktop scale from 100 % to 300 % per host. Windows has no documented API for a monitor's scale factor, which [03](03-virtual-display-driver.md) lists as a risk.

### Input

- Keys travel as USB HID usages. The agent maps them to scan codes and injects them with `SendInput` and `KEYEVENTF_SCANCODE`, so the host's keyboard layout decides the character.
- Key remapping, the Mac and Windows layout switch, and key conversions for Mac clients, such as Cmd+C sent as Ctrl+C, run on the client, so the agent receives ordinary Windows key combinations ([11](11-keyboard-cursor-and-game-mode.md)).
- Text from IMEs and on-screen keyboards travels as Unicode scalars and goes through `KEYEVENTF_UNICODE`.
- Absolute pointer positions travel as a display index plus coordinates from 0 to 65535 within that display, and the agent converts them to virtual-desktop coordinates. Game mode sends relative motion as running totals, which the agent injects as relative `SendInput` moves. The agent also watches the cursor and the foreground window and sends the capture hints of automatic game mode ([11](11-keyboard-cursor-and-game-mode.md)).
- Pen and touch go through `CreateSyntheticPointerDevice` and `InjectSyntheticPointerInput`, available since Windows 10 version 1809.
- The agent releases all held keys and buttons when the client disconnects, loses input ownership, or reports lost focus.
- The agent runs with a LocalSystem token on the current input desktop, so its input reaches elevated windows, UAC prompts, and the sign-in screen.
- Ctrl+Alt+Del arrives as a control message, and the service calls `SendSAS`. This needs the software SAS generation policy enabled for services, which the installer sets.
- One client owns input at a time. Other clients watch, and a client takes control through an explicit action, as in screen-relay.

### Cursor

Desktop Duplication reports the pointer position and shape separately from the frame, for physical outputs and for VDD with its hardware cursor enabled. The agent converts each shape to ARGB with an optional inversion mask, keyed by a hash. The host sends each client a shape's pixels once and its hash afterwards, and sends position and visibility updates on an unreliable channel. The client draws the cursor with its own operating system cursor, scaled like the video, so pointer movement shows no network delay. Each position update names the last pointer record the host applied, so the client can tell when something on the host moved the cursor and follow it. [11](11-keyboard-cursor-and-game-mode.md) covers shape types, inverting cursors, and the cursor in game mode.

### Audio

The agent captures the default render endpoint, or one the user chose, with WASAPI loopback at 48 kHz and follows default-device changes. It encodes Opus with 10 ms frames, and the service sends the result as a WebRTC audio track. Stereo comes first and multichannel later. From Phase 2 the agent plays the client's microphone into the render side of a virtual audio cable. A host without any render endpoint has no audio to capture (open question 5 in the [README](README.md)). [13](13-audio-and-stream-settings.md) covers device selection and the microphone.

### Clipboard

The agent registers with `AddClipboardFormatListener` and offers UTF-8 text in Phase 1, and PNG images, HTML, and RTF in Phase 2, on a reliable data channel. Offers carry MIME types and sizes, and each side converts them to and from its native clipboard formats. Received formats go on the clipboard with delayed rendering, and the data follows in the background. Each change carries a sequence number so neither side echoes a change back. Formats above the size limit, 32 MB by default, stay out of the offer. [12](12-clipboard.md) covers the transfer, sensitive content, and permissions.

### Statistics

Every frame carries its capture time. The agent records encode start and end, the service records the send time, and the client reports receive, decode, and present times over the control channel. The client shows them as an overlay together with the encoder, decoder, bitrate, frame rate, round trip, and loss. The overlay also names the address pair and protocol the media takes. The same data feeds the spike measurements.

## Clients

### macOS client

The macOS client ships in Phase 1.

- A Swift app uses SwiftUI for the computer list and settings, and AppKit windows for sessions, where full screen, key handling, and cursor control need AppKit's event APIs.
- The computer list shows nearby hosts found through one-shot mDNS queries from `arc-discovery`, and connects to any host by IP address or host name. Browsing and direct connections on the LAN need the Local Network permission, which the client requests on first use ([15](15-local-discovery.md)).
- `VTDecompressionSession` decodes H.264 and HEVC in hardware into IOSurface-backed pixel buffers.
- Presentation goes either through a `CAMetalLayer` with display sync turned off or through `AVSampleBufferDisplayLayer`, the path OpenDisplay's receivers use. Spike S5 measures both and keeps the one with lower decode-to-photon latency. ([OpenDisplay](https://github.com/peetzweg/opendisplay))
- Each decoded frame waits for a deadline that keeps the times between frames on the screen as they were between their captures on the host. The deadline follows the measured arrival jitter and holds a frame at most 16 ms beyond the median delay. Frames presented without vertical sync go to the screen as soon as they are decoded. On ProMotion screens the client asks for a 120 Hz virtual display.
- Matched displays are sized in pixels, the window's size in points times its `backingScaleFactor` with Retina resolution and times 1 without it. The client sends a new display request when a window moves to a screen with a different scale or refresh rate. A display that matches the window follows its size 500 ms after the last resize or when the user lets go of the window's edge, at a mode the host already runs where one fits. The per-computer setting Update Session Resolution on Resize, on by default, turns this off, and the display then keeps the window's size from the start of the session while the picture scales to the window.
- An app on the host, such as a game, may set a virtual display's mode itself. The host notices a mode that differs from the one it applied and marks the display with `resolution_set_by_app` in `DisplayStatus`, with the app's name when it can tell. While the mark stays, the host leaves the mode alone on fitted requests, the client stops following the window and the Mac's screens, tells the user once, and scales the picture to the window. A display request the user chooses still applies. When the display runs the host's mode again, the host clears the mark and the client sends the current window or screen size as a fitted request.
- `NSEvent` key codes map to HID usages through the core's tables. System shortcuts such as Cmd+Tab and Cmd+Space reach the session only through a `CGEventTap`, which the client installs while a session window has focus and the user has turned system shortcuts on or game mode has captured the mouse. The tap needs the Accessibility permission, which the client requests the first time the user turns the option on or game mode first captures. Spike S5 lists which shortcuts the tap can capture.
- The session window has a Send keys menu for keys and combinations that the Mac keyboard lacks or that macOS keeps for itself ([11](11-keyboard-cursor-and-game-mode.md)).
- In game mode the client holds and hides its cursor with `CGAssociateMouseAndMouseCursorPosition` and reads raw mouse counts through `GCMouse` ([11](11-keyboard-cursor-and-game-mode.md)).
- Trackpad scrolling uses the precise scrolling deltas of `NSEvent`, converted to wheel records in units of 1/120 notch. Momentum events pass through too, so inertial scrolling behaves like the Mac's own. Pinch becomes Ctrl plus wheel, which Windows apps treat as zoom. Right and middle clicks follow the mouse shortcuts in the key profile.
- The host's cursor shapes become `NSCursor` objects, scaled like the video, so pointer movement stays local. Inverting pixels become black with a white outline, because `NSCursor` takes images only.
- The client polls the `changeCount` of `NSPasteboard`, because macOS has no clipboard change notification, and follows the pasteboard access behavior of macOS 15.4 and later ([12](12-clipboard.md)).
- The core decodes Opus, and the client plays the PCM through an Audio Unit on the chosen output device. The microphone records through the voice processing I/O unit for echo cancellation ([13](13-audio-and-stream-settings.md)).

### Windows client

The Windows client ships in Phase 2.

- A C# app uses WinUI 3 and the Windows App SDK for the computer list, settings, and session window chrome.
- The computer list shows nearby hosts found through one-shot mDNS queries from `arc-discovery`, which work without a firewall rule, and connects to any host by IP address or host name ([15](15-local-discovery.md)).
- A Rust render engine owns decoding and presentation. It decodes into Direct3D 11 textures, converts to RGB in a shader, and presents through a flip-model swap chain.
- Two present paths are candidates. A composition swap chain in a WinUI 3 `SwapChainPanel` keeps the video inside the WinUI window. A separate Win32 window with its own swap chain can reach independent flip in full screen, which skips a composition pass. Spike S6 measures both.
- Media Foundation's HEVC decoder depends on Microsoft's HEVC Video Extensions package. Spike S6 decides between requiring that package and decoding HEVC through Direct3D 11 video decoding directly. ([heic-decoder-rs decoder backends](https://github.com/imazen/heic-decoder-rs))
- Raw input captures the keyboard and mouse, plus a low-level keyboard hook while a session window has focus, so Alt+Tab and the Windows key reach the host. In game mode `ClipCursor` holds the hidden cursor inside the window, and raw input supplies unaccelerated motion ([11](11-keyboard-cursor-and-game-mode.md)).
- The host's cursor shapes become Windows cursors through `CreateIconIndirect`, including inverting cursors.
- Pen and touch from Windows devices follow in Phase 4.

## macOS host

Mac hosts arrive in Phase 3 with a root launch daemon around the Rust core and a per-user agent for virtual displays, capture, encoding, and input. [08 macOS host](08-macos-host.md) covers the design.

## Repository layout

```text
crates/
  core/
    arc-proto          control messages and input records
    arc-transport      WebRTC session on str0m, TURN client, pacing
    arc-session        session state machine, signaling, capability negotiation, sign-in protocol
    arc-identity       device keys behind a key store interface, fingerprint signatures
    arc-discovery      mDNS and DNS-SD, mdns-sd on Windows hosts, mDNSResponder on Mac hosts, one-shot queries
    arc-keymap         HID usage tables, keyboard profiles, key remapping, Send keys entries
    arc-clipboard      clipboard offers and transfers, MIME conversions, CF_HTML
    arc-gamepad        SDL3 controller input for both clients, Phase 4
    arc-audio          Opus encoding and decoding
    arc-stats          frame timing and clock sync
    arc-client         client API for UniFFI and the media C ABI
  windows/
    arc-display-vdd    VDD control, topology save and restore
    arc-capture-dxgi   Desktop Duplication, desktop tracking
    arc-encode-win     NVENC, AMF, Intel VPL, Media Foundation, OpenH264
    arc-input-win      SendInput, synthetic pointer input, SAS requests
    arc-host           Windows service
    arc-agent          Windows session agent
    arc-user           Windows helper with the signed-in user's token, file transfer
    arc-credprov       Windows credential provider for sign-in at the sign-in and lock screens
    arc-render-win     Windows client decoding and presentation, Phase 2
  macos/
    arc-hostd          Mac host launch daemon, Phase 3
apps/
  macos-client         Swift, SwiftUI and AppKit
  windows-client       C#, WinUI 3, Phase 2
  macos-host-agent     Swift, virtual displays, capture, encoding, input, Phase 3
services/
  broker               Rust
installers/
  windows              Inno Setup scripts for the host and client setup programs, shared include files
deploy/
  coturn
LICENSE                MPL 2.0 license text
```
