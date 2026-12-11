// SPDX-License-Identifier: MPL-2.0

//! Clipboard images between Windows bitmaps and PNG with WIC, design document 12.

use windows::Win32::Foundation::HGLOBAL;
use windows::Win32::Graphics::Imaging::{
    CLSID_WICImagingFactory, GUID_ContainerFormatPng, GUID_WICPixelFormat32bppBGRA, IWICImagingFactory, IWICPalette,
    WICBitmapDitherTypeNone, WICBitmapEncoderNoCache, WICBitmapPaletteTypeCustom, WICDecodeMetadataCacheOnDemand,
};
use windows::Win32::System::Com::StructuredStorage::{CreateStreamOnHGlobal, GetHGlobalFromStream};
use windows::Win32::System::Com::{CLSCTX_INPROC_SERVER, CoCreateInstance, STATFLAG_NONAME, STATSTG};
use windows::Win32::System::Memory::{GlobalLock, GlobalUnlock};

const BI_RGB: u32 = 0;
const BI_BITFIELDS: u32 = 3;
const BITMAPINFOHEADER_SIZE: usize = 40;
const BITMAPV5HEADER_SIZE: u32 = 124;
/// `LCS_sRGB`, the color space of PNG data without a profile.
const LCS_SRGB: u32 = 0x7352_4742;
const LCS_GM_IMAGES: u32 = 4;
/// 72 DPI in pixels per meter.
const PIXELS_PER_METER: i32 = 2835;

/// Top-down 32-bit BGRA pixels with straight alpha.
struct Bgra {
    width: u32,
    height: u32,
    pixels: Vec<u8>,
}

/// Encodes a `CF_DIB` or `CF_DIBV5` bitmap as PNG.
pub fn dib_to_png(dib: &[u8]) -> Option<Vec<u8>> {
    let image = dib_to_bgra(dib)?;
    encode_png(&image).inspect_err(|error| tracing::warn!(%error, "PNG encoding failed")).ok()
}

/// Decodes PNG into a bottom-up `CF_DIBV5` bitmap with alpha.
pub fn png_to_dibv5(png: &[u8]) -> Option<Vec<u8>> {
    let image = decode_png(png).inspect_err(|error| tracing::warn!(%error, "PNG decoding failed")).ok()?;
    Some(bgra_to_dibv5(&image))
}

/// Reads uncompressed 24-bit and 32-bit bitmaps, the forms apps put on the clipboard.
fn dib_to_bgra(dib: &[u8]) -> Option<Bgra> {
    let u32_at = |offset: usize| {
        dib.get(offset..offset + 4).map(|bytes| u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]))
    };
    let header_size = u32_at(0)? as usize;
    let width = u32_at(4)? as i32;
    let height = u32_at(8)? as i32;
    let bit_count = dib.get(14..16).map(|bytes| u16::from_le_bytes([bytes[0], bytes[1]]))?;
    let compression = u32_at(16)?;
    let colors_used = u32_at(32)? as usize;
    let supported =
        width > 0 && height != 0 && matches!(bit_count, 24 | 32) && matches!(compression, BI_RGB | BI_BITFIELDS);
    if !supported {
        return None;
    }
    // A plain info header keeps its three color masks after the header.
    let masks = if compression == BI_BITFIELDS && header_size == BITMAPINFOHEADER_SIZE { 12 } else { 0 };
    let offset = header_size + masks + colors_used * 4;
    let width = width as usize;
    let rows = height.unsigned_abs() as usize;
    let bytes_per_pixel = bit_count as usize / 8;
    let stride = (width * bit_count as usize).div_ceil(32) * 4;
    let data = dib.get(offset..offset + stride * rows)?;
    let mut pixels = Vec::with_capacity(width * rows * 4);
    for row in 0..rows {
        // A positive height means the rows are stored bottom-up.
        let source_row = if height > 0 { rows - 1 - row } else { row };
        let line = &data[source_row * stride..source_row * stride + width * bytes_per_pixel];
        for pixel in line.chunks_exact(bytes_per_pixel) {
            pixels.extend_from_slice(&pixel[..3]);
            pixels.push(if bytes_per_pixel == 4 { pixel[3] } else { 255 });
        }
    }
    // Many apps leave the fourth byte of 32-bit bitmaps at 0, which would turn
    // the image fully transparent.
    if bit_count == 32 && pixels.chunks_exact(4).all(|pixel| pixel[3] == 0) {
        pixels.chunks_exact_mut(4).for_each(|pixel| pixel[3] = 255);
    }
    Some(Bgra { width: width as u32, height: rows as u32, pixels })
}

