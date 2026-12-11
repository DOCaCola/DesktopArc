# 09 arc-transport

The WebRTC peer connection on str0m, with UDP sockets in the host's ICE port range, data channels, video and audio tracks, bandwidth estimation, and frame admission. Design references are [02](../design/02-streaming-options.md), [04](../design/04-architecture.md), and [05](../design/05-connectivity-and-protocol.md).

## Tasks

- [x] Host candidate gathering on local IPv4 and global IPv6 addresses, with sockets bound in UDP 40401 to 40499
- [x] Run loop on its own thread that follows str0m's drain-to-timeout rule
- [x] Answer to the client's first offer, which carries data channels only
- [x] Renegotiation that adds one video track per display and one audio track
- [x] Data channels by label, with their delivery settings from the protocol
- [x] Video writes with H.264 and HEVC payload types and 90 kHz media time, and Opus writes
- [x] Keyframe requests from PLI and FIR as events
- [x] Bandwidth estimate events from transport-wide congestion control, and the bitrate split per display
- [x] Frame admission from a send budget fed at the estimated rate
- [x] Local DTLS fingerprint for signing, and the remote fingerprint from the SDP

## Notes

- str0m 0.26 configures bandwidth estimation with a minimum and a desired rate. The minimum is a padding floor, so the transport passes zero and only tells str0m the desired rate. Idle screens therefore send no padding.
- Opus is negotiated without RED, the redundant audio payload that str0m 0.26 can add.

## Later

- [ ] Server-reflexive candidates, TURN client, and port mappings, Phase 2 and spike S10
- [ ] ICE restart on client network changes
- [ ] Decision between str0m and libwebrtc in spike S3
- [ ] Fuzz targets for each network parser
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
