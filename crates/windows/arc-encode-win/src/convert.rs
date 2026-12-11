// SPDX-License-Identifier: MPL-2.0

//! RGB to YUV on the GPU with the D3D11 video processor.
//!
//! 8-bit streams convert BGRA to NV12 and 10-bit streams to P010, both in
//! BT.709, and 4:4:4 streams convert BGRA to AYUV in BT.709. Frames from a
//! display in HDR mode arrive as FP16 scRGB, linear light with BT.709
//! primaries, and convert to P010 with the PQ transfer function and BT.2020 primaries.
//!
//! The output can be smaller than the input by the odd last row or column
//! that the coded size leaves out. The source rectangle crops it, so pixels
//! map one to one without scaling.

use std::collections::HashMap;
use std::mem::ManuallyDrop;

use arc_proto::v1::ChromaFormat;
use windows::Win32::Foundation::RECT;
use windows::Win32::Graphics::Direct3D11::{
    D3D11_BIND_RENDER_TARGET, D3D11_TEX2D_VPIV, D3D11_TEX2D_VPOV, D3D11_TEXTURE2D_DESC, D3D11_USAGE_DEFAULT,
    D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, D3D11_VIDEO_PROCESSOR_CONTENT_DESC, D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC,
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC_0, D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC,
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC_0, D3D11_VIDEO_PROCESSOR_STREAM, D3D11_VIDEO_USAGE_OPTIMAL_SPEED,
    D3D11_VPIV_DIMENSION_TEXTURE2D, D3D11_VPOV_DIMENSION_TEXTURE2D, ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D,
    ID3D11VideoContext1, ID3D11VideoDevice, ID3D11VideoProcessor, ID3D11VideoProcessorEnumerator,
    ID3D11VideoProcessorEnumerator1, ID3D11VideoProcessorInputView, ID3D11VideoProcessorOutputView,
};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, DXGI_COLOR_SPACE_TYPE,
    DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020, DXGI_FORMAT,
    DXGI_FORMAT_AYUV, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_R16G16B16A16_FLOAT,
    DXGI_RATIONAL, DXGI_SAMPLE_DESC,
};
use windows::Win32::Graphics::Dxgi::DXGI_ERROR_UNSUPPORTED;
use windows::core::Interface;

use crate::EncoderSettings;

/// Output textures in flight. The encoder may still read one while the next frame converts.
const OUTPUT_POOL: usize = 2;

/// Formats and color spaces of one conversion.
struct Conversion {
    input_format: DXGI_FORMAT,
    input_space: DXGI_COLOR_SPACE_TYPE,
    output_format: DXGI_FORMAT,
    output_space: DXGI_COLOR_SPACE_TYPE,
}

impl Conversion {
    fn for_settings(settings: &EncoderSettings) -> Conversion {
        let output_format = if settings.chroma == ChromaFormat::ChromaFormat444 {
            DXGI_FORMAT_AYUV
        } else if settings.bit_depth > 8 {
            DXGI_FORMAT_P010
        } else {
            DXGI_FORMAT_NV12
        };
        if settings.hdr {
            Conversion {
                input_format: DXGI_FORMAT_R16G16B16A16_FLOAT,
                input_space: DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709,
                output_format,
                output_space: DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020,
            }
        } else {
            Conversion {
                input_format: DXGI_FORMAT_B8G8R8A8_UNORM,
                input_space: DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                output_format,
                output_space: DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
            }
        }
    }
}

pub struct YuvConverter {
    video_device: ID3D11VideoDevice,
    video_context: ID3D11VideoContext1,
    enumerator: ID3D11VideoProcessorEnumerator,
    processor: ID3D11VideoProcessor,
    outputs: Vec<(ID3D11Texture2D, ID3D11VideoProcessorOutputView)>,
    next: usize,
    input_views: HashMap<usize, ID3D11VideoProcessorInputView>,
}

impl YuvConverter {
    /// Whether the device's video processor makes the conversion of these settings.
    pub(crate) fn supports(device: &ID3D11Device, settings: &EncoderSettings) -> windows::core::Result<bool> {
        let video_device: ID3D11VideoDevice = device.cast()?;
        let enumerator = enumerator(&video_device, settings)?;
        converts(&enumerator, &Conversion::for_settings(settings))
    }

