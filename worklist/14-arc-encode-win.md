# 14 arc-encode-win

Video encoders on Windows hosts. Design references are [02](../design/02-streaming-options.md) and [04](../design/04-architecture.md).

## Tasks

- [x] Encoder interface with bitrate changes, forced keyframes, and encoded frames in Annex B
- [x] GPU color conversion from BGRA to NV12 with the D3D11 video processor
- [x] Media Foundation hardware encoder for H.264 and HEVC with low-latency settings, one frame in flight, no B-frames, and a long GOP
- [x] OpenH264 fallback that loads Cisco's binary, with CPU conversion to I420
- [x] Encoder probe per adapter in the design's order of preference, and handover to the next encoder on failure
- [x] Coded size rounded to even dimensions, with the color conversion and OpenH264 cropping odd-sized displays
- [x] Refinement frames, encoded at 16 times the stream's bitrate for one frame
- [x] AV1 through the Media Foundation hardware encoder, Main profile 4:2:0 8-bit, probed ahead of HEVC and H.264
- [x] HEVC and AV1 Main 10 from P010 input, for encoders that list P010 in the probe, in BT.709 or with PQ and BT.2020 for HDR capture
- [x] HEVC 4:4:4 8-bit through NVENC with bindings generated from `nvEncodeAPI.h` of Video Codec SDK 12.1. The driver's nvEncodeAPI64.dll loads at first use, the compute shader of the 10-bit encoder writes 8-bit studio range planes in BT.709 into an R8 texture three times the frame's height, and NVENC codes the Range Extensions profile with constant bitrate, one frame of buffer, the ultra low latency tuning, preset P3, and parameter sets on every IDR frame. The session runs on a CUDA context on the capture adapter from the driver's nvcuda.dll, which copies the planes into a pitched device buffer that NVENC reads as planar 4:4:4, because NVENC's Direct3D 11 input refused to register the R8 and R16 plane textures with status 12 on the test host. The probe offers it on NVIDIA adapters where CUDA starts and NVENC reports 4:4:4. The video processor of the NVIDIA driver 621.47 on an RTX 4090 refuses AYUV output, which the first version used. Tested on an RTX 4090 with arc-probe at 1512×944. The stream is Range Extensions yuv444p, every frame decodes with correct colors, and encoding takes about 3.4 to 3.8 ms per frame, against 2.2 ms for 4:2:0 through the Media Foundation encoder
- [x] HEVC 4:4:4 10-bit through NVENC. A compute shader, compiled at encoder start with the system's d3dcompiler_47.dll, writes Y, U, and V in studio range into an R16 texture three times the frame's height, which CUDA copies into the device buffer that NVENC reads as planar 4:4:4 10-bit. BGRA frames convert in BT.709 and frames from a display in HDR mode to PQ with BT.2020 primaries, with the matching VUI. The probe offers it on NVIDIA adapters whose NVENC reports 4:4:4 and 10-bit encoding. The shader passes glslang's HLSL front end on the Mac. Tested on an RTX 4090 with arc-probe at 1512×944 for BGRA frames. The stream is Range Extensions yuv444p10le, all 457 frames decode with correct colors at about 66 fps, and encoding takes about 2.6 to 2.7 ms per frame. Frames from a display in HDR mode are untested
- [x] HEVC 4:4:4 in 8 and 10 bits through Intel VPL, with bindings generated from the headers of VPL API 2.17, whose 231 layout tests pass for the Windows target. The encoder reads the runtime's folder from `DriverStorePathForVPL` in the adapter's registry key through `D3DKMTQueryAdapterInfo` and loads the driver's libmfx64-gen.dll from there, which covers GPUs from the 11th generation Core processors on. Drivers of older GPUs ship only the Media SDK runtime, which the encoder does not load. The session runs on the capture device, which the encoder makes multithread protected, and the low power encoder codes the Range Extensions profile with constant bitrate without HRD conformance, one frame of buffer, no B-frames, and an IDR frame for every I-frame. The video processor converts to AYUV for 8-bit, and the compute shader writes Y410 through an R10G10B10A2 view for 10-bit, in BT.709 or PQ with BT.2020 and the matching VUI. Each frame is copied into a surface from the runtime's pool. The bitstream memory grows to the buffer size that the encoder reports after each start and bitrate change, because the runtime requires that much free space for every frame. The probe offers each bit depth that `MFXVideoENCODE_Query` accepts as 4:4:4 Range Extensions on Intel adapters whose GPU writes the input format. Bitrate changes go through `MFXVideoENCODE_Reset`. All four shader variants pass glslang's HLSL front end on the Mac. Untested on a Windows host, and no Intel GPU is available for a test

## Notes from the first end-to-end run

- The NVIDIA Media Foundation encoders reject the B-frame count with E_INVALIDARG, so the encoder sets the B-frame count and GOP size as optional properties and logs a refusal.
- Errors while opening a Media Foundation encoder name the step that failed.
- Streams from the NVIDIA H.264 and HEVC encoders decode with ffmpeg and with VideoToolbox on a Mac. They use Main profile, no B-frames, BT.709 limited range, and start with an IDR frame.
- Text looked soft on idle screens because the only frame of a quiet screen got the constant bitrate's budget. The NVIDIA encoders accept a quantizer per frame through `MFSampleExtension_VideoEncodeQP` and `CODECAPI_AVEncVideoEncodeQP`, and through a lower `CODECAPI_AVEncVideoMaxQP`, but ignore all three in constant bitrate mode. A raised bitrate for one frame works. At 2 Mbps on a 1512 × 944 desktop the refinement frame took about 55 KB with H.264 and 62 KB with HEVC, and the frames after it returned to their former size.
- The NVIDIA encoders ignored the GOP length and sent an IDR frame every second, because they fix it when the media types are set. All codec settings now come before the media types, and a 15 second stream at 118 frames per second had one IDR frame after the first.
- The NVIDIA AV1 Encoder MFT on an RTX 4090 puts a sequence header in front of every keyframe, as str0m needs. A 5 second stream to arc-probe with `--codec av1` arrived as 28 frames with 2 keyframes, and with the temporal delimiters put back it decoded completely with dav1d at 1512 × 944 in Main profile.
- The NVIDIA HEVC and AV1 Encoder MFTs list P010 input. Streams to arc-probe with `--color-format 420-10` from a 2560 × 1440 SDR display decoded with ffmpeg as HEVC Main 10 and AV1 Main in `yuv420p10le`, with BT.709 primaries, transfer, and matrix in the bitstream, which the encoders take from the media types. The HDR path with PQ and BT.2020 is untested, since no display here runs in HDR mode.
- The macOS client decoded the HEVC Main 10 stream with VideoToolbox as 10-bit hvc1 at 2560 × 1440 in BT.709 limited range, into 10-bit pixel buffers without decode errors, with correct colors and sharp text. A banding comparison needs HDR capture, because SDR capture delivers 8-bit BGRA.

## Later

- [ ] Direct NVENC for the 4:2:0 formats, which the design prefers over the Media Foundation path for NVIDIA GPUs. NVENC serves HEVC 4:4:4 in 8 and 10 bits so far
- [ ] AMF, and Intel VPL for the 4:2:0 formats, Phase 2. AMD's encoders code 4:2:0 only, which the Media Foundation path serves until then
- [ ] Reference invalidation and long-term references for loss recovery
- [ ] Spike S2 measurements
- [x] Build with Rust 1.100.1, clippy and rustfmt clean
- [ ] Test
