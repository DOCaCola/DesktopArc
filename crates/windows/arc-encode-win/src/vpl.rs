// SPDX-License-Identifier: MPL-2.0

//! HEVC 4:4:4 through Intel VPL, the media runtime of Intel GPUs, design documents 02 and 04.
//!
//! The Intel graphics driver keeps its VPL runtime, libmfx64-gen.dll, in the
//! driver store and names the folder in the adapter's registry key, where
//! the encoder reads it by the adapter's LUID. The runtime stays loaded for
//! the life of the process. Drivers of GPUs older than the 11th generation
//! Core processors ship the older Media SDK runtime instead, which this
//! encoder does not load. AMD GPUs encode 4:2:0 only, so Intel VPL and
//! NVENC are the hardware encoders for 4:4:4.
//!
//! VPL codes HEVC 4:4:4 with the Range Extensions profile on the GPU's low
//! power encoder. For 4:4:4 8-bit, the video processor converts captured
//! BGRA to AYUV in BT.709. For 4:4:4 10-bit, a compute shader converts BGRA
//! in BT.709, or frames from a display in HDR mode to PQ with BT.2020
//! primaries, into Y410. The converted frame is copied into a surface from
//! the runtime's pool, which the encoder reads.
//!
//! The encoder runs synchronously with one frame in flight, constant
//! bitrate without HRD conformance so the bitrate can change without a
//! keyframe, no B-frames, and a long GOP. Every IDR frame repeats the
//! parameter sets. Keyframes come on request, and a refinement frame raises
//! the bitrate for one frame.

use std::path::PathBuf;
use std::sync::Mutex;
use std::time::{Duration, Instant};

use arc_proto::v1::{ChromaFormat, Codec};
use windows::Wdk::Graphics::Direct3D::{
    D3DDDI_QUERYREGISTRY_ADAPTERKEY, D3DDDI_QUERYREGISTRY_INFO, D3DDDI_QUERYREGISTRY_STATUS_BUFFER_OVERFLOW,
    D3DDDI_QUERYREGISTRY_STATUS_SUCCESS, D3DKMT_CLOSEADAPTER, D3DKMT_OPENADAPTERFROMLUID, D3DKMT_QUERYADAPTERINFO,
    D3DKMTCloseAdapter, D3DKMTOpenAdapterFromLuid, D3DKMTQueryAdapterInfo, KMTQAITYPE_QUERYREGISTRY,
};
use windows::Win32::Foundation::{HMODULE, LUID};
use windows::Win32::Graphics::Direct3D::{D3D_DRIVER_TYPE_UNKNOWN, D3D_FEATURE_LEVEL_11_0};
use windows::Win32::Graphics::Direct3D11::{
    D3D11_BOX, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, D3D11_SDK_VERSION, D3D11CreateDevice, ID3D11Device,
    ID3D11DeviceContext, ID3D11Multithread, ID3D11Texture2D,
};
use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIAdapter1, IDXGIFactory1};
use windows::Win32::System::LibraryLoader::{
    GetProcAddress, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW,
};
use windows::Win32::System::Registry::REG_SZ;
use windows::core::{HSTRING, Interface, s};

use crate::convert::YuvConverter;
use crate::planar::{Layout, PlanarConverter};
use crate::vpl_sys::*;
use crate::{
    EncodeError, EncodedFrame, EncoderSettings, FrameKind, GOP_SECONDS, REFINEMENT_BITRATE_FACTOR, VideoEncoder,
};

const INTEL_VENDOR_ID: u32 = 0x8086;

const RUNTIME_LIBRARY: &str = "libmfx64-gen.dll";

/// The value in the adapter's registry key that names the runtime's folder.
const RUNTIME_FOLDER_VALUE: &str = "DriverStorePathForVPL";

/// How long a frame may take to encode, including the time the encoder is busy, in milliseconds.
const FRAME_TIMEOUT_MS: u32 = 1000;

/// The video format of the VUI, unspecified.
const VIDEO_FORMAT_UNSPECIFIED: u16 = 5;

