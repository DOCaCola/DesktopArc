# DesktopArc design

DesktopArc is a low-latency remote desktop product for reaching your own computers. Hosts run Windows or macOS, and clients are native apps for macOS and Windows. The first release pairs a macOS client with a Windows host. All hosts and clients share a portable Rust core for the protocol, the WebRTC transport, session logic, and device identity. Each platform adds a native layer for capture, encoding, decoding, input, and its user interface.

The project cannot sign its own drivers. Windows hosts therefore rely on Windows user-mode APIs, plus the signed Virtual Display Driver (VDD) from the VirtualDrivers project for virtual displays. Mac hosts create virtual displays from user space through the private CGVirtualDisplay API and need no driver for them. Virtual displays are an optional host component, and every host can stream its own monitors without them.

The research behind these documents was checked on 3 December 2026. The design is a proposal, and the spikes in [07 Roadmap and spikes](07-roadmap-and-spikes.md) validate its riskiest parts before each phase starts.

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
| D13 | DesktopArc is open source under MPL 2.0 without the Exhibit B notice. Libraries carry a permissive license or MPL 2.0, platform runtimes from Apple and Microsoft aside, and GPL code stays out | Proposed | [10](10-licensing.md) |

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