    pub fn new(
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
    ) -> windows::core::Result<YuvConverter> {
        let (width, height) = settings.coded_size();
        let conversion = Conversion::for_settings(settings);
        let video_device: ID3D11VideoDevice = device.cast()?;
        let video_context: ID3D11VideoContext1 = context.cast()?;
        let enumerator = enumerator(&video_device, settings)?;
        if !converts(&enumerator, &conversion)? {
            return Err(windows::core::Error::new(
                DXGI_ERROR_UNSUPPORTED,
                format!(
                    "the video processor does not convert {:?} in {:?} to {:?} in {:?}",
                    conversion.input_format, conversion.input_space, conversion.output_format, conversion.output_space
                ),
            ));
        }
        let processor = unsafe { video_device.CreateVideoProcessor(&enumerator, 0)? };
        unsafe {
            video_context.VideoProcessorSetStreamColorSpace1(&processor, 0, conversion.input_space);
            video_context.VideoProcessorSetOutputColorSpace1(&processor, conversion.output_space);
            let source = RECT { left: 0, top: 0, right: width as i32, bottom: height as i32 };
            video_context.VideoProcessorSetStreamSourceRect(&processor, 0, true, Some(&source));
        }
        let mut outputs = Vec::with_capacity(OUTPUT_POOL);
        for _ in 0..OUTPUT_POOL {
            let desc = D3D11_TEXTURE2D_DESC {
                Width: width,
                Height: height,
                MipLevels: 1,
                ArraySize: 1,
                Format: conversion.output_format,
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                Usage: D3D11_USAGE_DEFAULT,
                BindFlags: D3D11_BIND_RENDER_TARGET.0 as u32,
                CPUAccessFlags: 0,
                MiscFlags: 0,
            };
            let mut texture = None;
            unsafe { device.CreateTexture2D(&desc, None, Some(&mut texture))? };
            let texture = texture.expect("CreateTexture2D succeeded without a texture");
            let view_desc = D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC {
                ViewDimension: D3D11_VPOV_DIMENSION_TEXTURE2D,
                Anonymous: D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC_0 { Texture2D: D3D11_TEX2D_VPOV { MipSlice: 0 } },
            };
            let mut view = None;
            unsafe { video_device.CreateVideoProcessorOutputView(&texture, &enumerator, &view_desc, Some(&mut view))? };
            outputs.push((texture, view.expect("CreateVideoProcessorOutputView succeeded without a view")));
        }
        let video_context_base = video_context.clone();
        Ok(YuvConverter {
            video_device,
            video_context: video_context_base,
            enumerator,
            processor,
            outputs,
            next: 0,
            input_views: HashMap::new(),
        })
    }

    /// Converts a captured texture and returns the NV12, P010, or AYUV texture that holds the result.
    pub fn convert(&mut self, input: &ID3D11Texture2D) -> windows::core::Result<ID3D11Texture2D> {
        let key = input.as_raw() as usize;
        if !self.input_views.contains_key(&key) {
            let desc = D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC {
                FourCC: 0,
                ViewDimension: D3D11_VPIV_DIMENSION_TEXTURE2D,
                Anonymous: D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC_0 {
                    Texture2D: D3D11_TEX2D_VPIV { MipSlice: 0, ArraySlice: 0 },
                },
            };
            let mut view = None;
            unsafe {
                self.video_device.CreateVideoProcessorInputView(input, &self.enumerator, &desc, Some(&mut view))?
            };
            self.input_views.insert(key, view.expect("CreateVideoProcessorInputView succeeded without a view"));
        }
        let input_view = self.input_views[&key].clone();
        let (texture, output_view) = &self.outputs[self.next];
        self.next = (self.next + 1) % self.outputs.len();
        let stream = D3D11_VIDEO_PROCESSOR_STREAM {
            Enable: true.into(),
            pInputSurface: ManuallyDrop::new(Some(input_view)),
            ..Default::default()
        };
        let streams = [stream];
        let result = unsafe { self.video_context.VideoProcessorBlt(&self.processor, output_view, 0, &streams) };
        let [mut stream] = streams;
        unsafe { ManuallyDrop::drop(&mut stream.pInputSurface) };
        result?;
        Ok(texture.clone())
    }
}

fn enumerator(
    video_device: &ID3D11VideoDevice,
    settings: &EncoderSettings,
) -> windows::core::Result<ID3D11VideoProcessorEnumerator> {
    let (width, height) = settings.coded_size();
    let rate = DXGI_RATIONAL { Numerator: settings.frame_rate.max(1), Denominator: 1 };
    let content = D3D11_VIDEO_PROCESSOR_CONTENT_DESC {
        InputFrameFormat: D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE,
        InputFrameRate: rate,
        InputWidth: settings.width,
        InputHeight: settings.height,
        OutputFrameRate: rate,
        OutputWidth: width,
        OutputHeight: height,
        Usage: D3D11_VIDEO_USAGE_OPTIMAL_SPEED,
    };
    unsafe { video_device.CreateVideoProcessorEnumerator(&content) }
}

fn converts(enumerator: &ID3D11VideoProcessorEnumerator, conversion: &Conversion) -> windows::core::Result<bool> {
    let supported = unsafe {
        enumerator.cast::<ID3D11VideoProcessorEnumerator1>()?.CheckVideoProcessorFormatConversion(
            conversion.input_format,
            conversion.input_space,
            conversion.output_format,
            conversion.output_space,
        )?
    };
    Ok(supported.as_bool())
}