type Initialize = unsafe extern "C" fn(mfxInitializationParam, *mut mfxSession) -> mfxStatus;
type Close = unsafe extern "C" fn(mfxSession) -> mfxStatus;
type SetHandle = unsafe extern "C" fn(mfxSession, mfxHandleType, mfxHDL) -> mfxStatus;
type SyncOperation = unsafe extern "C" fn(mfxSession, mfxSyncPoint, mfxU32) -> mfxStatus;
type Query = unsafe extern "C" fn(mfxSession, *mut mfxVideoParam, *mut mfxVideoParam) -> mfxStatus;
type Configure = unsafe extern "C" fn(mfxSession, *mut mfxVideoParam) -> mfxStatus;
type EncodeFrame = unsafe extern "C" fn(
    mfxSession,
    *mut mfxEncodeCtrl,
    *mut mfxFrameSurface1,
    *mut mfxBitstream,
    *mut mfxSyncPoint,
) -> mfxStatus;
type GetSurface = unsafe extern "C" fn(mfxSession, *mut *mut mfxFrameSurface1) -> mfxStatus;

/// The functions of a loaded runtime.
struct Runtime {
    folder: PathBuf,
    initialize: Initialize,
    close: Close,
    set_handle: SetHandle,
    sync_operation: SyncOperation,
    query: Query,
    init: Configure,
    reset: Configure,
    get_video_param: Configure,
    close_encoder: Close,
    encode_frame: EncodeFrame,
    get_surface: GetSurface,
}

fn check(status: mfxStatus, step: &'static str) -> Result<mfxStatus, EncodeError> {
    if status >= MFX_ERR_NONE { Ok(status) } else { Err(EncodeError::Vpl { step, status }) }
}

/// A VPL struct with every field zero, which the API asks for before the
/// caller sets the fields it uses.
fn zeroed<T>() -> T {
    // The VPL structs hold integers, raw pointers, and optional function
    // pointers, for all of which zero is a valid value.
    unsafe { std::mem::zeroed() }
}

/// The runtime of the adapter's driver, loaded at its first use.
fn runtime(adapter: LUID) -> Result<&'static Runtime, EncodeError> {
    static RUNTIMES: Mutex<Vec<&'static Runtime>> = Mutex::new(Vec::new());
    let folder = runtime_folder(adapter)?;
    let mut runtimes = RUNTIMES.lock().expect("a thread panicked while it loaded a VPL runtime");
    if let Some(runtime) = runtimes.iter().find(|runtime| runtime.folder == folder) {
        return Ok(runtime);
    }
    let runtime: &'static Runtime = Box::leak(Box::new(load(folder).map_err(EncodeError::VplUnavailable)?));
    runtimes.push(runtime);
    Ok(runtime)
}

/// Reads the runtime's folder from the registry key of the adapter's driver.
fn runtime_folder(adapter: LUID) -> Result<PathBuf, EncodeError> {
    let mut open = D3DKMT_OPENADAPTERFROMLUID { AdapterLuid: adapter, hAdapter: 0 };
    unsafe { D3DKMTOpenAdapterFromLuid(&mut open) }
        .ok()
        .map_err(|source| EncodeError::Step { step: "opening the adapter", source })?;
    let folder = read_adapter_string(open.hAdapter, RUNTIME_FOLDER_VALUE);
    let close = D3DKMT_CLOSEADAPTER { hAdapter: open.hAdapter };
    if let Err(error) = unsafe { D3DKMTCloseAdapter(&close) }.ok() {
        tracing::warn!(%error, "the adapter did not close");
    }
    folder.map(PathBuf::from)
}

