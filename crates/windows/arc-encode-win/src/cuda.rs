// SPDX-License-Identifier: MPL-2.0

//! The CUDA driver API for NVENC's 4:4:4 input, design document 04.
//!
//! NVENC's Direct3D 11 input registers no texture that holds 4:4:4 planes,
//! and it takes them from CUDA device memory. The compute shader writes the
//! planes one below the other into an R8 or R16 texture three times the
//! frame's height, and CUDA copies that texture into a pitched buffer of the
//! same layout, which NVENC reads. The NVIDIA driver installs nvcuda.dll,
//! which loads at its first use.

use std::collections::HashMap;
use std::collections::hash_map::Entry;
use std::ffi::c_void;
use std::sync::OnceLock;

use windows::Win32::Foundation::HMODULE;
use windows::Win32::Graphics::Direct3D11::ID3D11Texture2D;
use windows::Win32::Graphics::Dxgi::IDXGIAdapter;
use windows::Win32::System::LibraryLoader::{GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW};
use windows::core::{Interface, PCSTR, s, w};

use crate::EncodeError;

type CuResult = i32;
type CuDevice = i32;
type CuContext = *mut c_void;
pub type CuDevicePtr = u64;
type CuArray = *mut c_void;
type CuGraphicsResource = *mut c_void;
type CuStream = *mut c_void;

const CUDA_SUCCESS: CuResult = 0;
const CU_CTX_SCHED_BLOCKING_SYNC: u32 = 4;
const CU_GRAPHICS_REGISTER_FLAGS_NONE: u32 = 0;
const CU_MEMORYTYPE_DEVICE: u32 = 2;
const CU_MEMORYTYPE_ARRAY: u32 = 3;
/// The widest access to the buffer, which sets the alignment of its pitch.
const ELEMENT_BYTES: u32 = 16;

/// `CUDA_MEMCPY2D` of the CUDA driver API.
#[repr(C)]
struct Memcpy2D {
    src_x_in_bytes: usize,
    src_y: usize,
    src_memory_type: u32,
    src_host: *const c_void,
    src_device: CuDevicePtr,
    src_array: CuArray,
    src_pitch: usize,
    dst_x_in_bytes: usize,
    dst_y: usize,
    dst_memory_type: u32,
    dst_host: *mut c_void,
    dst_device: CuDevicePtr,
    dst_array: CuArray,
    dst_pitch: usize,
    width_in_bytes: usize,
    height: usize,
}

/// The functions of nvcuda.dll that the encoder calls.
struct Api {
    ctx_create: unsafe extern "system" fn(*mut CuContext, u32, CuDevice) -> CuResult,
    ctx_destroy: unsafe extern "system" fn(CuContext) -> CuResult,
    ctx_push_current: unsafe extern "system" fn(CuContext) -> CuResult,
    ctx_pop_current: unsafe extern "system" fn(*mut CuContext) -> CuResult,
    d3d11_get_device: unsafe extern "system" fn(*mut CuDevice, *mut c_void) -> CuResult,
    mem_alloc_pitch: unsafe extern "system" fn(*mut CuDevicePtr, *mut usize, usize, usize, u32) -> CuResult,
    mem_free: unsafe extern "system" fn(CuDevicePtr) -> CuResult,
    memcpy_2d: unsafe extern "system" fn(*const Memcpy2D) -> CuResult,
    graphics_register: unsafe extern "system" fn(*mut CuGraphicsResource, *mut c_void, u32) -> CuResult,
    graphics_unregister: unsafe extern "system" fn(CuGraphicsResource) -> CuResult,
    graphics_map: unsafe extern "system" fn(u32, *mut CuGraphicsResource, CuStream) -> CuResult,
    graphics_unmap: unsafe extern "system" fn(u32, *mut CuGraphicsResource, CuStream) -> CuResult,
    graphics_mapped_array: unsafe extern "system" fn(*mut CuArray, CuGraphicsResource, u32, u32) -> CuResult,
}

fn api() -> Result<&'static Api, EncodeError> {
    static API: OnceLock<Result<Api, String>> = OnceLock::new();
    API.get_or_init(load).as_ref().map_err(|reason| EncodeError::CudaUnavailable(reason.clone()))
}

