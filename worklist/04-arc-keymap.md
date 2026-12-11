# 04 arc-keymap

HID usage tables and the host-side translation to Windows scan codes. Design references are [05](../design/05-connectivity-and-protocol.md) and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] HID keyboard page usages as named constants
- [x] Table from HID usages to Windows set 1 scan codes with the extended-key flag
- [x] Modifier and lock key usages, and the modifier mask bits of input records
- [x] Keyboard profiles with key remapping, the Mac and Windows layout switch, and shortcut conversions for a Mac client on a Windows host, applied in the client core
- [x] Tests for remaps, the layout switch, Command shortcuts, Command taps, redo, quit, and Ctrl+Option+Delete
- [x] Send keys menu per host platform, and key combinations that bypass the profile and keep held modifiers consistent
- [x] Key names per host platform and the list of remap target keys for the remapping editors

## Later

- [ ] Shortcut conversions for a Windows client on a Mac host
- [x] User-defined Send keys entries and sequences of combinations, stored per computer by the clients. The Mac client keeps them in the keyboard settings and sends each combination with `send_key_combination`
- [x] Client shortcuts bound to Send keys entries. The Mac client binds user entries to Control, Option, and Command with a digit from 1 to 8
- [ ] Character layout of the client keyboard, Phase 2
- [x] macOS virtual key code table for the Mac client and Mac host
- [x] Tests that every usage in the table round-trips
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
