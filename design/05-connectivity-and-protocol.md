# 05 Connectivity and protocol

## Connection modes

| Mode | Phase | Signaling | Media path |
| --- | --- | --- | --- |
| Direct | 1 | The client connects to the host's TLS WebSocket | ICE with host and server-reflexive candidates |
| Brokered | 2 | Both sides keep TLS WebSockets to the broker | Direct when ICE succeeds, coturn relay otherwise |
| Relay only | 2 | Brokered | ICE restricted to relay candidates |
| Direct only | 2 | Brokered | ICE without relay candidates |

Direct mode needs no cloud service, which lets Phase 1 run entirely on a LAN. The proposed host defaults are TCP 40400 for signaling and UDP 40401 to 40499 for ICE, both configurable. Hosts advertise the signaling port on the LAN over mDNS and DNS-SD, so clients list them as nearby computers, and users can also connect by IP address or host name ([15 Local discovery](15-local-discovery.md)).

## Direct mode flow

```mermaid
sequenceDiagram
    participant C as Client
    participant H as arc-host
    participant A as arc-agent
    C->>H: TLS WebSocket to host:40400, host key pinned
    C->>H: SDP offer with data channels only, signed DTLS fingerprint
    H->>C: SDP answer, signed DTLS fingerprint
    C-->>H: ICE checks and DTLS handshake
    C->>H: hello (version, platform, screens, decoders)
    H->>C: hello (version, platform, encoders, sign-in methods)
    C->>H: Sign-in (host account credentials or device proof)
    H->>C: Display modes and active monitors
    C->>H: Display request
    H->>A: Start agent, display layout, encoder settings
    A->>H: Topology applied, first frame encoded
    H->>C: Renegotiation offer adding video and audio tracks
    C->>H: Answer
    H-->>C: Video, audio, cursor
    C-->>H: Input
```

The first offer carries only data channels. Media tracks appear in a renegotiation after sign-in, so no screen content leaves the host before the user has authenticated.

The diagram shows a Windows host. On a Mac host, arc-hostd and the DesktopArc Agent take the roles of arc-host and arc-agent ([08 macOS host](08-macos-host.md)).

## Ending a session

Either side ends a session with a bye on the signaling connection. The bye carries a reason and a message for logs. The client app shows a text and a next step for each reason, and the message as a detail.

| Reason | Sent when |
| --- | --- |
| `ended` | The user or the app on the sending side ended the session |
| `busy` | The host serves another device and joining is off, or its shared session has four clients ([18](18-shared-sessions.md)) |
| `replaced` | A new connection from the same device took the session over |
| `shutdown` | The host is shutting down |
| `connection_lost` | The transport or the signaling connection to the peer broke |
| `client_outdated` | The client's protocol major version is older than the host's |
| `host_outdated` | The host's protocol major version is older than the client's |
| `access_removed` | The client removed its own pairing, after which the host also drops the device's resume tokens |
| `error` | Another failure, which the message describes |

The client adds the ends it detects itself. These are a host that does not answer, a host key that differs from the pinned one, which the client reports with both fingerprints, and a connection that does not come back within the 60 second resume window. The host's hello carries an instance ID that is random for each start of the host service. A client that reconnects to resume and finds a new ID ends the session as a host restart, because the restarted host no longer knows the resume token.

## Brokered mode

- The host keeps a WebSocket to the broker for presence and incoming connection requests.
- A client asks the broker to connect to a host ID. The broker checks the account's access, forwards SDP and ICE candidates between the two sides, and hands both sides short-lived TURN credentials from coturn's shared-secret REST scheme.
- Peers verify each other's DTLS fingerprints against signatures from their device keys ([06 Security](06-security.md)), so a compromised broker cannot insert itself into a session.
- coturn listens on UDP 3478 and on TLS 443 for networks that allow only outbound HTTPS.

## Hosts behind NAT

A host on a home or office network usually sits behind a router that translates addresses and drops unsolicited inbound packets. A DesktopArc host needs no port forwarding there, because it opens every connection itself, starting with the WebSocket to the broker.

