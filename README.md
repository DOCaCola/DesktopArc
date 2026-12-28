# DesktopArc

DesktopArc is a low-latency remote desktop for reaching your own computers. It brings the screen and sound of a Windows PC to a native Mac app and sends back keyboard, mouse, microphone and game controller input. A session also shares the clipboard and transfers files.

Computers connect directly where the network allows it and through a relay otherwise. A broker that you can host yourself makes your computers reachable from other networks without port forwarding.

## Status

DesktopArc is in development and has no release yet. The Mac app, the broker and the Windows host build from this repository. The host has no setup program yet, and the [worklist](worklist/README.md) lists the functions that are still missing. A Windows client and a macOS host are planned.

## Code

The shared core, the broker and the host are written in C++20. The Mac app uses Swift on top of the same core.

| Path | Contents |
| --- | --- |
| [`native/core`](native/core) | Protocol, sign-in, WebRTC transport, bandwidth control, clipboard, file transfer and local discovery |
| [`native/client`](native/client) | Client library with its C and Swift interfaces |
| [`native/broker`](native/broker) | Accounts, device enrollment and connection setup between networks |
| [`native/console`](native/console), [`native/user`](native/user) | Host components for sound, microphone and file access |
| [`native/linksim`](native/linksim) | Network simulator for performance tests |
| [`apps/macos-client`](apps/macos-client) | Mac app |
| [`design`](design/README.md) | Design documents |

## Build

The [Mac app instructions](apps/macos-client/README.md) list the requirements and the build steps for macOS 15 or later.

On Linux, this command builds the core, the broker and the network simulator in Docker and runs their tests.

```sh
bash native/tools/linux.sh release
```

The [native code guide](native/README.md) covers the broker, the simulator and the Windows components.

## License

DesktopArc is licensed under the [Mozilla Public License 2.0](LICENSE). Each source file carries the identifier `SPDX-License-Identifier: MPL-2.0`. [10 Licensing](design/10-licensing.md) covers the license obligations and the licenses of dependencies.
