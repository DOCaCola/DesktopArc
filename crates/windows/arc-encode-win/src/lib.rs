// SPDX-License-Identifier: MPL-2.0

//! Video encoders on Windows hosts, design documents 02 and 04.
//!
//! The design's order of preference is NVENC, AMF, Intel VPL, a hardware
//! encoder through Media Foundation, and OpenH264. This crate implements the
//! last two. Hardware Media Foundation encoders run on the capture device,
//! so frames stay in GPU memory from capture to bitstream. All encoders
//! produce Annex B access units.

mod convert;
mod media_foundation;
mod software;

use std::path::{Path, PathBuf};

use arc_proto::v1::{Codec, CodecCapability};
use windows::Win32::Foundation::LUID;
use windows::Win32::Graphics::Direct3D11::{ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D};

pub use convert::YuvConverter;

#[derive(Debug, thiserror::Error)]
pub enum EncodeError {
    #[error("Windows call failed: {0}")]
    Windows(#[from] windows::core::Error),
    #[error("{step} failed: {source}")]
    Step { step: &'static str, source: windows::core::Error },
    #[error("OpenH264 failed: {0}")]
    OpenH264(String),
    #[error("no encoder named {0}")]
    Missing(String),
}

/// One encoded access unit.
#[derive(Debug)]
pub struct EncodedFrame {
    pub data: Vec<u8>,
    pub keyframe: bool,
    pub capture_us: u64,
    pub encode_start_us: u64,
    pub encode_end_us: u64,
}

/// Settings an encoder opens with.
#[derive(Clone, Debug)]
pub struct EncoderSettings {
    /// Size of the captured frames.
    pub width: u32,
    pub height: u32,
    pub frame_rate: u32,
    pub bitrate_kbps: u32,
    /// 8 codes NV12 and 10 codes P010, with Main 10 profiles.
    pub bit_depth: u32,
    /// The frames are FP16 scRGB from a display in HDR mode, which the
    /// encoder codes with PQ and BT.2020. Otherwise the frames are BGRA and
    /// the encoder codes BT.709.
    pub hdr: bool,
}

impl EncoderSettings {
    /// Size of the encoded video. 4:2:0 chroma covers blocks of 2x2 pixels,
    /// so a display with an odd width or height loses its last column or row.
    pub fn coded_size(&self) -> (u32, u32) {
        (self.width & !1, self.height & !1)
    }
}

/// How the encoder codes a frame.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FrameKind {
    /// Rate control picks the quantizer.
    Regular,
    /// A keyframe, for a new stream or after loss.
    Keyframe,
    /// The unchanged screen again at [`REFINEMENT_BITRATE_FACTOR`] times the
    /// bitrate, once the screen stopped changing, so text turns sharp, design document 04.
    Refinement,
}

/// Bitrate of a refinement frame relative to the stream's bitrate. Hardware
/// encoders in constant bitrate mode ignore a quantizer per frame, so a
/// refinement raises the bitrate for one frame, and its size follows the link's speed.
pub const REFINEMENT_BITRATE_FACTOR: u32 = 16;

pub trait VideoEncoder {
    fn name(&self) -> &str;

    fn codec(&self) -> Codec;

    /// Width and height of the encoded video, from [`EncoderSettings::coded_size`].
    fn size(&self) -> (u32, u32);

    /// Encodes a BGRA texture from the capture device. Returns every access
    /// unit that became ready, which is usually the one for this frame.
    fn encode(
        &mut self,
        frame: &ID3D11Texture2D,
        capture_us: u64,
        kind: FrameKind,
    ) -> Result<Vec<EncodedFrame>, EncodeError>;

    fn set_bitrate(&mut self, kbps: u32) -> Result<(), EncodeError>;
}

#[derive(Clone, Debug, PartialEq, Eq)]
enum Backend {
    MediaFoundation,
    OpenH264(PathBuf),
}

/// An encoder the probe found, in the order of preference.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Candidate {
    pub codec: Codec,
    /// 8 or 10, always with 4:2:0 chroma.
    pub bit_depth: u32,
    pub name: String,
    backend: Backend,
}

impl Candidate {
    pub fn capability(&self) -> CodecCapability {
        CodecCapability {
            codec: self.codec as i32,
            chroma: arc_proto::v1::ChromaFormat::ChromaFormat420 as i32,
            bit_depth: self.bit_depth,
            max_width: 0,
            max_height: 0,
            max_frame_rate: 0,
            name: self.name.clone(),
        }
    }
}

/// Starts Media Foundation for the process. The agent calls it once.
pub fn startup() -> Result<(), EncodeError> {
    media_foundation::startup()
}

/// Lists the encoders on an adapter: hardware AV1, HEVC, and H.264 encoders
/// through Media Foundation, then OpenH264 when Cisco's binary is installed.
/// AV1 and HEVC encoders that take P010 input also count as 10-bit encoders.
pub fn probe(adapter: LUID, openh264: Option<&Path>) -> Vec<Candidate> {
    let mut candidates = Vec::new();
    for (codec, bit_depth) in [(Codec::Av1, 8), (Codec::Av1, 10), (Codec::Hevc, 8), (Codec::Hevc, 10), (Codec::H264, 8)]
    {
        match media_foundation::hardware_encoders(adapter, codec, bit_depth) {
            Ok(names) => candidates.extend(names.into_iter().map(|name| Candidate {
                codec,
                bit_depth,
                name,
                backend: Backend::MediaFoundation,
            })),
            Err(error) => tracing::warn!(?codec, bit_depth, %error, "Media Foundation encoder probe failed"),
        }
    }
    if let Some(path) = openh264.filter(|path| path.exists()) {
        candidates.push(Candidate {
            codec: Codec::H264,
            bit_depth: 8,
            name: "OpenH264".into(),
            backend: Backend::OpenH264(path.to_path_buf()),
        });
    }
    candidates
}

/// Opens a probed encoder on the capture device.
pub fn open(
    candidate: &Candidate,
    adapter: LUID,
    device: &ID3D11Device,
    context: &ID3D11DeviceContext,
    settings: &EncoderSettings,
) -> Result<Box<dyn VideoEncoder>, EncodeError> {
    match &candidate.backend {
        Backend::MediaFoundation => Ok(Box::new(media_foundation::MediaFoundationEncoder::open(
            adapter,
            candidate.codec,
            &candidate.name,
            device,
            context,
            settings,
        )?)),
        Backend::OpenH264(path) => Ok(Box::new(software::OpenH264Encoder::open(path, device, context, settings)?)),
    }
}