/// Loads nvcuda.dll and initializes CUDA. The library stays loaded for the life of the process.
fn load() -> Result<Api, String> {
    let library = unsafe { LoadLibraryExW(w!("nvcuda.dll"), None, LOAD_LIBRARY_SEARCH_SYSTEM32) }
        .map_err(|error| format!("nvcuda.dll did not load: {error}"))?;
    let init: unsafe extern "system" fn(u32) -> CuResult = symbol(library, s!("cuInit"))?;
    let status = unsafe { init(0) };
    if status != CUDA_SUCCESS {
        return Err(format!("cuInit failed with status {status}"));
    }
    Ok(Api {
        ctx_create: symbol(library, s!("cuCtxCreate_v2"))?,
        ctx_destroy: symbol(library, s!("cuCtxDestroy_v2"))?,
        ctx_push_current: symbol(library, s!("cuCtxPushCurrent_v2"))?,
        ctx_pop_current: symbol(library, s!("cuCtxPopCurrent_v2"))?,
        d3d11_get_device: symbol(library, s!("cuD3D11GetDevice"))?,
        mem_alloc_pitch: symbol(library, s!("cuMemAllocPitch_v2"))?,
        mem_free: symbol(library, s!("cuMemFree_v2"))?,
        memcpy_2d: symbol(library, s!("cuMemcpy2D_v2"))?,
        graphics_register: symbol(library, s!("cuGraphicsD3D11RegisterResource"))?,
        graphics_unregister: symbol(library, s!("cuGraphicsUnregisterResource"))?,
        graphics_map: symbol(library, s!("cuGraphicsMapResources"))?,
        graphics_unmap: symbol(library, s!("cuGraphicsUnmapResources"))?,
        graphics_mapped_array: symbol(library, s!("cuGraphicsSubResourceGetMappedArray"))?,
    })
}

/// A function of the library as the function pointer type `F`, which must match the function's signature.
fn symbol<F>(library: HMODULE, name: PCSTR) -> Result<F, String> {
    let function = unsafe { GetProcAddress(library, name) }
        .ok_or_else(|| format!("nvcuda.dll lacks {}", String::from_utf8_lossy(unsafe { name.as_bytes() })))?;
    Ok(unsafe { std::mem::transmute_copy(&function) })
}

fn check(status: CuResult, step: &'static str) -> Result<(), EncodeError> {
    if status == CUDA_SUCCESS { Ok(()) } else { Err(EncodeError::Cuda { step, status }) }
}

/// A CUDA context on the GPU of a DXGI adapter.
pub struct Context {
    api: &'static Api,
    context: CuContext,
}

impl Context {
    pub fn new(adapter: &IDXGIAdapter) -> Result<Context, EncodeError> {
        let api = api()?;
        let mut device = 0;
        check(unsafe { (api.d3d11_get_device)(&mut device, adapter.as_raw()) }, "finding the adapter's CUDA device")?;
        let mut context = std::ptr::null_mut();
        check(unsafe { (api.ctx_create)(&mut context, CU_CTX_SCHED_BLOCKING_SYNC, device) }, "creating a context")?;
        let context = Context { api, context };
        // A new context is current on the creating thread. Every use pushes it on the thread it runs on.
        let mut popped = std::ptr::null_mut();
        check(unsafe { (api.ctx_pop_current)(&mut popped) }, "releasing the context")?;
        Ok(context)
    }

    /// The `CUcontext`, the device of an NVENC session on CUDA.
    pub fn raw(&self) -> *mut c_void {
        self.context
    }

