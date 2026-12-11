# DesktopArc design

DesktopArc is a low-latency remote desktop product for reaching your own computers. Hosts run Windows or macOS, and clients are native apps for macOS and Windows. The first release pairs a macOS client with a Windows host. All hosts and clients share a portable Rust core for the protocol, the WebRTC transport, session logic, and device identity. Each platform adds a native layer for capture, encoding, decoding, input, and its user interface.

The project cannot sign its own drivers. Windows hosts therefore rely on Windows user-mode APIs, plus the signed Virtual Display Driver (VDD) from the VirtualDrivers project for virtual displays. Mac hosts create virtual displays from user space through the private CGVirtualDisplay API and need no driver for them. Virtual displays are an optional host component, and every host can stream its own monitors without them.

The research behind these documents was checked on 3 December 2026, and for local discovery on 5 December 2026. The design is a proposal, and the spikes in [07 Roadmap and spikes](07-roadmap-and-spikes.md) validate its riskiest parts before each phase starts.

## Documents

| Document | Contents |
| --- | --- |
| [01 Scope and requirements](01-scope-and-requirements.md) | Scenarios, display modes, platforms and phases, quality targets, feature map, features that need drivers |
| [02 Streaming options](02-streaming-options.md) | screen-relay, WebRTC libraries, Moonlight and Sunshine, custom UDP and QUIC transports, codec strategy |
| [03 Virtual display driver](03-virtual-display-driver.md) | VDD control surface on Windows hosts, limits found in its source, session lifecycle, risks, alternatives |
| [04 Architecture](04-architecture.md) | Portable Rust core, boundary to native code, Windows host processes and frame pipeline, macOS and Windows clients, repository layout |
| [05 Connectivity and protocol](05-connectivity-and-protocol.md) | Direct and brokered connections, hosts behind NAT, relays, WebRTC session layout, data channels, input records, keys across platforms |
| [06 Security](06-security.md) | Threat model, device identity, host-side authentication, privilege separation, macOS signing |
| [07 Roadmap and spikes](07-roadmap-and-spikes.md) | Validation spikes with exit criteria, latency measurement, delivery phases |
| [08 macOS host](08-macos-host.md) | CGVirtualDisplay, ScreenCaptureKit, VideoToolbox, input, launchd processes, permissions, login window |
| [09 Languages](09-languages.md) | Language per component, options for the shared core, Windows UI frameworks, bindings between Rust, Swift, and C#, toolchains |
| [10 Licensing](10-licensing.md) | MPL 2.0 obligations, dependency licenses, code signing through SignPath Foundation, alternative licenses |
| [11 Keyboard, cursor, and game mode](11-keyboard-cursor-and-game-mode.md) | Keyboard profiles, key remapping, Mac and Windows key layouts, Send keys menu, cursor shapes and positions, game mode with automatic mouse capture, game controllers |
| [12 Clipboard](12-clipboard.md) | Formats including images, delayed transfers, size limit, sensitive content, directions, macOS pasteboard privacy |
| [13 Audio and stream settings](13-audio-and-stream-settings.md) | Host sound and microphone with device selection, virtual audio cables, bandwidth modes, quality preference, frame rate limit |
| [14 Windows installers](14-windows-installers.md) | Inno Setup programs for host and client, components, system changes, upgrades, silent installation, updates, signing |
| [15 Local discovery](15-local-discovery.md) | mDNS and DNS-SD advertising, nearby computers, connections by IP address or host name, responder options, one-shot queries, Local Network privacy, firewall, security |
| [16 File transfer](16-file-transfer.md) | Sending files and folders in both directions, dropping on the session window, files on the clipboard, the `files` channel with its send window and hashes, path checks, the arc-user helper, permissions |
| [17 Pen input](17-pen-input.md) | Stylus and tablet input with pressure, tilt, rotation, barrel button, and eraser, the `pen` channel records, tablet events on the Mac, synthetic pen injection on Windows |
| [18 Shared sessions](18-shared-sessions.md) | Several clients in one host session, joining, taking control, the participant list, the `presence` channel for the pointers of people without control |
| [19 Broker and accounts](19-broker-and-accounts.md) | Accounts, device enrollment with a code or a QR code, the broker connection, presence, brokered signaling, relay credentials, connection modes, proxies, running a broker |

## Proposed decisions