/// Reads a string value of the adapter's registry key, asking again with a
/// larger buffer when the first one was too small.
fn read_adapter_string(adapter: u32, name: &str) -> Result<String, EncodeError> {
    let header = std::mem::size_of::<D3DDDI_QUERYREGISTRY_INFO>();
    let mut size = header + 260 * 2;
    loop {
        // u64 elements align the buffer for the struct at its start.
        let mut buffer = vec![0u64; size.div_ceil(8)];
        let info = buffer.as_mut_ptr().cast::<D3DDDI_QUERYREGISTRY_INFO>();
        unsafe {
            (*info).QueryType = D3DDDI_QUERYREGISTRY_ADAPTERKEY;
            (*info).ValueType = REG_SZ.0;
            for (unit, character) in (*info).ValueName.iter_mut().zip(name.encode_utf16()) {
                *unit = character;
            }
        }
        let mut query = D3DKMT_QUERYADAPTERINFO {
            hAdapter: adapter,
            Type: KMTQAITYPE_QUERYREGISTRY,
            pPrivateDriverData: info.cast(),
            PrivateDriverDataSize: (buffer.len() * 8) as u32,
        };
        unsafe { D3DKMTQueryAdapterInfo(&mut query) }
            .ok()
            .map_err(|source| EncodeError::Step { step: "reading the adapter's registry key", source })?;
        let (status, value_size) = unsafe { ((*info).Status, (*info).OutputValueSize as usize) };
        if status == D3DDDI_QUERYREGISTRY_STATUS_BUFFER_OVERFLOW {
            size = header + value_size;
            continue;
        }
        if status != D3DDDI_QUERYREGISTRY_STATUS_SUCCESS {
            return Err(EncodeError::VplUnavailable(format!(
                "the driver names no VPL runtime in {name}, so it has none or ships the older Media SDK"
            )));
        }
        let value = unsafe {
            std::slice::from_raw_parts(std::ptr::addr_of!((*info).Anonymous.OutputString).cast::<u16>(), value_size / 2)
        };
        let end = value.iter().position(|&unit| unit == 0).unwrap_or(value.len());
        return Ok(String::from_utf16_lossy(&value[..end]));
    }
}

/// Loads the runtime from its folder and looks up the functions the encoder calls.
fn load(folder: PathBuf) -> Result<Runtime, String> {
    let path = folder.join(RUNTIME_LIBRARY);
    let library = unsafe {
        LoadLibraryExW(
            &HSTRING::from(path.as_os_str()),
            None,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32,
        )
    }
    .map_err(|error| format!("{} did not load: {error}", path.display()))?;
    macro_rules! export {
        ($name:literal as $function:ty) => {{
            let address =
                unsafe { GetProcAddress(library, s!($name)) }.ok_or(concat!("the VPL runtime lacks ", $name))?;
            // The runtime exports the function with the signature of the VPL headers.
            unsafe { std::mem::transmute::<unsafe extern "system" fn() -> isize, $function>(address) }
        }};
    }
    Ok(Runtime {
        folder,
        initialize: export!("MFXInitialize" as Initialize),
        close: export!("MFXClose" as Close),
        set_handle: export!("MFXVideoCORE_SetHandle" as SetHandle),
        sync_operation: export!("MFXVideoCORE_SyncOperation" as SyncOperation),
        query: export!("MFXVideoENCODE_Query" as Query),
        init: export!("MFXVideoENCODE_Init" as Configure),
        reset: export!("MFXVideoENCODE_Reset" as Configure),
        get_video_param: export!("MFXVideoENCODE_GetVideoParam" as Configure),
        close_encoder: export!("MFXVideoENCODE_Close" as Close),
        encode_frame: export!("MFXVideoENCODE_EncodeFrameAsync" as EncodeFrame),
        get_surface: export!("MFXMemory_GetSurfaceForEncode" as GetSurface),
    })
}

/// A session on a D3D11 device.
struct Session {
    runtime: &'static Runtime,
    session: mfxSession,
}

impl Session {
    /// Opens a session on the adapter with the device. The runtime numbers
    /// adapters in the order in which DXGI lists them.
    fn open(runtime: &'static Runtime, adapter_index: u32, device: &ID3D11Device) -> Result<Session, EncodeError> {
        let mut parameters: mfxInitializationParam = zeroed();
        parameters.AccelerationMode = MFX_ACCEL_MODE_VIA_D3D11;
        parameters.VendorImplID = adapter_index;
        let mut session = std::ptr::null_mut();
        check(unsafe { (runtime.initialize)(parameters, &mut session) }, "opening a session")?;
        let session = Session { runtime, session };
        // The runtime and the caller share the device's immediate context
        // from different threads. The call returns the previous setting.
        let _ = unsafe { device.GetImmediateContext()?.cast::<ID3D11Multithread>()?.SetMultithreadProtected(true) };
        check(
            unsafe { (runtime.set_handle)(session.session, MFX_HANDLE_D3D11_DEVICE, device.as_raw()) },
            "handing over the device",
        )?;
        Ok(session)
    }