    /// Runs `work` with the context current on this thread.
    fn with<T>(&self, work: impl FnOnce(&'static Api) -> Result<T, EncodeError>) -> Result<T, EncodeError> {
        check(unsafe { (self.api.ctx_push_current)(self.context) }, "making the context current")?;
        let result = work(self.api);
        let mut popped = std::ptr::null_mut();
        check(unsafe { (self.api.ctx_pop_current)(&mut popped) }, "releasing the context")?;
        result
    }
}

impl Drop for Context {
    fn drop(&mut self) {
        let status = unsafe { (self.api.ctx_destroy)(self.context) };
        if status != CUDA_SUCCESS {
            tracing::warn!(status, "CUDA context stayed alive");
        }
    }
}

/// A pitched buffer in device memory that receives the planes from the converter's textures.
pub struct Planes {
    buffer: CuDevicePtr,
    pitch: usize,
    row_bytes: usize,
    rows: usize,
    /// The converter's textures, registered with CUDA at their first copy
    /// and held while registered.
    textures: HashMap<usize, (ID3D11Texture2D, CuGraphicsResource)>,
    /// Declared last, so the context outlives what belongs to it.
    context: Context,
}

impl Planes {
    /// A buffer of `rows` rows of `width` samples of `sample_bytes` each.
    pub fn new(context: Context, width: u32, rows: u32, sample_bytes: u32) -> Result<Planes, EncodeError> {
        let row_bytes = (width * sample_bytes) as usize;
        let rows = rows as usize;
        let (buffer, pitch) = context.with(|api| {
            let mut buffer = 0;
            let mut pitch = 0;
            check(
                unsafe { (api.mem_alloc_pitch)(&mut buffer, &mut pitch, row_bytes, rows, ELEMENT_BYTES) },
                "allocating the planes",
            )?;
            Ok((buffer, pitch))
        })?;
        Ok(Planes { buffer, pitch, row_bytes, rows, textures: HashMap::new(), context })
    }

    pub fn context(&self) -> &Context {
        &self.context
    }

    pub fn buffer(&self) -> CuDevicePtr {
        self.buffer
    }

    /// Bytes from the start of one row to the start of the next.
    pub fn pitch(&self) -> usize {
        self.pitch
    }

    /// Copies the planes from a converter texture. Mapping the texture
    /// waits for the Direct3D work that wrote it, and the copy finishes
    /// before the call returns.
    pub fn copy(&mut self, texture: &ID3D11Texture2D) -> Result<(), EncodeError> {
        let textures = &mut self.textures;
        let (buffer, pitch, row_bytes, rows) = (self.buffer, self.pitch, self.row_bytes, self.rows);
        self.context.with(|api| {
            let resource = match textures.entry(texture.as_raw() as usize) {
                Entry::Occupied(entry) => entry.get().1,
                Entry::Vacant(entry) => {
                    let mut resource = std::ptr::null_mut();
                    check(
                        unsafe {
                            (api.graphics_register)(&mut resource, texture.as_raw(), CU_GRAPHICS_REGISTER_FLAGS_NONE)
                        },
                        "registering a texture",
                    )?;
                    entry.insert((texture.clone(), resource)).1
                }
            };
            let mut resources = [resource];
            check(unsafe { (api.graphics_map)(1, resources.as_mut_ptr(), std::ptr::null_mut()) }, "mapping a texture")?;
            let mut array = std::ptr::null_mut();
            let copied =
                check(unsafe { (api.graphics_mapped_array)(&mut array, resource, 0, 0) }, "reading a mapped texture")
                    .and_then(|()| {
                        let copy = Memcpy2D {
                            src_x_in_bytes: 0,
                            src_y: 0,
                            src_memory_type: CU_MEMORYTYPE_ARRAY,
                            src_host: std::ptr::null(),
                            src_device: 0,
                            src_array: array,
                            src_pitch: 0,
                            dst_x_in_bytes: 0,
                            dst_y: 0,
                            dst_memory_type: CU_MEMORYTYPE_DEVICE,
                            dst_host: std::ptr::null_mut(),
                            dst_device: buffer,
                            dst_array: std::ptr::null_mut(),
                            dst_pitch: pitch,
                            width_in_bytes: row_bytes,
                            height: rows,
                        };
                        check(unsafe { (api.memcpy_2d)(&copy) }, "copying the planes")
                    });
            let unmapped = check(
                unsafe { (api.graphics_unmap)(1, resources.as_mut_ptr(), std::ptr::null_mut()) },
                "unmapping a texture",
            );
            copied.and(unmapped)
        })
    }
}

impl Drop for Planes {
    fn drop(&mut self) {
        let released = self.context.with(|api| {
            for (_, resource) in self.textures.values() {
                check(unsafe { (api.graphics_unregister)(*resource) }, "unregistering a texture")?;
            }
            check(unsafe { (api.mem_free)(self.buffer) }, "freeing the planes")
        });
        if let Err(error) = released {
            tracing::warn!(%error, "CUDA planes stayed allocated");
        }
    }
}
