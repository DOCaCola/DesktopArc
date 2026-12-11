# 06 arc-audio

Opus encoding and decoding with 10 ms frames. Design reference is [13 Audio and stream settings](../design/13-audio-and-stream-settings.md).

## Tasks

- [x] Encoder for 48 kHz stereo with 10 ms frames, a configurable bitrate, and buffering of partial frames
- [x] Decoder for the clients and the Phase 2 microphone path
- [x] Conversion helpers between interleaved sample formats

## Notes

- The `opus` crate is 0.4, which builds on `opusic-sys`.

## Later

- [x] Microphone with in-band forward error correction, mono speech at 32 kbps with 10% expected loss
- [x] Multichannel sound. `SurroundEncoder` encodes 2 to 8 channels in Vorbis order with libopus's surround encoder and reports its `MultistreamLayout`, and `MultistreamDecoder` decodes any layout, including plain stereo. Tested with 5.1 and 7.1 round trips
- [x] `host_sound_kbps` with the host sound bitrates of design document 13 for stereo, 5.1, and 7.1
- [x] Packet loss concealment of one 10 ms frame. Opus conceals as much as the output buffer holds, so the decoders asked for 120 ms per lost packet before
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [x] Test the decoder with host sound through arc-client and arc-probe