    /// Whether the encoder takes the settings without changing the chroma format or the profile.
    fn supports(&self, settings: &EncoderSettings) -> Result<bool, EncodeError> {
        let mut parameters = Parameters::new(settings);
        let mut answer = Parameters::new(settings);
        let status = unsafe { (self.runtime.query)(self.session, &mut parameters.video, &mut answer.video) };
        if status < MFX_ERR_NONE {
            tracing::info!(bit_depth = settings.bit_depth, status, "VPL does not code these HEVC 4:4:4 settings");
            return Ok(false);
        }
        let mfx = unsafe { &answer.video.__bindgen_anon_1.mfx };
        Ok(mfx.FrameInfo.ChromaFormat == MFX_CHROMAFORMAT_YUV444 as u16
            && mfx.CodecProfile == MFX_PROFILE_HEVC_REXT as u16)
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        if let Err(error) = check(unsafe { (self.runtime.close)(self.session) }, "closing the session") {
            tracing::warn!(%error, "VPL session did not close");
        }
    }
}

/// The encoder's parameters with the extension buffers they point to,
/// boxed so the pointers stay valid.
struct Parameters {
    video: mfxVideoParam,
    coding: mfxExtCodingOption,
    signal: mfxExtVideoSignalInfo,
    buffers: [*mut mfxExtBuffer; 2],
}

impl Parameters {
    fn new(settings: &EncoderSettings) -> Box<Parameters> {
        let frame_rate = settings.frame_rate.max(1);
        let mut parameters = Box::new(Parameters {
            video: zeroed(),
            coding: zeroed(),
            signal: zeroed(),
            buffers: [std::ptr::null_mut(); 2],
        });
        let coding = &mut parameters.coding;
        coding.Header.BufferId = MFX_EXTBUFF_CODING_OPTION as u32;
        coding.Header.BufferSz = std::mem::size_of::<mfxExtCodingOption>() as u32;
        coding.NalHrdConformance = MFX_CODINGOPTION_OFF as u16;
        let signal = &mut parameters.signal;
        signal.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO as u32;
        signal.Header.BufferSz = std::mem::size_of::<mfxExtVideoSignalInfo>() as u32;
        signal.VideoFormat = VIDEO_FORMAT_UNSPECIFIED;
        signal.VideoFullRange = 0;
        signal.ColourDescriptionPresent = 1;
        // Code points of ITU-T H.273.
        (signal.ColourPrimaries, signal.TransferCharacteristics, signal.MatrixCoefficients) =
            if settings.hdr { (9, 16, 9) } else { (1, 1, 1) };
        parameters.buffers = [&raw mut parameters.coding.Header, &raw mut parameters.signal.Header];

        let (width, height) = settings.coded_size();
        let video = &mut parameters.video;
        video.AsyncDepth = 1;
        video.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY as u16;
        video.NumExtParam = 2;
        video.ExtParam = parameters.buffers.as_mut_ptr();
        let mfx = unsafe { &mut video.__bindgen_anon_1.mfx };
        mfx.CodecId = MFX_CODEC_HEVC as u32;
        mfx.CodecProfile = MFX_PROFILE_HEVC_REXT as u16;
        mfx.LowPower = MFX_CODINGOPTION_ON as u16;
        let info = &mut mfx.FrameInfo;
        info.FourCC = (if settings.bit_depth > 8 { MFX_FOURCC_Y410 } else { MFX_FOURCC_AYUV }) as u32;
        info.ChromaFormat = MFX_CHROMAFORMAT_YUV444 as u16;
        info.BitDepthLuma = settings.bit_depth as u16;
        info.BitDepthChroma = settings.bit_depth as u16;
        info.FrameRateExtN = frame_rate;
        info.FrameRateExtD = 1;
        info.PicStruct = MFX_PICSTRUCT_PROGRESSIVE as u16;
        let size = unsafe { &mut info.__bindgen_anon_1.__bindgen_anon_1 };
        // Surfaces cover whole macroblocks of 16 pixels, and the crop is the picture.
        size.Width = width.next_multiple_of(16) as u16;
        size.Height = height.next_multiple_of(16) as u16;
        size.CropW = width as u16;
        size.CropH = height as u16;
        let coding = unsafe { &mut mfx.__bindgen_anon_1.__bindgen_anon_1 };
        coding.TargetUsage = MFX_TARGETUSAGE_BALANCED as u16;
        coding.GopPicSize = (frame_rate * GOP_SECONDS).min(u16::MAX.into()) as u16;
        coding.GopRefDist = 1;
        // For HEVC, 1 makes every I-frame an IDR frame.
        coding.IdrInterval = 1;
        coding.RateControlMethod = MFX_RATECONTROL_CBR as u16;
        set_rate(mfx, settings.bitrate_kbps, frame_rate);
        parameters
    }
}