fn factory() -> windows::core::Result<IWICImagingFactory> {
    unsafe { CoCreateInstance(&CLSID_WICImagingFactory, None, CLSCTX_INPROC_SERVER) }
}

fn encode_png(image: &Bgra) -> windows::core::Result<Vec<u8>> {
    let factory = factory()?;
    unsafe {
        let bitmap = factory.CreateBitmapFromMemory(
            image.width,
            image.height,
            &GUID_WICPixelFormat32bppBGRA,
            image.width * 4,
            &image.pixels,
        )?;
        let stream = CreateStreamOnHGlobal(HGLOBAL::default(), true)?;
        let encoder = factory.CreateEncoder(&GUID_ContainerFormatPng, std::ptr::null())?;
        encoder.Initialize(&stream, WICBitmapEncoderNoCache)?;
        let mut frame = None;
        let mut options = None;
        encoder.CreateNewFrame(&mut frame, &mut options)?;
        let frame = frame.ok_or_else(windows::core::Error::from_win32)?;
        frame.Initialize(options.as_ref())?;
        frame.SetSize(image.width, image.height)?;
        let mut format = GUID_WICPixelFormat32bppBGRA;
        frame.SetPixelFormat(&mut format)?;
        frame.WriteSource(&bitmap, std::ptr::null())?;
        frame.Commit()?;
        encoder.Commit()?;

        let mut stat = STATSTG::default();
        stream.Stat(&mut stat, STATFLAG_NONAME)?;
        let memory = GetHGlobalFromStream(&stream)?;
        let pointer = GlobalLock(memory) as *const u8;
        if pointer.is_null() {
            return Err(windows::core::Error::from_win32());
        }
        let bytes = std::slice::from_raw_parts(pointer, stat.cbSize as usize).to_vec();
        let _ = GlobalUnlock(memory);
        Ok(bytes)
    }
}

fn decode_png(png: &[u8]) -> windows::core::Result<Bgra> {
    let factory = factory()?;
    unsafe {
        let stream = factory.CreateStream()?;
        stream.InitializeFromMemory(png)?;
        let decoder = factory.CreateDecoderFromStream(&stream, std::ptr::null(), WICDecodeMetadataCacheOnDemand)?;
        let frame = decoder.GetFrame(0)?;
        let converter = factory.CreateFormatConverter()?;
        converter.Initialize(
            &frame,
            &GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone,
            None::<&IWICPalette>,
            0.0,
            WICBitmapPaletteTypeCustom,
        )?;
        let (mut width, mut height) = (0u32, 0u32);
        converter.GetSize(&mut width, &mut height)?;
        let mut pixels = vec![0u8; width as usize * height as usize * 4];
        converter.CopyPixels(std::ptr::null(), width * 4, &mut pixels)?;
        Ok(Bgra { width, height, pixels })
    }
}

/// Builds a `BITMAPV5HEADER` with BGRA masks, followed by the rows bottom-up.
fn bgra_to_dibv5(image: &Bgra) -> Vec<u8> {
    let stride = image.width as usize * 4;
    let image_size = (stride * image.height as usize) as u32;
    let mut dib = Vec::with_capacity(BITMAPV5HEADER_SIZE as usize + image_size as usize);
    let put_u32 = |dib: &mut Vec<u8>, value: u32| dib.extend_from_slice(&value.to_le_bytes());
    put_u32(&mut dib, BITMAPV5HEADER_SIZE);
    dib.extend_from_slice(&(image.width as i32).to_le_bytes());
    dib.extend_from_slice(&(image.height as i32).to_le_bytes());
    dib.extend_from_slice(&1u16.to_le_bytes());
    dib.extend_from_slice(&32u16.to_le_bytes());
    put_u32(&mut dib, BI_BITFIELDS);
    put_u32(&mut dib, image_size);
    dib.extend_from_slice(&PIXELS_PER_METER.to_le_bytes());
    dib.extend_from_slice(&PIXELS_PER_METER.to_le_bytes());
    put_u32(&mut dib, 0);
    put_u32(&mut dib, 0);
    for mask in [0x00FF_0000, 0x0000_FF00, 0x0000_00FF, 0xFF00_0000] {
        put_u32(&mut dib, mask);
    }
    put_u32(&mut dib, LCS_SRGB);
    // Endpoints and gamma, unused for sRGB.
    dib.extend_from_slice(&[0u8; 36 + 12]);
    put_u32(&mut dib, LCS_GM_IMAGES);
    // Profile data, profile size, and the reserved field.
    for _ in 0..3 {
        put_u32(&mut dib, 0);
    }
    for row in image.pixels.chunks_exact(stride).rev() {
        dib.extend_from_slice(row);
    }
    dib
}
