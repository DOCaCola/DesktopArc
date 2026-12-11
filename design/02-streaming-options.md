# 02 Streaming options

## Requirements

DesktopArc's transport has to meet these requirements.

- Traverse NAT and fall back to relays when a direct path fails.
- Encrypt end to end, with relays and the broker unable to read traffic.
- Adapt the bitrate to the link within a few round trips and recover from packet loss without a visible freeze.
- Carry several video streams, audio, input, cursor updates, and clipboard data in one session.
- Accept frames from DesktopArc's own GPU encoders.
- Run the same transport code in Windows and macOS hosts and clients.
- Fit DesktopArc's MPL 2.0 license ([10 Licensing](10-licensing.md)).

## screen-relay

screen-relay from Vercel Labs streams a desktop to a browser and gives AI agents a CLI, a Node SDK, and an HTTP and WebSocket API for the same session. Its engine captures the screen, encodes H.264, and serves the viewer, the stream, and the input API on one port. ([README](https://github.com/vercel-labs/screen-relay))

| Area | screen-relay | Consequence for DesktopArc |
| --- | --- | --- |
| Transport | Binary messages over a WebSocket, built on libwebsockets and TCP | Head-of-line blocking on lossy links, no NAT traversal or relays |
| Encoder | x264 with ultrafast and zerolatency settings on one thread, CPU color conversion to NV12 | CPU-bound at high resolutions and frame rates |
| Decoder | WebCodecs in the browser viewer | Native clients need their own decoder |
| Windows capture | Desktop Duplication in the signed-in user's session, frames read on the CPU | No service mode, no sign-in screen, no RDP sessions |
| macOS capture | The signed-in user's display on macOS 12.3 and later, with the Screen & System Audio Recording and Accessibility permissions, no virtual displays, pointer left out of the video | A reference point for Mac host spike S8 |
| Displays | One display per session, and the stream stops when that display changes size or position | Virtual displays that follow the client window need a reconnect |
| Frame rate and bitrate | Up to 120 fps with a default of 60, 1 to 40 Mbps starting at 8 Mbps | Adequate for LAN tests |
| Input | SendInput, HID usage codes, coordinates from 0 to 65535, one input owner | Elevated windows refuse its input |
| Audio | None documented | |
| Access control | Session token plus scoped grants for watching or control, with a lifetime and an optional single-connection limit | Good model for share links |
| License | Apache-2.0, with an engine that links x264 under GPL-2.0-or-later | Reusing engine code brings GPL obligations |

Sources for the table are the [Windows guide](https://screen-relay.dev/docs/windows), the [macOS guide](https://screen-relay.dev/docs/macos), [CONTRIBUTING.md](https://github.com/vercel-labs/screen-relay/blob/main/CONTRIBUTING.md), [PROTOCOL.md](https://github.com/vercel-labs/screen-relay/blob/main/PROTOCOL.md), [How streaming works](https://screen-relay.dev/docs/how-streaming-works), and [Remote access](https://screen-relay.dev/docs/remote-access).

Its rate control deserves a close look. The viewer acknowledges every frame and reports how long the frame waited before drawing. From these acknowledgements the engine derives a base delay and a standing queue, sizes the number of frames in flight from the round trip, pauses capture while a queue stands, cuts the bitrate by a quarter when the network queue is high, and raises it by 10 % per second while the link is clear. The engine captures only when the screen changed, reads only the changed region, skips unchanged blocks, and sends a few refinement frames that sharpen the picture once the screen goes quiet. ([How streaming works](https://screen-relay.dev/docs/how-streaming-works))

DesktopArc borrows these ideas.

- Capture only when the transport can accept another frame, so frames never queue behind congestion.
- Capture changed regions only and send nothing when nothing changed.
- Send a low-quantizer refinement frame after motion stops so text turns sharp.
- Send the cursor separately and draw it on the client.
- Encode keys as physical HID usages, send Unicode text separately, and release held keys when input ownership ends.
- Keep one input owner per session, with view-only observers and an explicit take-control action.
- Issue scoped, expiring grants for watch or control links.

screen-relay can capture a VDD display today through its `--output` option, which makes it a baseline for spike S1 that needs no new code. ([Windows guide](https://screen-relay.dev/docs/windows))

## WebRTC

WebRTC bundles the pieces a remote desktop needs on the internet. ICE with STUN and TURN finds a direct path or a relay, DTLS-SRTP encrypts every media packet, transport-wide congestion control feeds a bandwidth estimator, NACK and RTX retransmit lost packets, and SCTP data channels carry reliable or unreliable messages. Every major browser implements it too, which keeps a browser client possible later.

| Library | Language and license | Strengths | Gaps for DesktopArc |
| --- | --- | --- | --- |
| libwebrtc | C++, BSD-3-Clause | Complete stack with bandwidth estimation, pacing, NACK, RTX, FEC, TURN, and a jitter buffer, the same code Chrome runs. LiveKit's Rust SDK ships prebuilt binaries and Rust bindings | Large build, an API designed around its own capture and encode pipeline, GPU encoders plug in through a custom encoder factory |
| str0m | Rust, MIT or Apache-2.0 | Sans-I/O design, accepts already encoded frames, transport-wide congestion control, bandwidth estimation, NACK, simulcast, data channels, DTLS through Windows CNG or Apple CryptoKit, tested on Windows and macOS on x64 and ARM64 | No TURN client, no adaptive jitter buffer, no capture, encode, or decode |
| libdatachannel | C++, MPL-2.0 | Small, data channels and media transport, RTX, prebuilt Windows libraries | Its feature list names no bandwidth estimator |

Sources are the [str0m README](https://github.com/algesten/str0m), [libdatachannel README](https://github.com/paullouisageneau/libdatachannel), and [LiveKit Rust SDKs](https://github.com/livekit/rust-sdks).

## Moonlight and Sunshine

Sunshine is a self-hosted game streaming host for Moonlight clients, licensed under GPL-3.0. It negotiates sessions over RTSP, carries control traffic over ENet on UDP, and sends video as RTP packets with forward error correction and encryption. It encodes on NVIDIA, AMD, and Intel GPUs. ([Sunshine documentation](https://docs.lizardbyte.dev/_/downloads/sunshine/en/v0.22.2/pdf/), [overview of Sunshine's stream transport](https://deepwiki.com/SunshineStream/Sunshine/2.2-rtsp-and-stream-transport))

Its LAN latency is the reference point for gaming. The protocol has no ICE or relays, so internet use depends on port forwarding, UPnP, or a VPN. The Apollo fork adds per-client virtual displays through SudoVDA, which ships with a project certificate. ([VDD driver comparison](https://github.com/VirtualDrivers/Virtual-Display-Driver#comparison-with-other-idds))

## Custom UDP or QUIC transport

A custom protocol over UDP gives full control over packetization, FEC, and pacing. DesktopArc would then build NAT traversal, relays, a key exchange, and congestion control that WebRTC already provides. QUIC through the Rust crate quinn brings encryption, congestion control for bulk transfers, and unreliable datagrams, and it still leaves NAT traversal, relays, and real-time rate control to DesktopArc. ([quinn](https://github.com/quinn-rs/quinn))

## Comparison

| Criterion | screen-relay | WebRTC with libwebrtc | WebRTC with str0m | Moonlight and Sunshine | Custom UDP or QUIC |
| --- | --- | --- | --- | --- | --- |
| NAT traversal and relays | Missing | Built in | ICE built in, TURN client missing | Missing | To build |
| End-to-end encryption | TLS to the engine | DTLS-SRTP | DTLS-SRTP | Built in | To build |
| Loss recovery | TCP retransmission | NACK, RTX, FEC, PLI | NACK, RTX, PLI | FEC | To build |
| Congestion control | Acknowledgement-based | Google congestion control | Estimator based on transport-wide feedback | Bitrate chosen by the client | To build |
| Same code in Windows and macOS hosts and clients | Hosts on both, browser viewer only | Yes, with LiveKit's prebuilt binaries | Yes, Rust only | Separate host and client code bases | Yes |
| DesktopArc's GPU encoders | Engine changes | Custom encoder factory | Encoded frames passed in | Built-in encoders | Yes |
| Several displays per session | One | Yes | Yes | One | Yes |
| Audio | No | Yes | Opus frames from DesktopArc | Yes | To build |
| MPL 2.0 fit | Engine links GPL x264 | Yes | Yes | GPL-3.0 | Yes |
| Effort | Low to start, high to grow | Medium, heavy build | Medium | High to adapt | Highest |

## Recommendation

Use WebRTC (D1). It covers NAT traversal, relays, encryption, and congestion control without new protocol work.

str0m is the leading library candidate (D6). DesktopArc already owns capture, GPU encoding, and native decoding, which are the parts str0m leaves out. str0m is written in Rust and can run DTLS on Windows CNG or Apple CryptoKit, so it builds for Windows and macOS on x64 and ARM64 without OpenSSL, and the Windows host, the Mac host, and both clients run the same transport code. Its sans-I/O design lets the frame pacer read transport state directly, Rust's memory safety matters for network-facing code in a LocalSystem service on Windows and a root daemon on macOS, and its license fits. The cost is a TURN client, which DesktopArc writes or adopts, plus FEC if spike S3 shows that retransmission alone recovers too slowly on long links. ([str0m](https://github.com/algesten/str0m))

libwebrtc takes over if spike S3 shows str0m's bandwidth estimator reacting too slowly to a bandwidth drop or its loss recovery producing longer freezes. LiveKit's Rust SDK downloads prebuilt libwebrtc binaries for Windows and macOS, which keeps that switch affordable. ([LiveKit Rust SDKs](https://github.com/livekit/rust-sdks))

## Codec strategy

| Codec and format | Role | Windows host encoders | Mac host encoders | Decoders |
| --- | --- | --- | --- | --- |
| H.264 4:2:0 8-bit | Baseline for every client | NVENC, AMF, Intel VPL, Media Foundation, OpenH264 | VideoToolbox | VideoToolbox on every Mac, Media Foundation or Direct3D 11 video decoding on Windows |
| HEVC 4:2:0 8-bit and 10-bit | Better quality per bit, HDR | NVENC, AMF, Intel VPL | VideoToolbox | VideoToolbox, Windows GPUs with HEVC decoding |
| HEVC 4:4:4 8-bit and 10-bit | Sharp text and accurate color | NVENC, Intel VPL on GPUs with 4:4:4 support | VideoToolbox on Macs whose encoder supports it, recorded in spike S8 | Macs with 4:4:4 hardware decoding, recorded in spike S5, and Windows GPUs with 4:4:4 decoding |
| AV1 4:2:0 | Lower bandwidth at high resolutions | Recent NVIDIA, AMD, and Intel GPUs | Not planned | Macs with an M3 chip or later, recent Windows GPUs |

Phase 1 sends H.264 and HEVC 4:2:0 to the macOS client, and HEVC 4:4:4, 10-bit, and AV1 follow in Phase 4 ([07 Roadmap and spikes](07-roadmap-and-spikes.md)). On Windows clients, Media Foundation decodes HEVC only with Microsoft's HEVC Video Extensions installed, and spike S6 decides how the client handles that ([04](04-architecture.md)).

AV1 travels as temporal units of OBUs that carry their sizes, the low overhead bitstream format. str0m packetizes them in the Alliance for Open Media's RTP payload format, drops temporal delimiters, and marks a new coded video sequence when a temporal unit starts with a sequence header, so host keyframes carry one. Windows hosts encode AV1 with the GPU's Media Foundation encoder, which on NVIDIA GPUs of the RTX 40 series and later puts a sequence header in front of every keyframe without further settings. The macOS client offers AV1 when VideoToolbox decodes it in hardware, builds the `av1C` record of the format description from the sequence header, and leaves temporal delimiters, tile lists, and padding out of its samples. Hosts prefer AV1, then HEVC, then H.264, and the codec menu offers Automatic, H.264, HEVC, and AV1 for each computer.

Each computer also has a color format, 4:2:0 8-bit, 4:4:4 8-bit, 4:2:0 10-bit, or 4:4:4 10-bit, which applies at the next connection. 4:4:4 keeps colored text and thin lines sharp, and 10-bit removes banding from gradients, both at a higher bitrate. The client's hello lists its decoders with the chosen format first and 4:2:0 8-bit after it, and within each format the codecs of the codec setting. A format appears only with codecs the client decodes in hardware. The macOS client always lists H.264 and HEVC in 4:2:0 8-bit and AV1 in 4:2:0 8-bit where hardware decodes AV1. It lists the other HEVC formats where VideoToolbox creates a hardware decoder for the parameter sets of a small sample stream in that format, which an M4 Pro does for all three. The host takes the client's formats in order and, within one format, the first codec of its preference that both sides support, so a client asking for 4:4:4 gets HEVC 4:4:4 before AV1 4:2:0 and falls back to 4:2:0 8-bit on hosts without a 4:4:4 encoder. The macOS client decodes 10-bit streams to 10 bits per component and presents them in a Metal layer of the same depth, which in a test with a gradient kept 876 steps where 8-bit output kept 255. Frames whose stream signals the PQ or HLG transfer function show with extended dynamic range in the matching BT.2100 color space, so an HDR stream from a host uses the headroom of the Mac's screen. Windows hosts send HDR in 10-bit streams from displays that run in HDR mode, and the stream announcement tells the client the chroma format, bit depth, and whether the stream carries HDR ([03](03-virtual-display-driver.md)).

The macOS client tags its video as Rec. 709, and Core Animation converts it to the color space of the screen. A per-computer Color Passthrough setting turns the conversion off, so the screen shows the host's pixel values as they are. It suits hosts where color-managed applications already render for the Mac display's profile, and it applies at once.

Cisco distributes OpenH264 binaries and covers the H.264 patent royalties for binaries downloaded from Cisco, which makes OpenH264 the software fallback on Windows hosts. ([OpenH264](https://www.openh264.org/)) Patent licensing for HEVC and AV1 through GPU vendor encoders needs a separate legal review.

Every codec gets the refinement frame described above, a frame that encodes the unchanged screen again at a much higher bitrate once the screen stops changing.
