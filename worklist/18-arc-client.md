# 18 arc-client

The client core that the native clients call through UniFFI, plus the command-line probe and the bindings generator. Design references are [04](../design/04-architecture.md), [05](../design/05-connectivity-and-protocol.md), and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] Client role in arc-transport, with the first offer carrying every data channel and answers to the host's renegotiation offers
- [x] Session thread with the TLS WebSocket, host key pinning, signed descriptions, and the sign-in flow for host accounts and paired devices
- [x] Session states, cursor shapes and positions, and host errors through a foreign delegate
- [x] Video access units through a C callback declared in `include/arc_client.h`, with frames held back until a keyframe after loss
- [x] Input records for keys, pointer, buttons, wheel, release all, and Ctrl+Alt+Del
- [x] Device fingerprint and the macOS key code table for the client's settings and key events
- [x] Keyboard profile per session, with the default for the host's platform until the client sets one
- [x] `arc-probe`, a command-line client that signs in, saves video samples, and checks cursor shapes
- [x] `uniffi-bindgen` for the Swift and Kotlin bindings
- [x] Build with Rust 1.100.1 for Windows and Apple targets, clippy and rustfmt clean

## Later

- [ ] Clipboard sharing
- [ ] Sound and microphone tracks
- [ ] Virtual display requests and display changes during a session
- [ ] Statistics overlay data
- [ ] Session resume after a network change
- [ ] Test with the macOS client against a Windows host
