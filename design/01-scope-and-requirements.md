# 01 Scope and requirements

## Product

DesktopArc lets people reach their own Windows and Mac computers from a Mac or a Windows PC, with a session that feels local. A session shows the host's own monitors, or virtual displays at the client's resolution, pixel density, and refresh rate when the host has the optional virtual display component.

## Scenarios

| Scenario | What the user expects |
| --- | --- |
| MacBook to a Windows workstation, the Phase 1 scenario | Sharp text at the MacBook's Retina resolution and ProMotion refresh rate, Mac shortcuts that do the expected thing on Windows, smooth trackpad scrolling, low input latency, sound, clipboard |
| Headless or rack-mounted host | A full desktop through virtual displays, with no monitor or dummy plug attached, including the Windows sign-in screen and the Mac login window |
| Remote help for a family member or colleague | A one-off link, view-only by default, with control granted by the person at the host |
| Long-running work and AI agents | Displays that persist after disconnect, and a scripted control API later |

## Display modes

Each session uses one of three display modes. The client asks on the first connection to a host, saves the choice for that computer, and can switch modes during a session.

| Mode | What the client shows | The host's own monitors | Needs virtual displays | Phase on Windows hosts |
| --- | --- | --- | --- | --- |
| Host displays | The host's active monitors at their own resolution, scaled into the client window | Unchanged, and anyone at the host sees the session on them | No | 1 with one display at a time, 2 with all displays at once |
| Host and virtual displays | The host's monitors plus virtual displays sized to the client | Stay on and show the session | Yes | 2 |
| Virtual displays only | Virtual displays sized to the client, or a saved fixed layout | Turned off for the session and back on when it ends | Yes | 1 |

Virtual displays are an optional host component. Windows hosts get them from the signed VDD driver ([03](03-virtual-display-driver.md)) and Mac hosts from the private CGVirtualDisplay API ([08](08-macos-host.md)), and Mac hosts gain all three modes in Phase 3. A host without the component offers host displays only, and a host without an active monitor offers only the two modes with virtual displays.

## Platforms

| Role | Platform | Phase |
| --- | --- | --- |
| Host | Windows 10 version 1809 or later and Windows 11, x64 | 1 |
| Client | macOS 14 Sonoma or later, Apple silicon and Intel | 1 |
| Client | Windows 10 and Windows 11, x64 and ARM64 | 2 |
| Host | macOS 14 Sonoma or later, Apple silicon and Intel | 3 |
| Host | Windows on ARM | After VDD's ARM64 package passes testing |
| Client | Browser, iPadOS, iOS, Android | Unplanned |
| Host | Linux | Unplanned |

The order of Phases 2 and 3 is an assumption. Both hosts and both clients build on the same Rust core ([04 Architecture](04-architecture.md)), so either platform can move first.

## Quality targets

The spikes confirm or correct these numbers. Glass-to-glass latency is the time from a pixel change on the host to the same change on the client's screen.

| Metric | Target | Notes |
| --- | --- | --- |
| Glass-to-glass latency, LAN, 60 Hz | 40 ms median or less, 60 ms p95 or less | About half of it comes from capture and scan-out timing at 60 Hz |
| Glass-to-glass latency, LAN, 120 Hz | 25 ms median or less | ProMotion MacBooks run at 120 Hz, and the virtual display has to match |
| Added latency over the internet | One-way network delay plus 15 ms at most | Compared with the LAN figure |
| Frame rate | Follows the client's refresh rate, capped at 144 fps in Phase 1 | Phase 4 supports refresh rates up to 240 Hz |
| Resolution per display | Up to 4096 × 2304 with H.264 and 5120 × 2880 with HEVC in Phase 1 | Covers built-in MacBook panels and 5K Apple displays |
| Displays per session | 1 in Phase 1, up to 4 in Phase 2 | |
| Connect to first frame | 3 s or less on a LAN, virtual display creation included | Measured in spike S0 |
| Host CPU with GPU encoding at 2560 × 1440 and 60 fps | 10 % of a 6-core desktop CPU or less | |
| Bitrate | Adaptive between 1 and 50 Mbps | |
| Recovery after packet loss | No visible freeze longer than one round trip | Retransmission first, keyframe last |

## Feature map

