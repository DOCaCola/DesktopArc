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

## Capture and input

DesktopArc follows these rules with every transport.

- Capture only when the transport can accept another frame, so frames never queue behind congestion.
- Capture changed regions only and send nothing when nothing changed.
- Send a low-quantizer refinement frame after motion stops so text turns sharp.
- Send the cursor separately and draw it on the client.
- Encode keys as physical HID usages, send Unicode text separately, and release held keys when input ownership ends.
- Keep one input owner per session, with view-only observers and an explicit take-control action.
- Issue scoped, expiring grants for watch or control links.

## WebRTC

The C++ transport uses libdatachannel for peer connections, libjuice for ICE, libsrtp for media protection and usrsctp for data channels. The [build recipe](../native/tools/prepare.sh) pins the sources and applies the changes that the session depends on. A site can supply STUN and TURN servers through the broker. Direct sessions also work without a broker.

DesktopArc owns the encoded picture pipeline. Each display has a [packetizer](../native/core/video_source.cpp). One [pacer](../native/core/pacer.cpp) schedules all displays and repairs. The [receiver](../native/core/video_receiver.cpp) groups packets into pictures, asks for missing packets and requests a keyframe when it cannot reconstruct a usable image. The [estimator](../native/core/screen.cpp) uses transport feedback across the session. A screen that has stopped changing needs little bandwidth, so low delivery by itself does not imply a slow path.

The agent captures at the requested native resolution and keeps the most recent image while the send budget is full. The frame scheduler controls cadence and requests a refinement after activity stops. The host can reduce frame rate or bitrate under load. It keeps the pixel dimensions fixed. A large picture increases queue delay and can delay control replies. Evaluate input, picture age, freezes and text quality together with throughput.

## WebSocket over TCP

A WebSocket reaches every browser and needs little code. TCP delivers in order, so one lost packet holds back all later video, audio, and input until its retransmission arrives. It also leaves NAT traversal and relays to DesktopArc.

## Validation

The [simulator](../native/linksim) exercises competing traffic, losses and capacity changes. Its generated frame sizes are test inputs. On a slow link the encoder and driver determine the real size after a pause. Verify hardware output, display cadence and control latency on a physical host before drawing product conclusions.

## Codec strategy

| Codec and format | Role | Windows host encoders | Mac host encoders | Decoders |
|---|---|---|---|---|
| H.264 4:2:0 8-bit | Baseline | Media Foundation, optional OpenH264 | VideoToolbox target | VideoToolbox on Mac |
| HEVC 4:2:0 | Higher compression and 10-bit color | Media Foundation where supported | VideoToolbox target | Hardware probe per format |
| HEVC 4:4:4 | Text and color detail | Direct encoder integration remains open | Verify per device | Hardware probe per format |
| AV1 4:2:0 | High resolution at lower rates | Hardware Media Foundation transform | Outside the Mac host target | Hardware probe per format |

The client offers the formats its hardware can decode. The host selects a compatible encoder on the capture adapter. Windows hardware support needs a check on each target GPU.

AV1 travels as temporal units of OBUs that carry their sizes, the low overhead bitstream format. The libdatachannel AV1 packetizer sends them in the Alliance for Open Media's RTP payload format, drops temporal delimiters, and marks a new coded video sequence when a temporal unit starts with a sequence header, so host keyframes carry one. Windows hosts encode AV1 with the GPU's Media Foundation encoder, which on NVIDIA GPUs of the RTX 40 series and later puts a sequence header in front of every keyframe without further settings. The macOS client offers AV1 when VideoToolbox decodes it in hardware, builds the `av1C` record of the format description from the sequence header, and leaves temporal delimiters, tile lists, and padding out of its samples. Hosts prefer AV1, then HEVC, then H.264, and the codec menu offers Automatic, H.264, HEVC, and AV1 for each computer.

Each computer also has a color format, 4:2:0 8-bit, 4:4:4 8-bit, 4:2:0 10-bit, or 4:4:4 10-bit, which applies at the next connection. 4:4:4 keeps colored text and thin lines sharp, and 10-bit removes banding from gradients, both at a higher bitrate. The client's hello lists its decoders with the chosen format first and 4:2:0 8-bit after it, and within each format the codecs of the codec setting. A format appears only with codecs the client decodes in hardware. The macOS client always lists H.264 and HEVC in 4:2:0 8-bit and AV1 in 4:2:0 8-bit where hardware decodes AV1. It lists the other HEVC formats where VideoToolbox creates a hardware decoder for the parameter sets of a small sample stream in that format, which an M4 Pro does for all three. The host takes the client's formats in order and, within one format, the first codec of its preference that both sides support, so a client asking for 4:4:4 gets HEVC 4:4:4 before AV1 4:2:0 and falls back to 4:2:0 8-bit on hosts without a 4:4:4 encoder. The macOS client decodes 10-bit streams to 10 bits per component and presents them in a Metal layer of the same depth, which in a test with a gradient kept 876 steps where 8-bit output kept 255. Frames whose stream signals the PQ or HLG transfer function show with extended dynamic range in the matching BT.2100 color space, so an HDR stream from a host uses the headroom of the Mac's screen. Windows hosts send HDR in 10-bit streams from displays that run in HDR mode, and the stream announcement tells the client the chroma format, bit depth, and whether the stream carries HDR ([03](03-virtual-display-driver.md)).

The macOS client tags its video as Rec. 709, and Core Animation converts it to the color space of the screen. A per-computer Color Passthrough setting turns the conversion off, so the screen shows the host's pixel values as they are. It suits hosts where color-managed applications already render for the Mac display's profile, and it applies at once.

Cisco distributes OpenH264 binaries and covers the H.264 patent royalties for binaries downloaded from Cisco, which makes OpenH264 the software fallback on Windows hosts. ([OpenH264](https://www.openh264.org/)) Patent licensing for HEVC and AV1 through GPU vendor encoders needs a separate legal review.

The frame scheduler can request a refinement picture after the desktop becomes idle.
