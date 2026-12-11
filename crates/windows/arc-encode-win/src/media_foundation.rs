// SPDX-License-Identifier: MPL-2.0

//! Hardware H.264, HEVC, and AV1 encoders through Media Foundation.
//!
//! 8-bit streams take NV12 input with Main profiles. 10-bit streams take
//! P010 input with the HEVC and AV1 Main 10 profiles, in BT.709 or, for a
//! display in HDR mode, with PQ and BT.2020.
//!
//! Hardware encoder MFTs are asynchronous. They ask for input and announce
//! output through events. The encoder keeps one frame in flight with low
//! latency mode, constant bitrate, no B-frames, and a long GOP. It forces
//! keyframes on request and raises the bitrate for refinement frames.

use std::mem::ManuallyDrop;

use arc_proto::v1::Codec;
use windows::Win32::Foundation::LUID;
use windows::Win32::Graphics::Direct3D11::{ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D};
use windows::Win32::Media::MediaFoundation::{
    CODECAPI_AVEncCommonMeanBitRate, CODECAPI_AVEncCommonRateControlMode, CODECAPI_AVEncMPVDefaultBPictureCount,
    CODECAPI_AVEncMPVGOPSize, CODECAPI_AVEncVideoForceKeyFrame, CODECAPI_AVLowLatencyMode, ICodecAPI, IMFActivate,
    IMFAttributes, IMFDXGIDeviceManager, IMFMediaEventGenerator, IMFMediaType, IMFSample, IMFTransform,
    MEDIA_EVENT_GENERATOR_GET_EVENT_FLAGS, METransformHaveOutput, METransformNeedInput, MF_E_TRANSFORM_STREAM_CHANGE,
    MF_LOW_LATENCY, MF_MT_AVG_BITRATE, MF_MT_FRAME_RATE, MF_MT_FRAME_SIZE, MF_MT_INTERLACE_MODE, MF_MT_MAJOR_TYPE,
    MF_MT_MPEG2_PROFILE, MF_MT_SUBTYPE, MF_MT_TRANSFER_FUNCTION, MF_MT_VIDEO_NOMINAL_RANGE, MF_MT_VIDEO_PRIMARIES,
    MF_MT_YUV_MATRIX, MF_TRANSFORM_ASYNC_UNLOCK, MF_VERSION, MFCreateAttributes, MFCreateDXGIDeviceManager,
    MFCreateDXGISurfaceBuffer, MFCreateMediaType, MFCreateMemoryBuffer, MFCreateSample, MFMediaType_Video,
    MFNominalRange_16_235, MFSTARTUP_FULL, MFSampleExtension_CleanPoint, MFStartup, MFT_CATEGORY_VIDEO_ENCODER,
    MFT_ENUM_ADAPTER_LUID, MFT_ENUM_FLAG_HARDWARE, MFT_ENUM_FLAG_SORTANDFILTER, MFT_FRIENDLY_NAME_Attribute,
    MFT_MESSAGE_COMMAND_FLUSH, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, MFT_MESSAGE_NOTIFY_START_OF_STREAM,
    MFT_MESSAGE_SET_D3D_MANAGER, MFT_OUTPUT_DATA_BUFFER, MFT_OUTPUT_STREAM_PROVIDES_SAMPLES, MFT_REGISTER_TYPE_INFO,
    MFTEnum2, MFVideoFormat_AV1, MFVideoFormat_H264, MFVideoFormat_HEVC, MFVideoFormat_NV12, MFVideoFormat_P010,
    MFVideoInterlace_Progressive, MFVideoPrimaries_BT709, MFVideoPrimaries_BT2020, MFVideoTransFunc_709,
    MFVideoTransFunc_2084, MFVideoTransferMatrix_BT709, MFVideoTransferMatrix_BT2020_10, eAVEncAV1VProfile_Main_420_8,
    eAVEncAV1VProfile_Main_420_10, eAVEncCommonRateControlMode_CBR, eAVEncH264VProfile_Main,
    eAVEncH265VProfile_Main_420_8, eAVEncH265VProfile_Main_420_10,
};
use windows::Win32::System::Com::CoTaskMemFree;
use windows::Win32::System::Variant::VARIANT;
use windows::core::{GUID, Interface, PWSTR};

