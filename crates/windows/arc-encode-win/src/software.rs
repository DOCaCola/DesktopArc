// SPDX-License-Identifier: MPL-2.0

//! OpenH264 as the last encoder, loaded from Cisco's binary so Cisco's patent
//! license covers it. Frames come back from the GPU through a staging texture
//! and OpenH264 converts BGRA to I420 on the CPU.

use std::path::Path;

use arc_proto::v1::Codec;
use openh264::OpenH264API;
use openh264::encoder::{BitRate, Encoder, EncoderConfig, FrameRate, FrameType, RateControlMode, UsageType};
use openh264::formats::{BgraSliceU8, YUVBuffer};
use openh264_sys2::{ENCODER_OPTION_BITRATE, SBitrateInfo, SPATIAL_LAYER_ALL};
use windows::Win32::Graphics::Direct3D11::{
    D3D11_CPU_ACCESS_READ, D3D11_MAP_READ, D3D11_MAPPED_SUBRESOURCE, D3D11_TEXTURE2D_DESC, D3D11_USAGE_STAGING,
    ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D,
};
use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SAMPLE_DESC};

use crate::{EncodeError, EncodedFrame, EncoderSettings, VideoEncoder};

pub struct OpenH264Encoder {
    encoder: Encoder,
    context: ID3D11DeviceContext,
    staging: ID3D11Texture2D,
    /// Encoded size. The staging texture has the captured size, and
    /// `read_back` leaves out an odd last row or column.
    width: u32,
    height: u32,
    pixels: Vec<u8>,
}

fn openh264_error(error: impl std::fmt::Display) -> EncodeError {
    EncodeError::OpenH264(error.to_string())
}

impl OpenH264Encoder {
    pub fn open(
        binary: &Path,
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
    ) -> Result<OpenH264Encoder, EncodeError> {
        let api = OpenH264API::from_blob_path(binary).map_err(openh264_error)?;
        let config = EncoderConfig::new()
            .bitrate(BitRate::from_bps(settings.bitrate_kbps * 1000))
            .max_frame_rate(FrameRate::from_hz(settings.frame_rate.max(1) as f32))
            .usage_type(UsageType::ScreenContentRealTime)
            .rate_control_mode(RateControlMode::Bitrate);
        let encoder = Encoder::with_api_config(api, config).map_err(openh264_error)?;
        let desc = D3D11_TEXTURE2D_DESC {
            Width: settings.width,
            Height: settings.height,
            MipLevels: 1,
            ArraySize: 1,
            Format: DXGI_FORMAT_B8G8R8A8_UNORM,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Usage: D3D11_USAGE_STAGING,
            BindFlags: 0,
            CPUAccessFlags: D3D11_CPU_ACCESS_READ.0 as u32,
            MiscFlags: 0,
        };
        let mut staging = None;
        unsafe { device.CreateTexture2D(&desc, None, Some(&mut staging))? };
        let (width, height) = settings.coded_size();
        Ok(OpenH264Encoder {
            encoder,
            context: context.clone(),
            staging: staging.expect("CreateTexture2D succeeded without a texture"),
            width,
            height,
            pixels: vec![0; (width * height * 4) as usize],
        })
    }

    /// Copies the frame into `pixels` as tightly packed BGRA rows.
    fn read_back(&mut self, frame: &ID3D11Texture2D) -> Result<(), EncodeError> {
        unsafe {
            self.context.CopyResource(&self.staging, frame);
            let mut mapped = D3D11_MAPPED_SUBRESOURCE::default();
            self.context.Map(&self.staging, 0, D3D11_MAP_READ, 0, Some(&mut mapped))?;
            let row = (self.width * 4) as usize;
            for y in 0..self.height as usize {
                let source =
                    std::slice::from_raw_parts((mapped.pData as *const u8).add(y * mapped.RowPitch as usize), row);
                self.pixels[y * row..(y + 1) * row].copy_from_slice(source);
            }
            self.context.Unmap(&self.staging, 0);
        }
        Ok(())
    }
}

impl VideoEncoder for OpenH264Encoder {
    fn name(&self) -> &str {
        "OpenH264"
    }

    fn codec(&self) -> Codec {
        Codec::H264
    }

    fn size(&self) -> (u32, u32) {
        (self.width, self.height)
    }

    fn encode(
        &mut self,
        frame: &ID3D11Texture2D,
        capture_us: u64,
        force_keyframe: bool,
    ) -> Result<Vec<EncodedFrame>, EncodeError> {
        let encode_start_us = arc_ipc_win::clock::now_micros();
        self.read_back(frame)?;
        if force_keyframe {
            self.encoder.force_intra_frame();
        }
        let source = BgraSliceU8::new(&self.pixels, (self.width as usize, self.height as usize));
        let yuv = YUVBuffer::from_rgb_source(source);
        let bitstream = self.encoder.encode(&yuv).map_err(openh264_error)?;
        let keyframe = matches!(bitstream.frame_type(), FrameType::IDR | FrameType::I);
        let skipped = matches!(bitstream.frame_type(), FrameType::Skip);
        let data = bitstream.to_vec();
        if skipped || data.is_empty() {
            return Ok(Vec::new());
        }
        Ok(vec![EncodedFrame {
            data,
            keyframe,
            capture_us,
            encode_start_us,
            encode_end_us: arc_ipc_win::clock::now_micros(),
        }])
    }

    fn set_bitrate(&mut self, kbps: u32) -> Result<(), EncodeError> {
        let mut info = SBitrateInfo { iLayer: SPATIAL_LAYER_ALL, iBitrate: (kbps * 1000) as i32 };
        let result = unsafe {
            self.encoder.raw_api().set_option(ENCODER_OPTION_BITRATE, (&mut info as *mut SBitrateInfo).cast())
        };
        if result != 0 {
            return Err(EncodeError::OpenH264(format!("bitrate change returned {result}")));
        }
        Ok(())
    }
}
