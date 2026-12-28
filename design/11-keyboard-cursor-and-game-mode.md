# 11 Keyboard, cursor, and game mode

This document covers how the clients present the keyboard, the mouse, the cursor, and game controllers to a host. [05 Connectivity and protocol](05-connectivity-and-protocol.md) defines the input records and data channels, and [04 Architecture](04-architecture.md) and [08 macOS host](08-macos-host.md) cover the platform APIs on each side.

## Keyboard profiles

Each saved computer has a keyboard profile. The Rust core keeps the profiles in `arc-keymap` and applies them on the client before it encodes key records, so both clients behave the same and the host receives ordinary key combinations. A profile has four parts, applied in this order.

| Part | Effect | Default |
| --- | --- | --- |
| Key remapping | Sends a physical key as another key or as a key combination | No entries |
| Key layout switch | Places Alt, Win, Option, and Command where the host platform's keyboards have them | The client platform's layout |
| Shortcut conversions | Converts combinations such as Cmd+C to Ctrl+C, as listed in [05](05-connectivity-and-protocol.md) | On when client and host platforms differ, off in game mode |
| Character layout | Decides whether the host's or the client's keyboard layout produces characters | The host's layout |

### Key remapping

- Users map any physical key to another key, to a key combination, or to an entry of the Send keys menu below. Typical entries send Caps Lock as Ctrl, right Command as the Menu key, or F13 as Print Screen.
- Entries use HID usages, so an entry means the same physical key on every client keyboard.
- The editor records the source key from a key press and takes the target from a key press or from a list, which covers keys that the client keyboard lacks.
- The client remembers which target each held key went down as and sends the key-up for that target. Editing the profile or flipping the layout switch while a key is held leaves no stuck key.
- Remapping applies in game mode too, so a player can move a key that a game needs.

### Mac and Windows key layout

| Keyboard | Keys left of the space bar, from the outside in |
| --- | --- |
| Mac | Control, Option, Command |
| PC | Ctrl, Win, Alt |

By HID usage, Option is Alt and Command is Win. A Mac client on a Windows host therefore sends Win from the key next to the space bar, where PC keyboards have Alt, and a Windows client on a Mac host sends Option from the spot where Mac keyboards have Command. The layout switch lets the user choose which arrangement the host sees.

| Setting | Mac client, Windows host | Windows client, Mac host |
| --- | --- | --- |
| Mac layout | Default. Option sends Alt, Command sends Win, and the shortcut conversions turn Cmd shortcuts into their Ctrl equivalents | Alt and Win swap, so the key next to the space bar sends Command and the key beside it sends Option. Shortcut conversions are off |
| Windows layout | Option and Command swap, so the key next to the space bar sends Alt and the key beside it sends Win. Shortcut conversions are off | Default. Alt sends Option, Win sends Command, and the shortcut conversions turn Ctrl shortcuts into their Cmd equivalents |

Both sides of the keyboard swap together, and Control stays Ctrl in both settings. The switch sits in the computer's settings, reaches a running session at the next key press, and can carry a client shortcut. Clients connected to a host of their own platform keep the switch available, with no swap in their default setting.

### Character layout

| Setting | How characters arise | Suits |
| --- | --- | --- |
| Host layout | Keys travel by position, and the host's active keyboard layout produces the characters | Shortcuts, games, users who type by the host's layout |
| Client layout | The client produces each character with its own active keyboard layout and sends it as a text record | Users who type by their client's layout, for example a German Mac layout on a Windows host |

Mac and Windows layouts of the same language differ in places. The German Mac layout types @ with Option+L, and the German Windows layout with AltGr+Q. In host layout mode the right Option key of a Mac sends right Alt, which Windows layouts with AltGr treat as AltGr, and key remapping can make the left Option key do the same.

In client layout mode the Mac client resolves characters through the current keyboard input source with `UCKeyTranslate`, and the Windows client through `ToUnicodeEx`. Key presses that produce a character travel as text records, and the client composes dead keys itself. Shortcuts with Command on a Mac client, or with Ctrl and without AltGr on a Windows client, travel as key records, together with all keys that produce no character. Windows hosts type a character of a text record as a key stroke when one key of the foreground window's layout produces it, alone or with Shift and under the current Caps Lock, which `ToUnicodeEx` confirms. Other characters, and all characters while the client holds keys, go in through `KEYEVENTF_UNICODE`, which many games ignore, so game mode always uses the host layout. Client layout mode arrives in Phase 2.

