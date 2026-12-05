# 08 macOS host

Mac hosts arrive in Phase 3. They reuse the Rust core and the protocol and replace the Windows platform layer with macOS APIs. Spikes S7 to S9 in [07 Roadmap and spikes](07-roadmap-and-spikes.md) validate this design before Phase 3 starts.

## Building blocks

| Task | macOS API | Notes |
| --- | --- | --- |
| Virtual displays | CGVirtualDisplay, a private CoreGraphics API | Used by BetterDisplay, FluffyDisplay, OpenRDP, and OpenDisplay |
| Capture | ScreenCaptureKit, macOS 12.3 and later | IOSurface-backed frames with dirty rectangles |
| Encoding | VideoToolbox `VTCompressionSession` | Hardware encoder on every Mac |
| Input | Quartz events through `CGEventPost` | Needs the Accessibility permission |
| System audio | ScreenCaptureKit audio capture, macOS 13 and later, and Core Audio process taps, macOS 14.2 and later, for a chosen app or output device | Falls under the Screen Recording permission |
| Microphone | Core Audio HAL plug-in, Phase 4 | See [13](13-audio-and-stream-settings.md) |
| Cursor | `NSCursor.currentSystemCursor` and the pointer position | Left out of the captured frames |
| Clipboard | `NSPasteboard` | Changes found by polling `changeCount`, reads governed by the pasteboard access behavior ([12](12-clipboard.md)) |
| Sign-in | Open Directory password verification | Accounts with empty passwords refused |
| Processes | launchd daemon and agents | See the process model below |