use crate::convert::YuvConverter;
use crate::{EncodeError, EncodedFrame, EncoderSettings, FrameKind, REFINEMENT_BITRATE_FACTOR, VideoEncoder};

/// GOP length in seconds. Keyframes come on request, so the GOP only bounds
/// recovery when a request gets lost.
const GOP_SECONDS: u32 = 600;

pub fn startup() -> Result<(), EncodeError> {
    unsafe { MFStartup(MF_VERSION, MFSTARTUP_FULL)? };
    Ok(())
}

fn subtype(codec: Codec) -> GUID {
    match codec {
        Codec::Hevc => MFVideoFormat_HEVC,
        Codec::Av1 => MFVideoFormat_AV1,
        _ => MFVideoFormat_H264,
    }
}

/// The uncompressed format an encoder takes for a bit depth.
fn input_subtype(bit_depth: u32) -> GUID {
    if bit_depth > 8 { MFVideoFormat_P010 } else { MFVideoFormat_NV12 }
}

/// Hardware encoders on one adapter for one codec and bit depth, by friendly name.
fn enumerate(adapter: LUID, codec: Codec, bit_depth: u32) -> Result<Vec<(String, IMFActivate)>, EncodeError> {
    let input = MFT_REGISTER_TYPE_INFO { guidMajorType: MFMediaType_Video, guidSubtype: input_subtype(bit_depth) };
    let output = MFT_REGISTER_TYPE_INFO { guidMajorType: MFMediaType_Video, guidSubtype: subtype(codec) };
    let mut attributes: Option<IMFAttributes> = None;
    let mut list: *mut Option<IMFActivate> = std::ptr::null_mut();
    let mut count = 0u32;
    unsafe {
        MFCreateAttributes(&mut attributes, 1)?;
        let attributes = attributes.expect("MFCreateAttributes succeeded without attributes");
        let luid_bytes: [u8; 8] = std::mem::transmute(adapter);
        attributes.SetBlob(&MFT_ENUM_ADAPTER_LUID, &luid_bytes)?;
        MFTEnum2(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
            Some(&input),
            Some(&output),
            &attributes,
            &mut list,
            &mut count,
        )?;
    }
    let mut encoders = Vec::new();
    for index in 0..count as usize {
        let activate = unsafe { std::ptr::read(list.add(index)) };
        let Some(activate) = activate else { continue };
        let name = friendly_name(&activate).unwrap_or_else(|| "Media Foundation encoder".into());
        encoders.push((name, activate));
    }
    unsafe { CoTaskMemFree(Some(list as *const _)) };
    Ok(encoders)
}

fn friendly_name(activate: &IMFActivate) -> Option<String> {
    let mut text = PWSTR::null();
    let mut len = 0u32;
    unsafe {
        activate.GetAllocatedString(&MFT_FRIENDLY_NAME_Attribute, &mut text, &mut len).ok()?;
        let name = text.to_string().ok();
        CoTaskMemFree(Some(text.0 as *const _));
        name
    }
}

pub fn hardware_encoders(adapter: LUID, codec: Codec, bit_depth: u32) -> Result<Vec<String>, EncodeError> {
    Ok(enumerate(adapter, codec, bit_depth)?.into_iter().map(|(name, _)| name).collect())
}

pub struct MediaFoundationEncoder {
    name: String,
    codec: Codec,
    /// Encoded width and height.
    size: (u32, u32),
    transform: IMFTransform,
    events: IMFMediaEventGenerator,
    codec_api: ICodecAPI,
    bitrate_kbps: u32,
    _manager: IMFDXGIDeviceManager,
    converter: YuvConverter,
    provides_samples: bool,
    output_size: u32,
    frame_duration: i64,
    /// Input requests the encoder made that have not been filled.
    input_requests: u32,
    /// Capture and encode start times of frames inside the encoder.
    in_flight: std::collections::VecDeque<(u64, u64)>,
}

