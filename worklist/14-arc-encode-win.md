# 14 arc-encode-win

Video encoders on Windows hosts. Design references are [02](../design/02-streaming-options.md) and [04](../design/04-architecture.md).

## Tasks

- [x] Encoder interface with bitrate changes, forced keyframes, and encoded frames in Annex B
- [x] GPU color conversion from BGRA to NV12 with the D3D11 video processor
- [x] Media Foundation hardware encoder for H.264 and HEVC with low-latency settings, one frame in flight, no B-frames, and a long GOP
- [x] OpenH264 fallback that loads Cisco's binary, with CPU conversion to I420
- [x] Encoder probe per adapter in the design's order of preference, and handover to the next encoder on failure

## Later

- [ ] Direct NVENC through the Video Codec SDK headers, which the design prefers over the Media Foundation path for NVIDIA GPUs
- [ ] AMF and Intel VPL, Phase 2
- [ ] Reference invalidation and long-term references for loss recovery
- [ ] Refinement frame at a low quantizer for idle screens
- [ ] Spike S2 measurements
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