Windows hosts space keyboard events, at least 8 ms after a key event and 16 ms after a Unicode event. Apps such as the Windows 11 Notepad take an event from their queue at once and read the modifier state and the character of a Unicode event later, so closer events lose Shift or repeat a later character. In tests a capital sent as Shift, key, and Shift release within a millisecond came out lowercase, and Unicode events 5 ms apart still turned into later characters while 10 ms apart they did not. The host's input thread waits out the spacing, so pointer records that arrive during a long text wait behind it.

## Special keys and the Send keys menu

Some keys and combinations cannot reach a host from the client keyboard.

- Mac keyboards lack Insert, Print Screen, Scroll Lock, Pause, and the Menu key, laptops lack a keypad, and only some keyboards have F13 and above.
- The top row of a Mac laptop sends media functions unless the user holds Fn or turns on "Use F1, F2, etc. keys as standard function keys", which macOS applies to all apps.
- Windows handles Ctrl+Alt+Del and Win+L itself, so a Windows client cannot capture them.
- System shortcuts reach the host only while the user has turned system shortcuts on ([05](05-connectivity-and-protocol.md)).

The session window has a Send keys menu in its toolbar and in the menu bar. Its entries follow the host platform.

| Group | Windows host | Mac host |
| --- | --- | --- |
| System | Ctrl+Alt+Del, Ctrl+Shift+Esc, Lock (Win+L) | Force Quit (Cmd+Option+Esc), Lock Screen (Ctrl+Cmd+Q), Spotlight (Cmd+Space) |
| Apps and windows | Alt+Tab, Alt+F4, Win, Win+R, Win+D, Win+E, Win+Tab | Cmd+Tab, Cmd+Q, Cmd+W, Mission Control (Ctrl+Up) |
| Screenshots | Print Screen, Alt+Print Screen, Win+Shift+S | Cmd+Shift+3, Cmd+Shift+4, Cmd+Shift+5 |
| Keys | F1 to F24, Insert, Pause, Scroll Lock, Num Lock, Caps Lock, Menu | F1 to F20, Caps Lock |

- An entry sends key records with fixed HID usages. It presses the keys in order and releases them in reverse, bypassing key remapping, the layout switch, and shortcut conversions, so it does the same thing in every profile.
- Ctrl+Alt+Del travels as a secure attention request, and the Windows service answers it with `SendSAS` ([04](04-architecture.md)). Spike S4 checks whether Windows accepts an injected Win+L or the agent has to call `LockWorkStation`.
- Users add their own entries per computer, as a key combination or a sequence of combinations, and can bind each of them to a client shortcut. The Mac client offers Control, Option, and Command with a digit from 1 to 8, which follows the setting for app shortcuts during sessions. An entry of the built-in menu gets a shortcut as a user entry with the same keys.
- The host reports Caps Lock, Num Lock, and Scroll Lock whenever they change, and the menu shows their state. The Clear key on full-size Apple keypads carries the HID usage of Num Lock, and the Mac client sends it as Num Lock.

## Cursor

The client draws the host's cursor with its own operating system cursor, so pointer movement shows no network delay. The cursor has to match the host in shape, size, hotspot, visibility, and position, including animated cursors, inverting cursors, and cursors that apps set themselves.

### Shapes

Windows hosts read shapes from Desktop Duplication, which reports three shape types ([DXGI_OUTDUPL_POINTER_SHAPE_TYPE](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_outdupl_pointer_shape_type)).

| Shape type | Content | Handling |
| --- | --- | --- |
| Color | 32-bit BGRA with alpha | Sent as is |
| Masked color | 32-bit pixels whose alpha byte marks each pixel as opaque or as XOR with the screen | Sent as ARGB plus an inversion mask |
| Monochrome | A 1-bit AND mask followed by a 1-bit XOR mask | Sent as ARGB plus an inversion mask, with the pixels that have both bits set marked as inverting |

