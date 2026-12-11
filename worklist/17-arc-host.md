# 17 arc-host

The Windows service. Design references are [04](../design/04-architecture.md), [05](../design/05-connectivity-and-protocol.md), [06](../design/06-security.md), [14](../design/14-windows-installers.md), and [15](../design/15-local-discovery.md).

## Tasks

- [x] Command line with `run`, `console`, `install`, `uninstall`, `vdd add`, `vdd remove`, and `restore-displays`
- [x] Service entry point with stop handling and console session change notifications
- [x] Host configuration in `%ProgramData%\DesktopArc\host.toml`
- [x] Device key in the TPM through the Platform Crypto Provider, with DPAPI in machine scope otherwise
- [x] TLS WebSocket listener on TCP 40400 with the device key certificate
- [x] Session orchestration from signaling to streaming, with sign-in before media tracks
- [x] Windows sign-in with `LogonUser`, empty passwords refused
- [x] An expired password or one that must be changed reported as its own sign-in failure, every other `LogonUser` rejection as wrong credentials. A wrong user name tested with arc-probe
- [x] Agent supervision with `CreateProcessAsUser` in the console session, restarts, and session switches
- [x] Frame ring reader that feeds the transport, with keyframe requests after drops
- [x] VDD session lifecycle and restore at service start
- [x] Local network advertising on Private and Domain networks, following network changes
- [x] Install and uninstall steps for the service, firewall rules, SAS policy, and VDD
- [x] Audit log without content. Every change of the client that owns input is audited as `input_owner` with the devices before and after, so a session that starts view-only shows as input taken at sign-in and given up right after. Tested with arc-probe
- [x] Last lock key report and capture hint for clients that sign in after the agent reported them
- [x] Forwarding of the agent's render endpoint list, and the last list for clients that sign in later
- [x] Microphone on and off for sessions that own input, into the cable the agent reports, which is the endpoint from the host settings or a VB-CABLE it found, stopped on losing input and at session end, audited as `microphone_on`. The refusal without a cable is tested from the Mac and with arc-probe, playback is not
- [x] Access rules on `%ProgramData%\DesktopArc` for SYSTEM and Administrators, and SYSTEM only on the DPAPI key file
- [x] A bye reason at every session end, design document 05
- [x] Video pause from the client, combined with the pause for a standing network queue, and a keyframe on resume
- [x] Random instance ID for each service start, and Remove My Access with an audit entry
- [x] Round trip and loss in the host statistics, and the media route in the host log. Tested with arc-probe on this PC, 0.23 to 0.29 ms over IPv6
- [x] The end of the newest host and agent log for owners, with an audit entry. Tested with arc-probe
- [x] Wake-on-LAN addresses of the connected Ethernet and Wi-Fi adapters in the TXT record and the sign-in result, without virtual, VPN, and filter adapters. Tested with arc-probe
- [x] Host displays mode with up to four monitors, each on its own track, and the codec chosen for the largest. Tested with arc-probe on a one-monitor host, including the errors for a missing monitor, a monitor named twice, and more than four
- [x] Input state reset at every session end, so pointer sequence numbers and relative totals start over with the next session
- [x] The pen channel's records for the agent, only from the client that owns input, and `pen_input` in the hello
- [x] arc-user helper supervision in the console session with the signed-in user's token, restarts with a growing delay, and a new helper after a user change
- [x] The files channel between the client and the helper, with the host settings `file_transfer` (off, client_to_host, host_to_client, or both) and `file_transfer_max_bytes`, the policy sent again when the client gains or loses input, transfers cancelled when it loses input, and an audit entry at each start and end. Refused with no destination while no user is signed in. Tested from arc-probe with a 30 MiB file, an empty file, and a subfolder, all with matching hashes
- [x] The client's file list from the agent passed to the helper for pasting while a user is signed in, the clipboard direction from the client is on, and files may pass to the host
- [x] Surround sound, design document 13. `StartAudio` carries the client's `audio_channels` and the high quality setting, the media sink sends the agent's layout records as AudioFormat through the transport's media queue and keeps the last one for media that starts later, and the video's share of the session rate leaves room for the sound rate of the client's channels
- [x] Attended approval, design document 06, with the host setting `attended_approval`, on by default. The request goes to the arc-user helper's dialog when a user is signed in at the console and it is unlocked, and otherwise ends as no one present. The host declines after 60 seconds, closes the dialog when the client leaves, answers no one present when the helper stops, and records the request and the answer in the audit log. Tested with arc-probe `--ask`, where allowing control gave the controller role and allowing a request to watch gave the viewer role. Declining, the timeout, and the locked console are untested
- [x] Shared sessions, design document 18, with the host setting `session_joining`, on by default. Up to four clients share one session and a fifth gets `busy`. Every client gets the same encoded stream over its own peer connection with its own tracks and mids, at the bitrate of the slowest client. The lead client, the one with the earliest first sign-in, decides the displays and the encoder settings. Later clients start without input, `InputOwnership` moves input and the clipboard, files, and microphone with it, `Participants` goes to every client on each sign-in, leave, and input change, and `PresencePointer` of clients without input goes to the others as `ParticipantPointer`. A second attended request while one is open is declined. Tested with arc-probe and the macOS client in both orders, including input moving from the probe to the Mac and the probe pointer drawn on the Mac. The pointer relay from the Mac, clients with different bandwidth, a joiner without the streamed codec, and the idle timeout of one client in a shared session are untested
- [x] Host setting `clients_choose_codec`, on by default. Off picks AV1, HEVC, and H.264 in that order for every client and tells clients in the hello. Tested on a Windows host, where on lets the client choose HEVC and H.264 from the NVIDIA Media Foundation encoders and off picks AV1
- [x] The display offer names why the host offers no virtual displays, a missing driver, the setting `virtual_displays`, or a driver lookup that failed, and the error for a virtual display request names the same reason. Tested on a Windows host for the setting and for a missing driver
- [x] Host setting `keep_virtual_displays`, on by default, reported in the display offer. Off restores the monitors after every session even when the display request asks to keep them. Untested on a Windows host
- [x] Up to four virtual displays per request at the requested positions, the first one primary, with `max_virtual_displays` of 4 in the display offer. A request for more is refused. Untested on a Windows host
- [x] A virtual display that another program removes, before its stream starts or while it streams, moves the session to the host monitors. The agent ends a stream whose output stays missing for 5 seconds with `DisplayUnavailable`, the host restores the saved topology as the local restore shortcut does, and the clients get `DisplayStatus` in host displays mode with a notice. In host displays mode a lost monitor leaves the display status and the other displays stream on. Tested on a Windows host where another remote desktop program puts its own monitor back, the host displays branch untested
- [x] Virtual game controllers through an installed ViGEmBus driver, design document 11. The hello offers game controllers when the driver answers, each arrival from the client that owns input plugs in a wired Xbox 360 controller and gets a `GamepadStatus`, states apply in sequence order, and the grip motors a game sets go back as `GamepadFeedback` on every change and every 100 ms while they run. The controllers go when input leaves the client or the session ends. Each controller starts from a neutral report, since the pad reads its sticks off center until the first update. Tested on a Windows host with arc-probe, where XInput saw every button, stick, and trigger change and the removal, and the host's rumble reached the client
- [x] Sign-in at the sign-in and lock screens, design document 06. `arc-host install --console-sign-in` registers the credential provider of worklist 20, and the hello offers `console_sign_in` while it is registered. A pipe server on the SYSTEM-only pipe `DesktopArcConsoleSignIn` keeps the connected providers by Windows session, passes the request of the client that owns input to the console session's provider, and answers `ConsoleSignInResult`. One request runs at a time, and the audit log records requests and results. Untested on a Windows host