Sources are [ScreenCaptureKit](https://developer.apple.com/documentation/screencapturekit), [displayoverride-mac](https://github.com/domdomegg/displayoverride-mac), [OpenRDP](https://github.com/org-event/OpenRDP), and [OpenDisplay](https://github.com/peetzweg/opendisplay).

OpenRDP is the closest existing reference. It is an RDP server for Apple silicon Macs, written in Rust and licensed under Apache-2.0 and MIT. It combines ScreenCaptureKit, VideoToolbox H.264, a CGVirtualDisplay sized to the client window, `CGEventPost` input, a launch daemon, a login-window launch agent, and a Core Audio plug-in for the client's microphone. ([OpenRDP](https://github.com/org-event/OpenRDP))

## Virtual displays

CGVirtualDisplay is an undocumented CoreGraphics class that creates displays macOS treats like attached monitors. Apps that use it declare its interface in their own headers, and it works only outside the App Sandbox. Apple can change or remove it in any macOS release, a risk that OpenDisplay notes for every virtual display product on the Mac. ([displayoverride-mac](https://github.com/domdomegg/displayoverride-mac), [OpenDisplay](https://github.com/peetzweg/opendisplay), [ScreenRelay app notes](https://www.buildthestack.com/apps/screenrelay/))

- The agent creates one virtual display per requested client screen in a HiDPI mode. A Retina client gets a display whose pixel size matches its window and whose size in points is half of that. OpenRDP matches RDP client windows the same way. ([OpenRDP](https://github.com/org-event/OpenRDP))
- A display exists while the creating process holds its object, which spike S7 confirms. Displays therefore belong to the per-user agent, which keeps its display objects after the client leaves when the user keeps the displays after disconnect.
- DesktopArc plans for up to four virtual displays on Apple silicon and three on Intel Macs, with scale factors of 100 % and 200 %, and spike S7 tests these limits. The login window and a session that fast user switching moved to the background get no virtual displays.
- Virtual displays are an optional part of the Mac host. Users can turn them off in the host settings, and the host then offers host displays only.

### Display modes on Mac hosts

| Mode | Mac host behavior |
| --- | --- |
| Host displays | The agent captures the physical displays with ScreenCaptureKit and uses no private API. The login window and a session that fast user switching moved to the background always use this mode |
| Host and virtual displays | The agent adds virtual displays next to the physical displays in the Quartz display configuration |
| Virtual displays only | The agent turns each physical display off while the virtual displays exist |

The agent saves the display layout before a session changes it and restores it when the session ends or the agent restarts.

macOS has no public API that turns a display off. SimpleDisplay and displayplacer take a display off the desktop with the private `CGSConfigureDisplayEnabled` call. screen_fixer reports that on Apple silicon with macOS 26 Tahoe, the built-in display accepts that call only while another display exists, which a virtual display provides. The other approach mirrors each physical display onto the main virtual display with the Quartz Display Services configuration API and dims it to zero brightness, as OpenRDP does. OpenRDP restores the brightness when the client leaves or the server stops, even after a crash. Spike S7 picks between the two. ([SimpleDisplay](https://simpledisplay.app/), [screen_fixer](https://github.com/cefege/screen_fixer), [OpenRDP](https://github.com/org-event/OpenRDP))

## Capture

- The agent runs one `SCStream` per streamed display, filtered to that display with an `SCContentFilter`, with `showsCursor` off because the cursor travels separately.
- Frames arrive as IOSurface-backed pixel buffers in NV12, BGRA, or a 10-bit format, which VideoToolbox encodes without a copy.
- Each frame carries a status and dirty rectangles. Idle frames produce no output, as on Windows hosts.
- `minimumFrameInterval` follows the display's refresh rate, and a small `queueDepth` keeps frames from waiting in the capture queue.
- The agent admits a frame only when the daemon reports room in the send window, the same rule the Windows agent follows.
- Audio comes from the same stream with `capturesAudio` on at 48 kHz and `excludesCurrentProcessAudio` set. OpenRDP captures sound the same way under the Screen Recording permission. ([OpenRDP](https://github.com/org-event/OpenRDP))

screen-relay's macOS backend attaches to the logged-in user's display on macOS 12.3 and later, needs the Screen & System Audio Recording and Accessibility permissions, leaves the pointer out of the video, and stops its stream when the display changes size or position. It serves as the measurement baseline on Mac hosts, the role spike S1 gives it on Windows. ([screen-relay macOS guide](https://screen-relay.dev/docs/macos))

## Encoding

- A `VTCompressionSession` per display runs in real-time mode with frame reordering off and one frame in flight. `kVTVideoEncoderSpecification_EnableLowLatencyRateControl` turns on the low-latency rate control that Apple introduced in macOS 11.3. Apple presented it for H.264, and spike S8 checks HEVC. ([Explore low-latency video encoding with VideoToolbox](https://developer.apple.com/videos/play/wwdc2021/10158/))
- Macs whose hardware encoder supports 4:4:4 send 4:4:4 color at 8 or 10 bits, and spike S8 records which Macs qualify.
- Every Mac has a hardware encoder, and a Mac in a virtual machine cannot use it. Mac hosts in virtual machines encode with OpenH264, which Cisco also ships for macOS. ([OpenH264](https://www.openh264.org/))
- Keyframe requests follow the Windows pipeline in [04](04-architecture.md). Refinement frames need per-frame quality control, which spike S8 checks in VideoToolbox.

## Input

- HID usages map to macOS virtual key codes through the core's tables, and the agent posts them with `CGEventCreateKeyboardEvent` and `CGEventPost`.
- Pointer coordinates from 0 to 65535 within a display convert to global display coordinates in points.
- Wheel records become scroll events in pixel units, so high-resolution deltas from Windows precision touchpads scroll smoothly.
- Text records post Unicode strings with `CGEventKeyboardSetUnicodeString`.
- Relative records of game mode become mouse-moved events with the delta fields set. Games that read `GCMouse` or HID devices directly do not see posted events, which spike S11 measures ([11](11-keyboard-cursor-and-game-mode.md)).
- The agent sends capture hints for automatic game mode from the cursor visibility and full-screen state, with signals that spike S11 picks.
- Posting events needs the Accessibility permission.
- Windows clients send Alt as Option and the Windows key as Command, as OpenRDP does, and convert Ctrl shortcuts such as Ctrl+C to Cmd+C before sending ([05](05-connectivity-and-protocol.md)). ([OpenRDP](https://github.com/org-event/OpenRDP))

## Process model

```mermaid
flowchart LR
    C["Client"]
    subgraph system["System domain"]
        D["arc-hostd<br/>launch daemon, root<br/>Rust core, transport, sign-in"]
    end
    subgraph gui["Each signed-in GUI session"]
        A["DesktopArc Agent<br/>virtual displays, capture,<br/>encoding, input"]
    end
    subgraph lw["Login window session"]
        L["Login-window agent<br/>root, physical displays"]
    end
    C <-->|WebRTC| D
    D <-->|"socket and frame ring"| A
    D <-->|"socket and frame ring"| L
```

| Process | Runs as | Responsibilities |
| --- | --- | --- |
| arc-hostd | root, launch daemon | Rust core, direct-mode listener, local network advertising, and broker connection, WebRTC transport, sign-in, policy, agent supervision, audit log |
| DesktopArc Agent | The signed-in user, launch agent in every GUI session | Virtual displays, capture, encoding, input, cursor, audio, clipboard, holder of the privacy permissions |
| Login-window agent | root in the login window session, launch agent limited to the `LoginWindow` session type | Capture of the physical displays and input while no one is signed in |

- The daemon follows the console user and connects the session to that user's agent. When fast user switching brings another session to the front, the daemon moves the stream to that session's agent, the way the Windows service follows the console session.
- The login-window agent is the same executable as the per-user agent, started in a login-window role, so both carry the same code signature. At the login window the session shows the physical displays. OpenRDP runs its server inside the login window session as root and reports that the Screen Recording and Accessibility grants already given to OpenRDP apply there. After sign-in the per-user agent takes over. ([OpenRDP](https://github.com/org-event/OpenRDP))
- Encoded frames reach the daemon through a shared-memory ring, and control messages through a Unix domain socket, using the Protocol Buffers definitions of the core.
- The agent lives inside DesktopArc.app, so its permissions appear under the app's name in System Settings.
- A signed installer package installs the app, the daemon, and both launch agent definitions. macOS lists them as background items in its Login Items settings.

## Permissions

| Permission | Purpose |
| --- | --- |
| Screen Recording, named Screen & System Audio Recording on recent releases | Capture of displays and system audio |
| Accessibility, named Device Control and Data Access on macOS 27, which the macOS 27.3 beta splits into System & App Protection Override and Accessibility | Posting keyboard and mouse events. Spike S9 finds which of the two settings event posting needs |
| Remote Desktop, macOS 14 and later | Unattended access without new screen recording approval prompts |
| Paste from Other Apps, macOS 15.4 and later | Reading the pasteboard without an alert, which unattended hosts need for clipboard sharing toward the client ([12](12-clipboard.md)) |

Sources are Apple's [Change Privacy & Security settings on Mac](https://support.apple.com/guide/mac-help/change-privacy-security-settings-on-mac-mchl211c911f/mac) and [Updates to Device Control and Data Access, and Full Disk Access in macOS](https://developer.apple.com/news/?id=oqng0zjk), Microsoft's [Endpoint DLP changes in macOS 27](https://learn.microsoft.com/en-us/purview/endpoint-dlp-macos-27-changes), and the [screen-relay macOS guide](https://screen-relay.dev/docs/macos).

macOS 15 added Local Network privacy, which requires the user's permission before an app browses with Bonjour or connects to an address on the local network. macOS exempts launch daemons and processes running as root, so arc-hostd registers the host with mDNSResponder and accepts LAN connections without a prompt. The agents leave networking to the daemon. ([15 Local discovery](15-local-discovery.md), [Local network privacy is getting better](https://eclecticlight.co/2026/10/22/local-network-privacy-is-getting-better/))

DesktopArc captures system audio through ScreenCaptureKit, which falls under the Screen Recording permission. The host app gets a setup assistant that checks each permission it can detect and opens the matching settings pane. The assistant asks the user to confirm the Remote Desktop permission by hand until spike S9 shows that the host can read its state.

### Recurring approval prompts

macOS 15 Sequoia began asking users to confirm screen recording access again at intervals, monthly in the release version. An unattended host has no one to answer. Apple's Persistent Content Capture entitlement covers VNC apps that need persistent access to screen capture, and Apple grants it on request. The Remote Desktop setting under Privacy & Security gives apps access to the screen and audio for remote desktop use, and spike S9 checks whether that setting alone keeps an unattended host free of these prompts. DesktopArc applies for the entitlement before Phase 3 (open question 8 in the [README](README.md)) and guides users through the Remote Desktop setting. ([TidBITS on Sequoia's prompts](https://tidbits.com/2024/09/23/how-to-avoid-sequoias-repetitive-screen-recording-permissions-prompts/), [Capturing screen content in macOS](https://developer.apple.com/documentation/screencapturekit/capturing-screen-content-in-macos), [Change Privacy & Security settings on Mac](https://support.apple.com/guide/mac-help/change-privacy-security-settings-on-mac-mchl211c911f/mac))

## Distribution

- Developer ID signing, the hardened runtime, notarization, and a signed installer package (open question 3 in the [README](README.md)).
- The private CGVirtualDisplay API, the launch daemon, and the need to run outside the App Sandbox keep the Mac host out of the Mac App Store.

## Risks

| Risk | Mitigation |
| --- | --- |
| Apple changes or removes CGVirtualDisplay | One small Objective-C file holds every private call, every macOS beta gets tested, and host displays mode works on its own |
| Apple changes `CGSConfigureDisplayEnabled` | The same Objective-C file holds the call, and spike S7 keeps mirroring at zero brightness as a tested alternative |
| Apple declines the Persistent Content Capture entitlement | The Remote Desktop permission, and a clear message when macOS asks for approval again |
| Capture or input fails at the login window | Spike S9, with OpenRDP as a working reference |
| Users struggle with the permission steps | A setup assistant, and a host status page that shows each permission |