- The agent converts every shape to ARGB with an optional 1-bit inversion mask, keyed by a 64-bit hash over its size, hotspot, pixels, mask, and the scale it was drawn for. The same pixels drawn for displays with different scales are different shapes, since the client shows them at different sizes. The agent passes every shape change to the host. The client keeps the last 64 shapes in the order their pixels arrived, and the host follows that order for each client, so it sends a shape's pixels only the first time on a connection and its hash afterwards. A client that signs in gets the current shape at once, and a reconnect starts with an empty cache. Animated cursors such as the busy cursor arrive as a series of shape changes and cost only their hashes after the first cycle, which spike S4 confirms.
- A shape has at most 65,536 pixels, for example 256 × 256. The host logs a warning about a larger one and the previous pointer stays. While the network has not confirmed a shape, only the newest of the following ones waits.
- Each shape carries its hotspot and the scale it was drawn for. Windows renders cursors at the display's scale factor and at the size set in the accessibility settings, so large cursors arrive large.
- The Windows client rebuilds inverting cursors exactly with `CreateIconIndirect` and a monochrome mask. `NSCursor` takes images only, so the Mac client draws inverting pixels black with a one-pixel white outline, which keeps the I-beam of Windows text fields readable on dark and light backgrounds.
- Mac hosts read shapes from `NSCursor.currentSystemCursor` and send its highest-resolution image ([08](08-macos-host.md)).
- The Mac client keeps one `NSCursor` per shape and gives it to AppKit as the cursor rectangle of the video, which it invalidates when the shape changes or the video moves. The client never sets the cursor itself. macOS puts its arrow back shortly after a cursor that an app set outside a cursor rectangle, and setting it again at every pointer motion makes the cursor flicker between the arrow and the host shape.

### Size

The client scales each shape by the same factor as the video of its display. In matched virtual display sessions that factor is 1, so the cursor has the size the host draws. In host displays mode the client scales the host display into its window, and the cursor scales with it. The Mac client builds the `NSCursor` image in points, the shape's pixel size times the video scale divided by the window's `backingScaleFactor`, and scales the hotspot the same way.

A client setting shows the cursor at its normal size instead. The client then divides the shape's pixel size by the scale the shape was drawn for, so a cursor that Windows draws 48 pixels wide at 150 % is 32 points wide on the Mac, whatever the video's scale in the window.

### Visibility

- The agent sends visibility changes with the position updates. A hidden host cursor hides the client cursor inside the session window, and the client cursor returns as soon as the pointer leaves the window.
- `GetCursorInfo` reports `CURSOR_SUPPRESSED` when Windows stops drawing the cursor because the user works with touch or pen. The agent reports that state separately, and game mode detection ignores it ([CURSORINFO](https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-cursorinfo)).
- Streaming hosts without a physical mouse have shown missing cursors in other products. Spike S4 tests a headless Windows host without a mouse in both display modes.

### Position

- Every cursor position update carries the sequence number of the last pointer record the host applied. When the reported position differs from the position that record set, something on the host moved the cursor, such as an app, a dialog that moves the cursor to its default button, or a person at the host.
- The client then moves its own cursor to the reported position, with `CGWarpMouseCursorPosition` on the Mac and `SetCursorPos` on Windows, while the session window has focus and the pointer is inside the video.
- Clients without input ownership, such as observers, draw the host cursor as an image over the video at the reported position.
- Position updates carry the display index, so the cursor follows the host across displays.
- Every signed-in client gets the positions. On a slow or stalled path only the latest one of each display waits.

## Game mode

Games and 3D apps read relative mouse motion and hide or confine the cursor. Game mode captures the client's mouse, sends relative motion, and sends the keyboard without shortcut conversions.

| Area | Desktop use | Game mode |
| --- | --- | --- |
| Mouse | Absolute positions, client cursor visible | Captured relative motion, client cursor hidden and held in place |
| Cursor | Drawn by the client from host shapes | Hidden while the host hides it, otherwise drawn as an image over the video at the host position |
| Keyboard | Profile with shortcut conversions and the chosen character layout | Key remapping and the layout switch apply, shortcut conversions are off, host layout |
| System shortcuts | As set for the session | Captured while the mouse is captured, so Cmd+Tab or Alt+Tab reach the game |
| Video | Quality preference from the stream settings | Prefers frame rate ([13](13-audio-and-stream-settings.md)) |

### Capture setting