/// Constant bitrate with room for one frame in the buffer, so a frame
/// leaves within one frame interval. Values above 65535 scale down by the
/// multiplier. In VPL, a KB is 1000 bytes.
fn set_rate(mfx: &mut mfxInfoMFX, kbps: u32, frame_rate: u32) {
    let buffer_kb = (kbps / 8 / frame_rate).max(1);
    let multiplier = kbps.div_ceil(u16::MAX.into()).max(1);
    mfx.BRCParamMultiplier = multiplier as u16;
    let coding = unsafe { &mut mfx.__bindgen_anon_1.__bindgen_anon_1 };
    coding.__bindgen_anon_2.TargetKbps = (kbps / multiplier) as u16;
    coding.__bindgen_anon_3.MaxKbps = (kbps / multiplier) as u16;
    coding.BufferSizeInKB = buffer_kb.div_ceil(multiplier) as u16;
    coding.__bindgen_anon_1.InitialDelayInKB = buffer_kb.div_ceil(multiplier) as u16;
}

/// A D3D11 device with video support on the adapter, for the probe.
fn create_device(adapter: &IDXGIAdapter1) -> Result<ID3D11Device, EncodeError> {
    let mut device = None;
    unsafe {
        D3D11CreateDevice(
            adapter,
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
    Ok(device.expect("D3D11CreateDevice succeeded without a device"))
}

/// The adapter with its number in the order in which DXGI lists adapters.
fn find_adapter(luid: LUID) -> Result<(IDXGIAdapter1, u32), EncodeError> {
    let factory: IDXGIFactory1 = unsafe { CreateDXGIFactory1()? };
    for index in 0.. {
        let adapter = unsafe { factory.EnumAdapters1(index)? };
        if unsafe { adapter.GetDesc1()? }.AdapterLuid == luid {
            return Ok((adapter, index));
        }
    }
    unreachable!("DXGI listed more than u32::MAX adapters")
}

/// The bit depths in which the adapter's Intel VPL encoder codes HEVC
/// 4:4:4, with the encoder's name. 8-bit needs the adapter's video
/// processor to convert to AYUV, and 10-bit needs Y410 textures that a
/// compute shader writes.
pub fn hevc_444_encoders(luid: LUID) -> Result<Vec<(u32, String)>, EncodeError> {
    let (adapter, index) = find_adapter(luid)?;
    let description = unsafe { adapter.GetDesc1()? };
    if description.VendorId != INTEL_VENDOR_ID {
        return Ok(Vec::new());
    }
    let runtime = runtime(luid)?;
    let device = create_device(&adapter)?;
    let session = Session::open(runtime, index, &device)?;
    let end = description.Description.iter().position(|&unit| unit == 0).unwrap_or(description.Description.len());
    let name = format!("Intel VPL HEVC 4:4:4 on {}", String::from_utf16_lossy(&description.Description[..end]));
    let mut encoders = Vec::new();
    for bit_depth in [8, 10] {
        let settings = EncoderSettings {
            width: 1920,
            height: 1080,
            frame_rate: 60,
            bitrate_kbps: 20_000,
            bit_depth,
            chroma: ChromaFormat::ChromaFormat444,
            hdr: false,
        };
        if !session.supports(&settings)? {
            continue;
        }
        let converts = match bit_depth {
            8 => YuvConverter::supports(&device, &settings)?,
            _ => PlanarConverter::supports(&device, Layout::Y410, 10)?,
        };
        if converts {
            encoders.push((bit_depth, name.clone()));
        } else {
            tracing::info!(bit_depth, "the GPU does not convert to the input format of VPL's HEVC 4:4:4");
        }
    }
    Ok(encoders)
}

/// What turns captured frames into the encoder's input.
enum Converter {
    /// The video processor's AYUV, for 4:4:4 8-bit.
    Ayuv(YuvConverter),
    /// The compute shader's Y410, for 4:4:4 10-bit.
    Y410(PlanarConverter),
}

impl Converter {
    fn convert(&mut self, frame: &ID3D11Texture2D) -> windows::core::Result<ID3D11Texture2D> {
        match self {
            Converter::Ayuv(converter) => converter.convert(frame),
            Converter::Y410(converter) => converter.convert(frame),
        }
    }
}

pub struct VplEncoder {
    name: String,
    size: (u32, u32),
    frame_rate: u32,
    bitrate_kbps: u32,
    context: ID3D11DeviceContext,
    converter: Converter,
    parameters: Box<Parameters>,
    /// The memory that `bitstream` points to, at least the encoder's buffer size.
    buffer: Vec<u8>,
    bitstream: mfxBitstream,
    /// Declared last, so the session closes after `Drop` closed the encoder.
    session: Session,
}

impl VplEncoder {
    pub fn open(
        name: &str,
        adapter: LUID,
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
    ) -> Result<VplEncoder, EncodeError> {
        let (_, index) = find_adapter(adapter)?;
        let session = Session::open(runtime(adapter)?, index, device)?;
        let mut parameters = Parameters::new(settings);
        let status = check(
            unsafe { (session.runtime.init)(session.session, &mut parameters.video) },
            "initializing the encoder",
        )?;
        if status > MFX_ERR_NONE {
            tracing::info!(status, "VPL initialized the encoder with a warning");
        }
        let converter = if settings.bit_depth > 8 {
            PlanarConverter::new(device, context, settings, Layout::Y410).map(Converter::Y410)
        } else {
            YuvConverter::new(device, context, settings).map(Converter::Ayuv)
        }
        .map_err(|source| EncodeError::Step { step: "creating the color converter", source })?;
        let (width, height) = settings.coded_size();
        let mut encoder = VplEncoder {
            name: name.to_string(),
            size: (width, height),
            frame_rate: settings.frame_rate.max(1),
            bitrate_kbps: settings.bitrate_kbps,
            context: context.clone(),
            converter,
            parameters,
            // A coded frame stays below the size of the 4:4:4 picture, at most 4 bytes per pixel.
            buffer: vec![0; (width * height * 4) as usize],
            bitstream: zeroed(),
            session,
        };
        encoder.bitstream.Data = encoder.buffer.as_mut_ptr();
        encoder.bitstream.MaxLength = encoder.buffer.len() as u32;
        encoder.fit_bitstream()?;
        Ok(encoder)
    }

    /// Grows the bitstream memory to the encoder's buffer size, which the
    /// encoder needs free for every frame. The encoder may raise the buffer
    /// size above the one it was given.
    fn fit_bitstream(&mut self) -> Result<(), EncodeError> {
        let mut current: mfxVideoParam = zeroed();
        check(
            unsafe { (self.session.runtime.get_video_param)(self.session.session, &mut current) },
            "reading the encoder's parameters",
        )?;
        let mfx = unsafe { &current.__bindgen_anon_1.mfx };
        let buffer_kb = unsafe { mfx.__bindgen_anon_1.__bindgen_anon_1.BufferSizeInKB };
        let required = usize::from(buffer_kb) * usize::from(mfx.BRCParamMultiplier.max(1)) * 1000;
        if required > self.buffer.len() {
            self.buffer.resize(required, 0);
            self.bitstream.Data = self.buffer.as_mut_ptr();
            self.bitstream.MaxLength = self.buffer.len() as u32;
        }
        Ok(())
    }

    /// Changes the bitrate of the running encoder without a keyframe.
    fn apply_bitrate(&mut self, kbps: u32) -> Result<(), EncodeError> {
        set_rate(unsafe { &mut self.parameters.video.__bindgen_anon_1.mfx }, kbps, self.frame_rate);
        check(
            unsafe { (self.session.runtime.reset)(self.session.session, &mut self.parameters.video) },
            "changing the bitrate",
        )?;
        self.fit_bitstream()
    }

    /// Copies the converted frame into a surface of the runtime's pool and encodes it.
    fn encode_converted(
        &mut self,
        converted: &ID3D11Texture2D,
        kind: FrameKind,
    ) -> Result<(Vec<u8>, bool), EncodeError> {
        let runtime = self.session.runtime;
        let mut surface = std::ptr::null_mut();
        check(unsafe { (runtime.get_surface)(self.session.session, &mut surface) }, "taking a surface")?;
        let interface = unsafe { &*(*surface).__bindgen_anon_1.FrameInterface };
        let encoded = self.copy_into(surface, interface, converted).and_then(|()| self.encode_surface(surface, kind));
        let release = interface.Release.expect("the VPL surface interface lacks Release");
        if let Err(error) = check(unsafe { release(surface) }, "releasing the surface") {
            tracing::warn!(%error, "VPL surface stayed in use");
        }
        encoded
    }

    fn copy_into(
        &self,
        surface: *mut mfxFrameSurface1,
        interface: &mfxFrameSurfaceInterface,
        converted: &ID3D11Texture2D,
    ) -> Result<(), EncodeError> {
        let native_handle = interface.GetNativeHandle.expect("the VPL surface interface lacks GetNativeHandle");
        let mut resource = std::ptr::null_mut();
        let mut resource_type = 0;
        check(unsafe { native_handle(surface, &mut resource, &mut resource_type) }, "reading the surface's texture")?;
        // A session on a D3D11 device keeps each surface in a texture of its own.
        let texture =
            unsafe { ID3D11Texture2D::from_raw_borrowed(&resource) }.expect("VPL returned a surface without a texture");
        let (width, height) = self.size;
        let area = D3D11_BOX { left: 0, top: 0, front: 0, right: width, bottom: height, back: 1 };
        unsafe { self.context.CopySubresourceRegion(texture, 0, 0, 0, 0, converted, 0, Some(&area)) };
        Ok(())
    }

    /// Encodes a surface and copies the access unit out of the bitstream buffer.
    fn encode_surface(
        &mut self,
        surface: *mut mfxFrameSurface1,
        kind: FrameKind,
    ) -> Result<(Vec<u8>, bool), EncodeError> {
        let runtime = self.session.runtime;
        let mut control: mfxEncodeCtrl = zeroed();
        control.FrameType = (MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF | MFX_FRAMETYPE_IDR) as u16;
        let control = if kind == FrameKind::Keyframe { &raw mut control } else { std::ptr::null_mut() };
        let deadline = Instant::now() + Duration::from_millis(FRAME_TIMEOUT_MS.into());
        let mut sync_point = std::ptr::null_mut();
        loop {
            let status = unsafe {
                (runtime.encode_frame)(self.session.session, control, surface, &mut self.bitstream, &mut sync_point)
            };
            if status != MFX_WRN_DEVICE_BUSY || Instant::now() >= deadline {
                check(status, "encoding a frame")?;
                break;
            }
            std::thread::sleep(Duration::from_millis(1));
        }
        check(
            unsafe { (runtime.sync_operation)(self.session.session, sync_point, FRAME_TIMEOUT_MS) },
            "waiting for the frame",
        )?;
        let start = self.bitstream.DataOffset as usize;
        let data = self.buffer[start..start + self.bitstream.DataLength as usize].to_vec();
        let keyframe = self.bitstream.FrameType & MFX_FRAMETYPE_IDR as u16 != 0;
        self.bitstream.DataOffset = 0;
        self.bitstream.DataLength = 0;
        Ok((data, keyframe))
    }
}

impl VideoEncoder for VplEncoder {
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
        if kind == FrameKind::Refinement {
            self.apply_bitrate(self.bitrate_kbps * REFINEMENT_BITRATE_FACTOR)?;
        }
        let converted = self.converter.convert(frame)?;
        let (data, keyframe) = self.encode_converted(&converted, kind)?;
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

impl Drop for VplEncoder {
    /// Closes the encoder before the session closes.
    fn drop(&mut self) {
        if let Err(error) =
            check(unsafe { (self.session.runtime.close_encoder)(self.session.session) }, "closing the encoder")
        {
            tracing::warn!(%error, "VPL encoder did not close");
        }
    }
}
