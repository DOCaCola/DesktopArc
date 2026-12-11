// SPDX-License-Identifier: MPL-2.0

//! HEVC 4:4:4 through NVENC, the encoder of NVIDIA GPUs, design documents 02 and 04.
//!
//! The NVIDIA driver installs nvEncodeAPI64.dll, which the encoder loads at
//! its first use. NVENC codes with the HEVC Range Extensions profile. For
//! 4:4:4 8-bit, the video processor converts captured BGRA to AYUV in
//! BT.709. For 4:4:4 10-bit, a compute shader converts BGRA in BT.709, or
//! frames from a display in HDR mode to PQ with BT.2020 primaries, into
//! planes. Media Foundation encoders take 4:2:0 input only, so they keep
//! the 4:2:0 formats.
//!
//! The encoder runs synchronously with one frame in flight, constant
//! bitrate, no B-frames, the ultra low latency tuning, and a long GOP. IDR
//! frames repeat the parameter sets. Keyframes come on request, and a
//! refinement frame raises the bitrate for one frame.

use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::OnceLock;

use arc_proto::v1::{ChromaFormat, Codec};
use windows::Win32::Foundation::{HMODULE, LUID};
use windows::Win32::Graphics::Direct3D::{D3D_DRIVER_TYPE_UNKNOWN, D3D_FEATURE_LEVEL_11_0};
use windows::Win32::Graphics::Direct3D11::{
    D3D11_CREATE_DEVICE_VIDEO_SUPPORT, D3D11_SDK_VERSION, D3D11CreateDevice, ID3D11Device, ID3D11DeviceContext,
    ID3D11Texture2D,
};
use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIAdapter1, IDXGIFactory4};
use windows::Win32::System::LibraryLoader::{GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW};
use windows::core::{GUID, Interface, s, w};

use crate::convert::YuvConverter;
use crate::nvenc_sys::*;
use crate::planar::{Layout, PlanarConverter};
use crate::{
    EncodeError, EncodedFrame, EncoderSettings, FrameKind, GOP_SECONDS, REFINEMENT_BITRATE_FACTOR, VideoEncoder,
};

const NVIDIA_VENDOR_ID: u32 = 0x10de;

/// The version field of an NVENC struct, the header's `NVENCAPI_STRUCT_VERSION`.
const fn struct_version(version: u32) -> u32 {
    NVENCAPI_VERSION | (version << 16) | (0x7 << 28)
}

const FUNCTION_LIST_VER: u32 = struct_version(2);
const OPEN_ENCODE_SESSION_EX_PARAMS_VER: u32 = struct_version(1);
const CAPS_PARAM_VER: u32 = struct_version(1);
const CONFIG_VER: u32 = struct_version(8) | (1 << 31);
const INITIALIZE_PARAMS_VER: u32 = struct_version(6) | (1 << 31);
const RECONFIGURE_PARAMS_VER: u32 = struct_version(1) | (1 << 31);
const PRESET_CONFIG_VER: u32 = struct_version(4) | (1 << 31);
const PIC_PARAMS_VER: u32 = struct_version(6) | (1 << 31);
const LOCK_BITSTREAM_VER: u32 = struct_version(1) | (1 << 31);
const MAP_INPUT_RESOURCE_VER: u32 = struct_version(4);
const REGISTER_RESOURCE_VER: u32 = struct_version(4);
const CREATE_BITSTREAM_BUFFER_VER: u32 = struct_version(1);

const CODEC_HEVC: GUID =
    GUID::from_values(0x790cdc88, 0x4522, 0x4d7b, [0x94, 0x25, 0xbd, 0xa9, 0x97, 0x5f, 0x76, 0x03]);
const PROFILE_HEVC_RANGE_EXTENSIONS: GUID =
    GUID::from_values(0x51ec32b5, 0x1b4c, 0x453c, [0x9c, 0xbd, 0xb6, 0x16, 0xbd, 0x62, 0x13, 0x41]);
/// Preset P3 of P1, the fastest, to P7, the best quality.
const PRESET_P3: GUID = GUID::from_values(0x36850110, 0x3a07, 0x441f, [0x94, 0xd5, 0x36, 0x70, 0x63, 0x1f, 0x91, 0xf6]);

/// Calls a function of the NVENC function list, which the driver fills completely.
macro_rules! nvenc {
    ($api:expr, $function:ident($($argument:expr),* $(,)?), $step:literal) => {
        check(
            unsafe {
                ($api.$function.expect(concat!("the NVENC function list lacks ", stringify!($function))))(
                    $($argument),*
                )
            },
            $step,
        )
    };
}

