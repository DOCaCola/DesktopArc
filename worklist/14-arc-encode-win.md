# 14 Windows encoders

Media Foundation provides hardware encoders for 4:2:0, with optional OpenH264 for H.264. NVENC and Intel VPL provide HEVC 4:4:4.

See [native/encode/encoder.hpp](../native/encode/encoder.hpp) and [native/encode/encoders.cpp](../native/encode/encoders.cpp).

## Work and verification

- [ ] Verify each encoder on real GPUs, including the negotiated format and depth, bitrate updates and keyframe requests.
- [ ] Measure input and picture delay, frame sizes, sharpness and recovery at native resolution, including motion after idle periods.
- [ ] Evaluate direct 4:2:0 paths, AMD support, reference invalidation and long-term references separately.
