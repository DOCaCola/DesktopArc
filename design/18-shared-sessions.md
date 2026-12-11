# 18 Shared sessions

A shared session lets several people see the same host at once, for example to show something to a colleague or to help someone. One client has control at a time, the others watch and point at things, and every client lists who is connected. Windows hosts serve one session at a time, so the clients of a shared session join that session. It arrives in Phase 4.

## What users do

- Connecting to a host whose session already runs joins that session when the host allows it. The client starts without control and shows the host's displays as they are.
- The session window lists the people in the session with their names, their devices, and who has control. The list sits in the toolbar and in the Session menu while others share the session, and a notice shows when someone joins, leaves, or takes control.
- A person with the Controller or Owner role takes control with Take Control, and the person who had it continues watching. Viewers watch only.
- The pointer of every person without control shows on the others' screens as an arrow in a color of its own with the person's name, so people can point at things without taking control. The host cursor carries the name of the person who has control.
- The session ends on the host when the last client leaves.

## Joining

A client signs in to a running session as it signs in to a new one ([06](06-security.md)), including Ask to Share Screen. The host accepts up to four clients per session and answers more with the `busy` reason. A host setting turns joining off, and the host then answers every second client with `busy` as before.

The first client keeps control, and every later client starts without it. Taking control uses the existing `InputOwnership` request. The host grants it to a client whose role allows input and reports `owns_input` false to the client that had it. The clipboard, file transfers, the microphone, and game controllers follow input ownership already ([12](12-clipboard.md), [16](16-file-transfer.md)), so they move with control.

The first client decides the display mode and the virtual display size. Later clients get the displays that run, and the host answers their display requests with the current display status. Every client gets video, the cursor, and sound.

## Participants

The host sends `Participants` as control message body 30 to every client whenever someone joins, leaves, or takes control.

| Field | Content |
| --- | --- |
| `participants` | One entry per client with its `id`, the person's `name`, the client's `device_name` from its hello, its `role`, and `owns_input` |
| `your_id` | The entry of the receiving client |

The name is the display name of the account that signed in, or the requester's name for Ask to Share Screen ([06](06-security.md)). A host that serves one client may send the list with that client alone or not at all.

## Pointers

Pointer positions travel on the unreliable, unordered `presence` data channel ([05](05-connectivity-and-protocol.md)), because only the latest position matters.

- While the last participant list names other clients, a client without control sends its pointer moves over the video as `PresencePointer` with the display and the position from 0 to 65535 across and down the display, as in `CursorPosition`. It sends at most one position every 33 milliseconds, holds back a faster one until then, and sends `visible` false at once when the pointer leaves the video.
- The host relays each position to the other clients as `ParticipantPointer` with the sender's participant ID.
- The client with control sends none, because its pointer moves the host cursor, which the other clients draw.
- A client draws each visible pointer of a participant without control as an arrow in a color picked by the participant ID, with the name next to it. A pointer goes away when its participant leaves the video, leaves the session, or takes control.

A client without control keeps the Mac's or the PC's own pointer and draws the host cursor's shape at the host's cursor position over the video ([11](11-keyboard-cursor-and-game-mode.md)), labelled with the name of the participant who has control. The host cursor has no label while the person at the host or nobody has control.

## Status

The protocol, the client core, and the macOS client are done. The Windows host needs to serve several clients from one session, with an encoder per client or a shared stream, which the host design decides.