fn check(status: NVENCSTATUS, step: &'static str) -> Result<(), EncodeError> {
    if status == NV_ENC_SUCCESS { Ok(()) } else { Err(EncodeError::Nvenc { step, status }) }
}

/// An NVENC struct with every field zero, which the API asks for before
/// the caller sets the version and the fields it uses.
fn zeroed<T>() -> T {
    // The NVENC structs hold integers, raw pointers, and optional function
    // pointers, for all of which zero is a valid value.
    unsafe { std::mem::zeroed() }
}

/// The driver's function list, loaded once per process.
struct Api(NV_ENCODE_API_FUNCTION_LIST);

// The list holds function pointers into the driver, which every thread may call.
unsafe impl Send for Api {}
unsafe impl Sync for Api {}

fn api() -> Result<&'static NV_ENCODE_API_FUNCTION_LIST, EncodeError> {
    static API: OnceLock<Result<Api, String>> = OnceLock::new();
    API.get_or_init(load).as_ref().map(|api| &api.0).map_err(|reason| EncodeError::NvencUnavailable(reason.clone()))
}

type GetMaxSupportedVersion = unsafe extern "system" fn(*mut u32) -> NVENCSTATUS;
type CreateInstance = unsafe extern "system" fn(*mut NV_ENCODE_API_FUNCTION_LIST) -> NVENCSTATUS;

/// Loads the driver's NVENC library, which stays loaded for the life of the process.
fn load() -> Result<Api, String> {
    let library = unsafe { LoadLibraryExW(w!("nvEncodeAPI64.dll"), None, LOAD_LIBRARY_SEARCH_SYSTEM32) }
        .map_err(|error| format!("nvEncodeAPI64.dll did not load: {error}"))?;
    let max_version = unsafe { GetProcAddress(library, s!("NvEncodeAPIGetMaxSupportedVersion")) }
        .ok_or("nvEncodeAPI64.dll lacks NvEncodeAPIGetMaxSupportedVersion")?;
    let create_instance = unsafe { GetProcAddress(library, s!("NvEncodeAPICreateInstance")) }
        .ok_or("nvEncodeAPI64.dll lacks NvEncodeAPICreateInstance")?;
    let max_version: GetMaxSupportedVersion = unsafe { std::mem::transmute(max_version) };
    let create_instance: CreateInstance = unsafe { std::mem::transmute(create_instance) };
    let mut version = 0;
    let status = unsafe { max_version(&mut version) };
    if status != NV_ENC_SUCCESS {
        return Err(format!("NvEncodeAPIGetMaxSupportedVersion failed with status {status}"));
    }
    // The driver reports the major version in the upper bits and the minor version in the lowest four.
    if version < (NVENCAPI_MAJOR_VERSION << 4 | NVENCAPI_MINOR_VERSION) {
        return Err(format!(
            "the NVIDIA driver offers NVENC {}.{}, and DesktopArc needs {NVENCAPI_MAJOR_VERSION}.{NVENCAPI_MINOR_VERSION}",
            version >> 4,
            version & 0xf
        ));
    }
    let mut functions: NV_ENCODE_API_FUNCTION_LIST = zeroed();
    functions.version = FUNCTION_LIST_VER;
    let status = unsafe { create_instance(&mut functions) };
    if status != NV_ENC_SUCCESS {
        return Err(format!("NvEncodeAPICreateInstance failed with status {status}"));
    }
    Ok(Api(functions))
}

/// An encode session on a D3D11 device.
struct Session {
    api: &'static NV_ENCODE_API_FUNCTION_LIST,
    encoder: *mut c_void,
}

impl Session {
    fn open(device: &ID3D11Device) -> Result<Session, EncodeError> {
        let api = api()?;
        let mut params: NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS = zeroed();
        params.version = OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        params.device = device.as_raw();
        params.apiVersion = NVENCAPI_VERSION;
        let mut encoder = std::ptr::null_mut();
        nvenc!(api, nvEncOpenEncodeSessionEx(&mut params, &mut encoder), "opening a session")?;
        Ok(Session { api, encoder })
    }

    fn codecs(&self) -> Result<Vec<GUID>, EncodeError> {
        let mut count = 0;
        nvenc!(self.api, nvEncGetEncodeGUIDCount(self.encoder, &mut count), "counting the codecs")?;
        let mut codecs = vec![GUID::zeroed(); count as usize];
        let mut listed = 0;
        nvenc!(
            self.api,
            nvEncGetEncodeGUIDs(self.encoder, codecs.as_mut_ptr(), count, &mut listed),
            "listing the codecs"
        )?;
        codecs.truncate(listed as usize);
        Ok(codecs)
    }