Each computer has a mouse capture setting of Off, Automatic, or Always, with Automatic as the default. The session menu and a client shortcut toggle capture at any time. The proposed release shortcut is Ctrl+Option+Shift+M on the Mac client and Ctrl+Alt+Shift+M on the Windows client. The client always handles it itself and never forwards it, and users can change it.

### Automatic capture

The host watches for the signs of a game that wants relative input and sends a capture hint on the control channel.

| Signal | Windows host | Mac host |
| --- | --- | --- |
| Cursor confined | `GetClipCursor` returns a rectangle smaller than the virtual desktop | Spike S11 finds a signal |
| Cursor hidden | Desktop Duplication or `GetCursorInfo` reports the cursor hidden and not suppressed | `CGCursorIsVisible`, checked in spike S11 |
| Full-screen window | The foreground window covers its whole display | The frontmost app owns a full-screen window |

- A confined cursor starts capture once it has stayed confined for 150 ms with no mouse button held. Windows clips the cursor while a window moves or resizes, and apps clip it for the length of a drag, and neither needs capture. Once capture runs, a confine keeps it going while buttons are held.
- A hidden cursor starts capture only when it disappeared within one second of pointer input from the client with no key input in between, which is how games hide it on a click or on focus. Video players that hide an idle cursor after a few seconds and apps that hide the cursor while someone types do not start capture.
- 3D modeling apps hide the cursor for the length of a drag, for example on a navigation gizmo, warp it back from the window edges, and put it back where the drag started. Absolute positions from the client push the cursor past those edges, so these drags need capture too, and the hidden-cursor rule covers them because the cursor disappears within the first pixels of the drag.
- The host keeps the hint on until the cursor has been shown and free for 200 ms. A cursor that hides again within that time continues the capture without new pointer input.
- A full-screen window supports the other signals and starts nothing by itself.
- The client captures when the hint is on, its window has focus, and the pointer is inside the video. It releases when the hint turns off, when the window loses focus, or when the user presses the release shortcut. After a manual release, automatic capture waits for the next click into the video.
- Users can mark the foreground app as always or never captured from the session menu. The host keeps that list by executable path, and it overrides the signals.
- On release, the client places its own cursor at the host's cursor position, so the pointer continues where the host left it.
- Spike S11 tunes the time limits against a set of games, browsers in pointer lock, 3D modeling apps, and video players.

### Capture on the clients

| Client | Mouse capture | Keyboard |
| --- | --- | --- |
| macOS | `CGAssociateMouseAndMouseCursorPosition(false)` holds the cursor in place and `NSCursor.hide` hides it. Mice deliver raw, unaccelerated counts through `GCMouse` from the GameController framework. Trackpads are not `GCMouse` devices, so their motion comes from `NSEvent` deltas | The event tap captures system shortcuts, which needs the Accessibility permission. The client asks for it the first time capture starts |
| Windows | `RegisterRawInputDevices` delivers unaccelerated `WM_INPUT` deltas, `ClipCursor` holds the cursor inside the window, and the cursor is hidden | The low-level keyboard hook captures Alt+Tab and the Windows key |

SDL uses `GCMouse` for its raw relative mouse mode on macOS for the same reason, because `NSEvent` deltas carry the system's pointer acceleration. ([SDL raw input notes](https://discourse.libsdl.org/t/sdl-updated-raw-mouse-input-section-in-docs/68566), [OpenH1 GCMouse change](https://github.com/OpenH1/OpenH1/pull/161), [Taking advantage of high-definition mouse movement](https://learn.microsoft.com/windows/win32/dxtecharts/taking-advantage-of-high-dpi-mouse-movement))

### Relative motion on the wire

Relative motion travels on the unordered `pointer` channel without retransmissions, so a lost record must not lose movement. Relative pointer records therefore carry running totals.

- When capture starts, the client increments a capture epoch and resets its totals to zero.
- Each relative record carries the epoch in its Code field and the running totals of X and Y motion in its X and Y fields, as 16-bit values that wrap around.
- The host keeps the last totals it applied per epoch and moves the cursor by the difference, computed with wrapping arithmetic. A lost record's motion arrives with the next record. A new epoch resets the host's totals.
- The client sends at most one record per millisecond and adds up the motion in between, so mice that report at 8000 Hz cost no more than 1000 records per second. Fractional `NSEvent` deltas keep their remainder for the next record.

