// SPDX-License-Identifier: MPL-2.0

use windows::Win32::Foundation::{HMODULE, LUID, RECT};
use windows::Win32::Graphics::Direct3D::{D3D_DRIVER_TYPE_UNKNOWN, D3D_FEATURE_LEVEL_11_0};
use windows::Win32::Graphics::Direct3D11::{
    D3D11_BIND_RENDER_TARGET, D3D11_BIND_SHADER_RESOURCE, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
    D3D11_CREATE_DEVICE_VIDEO_SUPPORT, D3D11_SDK_VERSION, D3D11_TEXTURE2D_DESC, D3D11_USAGE_DEFAULT, D3D11CreateDevice,
    ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D,
};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, DXGI_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM,
    DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_SAMPLE_DESC,
};
use windows::Win32::Graphics::Dxgi::{
    CreateDXGIFactory1, DXGI_ERROR_ACCESS_LOST, DXGI_ERROR_WAIT_TIMEOUT, DXGI_OUTDUPL_FRAME_INFO,
    DXGI_OUTDUPL_MOVE_RECT, DXGI_OUTDUPL_POINTER_SHAPE_INFO, IDXGIAdapter1, IDXGIFactory1, IDXGIOutput5, IDXGIOutput6,
    IDXGIOutputDuplication, IDXGIResource,
};
use windows::core::Interface;

use crate::CaptureError;
use crate::pointer::{self, CursorImage, RawShape};

/// Textures in the copy pool. The encoder reads one while the next frame is copied into another.
const POOL_SIZE: usize = 2;

/// Pointer position relative to the output, in pixels.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PointerPosition {
    pub x: i32,
    pub y: i32,
    pub visible: bool,
}

/// Result of one wait for a frame.
pub struct Captured {
    /// The copied frame, when the screen image changed.
    pub texture: Option<ID3D11Texture2D>,
    pub capture_us: u64,
    pub pointer_position: Option<PointerPosition>,
    pub pointer_shape: Option<CursorImage>,
}

/// Desktop Duplication of one output.
pub struct Duplicator {
    device: ID3D11Device,
    context: ID3D11DeviceContext,
    duplication: IDXGIOutputDuplication,
    pool: Vec<ID3D11Texture2D>,
    next: usize,
    width: u32,
    height: u32,
    desktop_rect: RECT,
    adapter_luid: LUID,
    /// The frames are FP16 scRGB from an output in HDR mode.
    hdr: bool,
    shape_buffer: Vec<u8>,
    holding_frame: bool,
}

impl Duplicator {
    /// Opens the output with this GDI device name, such as `\\.\DISPLAY1`, on
    /// a D3D11 device of the adapter that owns it. With `hdr_frames` set, an
    /// output in HDR mode delivers FP16 scRGB frames. Otherwise Windows maps
    /// HDR content to SDR and every output delivers BGRA frames.
    pub fn open(device_name: &str, hdr_frames: bool) -> Result<Duplicator, CaptureError> {
        let (adapter, output) = find_output(device_name)?;
        let adapter_luid = unsafe { adapter.GetDesc1()?.AdapterLuid };
        let desktop_rect = unsafe { output.GetDesc()?.DesktopCoordinates };
        let hdr_mode = unsafe { output.cast::<IDXGIOutput6>()?.GetDesc1()?.ColorSpace }
            == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        let format = if hdr_frames && hdr_mode { DXGI_FORMAT_R16G16B16A16_FLOAT } else { DXGI_FORMAT_B8G8R8A8_UNORM };
        let mut device = None;
        let mut context = None;
        unsafe {
            D3D11CreateDevice(
                &adapter,
                D3D_DRIVER_TYPE_UNKNOWN,
                HMODULE::default(),
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                Some(&[D3D_FEATURE_LEVEL_11_0]),
                D3D11_SDK_VERSION,
                Some(&mut device),
                None,
                Some(&mut context),
            )?;
        }
        let device = device.expect("D3D11CreateDevice succeeded without a device");
        let context = context.expect("D3D11CreateDevice succeeded without a context");
        let duplication = unsafe { output.DuplicateOutput1(&device, 0, &[format])? };
        let mode = unsafe { duplication.GetDesc().ModeDesc };
        let (width, height) = (mode.Width, mode.Height);
        let pool =
            (0..POOL_SIZE).map(|_| create_texture(&device, width, height, format)).collect::<Result<Vec<_>, _>>()?;
        Ok(Duplicator {
            device,
            context,
            duplication,
            pool,
            next: 0,
            width,
            height,
            desktop_rect,
            adapter_luid,
            hdr: format == DXGI_FORMAT_R16G16B16A16_FLOAT,
            shape_buffer: Vec::new(),
            holding_frame: false,
        })
    }