impl MediaFoundationEncoder {
    pub fn open(
        adapter: LUID,
        codec: Codec,
        name: &str,
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
    ) -> Result<MediaFoundationEncoder, EncodeError> {
        let (_, activate) = enumerate(adapter, codec, settings.bit_depth)?
            .into_iter()
            .find(|(found, _)| found == name)
            .ok_or_else(|| EncodeError::Missing(name.to_string()))?;
        let step = |step: &'static str| move |source| EncodeError::Step { step, source };
        unsafe {
            let transform: IMFTransform = activate.ActivateObject().map_err(step("activating the encoder"))?;
            let attributes = transform.GetAttributes()?;
            attributes.SetUINT32(&MF_TRANSFORM_ASYNC_UNLOCK, 1).map_err(step("unlocking the asynchronous encoder"))?;
            attributes.SetUINT32(&MF_LOW_LATENCY, 1)?;

            let mut token = 0u32;
            let mut manager: Option<IMFDXGIDeviceManager> = None;
            MFCreateDXGIDeviceManager(&mut token, &mut manager)?;
            let manager = manager.expect("MFCreateDXGIDeviceManager succeeded without a manager");
            manager.ResetDevice(device, token).map_err(step("handing the D3D11 device to Media Foundation"))?;
            transform
                .ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, manager.as_raw() as usize)
                .map_err(step("handing the device manager to the encoder"))?;

            // Encoders such as NVIDIA's fix the GOP length once the media types
            // are set and ignore later changes, so every setting comes first.
            let codec_api: ICodecAPI = transform.cast()?;
            codec_api.SetValue(&CODECAPI_AVLowLatencyMode, &VARIANT::from(true)).map_err(step("low latency mode"))?;
            codec_api
                .SetValue(
                    &CODECAPI_AVEncCommonRateControlMode,
                    &VARIANT::from(eAVEncCommonRateControlMode_CBR.0 as u32),
                )
                .map_err(step("constant bitrate mode"))?;
            codec_api
                .SetValue(&CODECAPI_AVEncCommonMeanBitRate, &VARIANT::from(settings.bitrate_kbps * 1000))
                .map_err(step("the bitrate"))?;
            // Not every encoder takes these two. NVIDIA's refuse the B-frame
            // count and produce no B-frames in low latency mode anyway.
            set_optional(&codec_api, &CODECAPI_AVEncMPVDefaultBPictureCount, &VARIANT::from(0u32), "B-frame count");
            set_optional(
                &codec_api,
                &CODECAPI_AVEncMPVGOPSize,
                &VARIANT::from(settings.frame_rate.max(1) * GOP_SECONDS),
                "GOP size",
            );

            let output_type = media_type(subtype(codec), settings)?;
            output_type.SetUINT32(&MF_MT_AVG_BITRATE, settings.bitrate_kbps * 1000)?;
            let ten_bit = settings.bit_depth > 8;
            let profile = match (codec, ten_bit) {
                (Codec::Hevc, false) => eAVEncH265VProfile_Main_420_8.0 as u32,
                (Codec::Hevc, true) => eAVEncH265VProfile_Main_420_10.0 as u32,
                (Codec::Av1, false) => eAVEncAV1VProfile_Main_420_8.0 as u32,
                (Codec::Av1, true) => eAVEncAV1VProfile_Main_420_10.0 as u32,
                _ => eAVEncH264VProfile_Main.0 as u32,
            };
            output_type.SetUINT32(&MF_MT_MPEG2_PROFILE, profile)?;
            transform.SetOutputType(0, &output_type, 0).map_err(step("setting the output type"))?;
            transform
                .SetInputType(0, &media_type(input_subtype(settings.bit_depth), settings)?, 0)
                .map_err(step("setting the input type"))?;

            let stream_info = transform.GetOutputStreamInfo(0)?;
            let provides_samples = stream_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32 != 0;

            transform.ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0)?;
            transform.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0).map_err(step("starting the stream"))?;
            transform.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0).map_err(step("starting the stream"))?;

            let events: IMFMediaEventGenerator = transform.cast()?;
            let (width, height) = settings.coded_size();
            let converter =
                YuvConverter::new(device, context, settings).map_err(step("creating the color converter"))?;
            Ok(MediaFoundationEncoder {
                name: name.to_string(),
                codec,
                size: (width, height),
                transform,
                events,
                codec_api,
                bitrate_kbps: settings.bitrate_kbps,
                _manager: manager,
                converter,
                provides_samples,
                output_size: stream_info.cbSize.max(width * height),
                frame_duration: 10_000_000 / settings.frame_rate.max(1) as i64,
                input_requests: 0,
                in_flight: std::collections::VecDeque::new(),
            })
        }
    }

    /// Waits for the next event and handles it.
    fn next_event(&mut self, outputs: &mut Vec<EncodedFrame>) -> Result<(), EncodeError> {
        let event = unsafe { self.events.GetEvent(MEDIA_EVENT_GENERATOR_GET_EVENT_FLAGS(0))? };
        let kind = unsafe { event.GetType()? };
        if kind == METransformNeedInput.0 as u32 {
            self.input_requests += 1;
        } else if kind == METransformHaveOutput.0 as u32 {
            if let Some(frame) = self.collect_output()? {
                outputs.push(frame);
            }
        }
        Ok(())
    }

    fn collect_output(&mut self) -> Result<Option<EncodedFrame>, EncodeError> {
        let sample = if self.provides_samples {
            None
        } else {
            unsafe {
                let sample = MFCreateSample()?;
                sample.AddBuffer(&MFCreateMemoryBuffer(self.output_size)?)?;
                Some(sample)
            }
        };
        let mut buffers = [MFT_OUTPUT_DATA_BUFFER {
            dwStreamID: 0,
            pSample: ManuallyDrop::new(sample),
            dwStatus: 0,
            pEvents: ManuallyDrop::new(None),
        }];
        let mut status = 0u32;
        let result = unsafe { self.transform.ProcessOutput(0, &mut buffers, &mut status) };
        let [buffer] = buffers;
        let sample = ManuallyDrop::into_inner(buffer.pSample);
        drop(ManuallyDrop::into_inner(buffer.pEvents));
        match result {
            Ok(()) => {}
            Err(error) if error.code() == MF_E_TRANSFORM_STREAM_CHANGE => {
                // The encoder changed its output type, for example after
                // picking its own profile. Accept the type it offers.
                unsafe {
                    let offered = self.transform.GetOutputAvailableType(0, 0)?;
                    self.transform.SetOutputType(0, &offered, 0)?;
                }
                return Ok(None);
            }
            Err(error) => return Err(error.into()),
        }
        let Some(sample) = sample else {
            return Ok(None);
        };
        let data = sample_bytes(&sample)?;
        let keyframe = unsafe { sample.GetUINT32(&MFSampleExtension_CleanPoint) }.unwrap_or(0) != 0;
        let (capture_us, encode_start_us) = self.in_flight.pop_front().unwrap_or_default();
        Ok(Some(EncodedFrame {
            data,
            keyframe,
            capture_us,
            encode_start_us,
            encode_end_us: arc_ipc_win::clock::now_micros(),
        }))
    }

    /// The encoder applies a new bitrate from the next input frame on.
    fn apply_bitrate(&self, kbps: u32) -> Result<(), EncodeError> {
        unsafe { self.codec_api.SetValue(&CODECAPI_AVEncCommonMeanBitRate, &VARIANT::from(kbps * 1000))? };
        Ok(())
    }
}

