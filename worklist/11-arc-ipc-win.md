# 11 arc-ipc-win

Local IPC between arc-host and arc-agent. Design references are [04](../design/04-architecture.md) and [06](../design/06-security.md).

## Tasks

- [x] Named pipes for commands and events, one per direction, with access for SYSTEM only
- [x] Security descriptor for SYSTEM and one user account, for the pipes of the arc-user helper
- [x] Request pipe that serves one client after another under the same name, for `arc-user send`, with a check of the server's process ID on the client side
- [x] Length-prefixed protobuf framing on the pipes
- [x] Shared-memory ring for encoded video and audio, single producer and single consumer, with a wake-up event and SYSTEM-only access
- [x] Ring records for the sound layout, an encoded AudioFormat ahead of the sound packets in that layout
- [x] Frame record header with kind, display, codec, flags, and timestamps
- [x] System-wide monotonic clock in microseconds from the performance counter
- [x] Pipe name, credential provider class ID, and the JSON messages between the service and the credential provider, design document 06

## Later

- [x] Tests for wrap-around and a full ring
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
