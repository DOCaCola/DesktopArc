# 09 Languages

## Build boundaries

DesktopArc uses C++20 for the portable libraries, transport, console integration, broker and command-line programs. [CMake](../native/CMakeLists.txt) defines the targets. [The build guide](../native/README.md) lists the dependencies and verification commands.

| Layer | Implementation | Interface |
|---|---|---|
| Shared protocol | Protocol Buffers and fixed-width input reports | A host protoc compiler generates C++ sources for the target library. |
| Client session | C++ | Opaque handles, C callbacks and explicit ownership in [native/client](../native/client) |
| Mac app | Swift 6, AppKit, SwiftUI, VideoToolbox and Metal | Xcode builds one static library per target architecture and imports the C headers. |
| Windows host libraries | C++ and Windows SDK | Direct3D, DXGI, Media Foundation, WASAPI and Win32. The service and agent exchange framed messages and media records. |
| Broker | C++ on Linux | HTTPS, WebSocket, SQLite and a command interface |
| Validation | C++, Swift, Python and shell | CTest drives unit, process and local network tests. |

## Ownership and execution

A session owns its network connections. A callback signals the owning loop when work becomes available. Dispatch to the UI thread before changing interface state. Raw pointers into received records stay within their specified lifetimes. C++ exceptions must be handled before returning across the C API.

A cross-build uses a compiler and libraries for the target architecture. Its build tools, including protoc, run on the build machine. Keep each architecture in a separate build directory and verify both the generated code and the linked binaries.

## Other platforms

The Windows client design uses a WinUI shell with native rendering. The Mac host design uses a daemon and an agent with the user's permissions. Neither is a shipping target. Their platform-specific code uses the same protocol as the Mac client and Windows service libraries.