| ID | Decision | Status | Covered in |
| --- | --- | --- | --- |
| D1 | WebRTC carries all session traffic, with ICE for NAT traversal, DTLS-SRTP for media, and SCTP data channels for input and control | Proposed | [02](02-streaming-options.md) |
| D2 | Phase 1 pairs a Windows host on Windows 10 version 1809 or later and Windows 11, x64, with a macOS client. The Windows client follows in Phase 2 and the Mac host in Phase 3 | Proposed, phase order assumed | [01](01-scope-and-requirements.md) |
| D3 | Windows hosts get optional virtual displays from the unmodified, signed VDD release, driven through its settings file, its device node, and its named pipe | Proposed, spike S0 | [03](03-virtual-display-driver.md) |
| D4 | DXGI Desktop Duplication captures each Windows display inside a per-session agent that runs with a LocalSystem token | Proposed, spike S2 | [04](04-architecture.md) |
| D5 | Windows hosts encode on the GPU with NVENC, AMF, or Intel VPL and fall back to OpenH264. Mac hosts encode with VideoToolbox | Proposed | [04](04-architecture.md), [08](08-macos-host.md) |
| D6 | One portable Rust core holds the protocol, transport, session state, signaling, sign-in protocol, and device identity for every host and client, with str0m as the leading WebRTC library and libwebrtc as the alternative | Open until spike S3 | [02](02-streaming-options.md), [04](04-architecture.md) |
| D7 | Each client has a native interface. The macOS client uses Swift with SwiftUI and AppKit, the Windows client uses C# with WinUI 3, and both call the Rust core through UniFFI bindings plus a small C ABI for video frames | Proposed, spikes S5 and S6 | [04](04-architecture.md) |
| D8 | screen-relay is the Phase 0 measurement baseline and the reference for capture pacing, input records, and scoped grants | Proposed, spike S1 | [02](02-streaming-options.md) |
| D9 | Mac hosts create virtual displays with CGVirtualDisplay, capture with ScreenCaptureKit, and inject input with Quartz events, split between a root launch daemon and per-user agents | Proposed, spikes S7 to S9 | [08](08-macos-host.md) |
| D10 | Rust, 2024 edition, for the core, the Windows host, the Mac host daemon, the broker, and the Windows client's render engine. Swift 6 for the macOS client and the Mac host agent. C# on .NET 10 with WinUI 3 for the Windows client's interface | Proposed | [09](09-languages.md) |
| D11 | Remote hosts need no port forwarding. They keep an outbound TLS WebSocket to the broker, ICE connects them over server-reflexive, IPv6, and port-mapped candidates, and coturn relays over UDP, TCP, or TLS on port 443 cover every other network | Proposed, spike S10 | [05](05-connectivity-and-protocol.md) |
| D12 | Each session uses one of three display modes. Host displays streams the host's own monitors without virtual displays, host and virtual displays adds virtual displays next to them, and virtual displays only turns the host's monitors off for the session. Virtual displays are an optional host component | Proposed, spikes S0 and S7 | [01](01-scope-and-requirements.md), [03](03-virtual-display-driver.md), [08](08-macos-host.md) |
| D13 | DesktopArc is open source under MPL 2.0 without the Exhibit B notice. Libraries carry a permissive license or MPL 2.0, platform runtimes from Apple and Microsoft aside, and GPL code stays out | Decided | [10](10-licensing.md) |
| D14 | Keyboard profiles per computer hold key remapping, a switch between Mac and Windows key layouts, shortcut conversions, and the choice of host or client character layout. A Send keys menu sends special keys and combinations | Proposed, spike S5 | [11](11-keyboard-cursor-and-game-mode.md) |
| D15 | The client draws the host cursor with its own operating system cursor, scaled like the video, with inverting cursors exact on Windows clients and outlined on Mac clients, and follows cursor moves made on the host | Proposed, spike S4 | [11](11-keyboard-cursor-and-game-mode.md) |
| D16 | Game mode captures the mouse Off, Automatic, or Always per computer. The host sends capture hints when a game confines or hides the cursor, the clients send raw relative motion as running totals, and Windows hosts inject it with `SendInput` | Proposed, spike S11 | [11](11-keyboard-cursor-and-game-mode.md) |
| D17 | Game controllers are optional and follow in Phase 4 or later, read with SDL3 on the clients and presented on Windows hosts through a signed virtual controller that the user installs | Open until spike S12 | [11](11-keyboard-cursor-and-game-mode.md) |
| D18 | The clipboard offers text, HTML, RTF, and PNG images with delayed rendering and background transfer, a 32 MB default limit per format, sensitive markers kept across platforms, and pasteboard reads on Macs within the access behavior of macOS 15.4 and later | Proposed, spike S13 | [12](12-clipboard.md) |
| D19 | Host sound comes from a chosen endpoint, and the client microphone reaches Windows hosts through a signed virtual audio cable that the user installs and Mac hosts through a HAL plug-in. Both clients pick their own audio devices | Proposed, spike S14 | [13](13-audio-and-stream-settings.md) |
| D20 | Bandwidth runs Automatic, Automatic with a limit, or Fixed, with a quality preference for short bandwidth, and a frame rate limit enforced in the host's capture pacing | Proposed | [13](13-audio-and-stream-settings.md) |
| D21 | Windows hosts and clients install through separate setup programs built with Inno Setup. The host setup needs administrator rights and leaves system changes to `arc-host install`, and the client setup installs per user by default | Decided | [14](14-windows-installers.md) |
| D22 | Hosts advertise `_desktoparc._tcp` over mDNS and DNS-SD by default, with a setting to turn it off, and both clients list nearby computers and connect by IP address or host name. Windows hosts answer through the mdns-sd crate, Mac hosts register with the system's mDNSResponder, and both clients send one-shot queries from the same Rust code, so Windows needs no Bonjour installation and Macs keep a single mDNS responder | Proposed, spike S15 | [15](15-local-discovery.md) |
| D23 | Files travel one transfer at a time on a single reliable `files` channel, paced by acknowledgments with an 8 MB send window and checked with a SHA-256 per file. The core's `arc-files` crate reads and writes files on both sides, and Windows hosts run it in the arc-user helper with the signed-in user's token | Proposed | [16](16-file-transfer.md) |
| D24 | Pen samples use the 20-byte input records on a reliable `pen` channel, with pressure, tilt, and rotation packed into the code and value fields. Mac clients send tablet events as pen records to hosts whose hello offers pen input, and Windows hosts inject them through a synthetic pen device | Proposed | [17](17-pen-input.md) |
| D25 | Clients without an account on the host can ask the person signed in there to allow a session. The host shows the request in a dialog, the person allows control, watching only, or nothing, and the session gets the controller or viewer role. The method is on by default, declines count toward the rate limit, and it never pairs the device | Proposed | [06](06-security.md) |
| D26 | Game controllers travel as full state records on an unordered `gamepad` channel, repeated every 100 ms, with button bits in SDL3's order. Hosts that create virtual controllers say so in their hello and answer each arrival with a status, and rumble and light come back as feedback that the client stops after 250 ms without news. The Mac client reads controllers through the GameController framework and plays rumble through Core Haptics | Proposed | [11](11-keyboard-cursor-and-game-mode.md) |
| D27 | Devices enroll in an account through the OAuth 2.0 device authorization grant with their device key bound to the request, and sign in to the broker with that key. The broker forwards direct-mode signals between client and host, so device keys keep signing the DTLS fingerprints end to end | Proposed | [19](19-broker-and-accounts.md) |
| D28 | The broker is a self-hostable Rust service with an SQLite database, and it hands out coturn credentials from a shared secret that stay valid for 24 hours | Proposed, open questions 4 and 13 | [19](19-broker-and-accounts.md) |
| D29 | Sessions that own input sign accounts in at a Windows host's sign-in and lock screens through a DesktopArc credential provider in LogonUI, which the service feeds over a SYSTEM-only pipe. Setup registers the provider only on request | Proposed | [06](06-security.md) |

