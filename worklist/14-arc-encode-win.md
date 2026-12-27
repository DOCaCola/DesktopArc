# 14 Windows encoders

Media Foundation and optional OpenH264 provide encoder paths. Direct hardware support for HEVC 4:4:4 is required.

See [native/encode/encoder.hpp](../native/encode/encoder.hpp).

## Work and verification

- [ ] Implement direct NVIDIA and Intel encoding on the capture adapter with surface conversion, bitrate updates and keyframe requests. Verify negotiated format and depth.
- [ ] Measure input and picture delay, frame sizes, sharpness and recovery at native resolution, including motion after idle periods.
- [ ] Evaluate direct 4:2:0 paths, AMD support, reference invalidation and long-term references separately.