fn media_type(subtype: GUID, settings: &EncoderSettings) -> windows::core::Result<IMFMediaType> {
    let (width, height) = settings.coded_size();
    unsafe {
        let media_type = MFCreateMediaType()?;
        media_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video)?;
        media_type.SetGUID(&MF_MT_SUBTYPE, &subtype)?;
        media_type.SetUINT64(&MF_MT_FRAME_SIZE, ((width as u64) << 32) | height as u64)?;
        media_type.SetUINT64(&MF_MT_FRAME_RATE, ((settings.frame_rate.max(1) as u64) << 32) | 1)?;
        media_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32)?;
        let (matrix, primaries, transfer) = if settings.hdr {
            (MFVideoTransferMatrix_BT2020_10.0, MFVideoPrimaries_BT2020.0, MFVideoTransFunc_2084.0)
        } else {
            (MFVideoTransferMatrix_BT709.0, MFVideoPrimaries_BT709.0, MFVideoTransFunc_709.0)
        };
        media_type.SetUINT32(&MF_MT_YUV_MATRIX, matrix as u32)?;
        media_type.SetUINT32(&MF_MT_VIDEO_PRIMARIES, primaries as u32)?;
        media_type.SetUINT32(&MF_MT_TRANSFER_FUNCTION, transfer as u32)?;
        media_type.SetUINT32(&MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235.0 as u32)?;
        Ok(media_type)
    }
}

