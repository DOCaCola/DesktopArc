# Host backend worklist

This worklist covers the Phase 1 host backend from the [design documents](../design/README.md): the shared Rust core crates that a Windows host links, the Windows service `arc-host`, and the session agent `arc-agent`. Each item has its own file with tasks, design references, and work that waits for a spike or a later phase.

The workspace builds with Rust 1.100.1 for x86_64-pc-windows-msvc, and clippy and rustfmt report nothing. Unit tests cover the key table, CF_HTML offsets, and the frame ring. Every item ends with a test task that stays open until the code has run on a Windows host with a client.

| Item | Crate or area | Path | Status |
| --- | --- | --- | --- |
| [01](01-workspace.md) | Cargo workspace and toolchain | `Cargo.toml` | Built |
| [02](02-arc-proto.md) | Protocol messages and input records | `crates/core/arc-proto` | Built |
| [03](03-arc-identity.md) | Device keys, fingerprints, TLS certificate | `crates/core/arc-identity` | Built |
| [04](04-arc-keymap.md) | HID usages and Windows scan codes | `crates/core/arc-keymap` | Built |
| [05](05-arc-clipboard.md) | Clipboard offers, transfers, CF_HTML | `crates/core/arc-clipboard` | Built |
| [06](06-arc-audio.md) | Opus encoding and decoding | `crates/core/arc-audio` | Built |
| [07](07-arc-stats.md) | Frame timing and clock sync | `crates/core/arc-stats` | Built |
| [08](08-arc-discovery.md) | mDNS advertising | `crates/core/arc-discovery` | Built |
| [09](09-arc-transport.md) | WebRTC peer connection on str0m | `crates/core/arc-transport` | Built |
| [10](10-arc-session.md) | Signaling, negotiation, sign-in, trust | `crates/core/arc-session` | Built |
| [11](11-arc-ipc-win.md) | Pipes and shared-memory frame ring | `crates/windows/arc-ipc-win` | Built |
| [12](12-arc-display-vdd.md) | VDD control and display topology | `crates/windows/arc-display-vdd` | Built |
| [13](13-arc-capture-dxgi.md) | Desktop Duplication, desktops, cursor shapes | `crates/windows/arc-capture-dxgi` | Built |
| [14](14-arc-encode-win.md) | Media Foundation and OpenH264 encoders | `crates/windows/arc-encode-win` | Built |
| [15](15-arc-input-win.md) | Input injection and SAS | `crates/windows/arc-input-win` | Built |
| [16](16-arc-agent.md) | Session agent | `crates/windows/arc-agent` | Built |
| [17](17-arc-host.md) | Windows service | `crates/windows/arc-host` | Built |
| [18](18-arc-client.md) | Client core, probe, and bindings generator | `crates/core/arc-client`, `crates/tools` | Built |
| [19](19-arc-user.md) | User helper for file transfer | `crates/windows/arc-user` | Built |
| [20](20-arc-credprov.md) | Credential provider for sign-in at the sign-in and lock screens | `crates/windows/arc-credprov` | Built |

Status values are Planned, Written, Built, and Tested.
