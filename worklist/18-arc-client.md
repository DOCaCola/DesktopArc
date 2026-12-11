# 18 arc-client

The client core that the native clients call through UniFFI, plus the command-line probe and the bindings generator. Design references are [04](../design/04-architecture.md), [05](../design/05-connectivity-and-protocol.md), and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] Client role in arc-transport, with the first offer carrying every data channel and answers to the host's renegotiation offers
- [x] Session thread with the TLS WebSocket, host key pinning, signed descriptions, and the sign-in flow for host accounts and paired devices
- [x] Session states, cursor shapes and positions, and host errors through a foreign delegate
- [x] Video access units through a C callback declared in `include/arc_client.h`, with frames held back until a keyframe after loss
- [x] Input records for keys, pointer, buttons, wheel, release all, and Ctrl+Alt+Del
- [x] Device fingerprint and the macOS key code table for the client's settings and key events
- [x] Keyboard profile per session, with the default for the host's platform until the client sets one
- [x] Send keys menu and `send_key_combination`
- [x] Host lock key states through the delegate, and the client's Caps Lock when the session window gains focus
- [x] Automatic reconnect after a lost connection, signing in again with the resume token for up to 60 seconds and requesting the same display, with `Reconnecting` session states and `drop_connection` for tests
- [x] `NearbyBrowser` with `NearbyDelegate` for the computer list, querying every 5 seconds while it exists, and `examples/nearby.rs`
- [x] `arc-probe`, a command-line client that signs in, saves video samples, checks cursor shapes, and tests reconnecting with `--drop-after`
- [x] `uniffi-bindgen` for the Swift and Kotlin bindings
- [x] Build with Rust 1.100.1 for Windows and Apple targets, clippy and rustfmt clean
- [x] Test with the macOS client against a Windows host: paired sign-in, the display list, HEVC video through VideoToolbox, clicks, typing, wheel scrolling, and disconnect

## Notes from the first test with the macOS client

- The first connect after a fresh app build took 8 and 30 seconds to the first frame, later connects 1 to 2.3 seconds. A keyframe request on an idle desktop used to wait for the next screen change, and the agent now answers it from the last picture. One slow connect also showed a 4 second gap between the TCP connect and the DTLS key generation, which is not explained yet.
- The client gathers ICE candidates on every local interface, including global IPv6, and leaves out interfaces of local virtual machines.

## Later