    pub fn device(&self) -> &ID3D11Device {
        &self.device
    }

    pub fn context(&self) -> &ID3D11DeviceContext {
        &self.context
    }

    pub fn size(&self) -> (u32, u32) {
        (self.width, self.height)
    }

    /// The output's rectangle on the virtual desktop.
    pub fn desktop_rect(&self) -> RECT {
        self.desktop_rect
    }

    pub fn adapter_luid(&self) -> LUID {
        self.adapter_luid
    }

    /// The frames are FP16 scRGB, linear light with BT.709 primaries, from an output in HDR mode.
    pub fn hdr(&self) -> bool {
        self.hdr
    }

    /// Waits up to `timeout_ms` for a new frame or pointer update. Returns
    /// `None` when nothing changed in that time.
    pub fn next_frame(&mut self, timeout_ms: u32) -> Result<Option<Captured>, CaptureError> {
        if self.holding_frame {
            unsafe { self.duplication.ReleaseFrame()? };
            self.holding_frame = false;
        }
        let mut info = DXGI_OUTDUPL_FRAME_INFO::default();
        let mut resource: Option<IDXGIResource> = None;
        match unsafe { self.duplication.AcquireNextFrame(timeout_ms, &mut info, &mut resource) } {
            Ok(()) => {}
            Err(error) if error.code() == DXGI_ERROR_WAIT_TIMEOUT => return Ok(None),
            Err(error) if error.code() == DXGI_ERROR_ACCESS_LOST => return Err(CaptureError::AccessLost),
            Err(error) => return Err(error.into()),
        }
        self.holding_frame = true;
        let capture_us = arc_ipc_win::clock::now_micros();

        let texture = if info.LastPresentTime != 0 && self.image_changed(&info)? {
            let source: ID3D11Texture2D = resource.expect("AcquireNextFrame succeeded without a resource").cast()?;
            let target = self.pool[self.next].clone();
            self.next = (self.next + 1) % self.pool.len();
            unsafe { self.context.CopyResource(&target, &source) };
            Some(target)
        } else {
            None
        };
        let pointer_position = (info.LastMouseUpdateTime != 0).then(|| PointerPosition {
            x: info.PointerPosition.Position.x,
            y: info.PointerPosition.Position.y,
            visible: info.PointerPosition.Visible.as_bool(),
        });
        let pointer_shape =
            if info.PointerShapeBufferSize > 0 { Some(self.pointer_shape(info.PointerShapeBufferSize)?) } else { None };

        // The copy is queued on the GPU, so the frame goes back right away.
        unsafe { self.duplication.ReleaseFrame()? };
        self.holding_frame = false;
        Ok(Some(Captured { texture, capture_us, pointer_position, pointer_shape }))
    }

