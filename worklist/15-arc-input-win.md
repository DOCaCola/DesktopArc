# 15 arc-input-win

Input injection on Windows hosts. Design references are [04](../design/04-architecture.md), [05](../design/05-connectivity-and-protocol.md), and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] Keys by scan code with the extended flag, tracking held keys
- [x] Absolute pointer moves from display coordinates to the virtual desktop
- [x] Relative moves from running totals per capture epoch, with wrapping arithmetic
- [x] Dropping pointer records older than the last applied one
- [x] Buttons with their own coordinates, vertical and horizontal wheel
- [x] Unicode text with surrogate pairs
- [x] Text that arrives faster than the target app reads it. Windows 11 Notepad took the first 10 or 11 UTF-16 units of a burst of `KEYEVENTF_UNICODE` input and turned every later unit into the last one of the burst, so "clipboard line" arrived as "clipboard eeee", and an F5 sent after the text landed before the late units. A capital sent as Shift down, key down, key up, Shift up within a millisecond arrived lowercase, because Notepad read the key after Shift was released. Waiting until the foreground thread's key state shows the previous key does not help, since that state changes within half a millisecond while Notepad reads later. Fixed spacing per event worked in Notepad. Unicode events were right at 10 and 16 ms and wrong at 2 and 5 ms, key strokes with Shift were right at 5 and 16 ms. The injector now types a character as a key stroke of the foreground window's layout when `VkKeyScanExW` and `ToUnicodeEx` agree on one key alone or with Shift, wraps it in Left Shift when needed, and sends the rest as Unicode events. Keyboard events go at least 8 ms after a key event and 16 ms after a Unicode event, design document 11. Long texts hold up pointer input for their duration. Tested in Notepad through `arc-probe --text` and `--press`, where "DesktopArc Type Text äöü ß 日本 😀", F5, and "clipboard line" arrived complete and in order. A classic Win32 edit control took the same text six times in a row without a fault
- [ ] Notepad drops a capital typed right after a space now and then. In ten `arc-probe --text` runs it lost the T of "Type" once and the T of "Text" once, and a Mac session lost the T of "Text" once, while a key hook showed Left Shift, T down, T up, and Shift up injected 8 ms apart. Lowercase letters after a space never went missing. The word-end processing of Notepad's spelling and autocorrect features is a likely cause. Check with those features off and with longer spacing after a space
- [x] Release all held keys and buttons
- [x] Lock key states and toggling Caps Lock to match the client
- [x] `SendSAS` for the service and `LockWorkStation`

## Later

- [x] Pen through a synthetic pen device, design document 17, created with a session's first pen record and removed at session end. The pointer flags follow the contact between samples, with pressure, tilt, rotation, the barrel button, and the eraser. Releasing input lifts the pen and takes it out of range. Not tested with a tablet yet
- [x] Touch through a synthetic touch device, design document 17, created with a session's first touch record and removed at session end. Each frame is one injection with every finger, as update, down, or up at the last location, with the primary flag on the lowest contact id. The agent repeats fingers that stay still every 100 ms, and releasing input lifts every finger. Tested with arc-probe `--touch` against a test page in Edge, where the pinch zoomed the page and the swipe panned it. With `touch-action: none` the page saw both pinch fingers stay down through the one-second hold and end with pointerup
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
