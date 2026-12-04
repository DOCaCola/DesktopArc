# 09 Languages

## Summary

DesktopArc uses three languages. Rust holds every part that more than one platform shares and every process that faces the network with elevated rights. Swift builds the Mac user interfaces and calls Apple's media frameworks, and C# builds the Windows client's user interface. Phase 1, a Windows host with a macOS client, needs Rust and Swift. C# arrives with the Windows client in Phase 2.

| Component | Language | Frameworks and libraries | Build | Phase |
| --- | --- | --- | --- | --- |
| Portable core, `crates/core/*` | Rust, 2024 edition | str0m, prost for Protocol Buffers, libopus | Cargo | 1 |
| Windows host service and agent, `crates/windows/*` | Rust, HLSL for the color conversion shader | `windows` crate for Win32, COM, DXGI, Direct3D 11, Media Foundation, and WASAPI, NVENC, AMF, Intel VPL, and OpenH264 through their C interfaces | Cargo | 1 |
| macOS client, `apps/macos-client` | Swift 6, Metal Shading Language | SwiftUI, AppKit, VideoToolbox, Metal, Core Audio, the core as an XCFramework | Xcode, Cargo for the XCFramework | 1 |
| Windows client shell, `apps/windows-client` | C# on .NET 10 | WinUI 3 and the Windows App SDK | dotnet and MSBuild | 2 |
| Windows client render engine, `arc-render-win` | Rust, HLSL | `windows` crate for Direct3D 11 and Media Foundation | Cargo, one DLL together with the core | 2 |
| Broker, `services/broker` | Rust | `arc-proto` from the core, tokio, an HTTP and WebSocket framework | Cargo, container image | 2 |
| Relays, `deploy/coturn` | coturn, unmodified | | Configuration only | 2 |
| Mac host daemon, `arc-hostd` | Rust | The core, `objc2` crates for the Apple frameworks the daemon calls | Cargo | 3 |
| Mac host agent, `apps/macos-host-agent` | Swift 6, one Objective-C header | ScreenCaptureKit, VideoToolbox, Quartz events, CGVirtualDisplay, the core's IPC code as an XCFramework | Xcode | 3 |

## Constraints

The other documents set these requirements for the choice.

- Each client has a native interface (D7 in the [README](README.md)). The Mac client needs AppKit's event APIs for full screen, key handling, and cursor control, and the Windows client needs a Windows UI framework ([04 Architecture](04-architecture.md)).
- Hosts and clients share one implementation of the protocol, the WebRTC transport, the session state machine, sign-in, and device identity ([04 Architecture](04-architecture.md)).
- Network parsing runs inside a LocalSystem service on Windows hosts and a root daemon on Mac hosts. Memory corruption there gives an attacker the whole machine ([06 Security](06-security.md)).
- Capture, encoding, and pacing run against a frame interval of about 4 to 17 ms. Garbage collection pauses on that path show up as latency spikes.
- GPU encoder SDKs have C interfaces, and the Windows display and media APIs are COM interfaces. Apple's media frameworks have Objective-C and Swift APIs, and CGVirtualDisplay is a private Objective-C class.
- Every component builds for Windows and macOS on x64 and ARM64 from one repository.
- DesktopArc ships under MPL 2.0, so libraries need a permissive license or MPL 2.0, with platform runtimes from Apple and Microsoft as the exception ([10 Licensing](10-licensing.md)).
- A small team builds Phase 1, and each extra language adds a toolchain, a build, and code review skills to keep up.

## Language for the shared core

| Criterion | Rust | C++ | Go | C# | Swift |
| --- | --- | --- | --- | --- | --- |
| Memory safety in privileged network code | Yes | No | Yes | Yes | Yes |
| Garbage collector on the frame path | None | None | Yes | Yes | None, reference counting |
| WebRTC without a browser | str0m, LiveKit's bindings to libwebrtc | libwebrtc, libdatachannel | Pion | SIPSorcery | libwebrtc's Objective-C wrapper, Apple platforms only |
| Windows APIs | Microsoft's `windows` crate | Native | `x/sys/windows`, third-party COM packages | Native | C and C++ interop, few Windows libraries |
| Apple frameworks | `objc2` crates generated from Apple's SDK headers | Objective-C++ | cgo | .NET for macOS | Native |
| Embedding in Swift and C# apps | C ABI with generated bindings | C ABI with hand-written bindings | C ABI, with a Go runtime and garbage collector in each app | Native in C#, Native AOT library in Swift | Native in Swift, C ABI in C# |

