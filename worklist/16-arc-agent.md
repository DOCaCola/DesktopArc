# 16 arc-agent

The session agent in the console session. Design references are [03](../design/03-virtual-display-driver.md), [04](../design/04-architecture.md), [11](../design/11-keyboard-cursor-and-game-mode.md), [12](../design/12-clipboard.md), and [13](../design/13-audio-and-stream-settings.md).

## Tasks

- [x] Startup with the pipe and ring names from the service, and a ready event with the monitor list
- [x] Display topology for host displays and virtual displays only, and restore on request
- [x] A display change that the agent's window notices reports the monitors with the app in the foreground while `SHQueryUserNotificationState` reports a Direct3D app in exclusive full screen, by its file description or its file name without the extension. The busy state named the foreground app for a mode that a console tool set, so it doesn't count. Tested on a Windows host with a tool that sets a mode with `CDS_FULLSCREEN`, where the name stays empty. Untested with a game
- [x] Mode change of the running virtual displays for window resizes. The stream threads open their displays again at the new size after Desktop Duplication loses access, and the injector gets the new display rectangles. Windows refusing the modes answers with the unchanged monitors. Untested
- [x] Capture and encode loop per streamed display with frame admission, the frame rate limit, keyframe requests, and bitrate changes
- [x] One refinement frame 250 ms after the screen stops changing, and keyframes for requests on an unchanged screen
- [x] Re-attachment to the input desktop on access loss
- [x] Cursor shapes with their pixels on every change, which the host sends each client once by hash, design document 11, and positions with the last applied pointer sequence
- [x] Input injection on the input desktop
- [x] WASAPI loopback on the default or a chosen endpoint, following default device changes, Opus into the ring
- [x] Surround sound, design document 13. Loopback in 7.1, 5.1 with the rear or the side pair, or stereo, the most both the mix's channel mask and the client's `max_channels` have, reordered to Vorbis order and encoded with `SurroundEncoder` at `host_sound_kbps`. The layout goes into the ring as an AudioFormat record ahead of its first packet, and stays pending while the ring is full. Tested with arc-probe `--speakers 5.1` and `7.1` on a 5.1 endpoint with the side pair, which gave 6 channels with the stereo content in front left and front right, and with stereo. Center, LFE, and the surround pair are untested with real content, since playing a test signal into this endpoint would be audible at the host
- [x] List of the active render endpoints with friendly names and the default, checked every 2 s and reported on change
- [x] Clipboard listener, delayed rendering, sensitive markers, pause on the secure desktop
- [x] Capture hints for automatic game mode from the confined and hidden cursor
- [x] Lock key reports
- [x] Local restore shortcut through a low-level keyboard hook that ignores injected keys
- [x] Clipboard images, HTML, and RTF, written ahead of their Phase 2 slot
- [x] Log of the app that asks for delayed clipboard data
- [x] Host copies of files offered with the helper's file list and the files' names as text, while the clipboard sequence number still matches the copy
- [x] The client's file list passed to the host for the helper's virtual files, asked from the client when its offer named the format only

## Notes

- Apps that watch the clipboard read delayed formats as soon as the agent places them. On the test host the Virtual Desktop streamer did, so an on-demand offer from a Mac was read at the sign-in instead of at the paste. The history and cloud markers only affect Windows clipboard history and cloud clipboard and would not have stopped it. `ExcludeClipboardContentFromMonitorProcessing` asks such apps to skip the content, but it would also hide ordinary copies from clipboard managers the user relies on, so the agent does not set it for on-demand offers.
- The agent runs as SYSTEM and sees only the OLE data object of a File Explorer copy (`DataObject`), while processes of the signed-in user see `CF_HDROP` and the shell formats too. So the helper reads copied files.

## Later

- [x] Frame rate limit pacing on a fixed grid of due times, so late frames do not add up. A 30 fps limit gave 26.8 to 27.0 fps before and gives 29.5 to 30.9 fps now, 60 fps gives 58.8 to 60.7 fps, measured with arc-probe

- [x] Microphone playback into a virtual audio cable, with at most 60 ms buffered, and VB-CABLE found by its device interface name. Not tested, because this PC has no VB-CABLE and no client sends a microphone yet
- [ ] Several displays at once, Phase 2
- [ ] Full-screen window signal and per-app capture lists for game mode, Phase 2
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
