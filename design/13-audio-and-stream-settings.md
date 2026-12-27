# 13 Audio and stream settings

This document covers sound from the host, the microphone from the client, the choice of audio devices on both sides, and the settings that shape the video stream, bandwidth and frame rate.

## Audio overview

| Direction | Source | Target | Phase |
| --- | --- | --- | --- |
| Host sound to client | A render endpoint on Windows hosts, system or app audio on Mac hosts | The client's chosen output device | 1 on Windows hosts, 3 on Mac hosts |
| Client microphone to host | The client's chosen input device | A virtual microphone on the host | 2 on Windows hosts with a virtual audio cable, 4 on Mac hosts |

Both directions use Opus over WebRTC audio tracks with 10 ms frames ([05](05-connectivity-and-protocol.md)).

## Host sound

### Windows hosts

- The agent captures a render endpoint with WASAPI loopback at 48 kHz. The host settings and the session menu offer Default device, which follows changes of the Windows default, or one specific endpoint by its ID.
- The host sends the active render endpoints with their names and the current default after sign-in and whenever the list changes. The agent checks the list every 2 seconds.
- When a chosen endpoint disappears, the session menu shows it as unavailable and sound stops until it returns or the user picks another endpoint.
- Capturing a single app, or everything except one app, uses process loopback, which Microsoft documents for Windows 10 build 20348 and later. It follows in Phase 4 ([AUDIOCLIENT_ACTIVATION_TYPE](https://learn.microsoft.com/en-us/windows/win32/api/audioclientactivationparams/ne-audioclientactivationparams-audioclient_activation_type)).
- Opus encodes stereo at 128 kbps by default and 256 kbps in the high setting. Surround sound is described below.
- A host without any render endpoint has nothing to capture. A virtual audio cable from the microphone section below also provides a render endpoint, which answers open question 5 in the [README](README.md) for users who install one.

### Mac hosts

- ScreenCaptureKit captures the audio of all apps by default ([08](08-macos-host.md)).
- Core Audio process taps, available since macOS 14.2, capture chosen apps or the audio headed to one output device. Choosing an output device or an app on a Mac host uses them. ([Capturing system audio with Core Audio taps](https://developer.apple.com/documentation/coreaudio/capturing-system-audio-with-core-audio-taps))

### Sound at the host during a session

The setting Play sound on offers This computer, the remote computer, or both, per computer.

- Mac hosts silence local output with the mute behavior of a process tap, which mutes the tapped audio on the device while the tap still receives it. Spike S14 confirms the behavior.
- Windows has no documented way to silence an endpoint for local listeners and keep the loopback stream. Spike S14 tests muting the endpoint with `IAudioEndpointVolume` and checks whether loopback capture still carries sound. Where it does not, the host keeps local sound on and the setting says so.

## Client playback

- The client plays host sound on System default, which follows the operating system's default output, or on one chosen device. The Mac client selects it on its output audio unit with `kAudioOutputUnitProperty_CurrentDevice`, and the Windows client opens the chosen WASAPI endpoint.
- The session menu has volume and mute, and the client remembers both per computer.
- A jitter buffer starts at 20 ms and grows with measured jitter up to 80 ms. A low-latency setting for networks with little jitter keeps it between 10 and 40 ms. Sound plays as soon as it arrives and never waits for video frames.
- A sync delay from 0 to 500 ms, set per computer, holds sound back when the picture reaches the screen later than the sound.

## Surround sound

Host sound can carry 5.1 or 7.1 channels as Opus multistream packets on the same track and payload type as stereo.

- The client's hello carries `audio_channels`, the most channels it plays, 2, 6, or 8. The macOS client takes them from the speakers set up for its output device in Audio MIDI Setup, which macOS reports as the device's preferred channel layout. Channels without a speaker position do not count, so a device with 8 unlabeled outputs plays stereo. The chosen output device counts while it is connected, else the system's default output.
- The host sends as many channels as both its captured endpoint and the client have, rounded down to 2, 6, or 8 by the endpoint's channel mask, and downmixes on the host when the endpoint has more. It reorders WASAPI's channel order to the Vorbis order of Opus mapping family 1, which puts front left, center, and front right first, then the side pair for 7.1, the rear pair, and LFE last, and encodes with libopus's surround encoder at 320 kbps for 5.1 and 448 kbps for 7.1, or 448 and 576 kbps in the high setting.
- The control message AudioFormat carries the stream count, the coupled stream count, and the channel mapping, and the host sends it before the first packet in a new layout. Packets before the first AudioFormat are plain stereo, which a multistream decoder with one coupled stream reads, so hosts without surround sound need no change.
- On a Windows host the agent asks WASAPI's loopback for 7.1, 5.1 with the rear pair, 5.1 with the side pair, or stereo, the most that both the mix's channel mask and the client have, and WASAPI's channel matrix does the downmix. It encodes every layout with the surround encoder, whose stereo packets are plain Opus packets. It writes the layout into the frame ring ahead of the first packet in it, and the service hands it to the transport as AudioFormat in the same queue as the sound packets, so the message leaves before them. Capture starts at sign-in, before the session's media is set up, so the service keeps the last layout and sends it when the media starts. A client whose hello has no `audio_channels` gets stereo and no AudioFormat. The video's share of the session rate leaves room for the bitrate of the client's channel count.
- The client decodes into the order front left, front right, center, LFE, rear left, rear right, side left, side right, as far as its layout goes, and the rear pair of 5.1 sound plays on the side pair of 7.1 speakers. The Mac client gives the engine this layout as a WAVE channel layout, and the engine's mixer maps it to the output device, downmixing to stereo when the user switches to a stereo device during the session.
- A lost packet is concealed as one 10 ms frame.

## Microphone

### On the clients

- The microphone is off by default and turns on per computer or from the session menu, with a mute shortcut while it runs.
- The client records from System default or from one chosen input device, in mono at 48 kHz, and encodes Opus at 32 to 64 kbps with in-band forward error correction.
- Echo cancellation keeps host sound from the client's speakers out of the microphone stream. The Mac client records through the voice processing I/O unit, which cancels the client's own playback, and the Windows client uses Windows acoustic echo cancellation with the playback endpoint as its reference, which spike S14 checks. Users with headsets can turn echo cancellation off.
- The Mac client asks for the Microphone permission the first time the user turns the microphone on. On Windows, the microphone privacy setting has to allow desktop apps, and the client says so when it does not.
- Only the client that owns input sends microphone audio, and support links start without it ([06](06-security.md)).

### Protocol

- The host's sound track is two-way. The host offers it as send and receive, and the client sends its microphone on the same track as mono Opus in 10 ms packets. A client with the microphone off sends nothing on it.
- The host's list of sound outputs carries the microphone cable it found, with the ID and name of its render side and the name of its capture side. Clients show the capture side's name, because apps on the host record from it. A host without a cable sends no cable, and clients keep the microphone setting disabled.
- The client turns the microphone on and off with a control message. The host refuses it with an error when it has no cable, when the client is view-only, or when the client does not own input. On success the host has the agent open the cable's render side.
- The host passes each microphone packet to the agent, which decodes it and plays it into the cable with a buffer of at most 60 ms. When packets arrive faster than the cable plays them, the agent drops packets to keep that limit.
- The microphone stops when the client turns it off, gives up input, switches to view-only, or the session ends.
- The host settings can name a render endpoint by its ID in place of the cable found by name, for cables that the host does not recognize. The host then reports that endpoint as the cable, with the capture side that shares its device interface when there is one.

### Windows hosts

Apps on the host can only record from a capture endpoint, and creating one needs a signed audio driver ([01](01-scope-and-requirements.md)). A virtual audio cable provides one. Whatever plays into the cable's render side comes out of its capture side, so the agent plays the client's microphone into the render side and apps on the host record from the capture side.

| Cable | Endpoints | Signing and license |
| --- | --- | --- |
| VB-CABLE from VB-Audio | CABLE Input as render endpoint, CABLE Output as capture endpoint | Installs as a signed driver on Windows 10 and 11, including ARM64 in the November 2026 package. Donationware with licenses sold separately ([VB-CABLE](https://vb-audio.com/Cable/)) |
| Virtual Audio Driver from the VirtualDrivers project | A virtual speaker and a virtual microphone | MIT-licensed, from the same project as VDD. Its README marks it as beta and asks for test signing, so DesktopArc waits for a signed release ([Virtual Audio Driver](https://github.com/VirtualDrivers/Virtual-Audio-Driver)) |
| Other cables the user already has | One render and one capture endpoint | Chosen by hand in the host settings |

- The host settings list render and capture endpoints in pairs and recognize known cables by name, so a VB-CABLE installation pairs itself. The agent pairs the two sides of a cable by the name of the device interface they share, such as VB-Audio Virtual Cable.
- The agent plays the decoded microphone into the render side with a small WASAPI buffer.
- Users choose the cable's capture side as the microphone in their apps. Making it the Windows default recording device for the session needs the undocumented `IPolicyConfig` interface, which spike S14 evaluates.
- The agent leaves the cable's render endpoint out of sound capture, so the client never hears its own voice.
- Bundling VB-CABLE with the installer needs VB-Audio's agreement (open question 18 in the [README](README.md)).

### Mac hosts

Mac hosts install a Core Audio HAL plug-in that appears as the DesktopArc Microphone input device, as planned in [01](01-scope-and-requirements.md). The agent feeds it through shared memory, and apps on the host choose it as their microphone. It arrives in Phase 4.

## Bandwidth

| Mode | Behavior |
| --- | --- |
| Automatic | Default. The bandwidth estimator works from transport-wide congestion control feedback, and the encoders target 90 % of its estimate, between 0.3 and 50 Mbps. The [screen estimator](../native/core/screen.cpp) uses the delivery history of the session. It keeps its estimate while the screen is idle or nearly idle, ignores delay noise from a nearly idle sender, and reports every new estimate without averaging, so the encoders follow a drop at once. The pacer sends at a multiple of the estimate with bursts sized by the estimator's state. Loss before the queue delay reaches 100 ms marks a short router queue, and the pacer's bursts shrink with each such loss. When the sender was using its estimate, or had just resumed after idle, the rate that got through counts as the capacity. The estimate then stays below it, and the pacer sends at least that rate. A sender far below its estimate delivers only what the screen needs, so its loss lowers the estimate by the loss rate without that cap. Both return to normal once busy feedback with low delay shows that more gets through, and moderate random loss pauses that recovery without resetting it |
| Automatic with a limit | As Automatic, never above a limit the user sets, for metered or shared connections |
| Fixed | The encoders hold a rate the user sets between 1 and 150 Mbps. When the estimator reports congestion for more than 2 s, the statistics overlay shows a warning |

- The setting applies per computer and changes from the session menu without renegotiation, because it only sets the encoder rate.
- Each display gets a share of the rate by its pixel count and recent activity, so an idle display costs little.
- The client recognizes metered networks, through `NWPath.isExpensive` and `isConstrained` on the Mac and the connection cost on Windows, and applies an optional separate limit on them.
- The statistics overlay shows the estimate, the target, and the actual rate ([04](04-architecture.md)).

### Quality preference

When bandwidth runs short, the encoder lowers image quality, frame rate, or both, as the preference sets.

| Preference | Behavior |
| --- | --- |
| Balanced | Default. Lowers quality first, then frame rate down to 30 fps |
| Smoothness | Keeps the frame rate and lowers quality. Game mode uses it ([11](11-keyboard-cursor-and-game-mode.md)) |
| Sharpness | Keeps quality and lowers the frame rate first, down to 15 fps, for text and design work |

- The Windows host turns the preference into a frame rate in its capture pacing. Balanced lowers the frame rate once a frame at the full rate would get fewer than 0.04 bits per pixel, and Sharpness below 0.1 bits per pixel. Both values are first guesses that spike S3 tunes.
- The encoder keeps the frame rate it opened with, and its rate control gives each frame the bitrate divided by that rate. The host raises the encoder's bitrate by the ratio of the opened rate to the paced rate, so each paced frame gets its share of the target. A change of the preference during a session takes effect at once, without restarting the encoder.

## Frame rate limit

- The setting Frame rate offers Match display, the refresh rate of the client screen and the default, or a limit of 30, 60, 90, 120, 144, or 240 fps up to that refresh rate. Rates above 144 fps follow in Phase 4 ([01](01-scope-and-requirements.md)).
- The host enforces the limit in capture pacing. It admits a frame only after the interval of the limit has passed since the last one. When the limit holds back a change, the agent captures again at the next allowed moment, so the last change on screen always arrives, even when the screen goes idle right after it.
- A session that starts with a limit adds the limit's refresh rate to its virtual display mode catalog, and matched virtual displays run at that rate, which also lowers the host's GPU load. A change during a session applies to pacing at once. The agent also switches the virtual display to the new rate with `SetDisplayConfig` when the catalog has it, and otherwise at the next session, because new modes need an adapter reinitialization ([03](03-virtual-display-driver.md)).
- An optional battery limit applies a lower frame rate while the client runs on battery, read from IOKit power sources on the Mac and `GetSystemPowerStatus` on Windows.
- When a session window is minimized, or fully covered as macOS reports through `NSWindow.occlusionState`, the client asks the host to pause that display's video. The host sends a keyframe when the window returns.
- While a client has every display paused, only audio reaches it. The bandwidth estimator counts that as an idle sender and keeps its estimate, so the stream comes back at the rate it had before the pause. A link that got worse during the pause shows as rising delay or loss and lowers the estimate again.

## Spikes

Spike S14 covers audio devices before Phase 2. It checks loopback capture of a muted Windows endpoint, VB-CABLE pairing and latency, Windows echo cancellation on the client, `IPolicyConfig`, and the mute behavior of Core Audio process taps. Spike S3 picks the bandwidth estimator with the WebRTC library. [07 Roadmap and spikes](07-roadmap-and-spikes.md) lists the spikes.