| Feature | DesktopArc phase | Approach |
| --- | --- | --- |
| Remote desktop sessions over WebRTC | 1 | WebRTC transport ([02](02-streaming-options.md)) |
| Host displays, the host's own monitors without virtual displays | 1 on Windows hosts with one display at a time, 2 with all displays at once, 3 on Mac hosts | Desktop Duplication of the physical outputs, ScreenCaptureKit on Mac hosts |
| One virtual display matching the client, at Retina pixel density, with the host's monitors off | 1 on Windows hosts, 3 on Mac hosts | VDD as an optional component ([03](03-virtual-display-driver.md)), CGVirtualDisplay ([08](08-macos-host.md)) |
| Up to four virtual displays, fixed layouts, displays kept after disconnect | 2 on Windows hosts, 3 on Mac hosts | VDD mode catalog and device lifecycle, CGVirtualDisplay |
| Hardware encoding | 1 for NVIDIA, 2 for AMD and Intel, 3 on Mac hosts | NVENC, AMF, Intel VPL, VideoToolbox |
| Software codec fallback | 1 | OpenH264 |
| HEVC | 1 for 4:2:0 8-bit | GPU encoders, VideoToolbox decoding on the Mac client |
| 4:4:4 and 10-bit color levels | 4 | HEVC Range Extensions |
| HDR | 4 | VDD HDR mode, FP16 capture, HEVC Main 10 |
| Keyboard and mouse profiles with key conversions | 1 | Profiles in the Rust core, with Mac-to-Windows defaults such as Cmd+C sent as Ctrl+C ([05](05-connectivity-and-protocol.md)) |
| System shortcuts sent to the host | 1 | Event tap on the Mac client, low-level keyboard hook on the Windows client |
| Trackpad scrolling and gestures | 1 | High-resolution wheel records, pinch sent as Ctrl and wheel |
| System audio | 1 on Windows hosts, 3 on Mac hosts | WASAPI loopback, ScreenCaptureKit audio, Opus |
| Clipboard sync | 1 for text, 2 for images and rich text | Reliable data channel |
| File transfer | 4 | Data channel and a helper process with the user's rights |
| Sign-in screen and unattended access | 1 on Windows hosts, 3 on Mac hosts | LocalSystem service and session agent, launch daemon and login-window agent |
| Sign in to hosts without a password | 4 | Windows credential provider, a user-mode COM DLL. Mac hosts need research |
| Observe mode and view-only sharing | 2 | Input ownership model from screen-relay |
| Screen sharing links | 4 | Scoped, expiring grants |
| Privacy mode | 1 on Windows hosts, 3 on Mac hosts after spike S7 | Virtual displays only mode turns off the host's own monitors for the session |
| Pen and touch | 4 | Pen and touch from Windows clients, synthetic pointer injection on Windows hosts |
| Browser, iPhone, iPad, and Android clients | Unplanned | |
| Relays, relay-only, and direct-only modes | 2 | coturn and ICE policies |
| Direct connections without a cloud service | 1 | Direct mode with a pinned host key |
| Organization accounts, SSO, SCIM, REST API | 5 | Broker features |
| CLI and AI agent control | 5 | Scripted control API modeled on screen-relay |
| RDP and VNC client connections | Later | |
| Microphone, USB devices, security keys, game controllers | Blocked on Windows hosts, microphone possible on Mac hosts | See the next section |

## Features that need a driver

### Windows hosts

Windows loads drivers only when they carry a trusted signature, and DesktopArc cannot produce one. The features below need a driver and have no user-mode substitute.

| Feature | Driver it needs | Options |
| --- | --- | --- |
| Microphone redirection | Virtual audio capture endpoint | Use a signed virtual audio device the user already has, or defer |
| USB device and FIDO security key redirection | Virtual USB host controller or bus driver | Defer |
| Game controllers | Virtual HID or XInput bus | ViGEmBus is signed and widely installed, but its author has retired it, so defer |
| Sound on a host without any audio device | Virtual audio render endpoint | Check the signing state of the virtual audio driver in the VDD repository |
| Virtual displays | Indirect display driver | Covered by the signed VDD release, installed as an optional component |

Pen, touch, keyboard, mouse, clipboard, audio capture from an existing device, display configuration, and credential providers all work through user-mode APIs.

### Mac hosts

The planned Mac host features need no kernel extension.

| Feature | Mechanism on macOS | Requirement |
| --- | --- | --- |
| Virtual displays | Private CGVirtualDisplay API in the per-user agent | Developer ID signing, a process outside the App Sandbox |
| Physical displays off during a session | Private `CGSConfigureDisplayEnabled` call in the per-user agent | Developer ID signing, spike S7 |
| System audio | ScreenCaptureKit audio capture, macOS 13 and later | The Screen Recording permission |
| Microphone redirection | A Core Audio HAL plug-in in `/Library/Audio/Plug-Ins/HAL`, a user-space bundle that coreaudiod loads. OpenRDP ships one for its microphone redirection ([OpenRDP](https://github.com/org-event/OpenRDP)) | Developer ID signing and notarization |
| USB devices and security keys | DriverKit system extension | DriverKit entitlements that Apple grants on request, so defer |
| Game controllers | Virtual HID device | An entitlement that Apple grants on request, so defer |

The macOS and Windows clients need no driver.
