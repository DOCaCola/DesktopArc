# 03 Virtual display driver

## Choice

DesktopArc uses the Virtual Display Driver (VDD) from the VirtualDrivers project for virtual monitors. VDD is MIT-licensed and ships signed x64 and ARM64 driver-only packages, with signing provided through SignPath Foundation. It targets IddCx 1.11, supports SDR at 8 and 10 bits, supports HDR on Windows 11 23H2 and later, uses a D3D12 swap chain where the GPU allows, and offers a hardware cursor, custom EDIDs, and fractional refresh rates. Release 26.12.2 is current. ([VDD README](https://github.com/VirtualDrivers/Virtual-Display-Driver))

DesktopArc installs the upstream signed package unmodified. Any change to the driver binary or its INF would break the signature.

Virtual displays are an optional host component. The installer selects VDD by default, the user can deselect it, and the host settings add or remove it later. A Windows host without VDD offers host displays mode only ([01 Scope and requirements](01-scope-and-requirements.md)). Its display offer names the reason, which is a driver that is not installed, the host setting `virtual_displays` turned off, or a driver that did not answer, and a client that asked for a virtual display tells its user why the session shows the host's monitors.

This document covers Windows hosts. Mac hosts create virtual displays without a driver, as described in [08 macOS host](08-macos-host.md).

## How an indirect display driver fits in

VDD is a UMDF driver built on the Indirect Display Driver class extension (IddCx). Windows treats each monitor it reports like a physical monitor, and the desktop window manager composes into a swap chain that the driver owns, on the render GPU the driver selects. ([Indirect Display Driver Model Overview](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview)) The monitors appear as ordinary outputs, so DesktopArc captures them with DXGI Desktop Duplication like any other display. Sunshine and OBS setups capture VDD monitors the same way, and spike S2 confirms it for DesktopArc.

## Control surface

| Mechanism | Details |
| --- | --- |
| Device node | Root-enumerated device with hardware ID `Root\MttVDD` in the Display class. Disabling the device removes its monitors |
| Settings file | `C:\VirtualDisplayDriver\vdd_settings.xml` with sections for the monitor count, the render GPU's friendly name, global refresh rates, resolutions, and options such as `HardwareCursor`, `SDR10bit`, `HDRPlus`, and `CustomEdid` |
| Registry | `HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver` holds setting overrides |
| Named pipe | `\\.\pipe\MTTVirtualDisplayPipe` accepts text commands |

Sources are the [MttVDD INF](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/Virtual%20Display%20Driver%20(HDR)/MttVDD/MttVDD.inf), the [configuration guide](https://github.com/VirtualDrivers/Virtual-Display-Driver/wiki/How-to-configure-the-driver), and [Driver.cpp](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/Virtual%20Display%20Driver%20(HDR)/MttVDD/Driver.cpp).

| Pipe command | Effect |
| --- | --- |
| `PING` | Returns `PONG` |
| `GETSETTINGS` | Returns the logging settings |
| `SETDISPLAYCOUNT n` | Writes the monitor count to the settings file and reinitializes the adapter |
| `SETGPU name` | Writes the render GPU to the settings file and reinitializes the adapter |
| `RELOAD_DRIVER` | Reinitializes the adapter, which re-reads the settings and re-creates every monitor |
| `HARDWARECURSOR`, `HDRPLUS`, `CUSTOMEDID` | Toggle the option in the settings file and reinitialize the adapter |
| `GETIDDCXFEATURES` | Reports which IddCx 1.11 features the system supports |

## Constraints found in the source

These come from reading [Driver.cpp](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/Virtual%20Display%20Driver%20(HDR)/MttVDD/Driver.cpp) on the master branch.

- Every virtual monitor shares one mode list, built from the settings file when the adapter initializes. A mode is a width, height, and refresh rate. The driver reports at most 100 distinct modes and falls back to 1920 × 1080 at 60 Hz when the list is empty.
- The driver never updates a live monitor's modes. A new resolution needs a settings change followed by an adapter reinitialization, which removes and re-adds every virtual monitor. Windows rearranges open windows as a result.
- A monitor count of zero becomes one, so an enabled device always shows at least one monitor.
- The named pipe's security descriptor is `D:(A;;GA;;;WD)`, which grants every local user full access. Any process on the host can change the monitor count or the render GPU and reload the adapter during a session. Only the command that changes the static desktop re-encode count checks for administrator rights.
- The settings path and registry key are fixed and shared with every other application that uses VDD, such as Virtual Driver Control, Sunshine, or Apollo.
- The driver runs in a driver host process under LocalService and reads the settings when the adapter starts. The service creates the directory with full access for SYSTEM and Administrators and read access for LocalService. It refuses an existing directory that another account owns or can change, or that is a link, because the write runs as LocalSystem. The session then shows the host's monitors, and the host log names the cause.

## Session lifecycle

The host keeps the VDD device disabled while no session uses virtual displays. Each session with virtual displays then gets monitors built from fresh settings, and an idle host shows no extra monitor. Host displays sessions leave the device and the topology untouched. Spike S0 confirms that enabling the device re-reads the settings file.

```mermaid
sequenceDiagram
    participant C as Client
    participant S as arc-host service
    participant V as VDD device
    participant A as arc-agent
    C->>S: Display request (mode, sizes, refresh rates, scales, positions)
    S->>A: Save current topology
    A->>S: Restore file written
    S->>V: Write vdd_settings.xml (count, mode catalog, GPU, options)
    S->>V: Enable Root\MttVDD
    V-->>A: Monitors arrive
    A->>A: SetDisplayConfig for the display mode
    A-->>C: Video, audio, cursor
    C->>S: Disconnect
    S->>A: Restore saved topology
    S->>V: Disable Root\MttVDD
```

1. The client sends its display request with the display mode, the sizing of the virtual displays, matched or fixed, and each virtual display's width, height, refresh rate, scale, and position. The display offer tells the client how many virtual displays the host creates, four on Windows hosts, and the first display of the request becomes primary. The Mac client's size choice One per Mac Screen asks for one display per Mac screen, each the size of a full-screen window there, with the main screen's display first and the displays side by side from left to right as the Mac screens are. Session > Save Current Display Layout as Preset saves the displays a session shows under a name in the computer's settings, with each display's size, position, refresh rate, and scale, and later sessions send the preset as a fixed request.
2. The agent saves the display topology to `%ProgramData%\DesktopArc\display-restore.json`. It takes the display database's configuration for the connected monitors, so a temporary mode that a game set with `CDS_FULLSCREEN` doesn't come back as a permanent one at the restore.
3. The service writes the monitor count, the mode catalog, the render GPU, and the options to the settings file.
4. The service enables the device node and waits for the monitors to arrive.
5. The agent applies the topology with `SetDisplayConfig`, and each virtual monitor gets its mode, its position, and the client's scale. In virtual displays only mode, only the virtual monitors stay active and one of them becomes primary, so the physical monitors lose their signal and go to standby. In host and virtual displays mode, the physical monitors keep their paths, modes, and primary display, and the virtual monitors join them at the requested positions.
6. Capture starts on every streamed output.
7. On disconnect, the agent restores the saved topology and the service disables the device. This happens at once when the client ends the session on purpose. After a lost connection, including a client's goodbye that names a lost connection, it waits for the 60 second resume window, so a client that comes back finds its displays as it left them. When the user keeps the displays after disconnect, both steps wait until a later session asks for a different layout or the user ends the kept displays. The client asks for this with the display request, and the host setting `keep_virtual_displays`, on by default, allows it and goes into the display offer, so the client can offer the choice only where it applies. In virtual displays only mode the physical monitors stay off for as long as the displays are kept.
8. When the service starts and finds a restore file without an active session, it restores the topology and disables the device. This recovers from crashes and power loss.

### Monitors back for a person at the host

A person at the host sees no picture while a virtual displays only session runs or while its displays are kept. The agent's low-level keyboard hook tells local key presses from injected ones by the `LLKHF_INJECTED` flag. A local shortcut, configurable in the host settings, makes the agent restore the saved topology and the service disable the device. The session continues in host displays mode, and the client shows a notice. Spike S0 also checks what Win+P does in this topology.

## Mode catalog

The mode list is fixed per adapter initialization and capped at 100 entries, so the service writes a catalog sized for the session that is about to start.

| Catalog entries | Refresh rates | Purpose |
| --- | --- | --- |
| The requested displays, then the sizes the client anticipates in `anticipated_sizes`, such as a full-screen window on each client screen with and without Retina resolution at the session's refresh rate | Their own refresh rates | The session's displays, and Enter Full Screen at an exact size. The host reuses a running catalog only when it holds these modes |
| Each client screen's native resolution, which on Retina Macs is the full panel resolution | The client's refresh rate and 60 Hz | Matched displays |
| Each client screen's full-screen window size, which on MacBooks with a notch leaves out the menu bar strip beside the notch | The client's refresh rate | Matched displays in full screen |
| Each client screen at 90 %, 80 %, 75 %, 66 %, 60 %, and 50 % size | The client's refresh rate | Windowed sessions and lower bandwidth |
| Fixed layouts the user saved | The saved refresh rate | Fixed displays |
| Common sizes from 1280 × 720 to 3840 × 2160 | 60 Hz and each client screen's refresh rate | Resizing during the session |

When the client window is resized, the client asks for the fitting mode, and the host switches to the largest catalog mode that fits the window at the same refresh rate. `SetDisplayConfig` applies that mode to the active paths only, so the adapter keeps running and the physical monitors stay dark. The stream keeps its transport, track, and codec. Desktop Duplication loses access at the mode change, and the agent opens the display again at the new size with a new encoder and a keyframe. The client scales the remaining difference. When no catalog mode fits, the session streams no single virtual display, or the fitting mode already runs, the display keeps its mode and the host answers with the current display status. Writing the exact size and reinitializing the adapter stays an explicit user action, because it moves windows on the host. Spike S0 measures how disruptive that is.

An app on the host, such as a game with its own resolution setting or exclusive full screen, can set a virtual display's mode itself. The host records the mode of each virtual monitor after it applied a topology or a resize and before it looks at later display changes, so its own changes never count as an app's. When Windows reports a display change while the session streams and a virtual monitor runs another mode than the recorded one, the display status marks that display with `resolution_set_by_app`. It names the app when Windows reports a Direct3D app in exclusive full screen at that moment, by the foreground app's file description or its file name. Fit requests then leave the mode alone and answer with the display status, and the client scales the picture. The mark clears when the recorded mode runs again. Windows restores the database mode when a game that used `CDS_FULLSCREEN` exits, and the host saved its own mode to the database. A display request that the user chooses applies the topology again and clears the mark too.

## Render GPU and hybrid systems

VDD renders on the GPU named in its settings. Desktop Duplication and the encoder run on that same adapter so frames stay on the GPU. The service picks the GPU with the best encoder and writes it to the settings, and the agent creates its D3D11 device on the adapter that owns the virtual outputs. Laptops whose internal panel hangs off the integrated GPU need testing in spike S0.

## Cursor and HDR

With `HardwareCursor` enabled, the driver receives the cursor separately and Windows leaves it out of the composed frame. Desktop Duplication then reports the pointer position and shape, and the client draws the cursor locally. VDD's own guide recommends this mode for streaming to avoid a double cursor. ([How to configure the driver](https://github.com/VirtualDrivers/Virtual-Display-Driver/wiki/How-to-configure-the-driver))

HDR needs Windows 11 23H2 or later and the `HDRPlus` option. For a 10-bit stream, the Windows host duplicates an output in HDR mode as FP16 scRGB, and the D3D11 video processor converts it to P010 with the PQ transfer function and BT.2020 primaries before the encoder codes HEVC or AV1 Main 10. Outputs in SDR mode and 8-bit streams keep BGRA capture, where Windows maps HDR content to SDR ([02](02-streaming-options.md)).

## Installation and removal

The host's Inno Setup installer carries VDD's signed driver-only package ([14](14-windows-installers.md)). When the virtual display component stays selected, it verifies the package hash, adds the package to the driver store with `pnputil /add-driver`, creates the `Root\MttVDD` device node through SetupAPI, and leaves the device disabled. It records whether VDD was present before. The host settings run the same steps when the user adds the component later. Removing the component or uninstalling DesktopArc removes the device and the driver package only when DesktopArc installed them.

The VDD README tells users to remove the driver before a major GPU or chipset driver update, and it documents a Safe Mode recovery for a physical monitor that stays black afterwards. DesktopArc keeps the device disabled outside sessions and restores the physical topology at service start, which narrows that exposure. Support documentation needs the Safe Mode procedure. ([VDD README](https://github.com/VirtualDrivers/Virtual-Display-Driver#troubleshooting))

## Coexistence with other VDD users

A host that already uses VDD for Sunshine, Apollo, OBS, or VR shares the device, the settings file, and the pipe with DesktopArc. Disabling the device between sessions would break those setups. Open question 6 in the [README](README.md) decides whether DesktopArc supports a shared installation. A shared mode would leave the device enabled, save the user's settings file before each session and restore it afterwards, and change only the topology during a session.

## Risks

| Risk | Mitigation |
| --- | --- |
| VDD changes behavior or its signing lapses | Pin a tested release, verify its hash, test new upstream releases in CI before adopting them |
| ARM64 packages rejected on some Windows 11 builds, reported in [issue #465](https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/465) against 25.7.23 | Windows on ARM hosts wait until the current release passes testing |
| Any local process can reconfigure the driver through the pipe | Detect unexpected monitor departures and restore the layout, restrict write access to the settings directory, propose an upstream fix for the pipe's access rights |
| Mode cap of 100 and no live mode updates | Session-specific catalog, explicit exact-resize action, upstream support for live mode updates |
| Enabling the device adds to connect time | Measure in S0, keep the device enabled for kept displays |
| GPU driver updates leave the topology broken | Restore at service start, Safe Mode support article |
| A person at the host has no picture during a virtual displays only session | Local restore shortcut, restore at session end and at service start |
| Per-display scaling relies on undocumented display configuration calls | Isolate them in the display manager and test on every Windows release |

Restricting the settings directory only helps if the driver host process lacks write access to it afterwards. Spike S0 checks which account the driver host runs under.

## Alternatives

| Option | Signing | Assessment |
| --- | --- | --- |
| VDD from VirtualDrivers | Release-signed x64 and ARM64 packages | Chosen |
| Parsec VDD | Signed | IddCx 1.9, 8-bit SDR only, and Parsec owns the driver binary, so bundling it needs Parsec's permission |
| SudoVDA, used by Apollo | Project certificate | Creates displays per client at runtime over IOCTLs, but the machine has to trust a project certificate first |
| RustDeskIddDriver | Test certificate | Needs test-signing mode |
| Amyuni usbmmidd_v2 | Signed | IddCx 1.2, 8-bit SDR, registry configuration |
| DesktopArc fork of VDD | SignPath Foundation for open source projects, or a commercial signing route | Best technical fit, depends on open question 1 |
| HDMI or DisplayPort dummy plug | No driver | Hardware the user buys, fixed EDID modes |
| Capture of physical displays | No driver | Always available as the host displays mode |

The signing and IddCx columns come from VDD's [comparison with other IDDs](https://github.com/VirtualDrivers/Virtual-Display-Driver#comparison-with-other-idds).

## Upstream contributions

VDD is MIT-licensed and its releases are signed through SignPath Foundation, so changes merged upstream reach DesktopArc as signed binaries. Three changes would remove most of the constraints above.

1. Restrict the named pipe to Administrators and SYSTEM.
2. Publish new modes to a live monitor through `IddCxMonitorUpdateModes`, which keeps existing monitors and windows in place.
3. Add and remove individual monitors while the others stay untouched.