```mermaid
sequenceDiagram
    participant R as Host router
    participant H as arc-host
    participant B as Broker
    participant T as coturn
    participant C as Client
    H->>B: TLS WebSocket on TCP 443, kept open
    C->>B: Connect to host ID over TLS WebSocket on TCP 443
    B->>H: Connection request with TURN credentials
    B->>C: TURN credentials
    H->>R: PCP, NAT-PMP, or UPnP mapping request
    H->>T: STUN binding request and TURN allocation
    C->>T: STUN binding request and TURN allocation
    C->>B: Offer and candidates
    B->>H: Offer and candidates
    H->>B: Answer and candidates
    B->>C: Answer and candidates
    H-->>C: ICE checks to every client candidate
    C-->>H: ICE checks to every host candidate
    Note over H,C: DTLS and the session run on the best pair that answered
```

Each ICE check that leaves a computer creates a mapping in its NAT and an entry in its firewall's state table. Both sides check every candidate pair at the same time, so the checks from each side find the path the other side has just opened. This is UDP hole punching, and ICE performs it as part of its normal connectivity checks. Candidates trickle through the broker as each side finds them, so a slow port mapping request delays only its own candidate. ([How NAT traversal works](https://tailscale.com/blog/how-nat-traversal-works))

### Candidates

| Candidate | Obtained through | Connects when |
| --- | --- | --- |
| Host | Local IPv4 addresses and global IPv6 addresses | Both computers share a LAN, or both have global IPv6 |
| Server-reflexive | STUN binding request to coturn on UDP 3478 | Both NATs are easy NATs |
| Port-mapped, announced as server-reflexive | PCP, NAT-PMP, or UPnP IGD on the host's router | The host's router holds the public IPv4 address |
| Relayed | TURN allocation on coturn over UDP 3478, TCP 3478, or TLS on port 443 | Always, as the fallback |

An easy NAT, in the terms of the Tailscale article, keeps one public port per socket for every destination, which RFC 4787 calls endpoint-independent mapping. A hard NAT picks a new public port for each destination, so the port that coturn reports never reaches the other side's checks. ([RFC 4787](https://www.rfc-editor.org/rfc/rfc4787), [How NAT traversal works](https://tailscale.com/blog/how-nat-traversal-works))

### Paths by network

The first matching row decides the path.

| Host network | Client network | Path |
| --- | --- | --- |
| UDP blocked | Any | Relay, with the host on TURN over TLS on port 443 |
| Any | UDP blocked | Relay, with the client on TURN over TLS on port 443 |
| Global IPv6 | Global IPv6 | Direct over IPv6 |
| Router with port mapping | Easy or hard NAT | Direct to the mapped port |
| Easy NAT | Easy NAT | Direct over UDP, hole punched |
| Hard NAT | Any | Relay over TURN on UDP 3478 |
| Any | Hard NAT | Relay over TURN on UDP 3478 |

### ICE and the core

[ICE configuration](../native/core/ice.cpp) supplies interface policy, port range, relay settings and address filtering. libjuice checks candidates and nominates the best validated route. Both peers accept a later nomination of a better route. Until it succeeds the previous route carries traffic. A signaled candidate for a known peer-reflexive endpoint updates the existing route. If consent for the selected route expires during an unanswered upgrade, the connection closes. The [transport guide](../native/README.md) covers the 30-second consent window and the independent client reconnect policy.

### Port mappings