Sources for the table are [str0m](https://github.com/algesten/str0m), [LiveKit Rust SDKs](https://github.com/livekit/rust-sdks), [windows-rs](https://github.com/microsoft/windows-rs), [objc2](https://github.com/madsmtm/objc2), [Pion WebRTC](https://github.com/pion/webrtc), [SIPSorcery](https://github.com/sipsorcery-org/sipsorcery), and [Swift on Windows](https://www.swift.org/install/windows/).

Rust is the choice for the core (D6 and D10). str0m, the leading WebRTC library in [02 Streaming options](02-streaming-options.md), is written in Rust and accepts DesktopArc's encoded frames directly, and its alternative, libwebrtc, has maintained Rust bindings from LiveKit. Rust provides memory safety without a garbage collector, which covers the privileged network processes and the frame path at once. Microsoft maintains the `windows` crate for Win32 and COM, and the `objc2` crates cover Apple's frameworks, so the Windows host and the Mac host daemon need no second language. UniFFI generates the Swift and C# bindings from one interface definition. The 2024 edition is the current Rust edition, stable since Rust 1.85. ([Rust 2024 edition guide](https://doc.rust-lang.org/edition-guide/rust-2024/index.html))

Rust also has costs.

- Calls into COM, Objective-C, and the GPU SDKs are `unsafe` code. Each platform crate wraps them in a small safe interface, and review treats every `unsafe` block as a security boundary.
- Compile times grow with the workspace. Small crates and CI caching keep rebuilds short.
- Developers who come from C# or Swift need time to learn ownership and lifetimes.

C++ comes closest. libwebrtc and every GPU SDK are native C or C++, and Objective-C++ calls Apple's frameworks directly. Its parsers would run without memory safety in LocalSystem and root processes, which [06 Security](06-security.md) counts as the main threat to host integrity.

Go has Pion, a complete WebRTC stack. A Go core inside the Swift and C# clients would add a second runtime and garbage collector to each app, and the frame path would run under that collector.

C# would match the Windows client. The macOS client would then load a Native AOT library with its own garbage collector, the root daemon on Mac hosts would run on .NET, and SIPSorcery would carry the transport.

Swift would match the macOS client and the Mac host. The Windows host and the Windows client would call Win32, COM, and the GPU SDKs through Swift's C and C++ interop with few Windows libraries to build on, and WebRTC on Windows would need bindings to libwebrtc.

## macOS client and Mac host agent

Swift 6 with SwiftUI and AppKit is Apple's own stack for native Mac apps, and VideoToolbox, ScreenCaptureKit, Metal, and Core Audio all have Swift APIs. SwiftUI covers the computer list and settings, and session windows use AppKit ([04 Architecture](04-architecture.md)). Presentation shaders use the Metal Shading Language if spike S5 picks `CAMetalLayer`.

The Swift 6 language mode checks for data races at compile time. The core calls back on its own threads, so the generated bindings and the callbacks need `Sendable` types. Spike S5 checks how UniFFI's generated Swift code behaves in the Swift 6 language mode.

The Mac host agent uses Swift for the same frameworks. It holds the privacy permissions ([06 Security](06-security.md)), so it also walks the user through granting them. CGVirtualDisplay is a private class without a public header, so one Objective-C header declares the classes DesktopArc uses, and Swift calls them through a bridging header. Every private call stays in that one file ([08 macOS host](08-macos-host.md)). The agent links the core's IPC code through UniFFI, as the macOS client links the core, so the Protocol Buffers messages and the frame ring to arc-hostd have a single implementation.

OpenRDP runs its whole Mac server in Rust with ScreenCaptureKit, VideoToolbox, and CGVirtualDisplay, so a Rust agent remains possible if spike S8 finds the Swift agent hard to keep in step with the core. ([OpenRDP](https://github.com/org-event/OpenRDP))

## Windows client

| Option | Language | Assessment | Status |
| --- | --- | --- | --- |
| WinUI 3 with the Windows App SDK | C# | Microsoft's recommended native UI framework for new Windows desktop apps, Fluent controls, `SwapChainPanel` for Direct3D content, Native AOT since Windows App SDK 1.6, Windows 10 version 1809 and later | Chosen |
| WinUI 3 with C++/WinRT | C++ | Same framework, with C++/WinRT reported to be in maintenance mode | Rejected |
| WinUI 3 from Rust | Rust | Microsoft archived its windows-app-rs crate in 2022 and called the Windows App SDK too tied to .NET and Visual Studio for other languages | Unavailable |
| WPF | C# | Mature and well documented, older visual style, Direct3D 11 content through surface sharing with `D3DImage` or a child window | Alternative |
| Win32 with a UI written in Rust | Rust | One language for the whole client, with controls, accessibility, and localization built by DesktopArc | Alternative |
| .NET MAUI or Avalonia | C# | One UI code base for both clients, which conflicts with a native interface per client | Rejected |

Sources for the table are [WinUI 3](https://learn.microsoft.com/en-us/windows/apps/winui/winui3/), [What's new in Windows App SDK 1.6](https://blogs.windows.com/windowsdeveloper/2024/09/04/whats-new-in-windows-app-sdk-1-6/), the [microsoft-ui-xaml discussion #9417](https://github.com/microsoft/microsoft-ui-xaml/discussions/9417), and the archive notice of [windows-app-rs](https://github.com/microsoft/windows-app-rs).

C# on .NET 10 with WinUI 3 is the choice (D7 and D10). .NET 10 is a long-term support release with support until November 2028. Native AOT compiles the shell ahead of time for faster startup and a smaller memory footprint, and spike S6 checks it together with the generated bindings. ([.NET support policy](https://dotnet.microsoft.com/en-us/platform/support/policy/dotnet-core))

Microsoft publishes the source of .NET and the Windows App SDK under MIT and ships its Windows builds under its own license terms. SignPath Foundation accepts no proprietary component apart from system libraries, so it confirms that the Windows client qualifies before DesktopArc applies for signing (open question 1 in the [README](README.md) and [10 Licensing](10-licensing.md)).

The C# layer stays thin. It owns windows, controls, settings, and the computer list. Decoding, presentation, and input encoding run in the Rust DLL, which keeps the frame path out of managed code.

## Bindings between languages

| Boundary | Mechanism | Notes |
| --- | --- | --- |
| Core API to Swift | UniFFI | Maintained by Mozilla, generates Swift from Rust interface definitions |
| Core API to C# | uniffi-bindgen-cs from NordSecurity | Version 0.12.1 targets UniFFI 0.32.2 and needs .NET 8 or later. The project is still at major version 0, so the workspace pins the generator and UniFFI together |
| Video frames and cursor shapes | Hand-written C ABI | One copy per frame into the decoder's input buffer ([04 Architecture](04-architecture.md)) |
| Mac host agent to arc-hostd | Unix domain socket and shared-memory ring | Protocol Buffers messages from the core, linked into the agent through UniFFI |
| Core to C libraries | bindgen | NVENC, AMF, Intel VPL, OpenH264, libopus |

Sources for the table are [UniFFI](https://github.com/mozilla/uniffi-rs) and [uniffi-bindgen-cs](https://github.com/NordSecurity/uniffi-bindgen-cs).

swift-bridge generates bindings between Rust and Swift, and csbindgen generates C# P/Invoke declarations from Rust `extern "C"` functions. Either one can replace UniFFI on its side if spikes S5 or S6 find the generated bindings too slow or too limited. ([swift-bridge](https://github.com/chinedufn/swift-bridge), [csbindgen](https://github.com/Cysharp/csbindgen))

## Toolchains

- Rust stable, pinned in `rust-toolchain.toml`, with the targets `x86_64-pc-windows-msvc`, `aarch64-pc-windows-msvc`, `x86_64-apple-darwin`, and `aarch64-apple-darwin`.
- Xcode on a Mac for the Swift apps, Developer ID signing, and notarization. Mac builds need a Mac, in CI too.
- The .NET SDK, pinned in `global.json`, plus the Visual Studio Build Tools, whose MSVC linker the Rust Windows targets also use.
- Inno Setup 7 builds the Windows setup programs, with its version pinned in CI ([14](14-windows-installers.md)).
- Cargo builds the XCFramework for the Mac apps and the DLL for the Windows client, and each app's build runs Cargo before it compiles.
- CI runs on Windows and macOS machines and builds every target on every change.

## Open question

Which of Rust, Swift, and C# does the team already know? Phase 1 needs Rust and Swift. A team new to Rust learns it during spikes S0 to S4, and the Phase 1 schedule has to include that time.