    /// Dirty and move rectangles tell whether the image changed. A frame
    /// without metadata counts as changed.
    fn image_changed(&self, info: &DXGI_OUTDUPL_FRAME_INFO) -> Result<bool, CaptureError> {
        if info.TotalMetadataBufferSize == 0 {
            return Ok(true);
        }
        let mut moves = vec![
            DXGI_OUTDUPL_MOVE_RECT::default();
            info.TotalMetadataBufferSize as usize / std::mem::size_of::<DXGI_OUTDUPL_MOVE_RECT>() + 1
        ];
        let mut required = 0u32;
        unsafe {
            self.duplication.GetFrameMoveRects(
                std::mem::size_of_val(moves.as_slice()) as u32,
                moves.as_mut_ptr(),
                &mut required,
            )?;
        }
        if required > 0 {
            return Ok(true);
        }
        let mut dirty = vec![RECT::default(); info.TotalMetadataBufferSize as usize / std::mem::size_of::<RECT>() + 1];
        unsafe {
            self.duplication.GetFrameDirtyRects(
                std::mem::size_of_val(dirty.as_slice()) as u32,
                dirty.as_mut_ptr(),
                &mut required,
            )?;
        }
        let count = required as usize / std::mem::size_of::<RECT>();
        Ok(dirty[..count].iter().any(|rect| rect.right > rect.left && rect.bottom > rect.top))
    }

    fn pointer_shape(&mut self, size: u32) -> Result<CursorImage, CaptureError> {
        self.shape_buffer.resize(size as usize, 0);
        let mut required = 0u32;
        let mut info = DXGI_OUTDUPL_POINTER_SHAPE_INFO::default();
        unsafe {
            self.duplication.GetFramePointerShape(
                size,
                self.shape_buffer.as_mut_ptr().cast(),
                &mut required,
                &mut info,
            )?;
        }
        Ok(pointer::convert(&RawShape {
            kind: info.Type,
            width: info.Width,
            height: info.Height,
            pitch: info.Pitch,
            hotspot_x: info.HotSpot.x,
            hotspot_y: info.HotSpot.y,
            data: &self.shape_buffer[..required as usize],
        }))
    }
}

fn create_texture(
    device: &ID3D11Device,
    width: u32,
    height: u32,
    format: DXGI_FORMAT,
) -> Result<ID3D11Texture2D, CaptureError> {
    let desc = D3D11_TEXTURE2D_DESC {
        Width: width,
        Height: height,
        MipLevels: 1,
        ArraySize: 1,
        Format: format,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Usage: D3D11_USAGE_DEFAULT,
        BindFlags: (D3D11_BIND_RENDER_TARGET.0 | D3D11_BIND_SHADER_RESOURCE.0) as u32,
        CPUAccessFlags: 0,
        MiscFlags: 0,
    };
    let mut texture = None;
    unsafe { device.CreateTexture2D(&desc, None, Some(&mut texture))? };
    Ok(texture.expect("CreateTexture2D succeeded without a texture"))
}

/// LUID of the adapter that owns the output with this GDI device name, for
/// probing encoders before any capture starts.
pub fn adapter_luid_of(device_name: &str) -> Result<LUID, CaptureError> {
    let (adapter, _) = find_output(device_name)?;
    Ok(unsafe { adapter.GetDesc1()?.AdapterLuid })
}

/// Finds the adapter and output with this GDI device name.
fn find_output(device_name: &str) -> Result<(IDXGIAdapter1, IDXGIOutput5), CaptureError> {
    let factory: IDXGIFactory1 = unsafe { CreateDXGIFactory1()? };
    let mut adapter_index = 0;
    while let Ok(adapter) = unsafe { factory.EnumAdapters1(adapter_index) } {
        let mut output_index = 0;
        while let Ok(output) = unsafe { adapter.EnumOutputs(output_index) } {
            let desc = unsafe { output.GetDesc()? };
            let end = desc.DeviceName.iter().position(|&unit| unit == 0).unwrap_or(desc.DeviceName.len());
            if String::from_utf16_lossy(&desc.DeviceName[..end]).eq_ignore_ascii_case(device_name) {
                return Ok((adapter, output.cast()?));
            }
            output_index += 1;
        }
        adapter_index += 1;
    }
    Err(CaptureError::NoOutput(device_name.to_string()))
}