    fn capability(&self, codec: GUID, capability: NV_ENC_CAPS) -> Result<i32, EncodeError> {
        let mut query: NV_ENC_CAPS_PARAM = zeroed();
        query.version = CAPS_PARAM_VER;
        query.capsToQuery = capability;
        let mut value = 0;
        nvenc!(self.api, nvEncGetEncodeCaps(self.encoder, codec, &mut query, &mut value), "reading a capability")?;
        Ok(value)
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        if let Err(error) = nvenc!(self.api, nvEncDestroyEncoder(self.encoder), "closing the session") {
            tracing::warn!(%error, "NVENC session did not close");
        }
    }
}

/// The bit depths in which the adapter's NVENC encoder codes HEVC 4:4:4,
/// with the encoder's name. 8-bit needs the adapter's video processor to
/// convert to AYUV, and 10-bit needs NVENC's 10-bit support.
pub fn hevc_444_encoders(adapter: LUID) -> Result<Vec<(u32, String)>, EncodeError> {
    let factory: IDXGIFactory4 = unsafe { CreateDXGIFactory1()? };
    let adapter: IDXGIAdapter1 = unsafe { factory.EnumAdapterByLuid(adapter)? };
    let description = unsafe { adapter.GetDesc1()? };
    if description.VendorId != NVIDIA_VENDOR_ID {
        return Ok(Vec::new());
    }
    let mut device = None;
    unsafe {
        D3D11CreateDevice(
            &adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            HMODULE::default(),
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            Some(&[D3D_FEATURE_LEVEL_11_0]),
            D3D11_SDK_VERSION,
            Some(&mut device),
            None,
            None,
        )?
    };
    let device = device.expect("D3D11CreateDevice succeeded without a device");
    let session = Session::open(&device)?;
    if !session.codecs()?.contains(&CODEC_HEVC)
        || session.capability(CODEC_HEVC, NV_ENC_CAPS_SUPPORT_YUV444_ENCODE)? == 0
    {
        return Ok(Vec::new());
    }
    let end = description.Description.iter().position(|&unit| unit == 0).unwrap_or(description.Description.len());
    let name = format!("NVENC HEVC 4:4:4 on {}", String::from_utf16_lossy(&description.Description[..end]));
    let mut encoders = Vec::new();
    let probe_settings = EncoderSettings {
        width: 1920,
        height: 1080,
        frame_rate: 60,
        bitrate_kbps: 20_000,
        bit_depth: 8,
        chroma: ChromaFormat::ChromaFormat444,
        hdr: false,
    };
    if YuvConverter::supports(&device, &probe_settings)? {
        encoders.push((8, name.clone()));
    } else {
        tracing::info!("the video processor does not convert to AYUV, so NVENC offers no HEVC 4:4:4 8-bit");
    }
    if session.capability(CODEC_HEVC, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE)? != 0 {
        encoders.push((10, name));
    }
    Ok(encoders)
}

/// What turns captured frames into the encoder's input.
enum Converter {
    /// The video processor's AYUV, for 4:4:4 8-bit.
    Ayuv(YuvConverter),
    /// The compute shader's planes, for 4:4:4 10-bit.
    Planar(PlanarConverter),
}

impl Converter {
    fn convert(&mut self, frame: &ID3D11Texture2D) -> windows::core::Result<ID3D11Texture2D> {
        match self {
            Converter::Ayuv(converter) => converter.convert(frame),
            Converter::Planar(converter) => converter.convert(frame),
        }
    }

    fn buffer_format(&self) -> NV_ENC_BUFFER_FORMAT {
        match self {
            Converter::Ayuv(_) => NV_ENC_BUFFER_FORMAT_AYUV,
            Converter::Planar(_) => NV_ENC_BUFFER_FORMAT_YUV444_10BIT,
        }
    }
}

pub struct NvencEncoder {
    name: String,
    size: (u32, u32),
    frame_rate: u32,
    bitrate_kbps: u32,
    converter: Converter,
    /// The configuration that `reconfigure` points to, boxed so the pointer stays valid.
    config: Box<NV_ENC_CONFIG>,
    /// The parameters the encoder initialized with, inside the parameters
    /// that later change its bitrate.
    reconfigure: Box<NV_ENC_RECONFIGURE_PARAMS>,
    bitstream: NV_ENC_OUTPUT_PTR,
    /// The converter's output textures, registered with NVENC at their first use.
    registered: HashMap<usize, NV_ENC_REGISTERED_PTR>,
    /// Declared last, so the session closes after `Drop` released what belongs to it.
    session: Session,
}

