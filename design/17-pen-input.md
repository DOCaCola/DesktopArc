# 17 Pen input

Pen input sends a stylus or graphics tablet from the client to the host with its pressure, tilt, rotation, barrel button, and eraser, so drawing and handwriting apps on the host respond as they do to a local pen. Mac clients send pens and tablets that macOS reports as tablet events, and Windows clients add pen and touch in Phase 4. It arrives in Phase 4.

## What users do

- A pen over the session window moves the host's pen cursor while it hovers, draws while its tip touches, and erases with its eraser end in apps that support erasing.
- The barrel buttons act as the pen's barrel button, which Windows apps treat as a right click or a tool switch.
- Each computer's keyboard and mouse settings can send the pen as a mouse instead, for hosts or apps where pen input gets in the way.
- A host that does not take pen input receives the pen as a mouse, as before.

## Protocol

Pen samples travel on the reliable, ordered `pen` data channel ([05](05-connectivity-and-protocol.md)), because a stroke with a lost sample draws a gap. They use the fixed 20-byte input records with two record types.

| Type | Name | Meaning |
| --- | --- | --- |
| 10 | Pen | The pen is in range, hovering or touching |
| 11 | Pen leave | The pen left the range of the tablet |
| 12 | Touch | One finger of a touch frame |
| 13 | Touch frame | Ends a touch frame |

A pen record fills the fields as follows.

| Field | Content |
| --- | --- |
| Display | The display the pen is over |
| Code | Pressure from 0 to 1024, 0 while hovering |
| Value | Tilt along X in degrees from -90 to 90 in bits 31 to 24, tilt along Y in bits 23 to 16, both as signed bytes, and the rotation in degrees from 0 to 359 clockwise in bits 15 to 0 |
| X, Y | Position from 0 to 65535 across the display, as in pointer records |
| Buttons | Bit 0 the tip touches, bit 1 a barrel button is down, bit 2 the eraser end points at the tablet, bit 3 the eraser touches |
| Modifiers | The keyboard modifiers, as in other records |
| Sequence | The record's sequence number |

A pen leave record carries the display and the sequence number. The host's hello sets `pen_input` when the host injects pen input, and clients send pen records only to such hosts. Only the client that owns input sends pen records, as with other input ([06](06-security.md)), and the host releases the pen with the other input when the client loses input or the session ends.

### Touch

A touch frame lists every finger on the screen in one message on the `pen` channel, with one touch record per finger followed by a touch frame record. A frame without touch records lifts every finger.

| Field | Content |
| --- | --- |
| Display | The display the finger touches |
| Code | The contact id from 0 to 9, which stays the same while the finger stays on the screen |
| X, Y | Position from 0 to 65535 across the display, as in pointer records |
| Modifiers | The keyboard modifiers, as in other records |
| Sequence | The record's sequence number, one for each record |

The touch frame record carries the modifiers and the sequence number. Clients send a frame when a finger lands, moves, or lifts, at most one per video frame, and nothing while the fingers stay still. The host's hello sets `touch_input` when the host injects touch, and clients send touch frames only to such hosts.

## Mac clients

- Tablet drivers deliver pen motion as mouse events with the tablet point subtype, with pressure, tilt from -1 to 1, rotation, and the pen's buttons. Proximity events tell when the pen enters and leaves the tablet and whether its eraser end points down.
- The session window turns these events into pen records and sends no mouse events for them while the host takes pen input and the computer's settings send the pen as a pen.
- Tilt from -1 to 1 maps to -90 to 90 degrees. macOS reports rotation counterclockwise, so the client turns it into clockwise degrees.

## Windows hosts

- The host creates a synthetic pen device with `CreateSyntheticPointerDevice` and injects samples with `InjectSyntheticPointerInput` in the agent, which needs no driver ([CreateSyntheticPointerDevice](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-createsyntheticpointerdevice), [InjectSyntheticPointerInput](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-injectsyntheticpointerinput)).
- The host derives the pointer flags for down, update, and up from the changes of the tip bit, maps the position to the display's pixels, and sets the pen flags for the barrel button, the inverted pen, and the eraser.
- Windows promotes pen input to mouse input for apps that do not handle pen messages, so those apps still respond.
- Touch goes to a synthetic touch device with 10 contacts, which the agent creates with the first touch record of a session. Each frame becomes one injection that lists every finger. Fingers that were down move with `POINTER_FLAG_UPDATE`, new fingers land with `POINTER_FLAG_DOWN`, and fingers missing from the frame lift with `POINTER_FLAG_UP` where they were. The lowest contact id carries `POINTER_FLAG_PRIMARY`, and only the pixel location is set.
- Windows cancels contacts it hears nothing about for a while, so the agent injects fingers that stay still again every 100 ms until the next frame arrives. Releasing input lifts every finger, and the touch device goes away when the session ends.

## Implementation

| Part | Owner | Content |
| --- | --- | --- |
| `arc-proto` | Core | The `pen` channel, the record types, and `pen_input` and `touch_input` in the hello |
| `arc-client` | Core | `arc_stream_pen`, `arc_stream_pen_leave`, and `arc_stream_touch`, and whether the host takes pen and touch input in the signed-in state |
| arc-agent | Windows host | The synthetic pen and touch devices and the injection |
| Mac client | Client | Tablet events in the session window and the per-computer setting |
