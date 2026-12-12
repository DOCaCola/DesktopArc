# 15 arc-input-win

Input injection on Windows hosts. Design references are [04](../design/04-architecture.md), [05](../design/05-connectivity-and-protocol.md), and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] Keys by scan code with the extended flag, tracking held keys
- [x] Absolute pointer moves from display coordinates to the virtual desktop
- [x] Relative moves from running totals per capture epoch, with wrapping arithmetic
- [x] Dropping pointer records older than the last applied one
- [x] Buttons with their own coordinates, vertical and horizontal wheel
- [x] Unicode text with surrogate pairs
- [ ] Text that arrives faster than the target app reads it. Windows 11 Notepad took the first 10 or 11 UTF-16 units of a burst of `KEYEVENTF_UNICODE` input and turned every later unit into the last one of the burst, so "clipboard line" arrived as "clipboard eeee". This happened with one `SendInput` call per character and with the whole text in one call, and an F5 sent after the text landed before the late units. A Mac session's Type Text, Send Keys > F5 and Type Clipboard Text showed the same pattern. Bursts need pacing that the target app keeps up with, or characters that the host's layout can produce need to go in as key strokes. Reports from other projects say that fixed delays of up to 8 ms per character still fail. One project waits for each key until the foreground thread has read the previous one, through `AttachThreadInput` and that thread's key state, and types layout characters as key strokes with Shift held across a run. Fast key strokes have a second problem: a capital sent as Shift down, key down, key up, Shift up within a millisecond arrived lowercase, because Notepad read the key after Shift was released. So pacing has to cover key strokes with modifiers as well as Unicode input. Try that design, and test a classic Win32 edit control. `arc-probe --text` and `--press` reproduce it
- [x] Release all held keys and buttons
- [x] Lock key states and toggling Caps Lock to match the client
- [x] `SendSAS` for the service and `LockWorkStation`

## Later

- [x] Pen through a synthetic pen device, design document 17, created with a session's first pen record and removed at session end. The pointer flags follow the contact between samples, with pressure, tilt, rotation, the barrel button, and the eraser. Releasing input lifts the pen and takes it out of range. Not tested with a tablet yet
- [x] Touch through a synthetic touch device, design document 17, created with a session's first touch record and removed at session end. Each frame is one injection with every finger, as update, down, or up at the last location, with the primary flag on the lowest contact id. The agent repeats fingers that stay still every 100 ms, and releasing input lifts every finger. Tested with arc-probe `--touch` against a test page in Edge, where the pinch zoomed the page and the swipe panned it. With `touch-action: none` the page saw both pinch fingers stay down through the one-second hold and end with pointerup
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
