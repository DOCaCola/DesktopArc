# 13 arc-capture-dxgi

Desktop Duplication, desktop tracking, and cursor shapes. Design references are [04](../design/04-architecture.md) and [11](../design/11-keyboard-cursor-and-game-mode.md).

## Tasks

- [x] D3D11 device on the adapter that owns an output, found by its GDI device name
- [x] `DuplicateOutput1` with a pool of textures, frame release right after the copy, and change detection from dirty and move rectangles
- [x] Access lost and desktop switches with re-attachment to the input desktop
- [x] Pointer position and shape updates
- [x] Conversion of color, masked color, and monochrome shapes to ARGB with an inversion mask, and a 64-bit hash
- [x] Input desktop name, to pause the clipboard on the secure desktop
- [x] FP16 duplication of an output in HDR mode for 10-bit streams, BGRA otherwise

## Later

- [ ] Test HDR capture on a display with Windows HDR turned on
- [ ] Spike S2 measurements
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