impl NvencEncoder {
    pub fn open(
        name: &str,
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
    ) -> Result<NvencEncoder, EncodeError> {
        let session = Session::open(device)?;
        let api = session.api;
        let frame_rate = settings.frame_rate.max(1);
        let mut preset: NV_ENC_PRESET_CONFIG = zeroed();
        preset.version = PRESET_CONFIG_VER;
        preset.presetCfg.version = CONFIG_VER;
        nvenc!(
            api,
            nvEncGetEncodePresetConfigEx(
                session.encoder,
                CODEC_HEVC,
                PRESET_P3,
                NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
                &mut preset
            ),
            "reading the preset"
        )?;
        let mut config = Box::new(preset.presetCfg);
        config.version = CONFIG_VER;
        config.profileGUID = PROFILE_HEVC_RANGE_EXTENSIONS;
        config.gopLength = frame_rate * GOP_SECONDS;
        config.frameIntervalP = 1;
        config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        set_rate(&mut config.rcParams, settings.bitrate_kbps, frame_rate);
        let hevc = unsafe { &mut config.encodeCodecConfig.hevcConfig };
        hevc.idrPeriod = config.gopLength;
        hevc.set_repeatSPSPPS(1);
        hevc.set_chromaFormatIDC(3);
        hevc.set_pixelBitDepthMinus8(settings.bit_depth - 8);
        let vui = &mut hevc.hevcVUIParameters;
        vui.videoSignalTypePresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = 0;
        vui.colourDescriptionPresentFlag = 1;
        if settings.hdr {
            vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084;
            vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
        } else {
            vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        }

        let (width, height) = settings.coded_size();
        let mut reconfigure: Box<NV_ENC_RECONFIGURE_PARAMS> = Box::new(zeroed());
        reconfigure.version = RECONFIGURE_PARAMS_VER;
        let initialize = &mut reconfigure.reInitEncodeParams;
        initialize.version = INITIALIZE_PARAMS_VER;
        initialize.encodeGUID = CODEC_HEVC;
        initialize.presetGUID = PRESET_P3;
        initialize.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        initialize.encodeWidth = width;
        initialize.encodeHeight = height;
        initialize.darWidth = width;
        initialize.darHeight = height;
        initialize.maxEncodeWidth = width;
        initialize.maxEncodeHeight = height;
        initialize.frameRateNum = frame_rate;
        initialize.frameRateDen = 1;
        initialize.enablePTD = 1;
        initialize.encodeConfig = &mut *config;
        nvenc!(api, nvEncInitializeEncoder(session.encoder, initialize), "initializing the encoder")?;

        let mut buffer: NV_ENC_CREATE_BITSTREAM_BUFFER = zeroed();
        buffer.version = CREATE_BITSTREAM_BUFFER_VER;
        nvenc!(api, nvEncCreateBitstreamBuffer(session.encoder, &mut buffer), "creating the bitstream buffer")?;
        let converter = if settings.bit_depth > 8 {
            PlanarConverter::new(device, context, settings, Layout::Planes).map(Converter::Planar)
        } else {
            YuvConverter::new(device, context, settings).map(Converter::Ayuv)
        }
        .map_err(|source| EncodeError::Step { step: "creating the color converter", source })?;
        Ok(NvencEncoder {
            name: name.to_string(),
            size: (width, height),
            frame_rate,
            bitrate_kbps: settings.bitrate_kbps,
            converter,
            config,
            reconfigure,
            bitstream: buffer.bitstreamBuffer,
            registered: HashMap::new(),
            session,
        })
    }

    /// Changes the bitrate of the running encoder without a keyframe.
    fn apply_bitrate(&mut self, kbps: u32) -> Result<(), EncodeError> {
        set_rate(&mut self.config.rcParams, kbps, self.frame_rate);
        nvenc!(
            self.session.api,
            nvEncReconfigureEncoder(self.session.encoder, &mut *self.reconfigure),
            "changing the bitrate"
        )
    }

    fn registration(&mut self, texture: &ID3D11Texture2D) -> Result<NV_ENC_REGISTERED_PTR, EncodeError> {
        let key = texture.as_raw() as usize;
        if let Some(&registered) = self.registered.get(&key) {
            return Ok(registered);
        }
        let mut resource: NV_ENC_REGISTER_RESOURCE = zeroed();
        resource.version = REGISTER_RESOURCE_VER;
        resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        resource.width = self.size.0;
        resource.height = self.size.1;
        resource.resourceToRegister = texture.as_raw();
        resource.bufferFormat = self.converter.buffer_format();
        resource.bufferUsage = NV_ENC_INPUT_IMAGE;
        nvenc!(
            self.session.api,
            nvEncRegisterResource(self.session.encoder, &mut resource),
            "registering an input texture"
        )?;
        self.registered.insert(key, resource.registeredResource);
        Ok(resource.registeredResource)
    }

