# 09 arc-transport

The WebRTC peer connection on str0m, with UDP sockets in the host's ICE port range, data channels, video and audio tracks, bandwidth estimation, and frame admission. Design references are [02](../design/02-streaming-options.md), [04](../design/04-architecture.md), and [05](../design/05-connectivity-and-protocol.md).

## Tasks

- [x] Host candidate gathering on local IPv4 and global IPv6 addresses, with sockets bound in UDP 40401 to 40499 from a random port of the range on. The previous version took the first free port, so a host whose process stopped without deleting its TURN allocation sent its next allocation from the same address and port, which coturn answers with an unsigned 437 Allocation Mismatch until the old allocation expires, reproduced against the test coturn. After the Windows host was killed during a relay session, its next two relay sessions allocated without errors. The transport logs its socket addresses at start
- [x] Run loop on its own thread that follows str0m's drain-to-timeout rule
- [x] Answer to the client's first offer, which carries data channels only
- [x] Renegotiation that adds one video track per display and one audio track
- [x] The audio track is two-way, and clients write their microphone to it. Host sound over the two-way track tested with arc-probe
- [x] `MediaSender::send` for data channel messages that must leave in order with the media, such as the sound layout ahead of its packets
- [x] Interfaces of local virtual machines stay out of ICE gathering, on Windows also host-only adapters found by their adapter description. Tested on this PC, whose VirtualBox host-only adapter is named Ethernet 2
- [x] Data channels by label, with their delivery settings from the protocol
- [x] Video writes with H.264 and HEVC payload types and 90 kHz media time, and Opus writes
- [x] AV1 payload type, with temporal units of OBUs that carry their sizes in both directions. str0m drops temporal delimiters and marks keyframes that start with a sequence header
- [x] The `gamepad` data channel, unordered without retransmissions
- [x] Keyframe requests from PLI and FIR as events
- [x] Bandwidth estimate events from transport-wide congestion control, and the bitrate split per display
- [x] Frame admission from a send budget fed at the estimated rate
- [x] Local DTLS fingerprint for signing, and the remote fingerprint from the SDP
- [x] Path statistics once a second from str0m, with the round trip of the ICE checks, loss in both directions, and the selected address pair and protocol
- [x] Send queue per reliable data channel for messages that str0m's send buffer has no room for, written as acknowledgements free room, control first and files last. Unreliable messages are dropped when the buffer is full. Tested with a 30 MiB file transfer from arc-probe

## Notes

- str0m 0.26 configures bandwidth estimation with a minimum and a desired rate. The minimum is a padding floor, so the transport passes zero and only tells str0m the desired rate. Idle screens therefore send no padding.
- Opus is negotiated without RED, the redundant audio payload that str0m 0.26 can add.
- str0m's data channel send buffer is shared by all channels and holds written data until the peer acknowledges it. `Channel::write` returns false for a message that does not fit, 128 KiB by default. The transport ignored that result, so file chunks beyond the first 128 KiB were lost and the receiver failed the transfer. The buffer is now 1 MiB, which caps data channel throughput at about 1 MiB per round trip.
- str0m packetizes one queued frame per timeout and refuses writes once 512 frames wait. The engine used to wait at least 1 ms for a due timeout, which lasts a whole 15.6 ms timer tick on Windows, so at 60 to 120 frames per second the queue filled up, latency grew by seconds, and frames were dropped. A due timeout now runs at once. A view-only session over the LAN address went from 34.6 to 86.8 frames per second with no dropped writes, and the host used about 6 % of one core at 118 frames per second.

## Later

- [x] Server-reflexive candidates, TURN client, and port mappings, Phase 2 and spike S10. `TransportConfig` takes STUN and TURN servers, a candidate policy for all, direct-only, or relay-only candidates, and an HTTP proxy for TURN over TCP and TLS. TURN over UDP and TCP was tested with a local coturn and arc-probe's relay check, TURN over TLS was tested with the Windows host in a brokered relay-only session against a TLS relay with a test CA, and the statistics name the relay and whether it is reached over UDP, TCP, or TLS. `port_mapping` asks the gateway for a mapping through PCP, NAT-PMP, and UPnP IGD in that order, offers it as a server-reflexive candidate, renews it at half the lease, and deletes it when the transport stops. PCP and NAT-PMP mappings keep the socket of their first request, because routers answer renewals and deletions only from that source port. Tested with a simulated router. The test network's router refuses all three for the Mac, and grants the Windows host PCP mappings of 120 seconds, whose renewal and deletion from one socket were checked with a script. A brokered session of 200 seconds on the Windows host renewed its PCP mapping every 60 seconds from the socket of the first request, the router answered every renewal, the external port stayed, and the mapping was deleted when the session ended
- [ ] ICE restart on client network changes
- [ ] Prefer relayed candidates by the transport to the TURN server, UDP before TCP before TLS. str0m 0.26 ranks a side's relayed candidates by the order they are added and offers no way to set their local preference, so the allocation that completes first wins. In a brokered relay-only session the Windows host's leg went to coturn over TCP while its UDP allocation to the same server worked, and the Mac's leg went over UDP. A TCP leg adds head-of-line blocking to the video on lossy paths. Needs a local preference hook in str0m or the is crate
- [ ] Decision between str0m and libwebrtc in spike S3
- [x] A paused send budget that a new bitrate estimate refilled before the timeout polled it is due at once. The negative wait had panicked the transport thread, which ended a host session half a second after the client resumed video
- [ ] Fuzz targets for each network parser
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
