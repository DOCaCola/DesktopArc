# 02 arc-proto

Control messages, clipboard and cursor messages, agent IPC messages, and the 20-byte input records. Design references are [05 Connectivity and protocol](../design/05-connectivity-and-protocol.md), [11](../design/11-keyboard-cursor-and-game-mode.md), and [12](../design/12-clipboard.md).

## Tasks

- [x] `proto/desktoparc.proto` as the single schema shared with the Swift and C# clients
- [x] Build script that compiles the schema with protox and prost-build, so no `protoc` install is needed
- [x] Control channel messages for hello, sign-in, display offer and request, stream settings, input ownership, secure attention, capture hints, lock keys, frame times, clock probes, video pause, errors
- [x] Cursor shape and cursor position messages
- [x] `Participants` as control message body 30, and the `presence` channel with `PresencePointer` and `ParticipantPointer` for shared sessions, design document 18
- [x] Clipboard offer, request, chunk, and cancel messages
- [x] Agent commands and agent events for the service and agent pipe
- [x] Input record encoding and decoding in big-endian with all nine record types
- [x] Data channel labels and length-prefixed framing helpers
- [x] Protocol version constants

## Later

- [ ] Unit tests for record round trips and malformed input
- [ ] Fuzz target for record decoding and protobuf decoding
- [ ] Gamepad and pen records, Phase 4
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
