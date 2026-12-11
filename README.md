# DesktopArc

DesktopArc is a low-latency remote desktop product for reaching your own computers. Hosts run Windows or macOS, and clients are native apps for macOS and Windows.

The project is in the design phase. The [design documents](design/README.md) cover scope, streaming, virtual displays, architecture, connectivity, security, the roadmap, the macOS host, languages and licensing.

## Code

The Phase 1 host backend for Windows is written in Rust and builds with `cargo build --workspace` on Windows. It has not run on a host with a client yet. The [worklist](worklist/README.md) tracks each crate.

| Path | Contents |
| --- | --- |
| `crates/core` | Platform-independent crates for the protocol, device identity, key mapping, clipboard, sound, statistics, local discovery, WebRTC transport, and session logic |
| `crates/windows` | The `arc-host` service, the `arc-agent` session agent, and the Windows crates for IPC, VDD and display topology, capture, encoding, and input |

## License

DesktopArc is licensed under the [Mozilla Public License 2.0](LICENSE). Each source file carries the identifier `SPDX-License-Identifier: MPL-2.0`. [10 Licensing](design/10-licensing.md) covers the license obligations and the licenses of dependencies.
