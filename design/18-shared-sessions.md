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

## Windows host

The Windows host encodes each display once and sends the same encoded stream to every client. Each client has its own peer connection, its own video tracks from its own renegotiation, and its own `DisplayStatus` with the mids of those tracks.

- The lead client is the signed-in client with the earliest first sign-in. A resumed connection keeps the time of its first sign-in, so a lead whose network dropped is the lead again after it resumes. The lead decides the display mode, the virtual display size, the codec, the frame rate limit, and the quality.
- A later client's display request marks it as wanting video. While the displays run it gets an offer at once, and while the lead's display change runs it gets the offer when the streams start. A client whose hello lacks the streamed codec gets `encoder_failed`.
- The encoder bitrate of each display is the smallest share any signed-in client takes of its own rate ([13](13-audio-and-stream-settings.md)), so the slowest connection sets the quality for everyone. Capture of every display waits while the network queue of any client stands, and a display waits while every client that gets video has hidden it. A client that gets the stream asks for keyframes, which every client receives.
- Every start of the displays has its own number. The host names it in `DisplayStatus` and then sends `VideoStart` with the first RTP sequence number of the new stream on each track that carried an earlier one. A client sends positions and presses for a display only once it shows a picture of that stream. Keys, text, relative movement and releases do not wait.
- Sound capture runs while any signed-in client has sound on. The first of those clients picks the endpoint and the quality, and the capture has no more channels than the client with the fewest speakers. Only clients with sound on get sound packets.
- A client takes input at sign-in only while no other client is signed in. Taking control moves input and releases the keys and buttons the previous client held. Clipboard sharing restarts on every move, so the host drops what the previous client offered. That client's microphone stops and its file transfers are cancelled.
- The clipboard and the files channel work only for the client that owns input, and the host refuses file offers of other clients with `not_permitted`.
- Session limits ([06](06-security.md)) apply to each client on its own, and reaching one ends that client's connection. The host ends the session when the last client leaves.
- The host setting `session_joining`, on by default, turns joining off.

## Status

The [participant logic](../native/core/participants.cpp) tracks membership and control. The [host session logic](../native/host/sessions.cpp) shares displays between clients. The [transport test](../native/tests/split_rtc.cpp) and the [shared session test](../native/tests/shared_session.cpp) exercise the policy. A check with several clients on a real host is open. Join in both orders, verify independent tracks and pointer relay in each direction, transfer control, then disconnect the controller. Include unequal bandwidth and a joiner without a decoder for the active codec.