- [ ] Test the Command shortcut conversion, cursor shapes under the real pointer, and display switching with the macOS client
- [x] Leave virtual machine bridge interfaces out of ICE gathering, in arc-transport for both roles. macOS skips bridge100 and up, vmenet, vmnet, and vboxnet. Windows skips the Default Switch and WSL vEthernet adapters and host-only adapters of VirtualBox and VMware by their adapter description, because Windows names them Ethernet 2 and the like
- [ ] Clipboard sharing
- [x] Host sound through `set_audio_settings` and `arc_client_read_audio`, decoded with Opus into a ring buffer per session. The playout delay starts at 20 ms, grows by 10 ms per underrun up to 80 ms and shrinks again after 30 s without one. Tested with arc-probe against the Windows host
- [x] Choice of the host sound endpoint through `AudioSettings.endpoint_id`, with the host's list in `on_host_audio_endpoints`
- [x] Surround sound, design document 13. `ClientConfig.speakers` sets the hello's `audio_channels` and the frames of `arc_client_read_audio`, which now takes the channel count. AudioFormat from the host switches the multistream decoder, and the receiver puts the host's Vorbis order on the client's speakers. The Mac client reads the speaker setup of its output device and plays 5.1 and 7.1 through the engine's mixer. Tested with an encoded 5.1 stream in arc-client and with the mixer's downmix on the Mac. arc-probe as a 5.1 and a 7.1 client got the Windows host's 6-channel layout without errors while the host was silent, so channel placement with sound and the Mac app on a surround device are untested
- [x] Microphone track. `set_microphone` and `arc_client_write_microphone` take mono 48 kHz input while the client owns input, encode 10 ms Opus packets with forward error correction, and send them on the two-way sound track. The host's cable arrives with the sound outputs, and a host without one turns the microphone off through `on_microphone_unavailable`. Tested with `arc-probe --microphone` against a host without a cable
- [ ] Test the microphone into a virtual audio cable on the host
- [x] Client screens in the hello, the host's virtual display offer in the signed-in state, and `request_virtual_display` for one matched or fixed virtual display. Tested only against a host without the virtual display driver, which refuses the request
- [ ] Test a virtual display with the driver installed, and display changes during a session
- [x] Video settings (bandwidth mode, quality preference, frame rate limit) sent after every sign-in and at once during a session, and statistics per display through `on_statistics`, with the host's encoder figures and what reached the client. Tested with a fixed 4 Mbit/s and a 30 fps limit
- [x] An end reason in the closed state for every session end, with both fingerprints when the host key changed. Tested with a wrong pin, a closed port, a busy host, and a disconnect
- [x] `set_video_paused` for hidden windows, repeated after a reconnect. Tested with arc-probe, the host encoded no frames during the pause and resumed with a keyframe
- [x] A lost ICE path or a closed transport reconnects with the resume token like a dropped signaling connection
- [x] Observe mode with `set_observing`, `start_observing`, and `on_input_ownership`. Input stays on the client while it does not own input. Tested with arc-probe
- [x] `SessionEnd::HostRestarted` when a resumed session finds a new host instance ID. Tested by killing the host process during a session
- [x] `remove_my_access` with `SessionEnd::AccessRemoved`. Tested with arc-probe, and the pairing was restored from a backup afterwards
- [x] Round trip, loss, and the media route in `StreamStatistics`. The round trip is in microseconds, so LAN values below 1 ms show
- [x] `request_host_log` with `on_host_log`, one call per host log file. Tested with arc-probe
- [x] The host's Wake-on-LAN addresses in `SessionState::SignedIn` and `NearbyHostInfo`
- [x] `send_text` with one text record per Unicode scalar, and `send_relative_motion` with running totals and a new capture epoch after each absolute move
- [x] `on_capture_hint` with the host's capture hints. Tested with arc-probe
- [x] Sync delay from 0 to 500 ms and a low-latency mode with a 10 to 40 ms jitter buffer in `AudioSettings`, and a 1 s ring buffer
- [x] `CodecPreference` in `ClientConfig` in place of the HEVC flag
- [x] AV1, design document 02. `CodecPreference` offers Automatic, H.264, HEVC, and AV1, Automatic offers AV1 when `ClientConfig.decoders` lists it, and the video sink gets AV1 temporal units as codec 3. The Mac client builds the `av1C` record from the sequence header and decodes with VideoToolbox, tested with a 1512x944 stream from an AV1 encoder on the Mac and with a Windows host encoding on an RTX 4090, where VideoToolbox decoded every frame of a recorded stream in hardware and the Mac client showed the session. arc-probe has `--codec` in place of `--h264-only` and writes temporal delimiters into recorded AV1 streams
- [x] Color formats, design document 02. `ClientConfig.color_format` and `ClientConfig.decoders` order the hello's decoders with the chosen format first and 4:2:0 8-bit after it. The Mac client probes VideoToolbox for hardware HEVC decoding of 4:4:4 8-bit, 4:2:0 10-bit, and 4:4:4 10-bit and offers a Color setting per computer and in the Session menu. 10-bit streams decode to 10 bits per component into a 10-bit Metal layer, checked with a Main 10 gradient from the Mac's own encoder. arc-probe has `--color-format`. Untested against a host until it encodes 4:4:4 or 10-bit
- [x] Color passthrough, design document 02. A per-computer setting in the Video section and the Session menu leaves the Metal layer without a color space, so the Mac's screen shows the host's pixel values unconverted. It applies at once to every display of the session
- [x] HDR presentation in the Mac client, design document 02. Frames that VideoToolbox tags with the PQ or HLG transfer function turn on extended dynamic range for the Metal layer with the BT.2100 PQ or HLG color space, and other frames return to Rec. 709. Decoding a PQ Main 10 frame from the Mac's own encoder gave 10-bit output tagged BT.2100 PQ. Untested on screen until a host sends HDR, and the hello does not yet tell the host whether the Mac's screens show HDR
- [x] Shared sessions, design document 18. `on_participants` delivers the host's `Participants` list with the client's own entry marked, and `on_participant_pointer` the pointers the host relays on the `presence` channel. While the list names other clients, pointer moves of a client without input go out as `PresencePointer` at most every 33 ms, and `pointer_left` hides the pointer. The Mac client lists the people in a toolbar item and a Session submenu with Take Control, shows join, leave, and control notices, draws the others' pointers with their names, and without input draws the host cursor over the video with the name of the person who has control. arc-probe prints the list and the pointers, and `--observe --move-pointer` sends presence. Untested until the host serves several clients
- [x] `request_host_displays` for up to four host monitors, each on its own track, requested again after a reconnect
- [x] `wake_host`, which the Mac client offers when a saved computer does not answer and from the computer list
- [x] `start_logging` reads the level from `DESKTOPARC_LOG`, because a `RUST_LOG` in the login session's environment is meant for other tools and silenced the core's info messages
- [ ] ICE restart when the network changes during a session, so a reconnect is needed only when the host is unreachable
- [x] File transfer with the `arc-files` crate on a thread of its own. `send_files`, `cancel_file_transfer`, `set_file_options`, and `on_file_transfer`, with per-computer directions and a receive folder in `FileOptions`. Transfers run only while the client owns input, and losing input or the connection ends them. Tested in `arc-files` between two instances, untested against a host until the host implements the files channel
- [ ] Test file transfer against the Windows host in both directions, with arc-probe `--send` and `--receive-folder`. Client to host was tested from the Windows side with a 30 MiB file, an empty file, and a subfolder, and host to client with the host's Send to entry. The Mac client's Send Files window is untested
- [x] Files on the clipboard, design document 16. Copied files reach `clipboard_changed`, `provide_clipboard`, and `send_clipboard` as paths, and the transfer thread lists them as the format `application/x-desktoparc-file-list` unless a newer clipboard change overtook the listing. The host's lists arrive decoded through `on_clipboard_files`, `request_host_files` fetches entries into a folder, and `on_host_files_unavailable` reports requests that bring nothing. arc-probe has `--copy` and `--paste-files`. Tested against the Windows host from the Mac client in both directions with a folder holding a large file, an empty file, and a subfolder, pasted in File Explorer and read from the Mac pasteboard, with matching hashes. A paste on the Mac that waits for files beyond the size limit is untested
- [x] `on_session_end_warning` with the host's idle timeout and time limit warnings and their withdrawal, `SessionEnd::IdleTimeout` and `TimeLimit`, and `SignInFailure::ComputerInUse`. The Mac client counts down in a banner. Untested against a host with the limits turned on
- [x] Pen input, design document 17. `send_pen` with a `PenSample` and `send_pen_leave` on the `pen` channel, and `pen_input` from the host's hello in the signed-in state. The Mac client turns tablet events into pen samples and has a per-computer Send Pen as Mouse setting. Untested without a tablet and a host that injects pens
- [x] Game controllers, design document 11. `gamepad_connected`, `gamepad_disconnected`, and `send_gamepad` with `GamepadInfo` and `GamepadInput`, passed to hosts whose signed-in state sets `gamepad_input` while the session owns input, with the latest states repeated every 100 ms on the unordered `gamepad` channel. `on_gamepad_status` reports the host's answer and `on_gamepad_feedback` its rumble and light, with motors stopped after 250 ms without feedback. The Mac client reads controllers through the GameController framework, plays rumble through Core Haptics, and has a per-computer Send Game Controllers setting. arc-probe has `--gamepad`. Untested without a controller on the Mac and a host that creates virtual controllers
- [x] Ask to Share Screen, design document 06. `sign_in_attended` sends the requester's name and whether control is wanted, the session waits in `SessionState::AwaitingApproval`, and a refusal ends with `SignInFailure::Declined` or `NoOnePresent`. The Mac sign-in sheet offers the request with a View only choice when the host lists the method, and arc-probe has `--ask` and `--ask-view-only`. Tested from the Mac sheet against a Windows host that declined the request, and the sheet showed the refusal. Approval and the timeout are untested from the Mac