/// Sets an encoder property that the encoder may refuse, which leaves its default.
fn set_optional(codec_api: &ICodecAPI, property: &GUID, value: &VARIANT, name: &str) {
    if let Err(error) = unsafe { codec_api.SetValue(property, value) } {
        tracing::info!(property = name, %error, "the encoder keeps its default");
    }
}

fn sample_bytes(sample: &IMFSample) -> windows::core::Result<Vec<u8>> {
    unsafe {
        let buffer = sample.ConvertToContiguousBuffer()?;
        let mut data = std::ptr::null_mut();
        let mut len = 0u32;
        buffer.Lock(&mut data, None, Some(&mut len))?;
        let bytes = std::slice::from_raw_parts(data, len as usize).to_vec();
        buffer.Unlock()?;
        Ok(bytes)
    }
}

impl VideoEncoder for MediaFoundationEncoder {
    fn name(&self) -> &str {
        &self.name
    }

    fn codec(&self) -> Codec {
        self.codec
    }

    fn size(&self) -> (u32, u32) {
        self.size
    }

    fn encode(
        &mut self,
        frame: &ID3D11Texture2D,
        capture_us: u64,
        kind: FrameKind,
    ) -> Result<Vec<EncodedFrame>, EncodeError> {
        let encode_start_us = arc_ipc_win::clock::now_micros();
        let mut outputs = Vec::new();
        match kind {
            FrameKind::Regular => {}
            FrameKind::Keyframe => unsafe {
                self.codec_api.SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &VARIANT::from(1u32))?
            },
            FrameKind::Refinement => self.apply_bitrate(self.bitrate_kbps * REFINEMENT_BITRATE_FACTOR)?,
        }
        let nv12 = self.converter.convert(frame)?;
        while self.input_requests == 0 {
            self.next_event(&mut outputs)?;
        }
        unsafe {
            let buffer = MFCreateDXGISurfaceBuffer(&ID3D11Texture2D::IID, &nv12, 0, false)?;
            let sample = MFCreateSample()?;
            sample.AddBuffer(&buffer)?;
            sample.SetSampleTime(capture_us as i64 * 10)?;
            sample.SetSampleDuration(self.frame_duration)?;
            self.transform.ProcessInput(0, &sample, 0)?;
        }
        self.input_requests -= 1;
        self.in_flight.push_back((capture_us, encode_start_us));
        if kind == FrameKind::Refinement {
            self.apply_bitrate(self.bitrate_kbps)?;
        }
        // Wait for this frame's output. An encoder that asks for more input
        // first delivers the output with a later call.
        while outputs.is_empty() && self.input_requests == 0 {
            self.next_event(&mut outputs)?;
        }
        Ok(outputs)
    }

    fn set_bitrate(&mut self, kbps: u32) -> Result<(), EncodeError> {
        self.apply_bitrate(kbps)?;
        self.bitrate_kbps = kbps;
        Ok(())
    }
}