When a session starts, the host asks its router for a UDP mapping of its ICE socket through PCP, NAT-PMP, or UPnP IGD and announces the mapped address as a server-reflexive candidate. The mapping has a short lease that the host renews during the session and deletes when the session ends. The ICE socket answers only STUN checks authenticated with the ICE password from the broker exchange, and DTLS accepts only fingerprints signed by a paired device key ([06 Security](06-security.md)). Hosts request mappings by default and users can turn them off, and open question 11 in the [README](README.md) asks whether that default fits. ([RFC 6887 PCP](https://www.rfc-editor.org/rfc/rfc6887), [RFC 6886 NAT-PMP](https://www.rfc-editor.org/rfc/rfc6886))

### Keeping paths open

NATs and stateful firewalls forget idle UDP flows. RFC 4787 requires NATs to keep a UDP mapping for at least 2 minutes, and the Tailscale article names 30 seconds as a common firewall timeout. An idle host screen produces no video frames, so the session relies on ICE consent checks, which RFC 7675 sends every 4 to 6 seconds, to keep the path open. The host's broker WebSocket sends a ping every 25 seconds, and the host reconnects with backoff when the WebSocket drops. ([RFC 4787](https://www.rfc-editor.org/rfc/rfc4787), [RFC 7675](https://www.rfc-editor.org/rfc/rfc7675), [How NAT traversal works](https://tailscale.com/blog/how-nat-traversal-works))

### Relays

- coturn runs on servers with public IPv4 and IPv6 addresses.
- The broker also listens on port 443, so TURN over TLS gets its own IP address or sits behind a TLS front end that routes by SNI.
- A relay receives the full stream from one side and sends it on to the other, so a 40 Mbps session costs the relay 40 Mbps inbound and 40 Mbps outbound. Cloud providers bill the outbound traffic, and relays in several regions keep the detour short.
- The broker hands out credentials for the relay region closest to both sides.
- Customer-run relays follow later.

### Proxies

Some company networks allow outbound traffic only through an HTTP proxy. The host and client then send the broker WebSocket and TURN over TLS through an HTTP CONNECT tunnel, using the system proxy settings. A proxy that inspects TLS expects HTTP inside the tunnel and breaks TURN over TLS. A relay protocol over WebSocket, as Tailscale relays over HTTP, would pass such proxies, and spike S10 shows whether DesktopArc needs one. ([How NAT traversal works](https://tailscale.com/blog/how-nat-traversal-works))

### Hard NATs

Mobile networks and some carrier-grade NATs behave as hard NATs. RFC 6888 asks carrier-grade NATs for endpoint-independent mapping, and carriers follow it to different degrees. Tailscale estimates that STUN, simultaneous checks, and a relay fallback give a direct connection over 90 % of the time. When only one side is behind a hard NAT, the hard side can open 256 sockets while the easy side probes random ports, and Tailscale's calculation gives a 50 % chance of a direct path within 2 seconds at 100 probes per second. Two hard NATs stay out of reach in practice. DesktopArc defers this probing to Phase 4 and decides on it based on the relay share that telemetry reports. ([How NAT traversal works](https://tailscale.com/blog/how-nat-traversal-works), [RFC 6888](https://www.rfc-editor.org/rfc/rfc6888))

### DS-Lite

Many German cable and fiber connections use DS-Lite. The router receives only IPv6 from the provider and tunnels IPv4 to the provider's carrier-grade NAT, so it has no public IPv4 address, and port forwarding or port mapping on the router has no effect on IPv4. Every device gets a global IPv6 address, so IPv6 host candidates give these hosts a direct path whenever the client also has IPv6. The router's IPv6 firewall drops unsolicited packets, and the simultaneous ICE checks open it. ([Heimserver hinter DS-Lite oder CGNAT](https://www.ssdnodes.com/learn/lang/de/reach-a-home-server-behind-ds-lite-or-cgnat))

### Host firewalls

Windows Defender Firewall and the macOS application firewall filter inbound traffic on the host itself. A DesktopArc host binds its ICE sockets in UDP 40401 to 40499 in every connection mode. The Windows installer adds an inbound rule for arc-network on that range for all network profiles, because checks through a port mapping can arrive from a client port the host has not sent to. The inbound rule for TCP 40400, which only direct mode uses, covers the Private and Domain profiles. Windows DNS Client handles mDNS on UDP 5353 without a DesktopArc firewall rule ([15](15-local-discovery.md)). The macOS application firewall lets downloaded software signed with a valid certificate receive incoming connections by default, which covers the Developer ID-signed Mac host. ([Change Firewall settings on Mac](https://support.apple.com/guide/mac-help/mh11783/mac))

### Measuring the outcome

Host and client report the type and protocol of the selected candidate pair for each session, without IP addresses. The relay share per network type guides relay capacity and the Phase 4 decision on probing through hard NATs.

### Before Phase 2

Phase 1 ships direct mode only, where the client must reach the host's TCP 40400 and UDP ports. Until the broker and relays arrive in Phase 2, a remote host behind NAT is reachable through a VPN such as Tailscale or WireGuard, or through ports forwarded on its router. Behind DS-Lite, only IPv6 ports can be opened that way.

## WebRTC session layout

One peer connection with BUNDLE carries the whole session over a single UDP flow.

| Stream | Direction | Content |
| --- | --- | --- |
| Video, one transceiver per display | Host to client | H.264, HEVC, or AV1 with NACK, RTX, PLI, and transport-wide congestion control feedback |
| Audio | Host to client, and client to host for the microphone from Phase 2 | Opus |
| Data channels over SCTP | Both | See the next table |

| Channel | Delivery | Content |
| --- | --- | --- |
| `control` | Reliable, ordered | hello, sign-in, display requests, codec and color changes, input ownership, stream settings, game mode capture hints, lock key states, controller arrival and removal, statistics, host log requests from owners, errors |
| `input` | Reliable, ordered | Key, button, wheel, text, and release-all records |
| `pointer` | Unordered, no retransmissions | Absolute pointer motion records, and relative records with running totals in game mode |
| `pen` | Reliable, ordered | Pen samples from Mac and Windows clients and touch from Windows clients, Phase 4 ([17](17-pen-input.md)) |
| `cursor` | Reliable, ordered | Cursor shapes and visibility |
| `cursor-pos` | Unordered, no retransmissions | Host cursor position and visibility, with the sequence number of the last applied pointer record |
| `clipboard` | Reliable, ordered | Clipboard offers, requests, and data chunks ([12](12-clipboard.md)) |
| `gamepad` | Unordered, no retransmissions | Controller state records and feedback such as rumble, Phase 4 or later ([11](11-keyboard-cursor-and-game-mode.md)) |
| `presence` | Unordered, no retransmissions | Pointer positions of clients without control in a shared session, relayed by the host to the other clients, Phase 4 ([18](18-shared-sessions.md)) |
| `files` | Reliable, ordered | File transfer offers, chunks, acknowledgments, and hashes, one transfer at a time, Phase 4 ([16](16-file-transfer.md)) |

Button and wheel records carry their own coordinates, so a click lands in the right place even when an earlier motion record was lost.

## Capability exchange

The client's hello lists the protocol version, its platform, its screens with size in pixels, backing scale factor, refresh rate, position, and HDR headroom, and its decoders with profile, chroma format, bit depth, and maximum resolution and frame rate. The host's hello lists the protocol version, its platform, its encoders per GPU with the same attributes, the sign-in methods it accepts, and limits such as the maximum number of displays. The host picks a codec for each display from the intersection and announces it before renegotiating. The client's hello names the codec its user chose, and the host tries that codec first within each color format and its own order of AV1, HEVC, and H.264 after it. The host setting `clients_choose_codec` turns the client's choice off, and the host's hello says so, so the client can show that the host picks the codec. The client picks its default key profile from the host's platform. A major version mismatch ends the session with a message that names the side to update.

The protocol major version is 2. A client also sends it in the greeting that opens the signaling connection, directly before its offer. A host with another major version reads both, answers with the `client_outdated` or `host_outdated` bye instead of an answer, and closes the connection. The audit log records the refusal with the same message. In brokered mode the broker compares the versions before it starts a session ([19](19-broker-and-accounts.md)).

After sign-in the host sends the display modes it offers, its active monitors with size, refresh rate, scale, position, and primary flag, and its virtual display limits. Sending them after sign-in keeps the host's monitor layout from unauthenticated peers. The client's display request then names the display mode and the sizing of any virtual displays ([01](01-scope-and-requirements.md)).

## Message encoding

[Control messages](../native/proto/desktoparc.proto) use Protocol Buffers, which keeps them compact and lets either side add fields without breaking older peers. [Input](../native/core/session.hpp) uses fixed 20-byte big-endian records that include a display index and a sequence number.

| Offset | Size | Field | Value |
| --- | --- | --- | --- |
| 0 | 1 | Type | Event type from the next table |
| 1 | 1 | Display | Index of the target display |
| 2 | 2 | Code | HID usage, button number, wheel axis, or capture epoch of relative motion |
| 4 | 4 | Value | Signed wheel delta or Unicode scalar |
| 8 | 2 | X | 0 to 65535 across the display, or the running X total of relative motion |
| 10 | 2 | Y | 0 to 65535 down the display, or the running Y total of relative motion |
| 12 | 2 | Buttons | Button mask |
| 14 | 2 | Modifiers | Modifier mask |
| 16 | 4 | Sequence | Increases by one per record on each channel |

| Type | Event |
| --- | --- |
| 1, 2 | Key down, key up |
| 3 | Absolute pointer move |
| 4, 5 | Button down, button up |
| 6 | Wheel, 120 per notch, smaller steps for high-resolution wheels and touchpads |
| 7 | Release all |
| 8 | Text, one Unicode scalar |
| 9 | Relative pointer move with running totals that wrap around at 16 bits |

The host drops pointer records whose sequence number is older than the last one applied. For relative records it applies the difference between the record's totals and the last applied totals of the same capture epoch, so the motion of a lost record arrives with the next one ([11](11-keyboard-cursor-and-game-mode.md)).

## Keys across platforms

Key records carry usages from the USB HID Usage Tables, so each key keeps its physical position on every platform. The core holds the tables that translate macOS virtual key codes and Windows scan codes to usages and back. The Option key of a Mac keyboard shares its usage with Alt, and the Command key shares its usage with the Windows key, so a Windows host receives them as Alt and Win without any conversion.

The client converts some key combinations before it encodes them, as set in a keyboard profile. The core applies the profile, the client picks the default profile from the host's platform, and users can edit a profile or assign another one per computer.

Keyboard profiles also hold key remapping, the switch between Mac and Windows key layouts, and the choice of character layout. The Send keys menu sends special keys and combinations that the client keyboard lacks. [11 Keyboard, cursor, and game mode](11-keyboard-cursor-and-game-mode.md) covers all three.

| Client and host | Pressed on the client | Received by the host |
| --- | --- | --- |
| Mac client, Windows host | Cmd+C, Cmd+X, Cmd+V, Cmd+A, Cmd+Z, Cmd+S, Cmd+P, Cmd+F, Cmd+T | Ctrl with the same key |
| Mac client, Windows host | Shift+Cmd+Z | Ctrl+Y |
| Mac client, Windows host | Cmd+Q | Alt+F4 |
| Mac client, Windows host | Ctrl+Option+Delete with the Mac layout, Ctrl+Cmd+Delete with the Windows layout | Secure attention request |
| Windows client, Windows host | Ctrl+Alt+End | Secure attention request |
| Windows client, Windows host | Ctrl+Alt+Tab | Alt+Tab |
| Windows client, Mac host | Left Ctrl with most keys | Cmd with the same key, with Ctrl+Tab and Ctrl+arrow keys unchanged |
| Windows client, Mac host | Alt+F4, Ctrl+F4 | Cmd+Q, Cmd+W |
| Windows client, Mac host | Ctrl+Y | Shift+Cmd+Z |
| Windows client, Mac host | Ctrl+Alt+Tab | Cmd+Tab |
| Mac client, Mac host | Option+Tab while system shortcuts are off | Cmd+Tab |

A secure attention request travels as a control message, and a Windows host answers it with `SendSAS` ([04 Architecture](04-architecture.md)).

System shortcuts such as Cmd+Tab and Cmd+Space on a Mac, or Alt+Tab and the Windows key on Windows, reach the host only while system shortcuts are on for the session. The macOS client captures them with an event tap and the Windows client with a low-level keyboard hook ([04 Architecture](04-architecture.md)).

When a session window gains focus, the client sends its Caps Lock state, and the host toggles Caps Lock once if its own state differs. Mac keyboards have no Num Lock key, so a Mac client leaves the host's Num Lock state as it is on focus changes. The Clear key of full-size Apple keypads and the Send keys menu toggle Num Lock on purpose.

Apple ISO keyboards, such as the German layout, report the key left of 1 and the key right of the left Shift key with each other's codes compared with PC keyboards. With a plain lookup table, a Windows host would type ^ on the < key and the reverse. The macOS client swaps the two usages when macOS reports an ISO keyboard, and spike S5 verifies the swap on a German Apple keyboard.

## Loss recovery

- NACK with RTX retransmits lost packets while a retransmission can still arrive within the frame budget.
- When a frame cannot be completed, the client sends a PLI. The encoder invalidates the affected reference frames, or falls back to a recent long-term reference, when it supports either, and sends a keyframe otherwise.
- FlexFEC stays an option for long, lossy links, depending on spike S3 results and on library support.

## Reconnection

A network change on the client triggers an ICE restart within the same session. When the peer connection drops completely, the client reconnects with a resume token that the host accepts for 60 seconds without a new sign-in, and the agent keeps the display topology for that period.

The client does not wait for ICE to notice a lost path, which takes about 20 seconds with the default STUN timing. The host answers the client's clock probe every second in every phase of the session, so something arrives from it at least once a second. After 2 seconds without anything from the host, the client shows that the connection is interrupted over the last frame. After 6 seconds it counts the connection as lost and reconnects.