## Decisions made while writing

- One session runs at a time, and up to four clients share it, design document 18. A new connection from the device of a connected client replaces that client. With joining off, a second client gets a bye with the reason `busy`.
- Clients of a shared session get one shared encoded stream, with the bitrate of the slowest client. The earlier plan of an encoder per client would cost an encoder session per client and per display.
- A session ends when its signaling WebSocket closes, when ICE reports the path lost, or when the transport closes. The client reconnects with its resume token.
- Virtual displays go back to the saved topology 60 seconds after a session ends, the length of the resume window, unless the client asked to keep them. Service stop restores right away.
- The service streams one display in Phase 1 and offers a sound track in the first renegotiation, so turning sound on later needs no new offer.
- The VDD package hash is SHA-256 over the package files in name order, each as its name, a zero byte, its length as a little-endian u64, and its content.
- Restore shortcut default is Ctrl+Alt+Shift+F12.
- `LogonUser` refusals for wrong credentials, locked, disabled, or expired accounts, and logon restrictions all reach the client as the same rejection. The log keeps the reason.
- `arc-host restore-displays` turns VDD off, so Windows brings the physical monitors back, and leaves the restore file for the service's next start.
- The TLS listener uses rustls with the aws-lc-rs provider, which prefers the X25519MLKEM768 key exchange.

## Later

- [x] Broker connection, design document 19. `arc-host enroll <url> [--token T]` and `arc-host leave` ask the running service over the admin pipe `DesktopArcHostAdmin`, which only SYSTEM and administrators can open. The service enrolls with its own key by device code or token, writes `broker_url`, `broker_device_id`, and `broker_account` to host.toml, and connects without a restart. The link through arc-broker-link answers the challenge, resumes running sessions, pings every 25 s, and reconnects with backoff from 1 to 60 s. Each `incoming` waits 20 s for the hello and the offer, checks that the hello carries the key the broker named, and reaches the host loop like a direct connection, with the relays and the candidate policy from both connection modes, trickled candidates both ways, and the account name as the requester of attended requests. Brokered sign-ins are rate limited by the client key only. The host reports its participants as presence, names only when `presence_names` is on. The proxy comes from `proxy_url` or from WinHTTP with automatic detection. Tested with the Mac's arc-probe through the broker on the Mac with a pinned self-signed certificate. Token enrollment connected without a restart, and view-only sessions streamed in automatic and direct mode over global IPv6 and in relay mode through coturn over UDP. PCP created a mapping of the ICE port on this router, renewed it every 60 s through a 200 s session, and deleted it at the session's end. A client that fails sign-in leaves only after the 20 s ICE timeout. Device-code enrollment of the host, proxies, presence on the client, and resume after a broker restart are untested. WPAD runs at each link start only, the proxy bypass list is ignored, `leave` keeps the device record on the broker, enrollment is missing from the audit log, and the installer has no `/ENROLL=token` yet
- [ ] Tray app with the session indicator and host settings
- [ ] Transport in a restricted process, Phase 5
- [ ] Organization policies, Phase 5
- [x] The quality preference sets the frame rate in the agent's capture pacing and changes during a session without restarting the encoder. Tested with the probe at a fixed 3 Mbit/s on a 1512×944 display at 120 Hz, where Smoothness kept 120 fps and Sharpness ran at 20 fps. The bits-per-pixel values are untuned
- [x] Session limits from design document 06, all off by default. The idle timeout and the time limit warn a minute ahead and end the session with their own reasons, and new sign-ins are refused while the computer's own keyboard or mouse was used recently. Tested with the probe at 2 minutes each, the time limit across a dropped and resumed connection, and the refusal while the PC was in use. Exclusion of the agent's own injected input is untested
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