## Working assumptions

- DesktopArc is open source under MPL 2.0 (D13). GPL code such as x264 and Sunshine stays out, because a release that contains GPL code can only be distributed under the GPL as a whole.
- A small team builds the first release. Rust covers everything the platforms share, and Swift and C# appear only where Apple's and Microsoft's UI and media frameworks call for them.
- Phase 2 brings the Windows client and Phase 3 the Mac host. The Windows client comes first because it builds on the Direct3D and Media Foundation work of the Windows host, and the Mac host needs its own spikes first.
- macOS 14 Sonoma is the oldest supported macOS release for clients and hosts. It covers ScreenCaptureKit audio capture and the Remote Desktop privacy permission that unattended Mac hosts rely on.
- Browser, iPadOS, iOS, and Android clients are out of scope. WebRTC keeps a browser client possible later.
- Users install hosts with administrator rights, because the Windows service, the display driver, and the Mac launch daemon need them.

## Open questions

1. Should DesktopArc sign its Windows releases through SignPath Foundation, the route VDD uses? MPL 2.0 qualifies. SignPath Foundation then appears as the publisher, every release needs a manual approval, the apps cannot have a closed edition, and SignPath has to accept Microsoft's .NET and Windows App SDK runtimes in the Windows client. The route would also allow a DesktopArc fork of VDD with live mode changes ([10 Licensing](10-licensing.md)).
2. Is an Authenticode certificate available for the Windows service, client, and installer? DesktopArc needs one if it signs without SignPath Foundation. Unsigned remote access software triggers SmartScreen warnings and antivirus heuristics.
3. Is an Apple Developer Program membership available? The macOS client and host need Developer ID signing and notarization to open without Gatekeeper warnings. macOS also ties privacy permissions to the app's code signature, so a stable signing identity keeps them across updates.
4. Should the first internet-capable release use a hosted broker, a self-hosted broker, or both?
5. Do headless Windows hosts without any audio device need sound? WASAPI loopback needs a render endpoint, and creating one requires a signed virtual audio driver.
6. Should DesktopArc share a VDD installation that the user already runs for Sunshine, Apollo, or OBS, or require exclusive use of it?
7. Is a private Apple API acceptable for Mac hosts? CGVirtualDisplay keeps the Mac host out of the Mac App Store and can break with any macOS update. Without it, Mac hosts can stream only their physical displays.
8. When should DesktopArc apply for Apple's Persistent Content Capture entitlement? Apple grants it on request to VNC-style apps that need lasting screen capture access, and unattended Mac hosts depend on it or on the Remote Desktop permission to avoid recurring approval prompts ([08 macOS host](08-macos-host.md)).
9. Should the Mac host move ahead of the Windows client?
10. Which of Rust, Swift, and C# does the team already know? Phase 1 needs Rust and Swift, and C# arrives with the Windows client in Phase 2 ([09 Languages](09-languages.md)).
11. Should hosts request router port mappings through PCP, NAT-PMP, or UPnP by default? Mappings raise the share of direct sessions, and each one opens a UDP port on the user's router for the length of a session ([05](05-connectivity-and-protocol.md)).
12. Should the Windows installer select the virtual display component by default? This design selects it, because the Phase 1 scenario relies on a matched virtual display, and users who want host displays only can deselect it ([03](03-virtual-display-driver.md)).
13. Should the broker use AGPL-3.0, so that anyone who runs a modified broker as a service publishes the changes? The core, the hosts, and the clients keep MPL 2.0, which allows the combination ([10 Licensing](10-licensing.md)).
14. Which virtual controller should Windows hosts use, and is a third-party driver acceptable for an optional feature? usbip-win2 with VIIPER and an existing ViGEmBus are the leading options ([11](11-keyboard-cursor-and-game-mode.md)).
15. Should DesktopArc support a virtual HID mouse for games that ignore injected motion? It needs the same kind of third-party driver as game controllers ([11](11-keyboard-cursor-and-game-mode.md)).
16. Is Ctrl+Option+Shift+M on the Mac client and Ctrl+Alt+Shift+M on the Windows client the right default for releasing the mouse in game mode ([11](11-keyboard-cursor-and-game-mode.md))?
17. Should content that password managers mark as sensitive cross the clipboard by default? Pasting a password into the host needs it, and keeping secrets on one machine argues against it ([12](12-clipboard.md)).
18. Should the Windows host installer offer VB-CABLE for the microphone? It is donationware with licenses sold separately, so bundling it needs VB-Audio's agreement. The Virtual Audio Driver from the VirtualDrivers project becomes the alternative once it ships signed ([13](13-audio-and-stream-settings.md)).
19. Should game mode move into Phase 1? The Phase 1 scenario centers on desktop work, and spike S11 needs a set of games and anti-cheat tests first ([07](07-roadmap-and-spikes.md)).
20. Do organizations need an MSI package for Group Policy deployment in Phase 5? The Inno Setup programs install silently through Intune and other distribution tools ([14](14-windows-installers.md)).
21. When does DesktopArc buy an Inno Setup commercial license? Its authors ask commercial users with more than USD 5000 in annual revenue, donations included, to buy one ([10 Licensing](10-licensing.md)).
22. Should Windows hosts also advertise on networks in the Public profile? This design keeps them silent there, which matches the firewall rule for TCP 40400 and keeps the computer name off hotel and café networks. Users then connect to such hosts by IP address ([15](15-local-discovery.md)).
