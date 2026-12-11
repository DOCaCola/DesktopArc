# 14 arc-encode-win

Video encoders on Windows hosts. Design references are [02](../design/02-streaming-options.md) and [04](../design/04-architecture.md).

## Tasks

- [x] Encoder interface with bitrate changes, forced keyframes, and encoded frames in Annex B
- [x] GPU color conversion from BGRA to NV12 with the D3D11 video processor
- [x] Media Foundation hardware encoder for H.264 and HEVC with low-latency settings, one frame in flight, no B-frames, and a long GOP
- [x] OpenH264 fallback that loads Cisco's binary, with CPU conversion to I420
- [x] Encoder probe per adapter in the design's order of preference, and handover to the next encoder on failure
- [x] Coded size rounded to even dimensions, with the color conversion and OpenH264 cropping odd-sized displays

## Notes from the first end-to-end run

- The NVIDIA Media Foundation encoders reject the B-frame count with E_INVALIDARG, so the encoder sets the B-frame count and GOP size as optional properties and logs a refusal.
- Errors while opening a Media Foundation encoder name the step that failed.
- Streams from the NVIDIA H.264 and HEVC encoders decode with ffmpeg and with VideoToolbox on a Mac. They use Main profile, no B-frames, BT.709 limited range, and start with an IDR frame.
- Text looks soft on idle screens because the first frame of a quiet screen gets the constant bitrate's budget, which the refinement frame below addresses.

## Later

- [ ] Direct NVENC through the Video Codec SDK headers, which the design prefers over the Media Foundation path for NVIDIA GPUs
- [ ] AMF and Intel VPL, Phase 2
- [ ] Reference invalidation and long-term references for loss recovery
- [ ] Refinement frame at a low quantizer for idle screens
- [ ] Spike S2 measurements
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
