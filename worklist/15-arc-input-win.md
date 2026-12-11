# 15 arc-input-win

Input injection on Windows hosts. Design references are [04](../design/04-architecture.md), [05](../design/05-connectivity-and-protocol.md), and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] Keys by scan code with the extended flag, tracking held keys
- [x] Absolute pointer moves from display coordinates to the virtual desktop
- [x] Relative moves from running totals per capture epoch, with wrapping arithmetic
- [x] Dropping pointer records older than the last applied one
- [x] Buttons with their own coordinates, vertical and horizontal wheel
- [x] Unicode text with surrogate pairs
- [x] Release all held keys and buttons
- [x] Lock key states and toggling Caps Lock to match the client
- [x] `SendSAS` for the service and `LockWorkStation`

## Later

- [ ] Pen and touch through synthetic pointer devices, Phase 4
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