    /// Encodes a mapped input and copies the access unit out of the bitstream buffer.
    fn encode_mapped(
        &mut self,
        input: &NV_ENC_MAP_INPUT_RESOURCE,
        flags: u32,
        capture_us: u64,
    ) -> Result<(Vec<u8>, bool), EncodeError> {
        let api = self.session.api;
        let mut picture: NV_ENC_PIC_PARAMS = zeroed();
        picture.version = PIC_PARAMS_VER;
        picture.inputWidth = self.size.0;
        picture.inputHeight = self.size.1;
        picture.encodePicFlags = flags;
        picture.inputTimeStamp = capture_us;
        picture.inputBuffer = input.mappedResource;
        picture.bufferFmt = input.mappedBufferFmt;
        picture.outputBitstream = self.bitstream;
        picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        nvenc!(api, nvEncEncodePicture(self.session.encoder, &mut picture), "encoding a frame")?;
        let mut lock: NV_ENC_LOCK_BITSTREAM = zeroed();
        lock.version = LOCK_BITSTREAM_VER;
        lock.outputBitstream = self.bitstream;
        nvenc!(api, nvEncLockBitstream(self.session.encoder, &mut lock), "locking the bitstream")?;
        let data = unsafe {
            std::slice::from_raw_parts(lock.bitstreamBufferPtr as *const u8, lock.bitstreamSizeInBytes as usize)
        }
        .to_vec();
        let keyframe = lock.pictureType == NV_ENC_PIC_TYPE_IDR;
        nvenc!(api, nvEncUnlockBitstream(self.session.encoder, self.bitstream), "unlocking the bitstream")?;
        Ok((data, keyframe))
    }
}

/// Constant bitrate with room for one frame in the buffer, so a frame leaves within one frame interval.
fn set_rate(rate: &mut NV_ENC_RC_PARAMS, kbps: u32, frame_rate: u32) {
    let bits_per_second = kbps * 1000;
    rate.averageBitRate = bits_per_second;
    rate.maxBitRate = bits_per_second;
    rate.vbvBufferSize = bits_per_second / frame_rate;
    rate.vbvInitialDelay = rate.vbvBufferSize;
}

impl VideoEncoder for NvencEncoder {
    fn name(&self) -> &str {
        &self.name
    }

    fn codec(&self) -> Codec {
        Codec::Hevc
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
        let flags = match kind {
            FrameKind::Regular => 0,
            FrameKind::Keyframe => (NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS) as u32,
            FrameKind::Refinement => {
                self.apply_bitrate(self.bitrate_kbps * REFINEMENT_BITRATE_FACTOR)?;
                0
            }
        };
        let converted = self.converter.convert(frame)?;
        let registered = self.registration(&converted)?;
        let api = self.session.api;
        let mut input: NV_ENC_MAP_INPUT_RESOURCE = zeroed();
        input.version = MAP_INPUT_RESOURCE_VER;
        input.registeredResource = registered;
        nvenc!(api, nvEncMapInputResource(self.session.encoder, &mut input), "mapping the input")?;
        let encoded = self.encode_mapped(&input, flags, capture_us);
        nvenc!(api, nvEncUnmapInputResource(self.session.encoder, input.mappedResource), "unmapping the input")?;
        let (data, keyframe) = encoded?;
        if kind == FrameKind::Refinement {
            self.apply_bitrate(self.bitrate_kbps)?;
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
        self.apply_bitrate(kbps)?;
        self.bitrate_kbps = kbps;
        Ok(())
    }
}

impl Drop for NvencEncoder {
    /// Releases the textures and the bitstream buffer before the session closes.
    fn drop(&mut self) {
        let api = self.session.api;
        for registered in self.registered.values() {
            if let Err(error) =
                nvenc!(api, nvEncUnregisterResource(self.session.encoder, *registered), "unregistering a texture")
            {
                tracing::warn!(%error, "NVENC texture stayed registered");
            }
        }
        if let Err(error) =
            nvenc!(api, nvEncDestroyBitstreamBuffer(self.session.encoder, self.bitstream), "freeing the bitstream")
        {
            tracing::warn!(%error, "NVENC bitstream buffer stayed allocated");
        }
    }
}