### Injection on the hosts

- Windows hosts inject relative motion with `SendInput` and `MOUSEEVENTF_MOVE`. Windows applies the pointer speed and acceleration settings to relative injected motion, so the clients send unaccelerated counts and acceleration happens once, on the host, as with a local mouse. Games that read raw input receive the counts unchanged. ([MOUSEINPUT](https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-mouseinput))
- Some games that read raw input handle injected motion badly, and some anti-cheat systems ignore injected input. Users have reported broken mouse motion in such games, and a signed virtual HID mouse driver avoids it. DesktopArc tests a list of games in spike S11 and treats a virtual mouse as a later option with the same driver choices as game controllers below. ([FiveM issue 3957](https://github.com/citizenfx/fivem/issues/3957))
- Mac hosts post mouse-moved events with the delta fields set. Games that read `GCMouse` or HID devices directly do not see posted events, which spike S11 measures before game mode reaches Mac hosts.

## Game controllers

Game controller support is optional and follows in Phase 4 or later, after spike S12.

### On the clients

The Mac client reads controllers through the GameController framework, which ships with macOS, maps Xbox, PlayStation, Nintendo, and MFi controllers to one extended gamepad layout, and drives their motors through Core Haptics. It passes the buttons, sticks, triggers, and motion sensors. Buttons that macOS keeps for itself, such as the Home button, go to the host while a session has the controller. Touchpad points stay on the Mac for now, because the framework reports the touchpad as a direction pad without a sign of whether a finger rests on it. The touchpad's click goes to the host.

The Windows client reads controllers through SDL3's gamepad API, which maps hundreds of controller models to one layout and reads the gyro, accelerometer, and touchpad of PlayStation controllers. SDL3 uses the zlib license, which fits MPL 2.0. GameInput is the native alternative, and spike S12 compares them. ([SDL](https://github.com/libsdl-org/SDL))

The controllers go to the session window the user worked in last, and each computer can keep them on the client. The app hands them on when another session window comes to the front. The GameController framework delivers input only while the app is active, so leaving the app sends every controller at rest.

### Protocol

- Hosts that create virtual controllers set `gamepad_input` in their hello. Clients pass controllers only to those hosts and only while the session owns input.
- A `gamepad` data channel, unordered without retransmissions, carries a `GamepadState` per controller whenever its state changes, and the client repeats the latest state every 100 ms. A lost record costs nothing, and a lost button release cannot leave a button stuck. The sequence counts the records of all controllers, and the host ignores records older than the newest it applied.
- A state holds the controller index, a sequence number, 32 button bits, two sticks from -32768 to 32767 with positive values to the right and up, two triggers from 0 to 65535, and optionally the gyro in radians per second, the accelerometer in meters per second squared with gravity, and up to two touchpad points. Motion axes point right, up, and toward the player for a controller held level.
- The button bits follow SDL3's gamepad buttons, so the Windows client passes SDL's button numbers on as bit positions. `arc_proto::gamepad` lists them, from the bottom face button at bit 0 to the touchpad click at bit 20.
- `GamepadArrived` on the control channel announces a controller with its index from 0 to 3, its kind (Xbox, PlayStation, Nintendo, or another), its name, and whether it has motion sensors, a touchpad, rumble, trigger rumble, and a light bar. The client sends one for every connected controller whenever it gains input, also after reconnecting, and `GamepadRemoved` when one disconnects. The host removes every virtual controller on its own when the session loses input or ends.
- The host answers each arrival with `GamepadStatus`, which says whether a virtual controller exists for the index, which kind games see, and why it failed otherwise. Hosts without virtual controllers answer that they create none.
- `GamepadFeedback` goes from host to client on the same channel, with the large and small grip motors, the trigger motors from 0 to 65535, and an optional light bar color. The host sends it on every change and repeats it every 100 ms while a motor runs. The client stops the motors when no feedback came for 250 ms, when the controller disconnects, and when the session loses input, so a lost stop record cannot leave a controller shaking.

### Virtual controllers on Windows hosts

A host needs a virtual controller that games accept, and every option depends on a driver that DesktopArc cannot sign itself ([01](01-scope-and-requirements.md)).

| Option | How it works | Signing and status |
| --- | --- | --- |
| ViGEmBus | Kernel bus driver that emulates Xbox 360 and DualShock 4 controllers | WHQL-signed and still working, but retired and archived since November 2023 with 1.22.0 as the final release. Its successor VirtualPad is in development. DesktopArc could use an existing installation ([ViGEmBus](https://vigembus.com/), [LizardByte roadmap](https://github.com/LizardByte/roadmap/issues/10)) |
| WinUHid | UMDF2 driver on Microsoft's Virtual HID Framework, MIT-licensed, with DualSense emulation | A driver package that still needs a trusted signature, signing state unverified ([WinUHid](https://github.com/cgutman/WinUHid)) |
| HIDMaestro | UMDF2 driver with controller profiles that XInput, DirectInput, SDL3, and GameInput see | Signed on the machine with a self-signed certificate that the installer trusts locally. ARM64 does not accept that, so it falls back to usbip-win2 ([HIDMaestro](https://github.com/hifihedgehog/HIDMaestro)) |
| libvirtualhid | UMDF2 and Virtual HID Framework library | Its Windows driver needs a paid license ([libvirtualhid](https://github.com/LizardByte/libvirtualhid)) |
| usbip-win2 with VIIPER | Emulates whole USB controllers over a virtual USB host controller, so every game API sees a real device | usbip-win2's kernel driver carries a Microsoft signature, and DS4Windows 5 uses this path ([VIIPER](https://github.com/Alia5/VIIPER), [DS4Windows on usbip](https://pav-osmolski.github.io/DS4Windows/docs/usbip-upgrade/)) |
| `InputInjector` gamepad injection | Windows API since Windows 10 version 1709, no driver | Needs the restricted `inputInjectionBrokered` capability, and unpackaged apps have reported Access denied. Games that read XInput may not see it ([InjectGamepadInput](https://learn.microsoft.com/en-us/uwp/api/windows.ui.input.preview.injection.inputinjector.injectgamepadinput), [windows-rs issue 2574](https://github.com/microsoft/windows-rs/issues/2574)) |

Spike S12 tests usbip-win2 with VIIPER, an existing ViGEmBus installation, and `InputInjector`, and records which of XInput, Windows.Gaming.Input, GameInput, DirectInput, and SDL see each option. A self-signed certificate in the machine's trusted store weakens the host's security, so HIDMaestro's approach stays out unless the user installs it separately.

Until spike S12 picks a backend, the Windows host uses an existing ViGEmBus installation through the vigem-client crate ([vigem-client](https://github.com/CasualX/vigem-client)).

- The host connects to the driver when a client connects and sets `gamepad_input` in its hello only when the driver answers, so a driver installed while the service runs serves the next client.
- Every client controller becomes a wired Xbox 360 controller, whatever its kind, and `GamepadStatus` reports Xbox as the emulated kind. Xbox 360 controllers have no paddles, touchpad, motion sensors, trigger motors, or light bar, so those parts of a client controller have no effect on the host.
- Button bits map to the Xbox 360 buttons, triggers go from 0 to 65535 down to 0 to 255, and sticks pass through, since both count from -32768 to 32767 with up positive.
- The driver reports the grip motors from 0 to 255 on a thread of its own, and the host sends them to the client that owns input scaled to 0 to 65535.
- A controller state with a new sequence that leaves the Xbox 360 report unchanged does not count as input for the idle timeout, because the client repeats its states every 100 ms.

### Mac hosts

A virtual HID controller on macOS needs an entitlement that Apple grants on request ([01](01-scope-and-requirements.md)). Mac hosts get controllers only after Apple grants it.

## Spikes

| Spike | Covers |
| --- | --- |
| S4 | Cursor shape types, inverting cursors on both clients, host-moved cursors, animated cursors, a headless host without a mouse, Win+L |
| S5 | Key remapping, the layout switch, and the Send keys menu on a German Apple keyboard |
| S11 | Automatic capture signals and time limits, raw mouse counts on both clients, injected relative motion in a list of games, Mac host signals and posted mouse events |
| S12 | Client controller libraries and the virtual controller options on Windows hosts |

[07 Roadmap and spikes](07-roadmap-and-spikes.md) lists their methods and exit criteria.
