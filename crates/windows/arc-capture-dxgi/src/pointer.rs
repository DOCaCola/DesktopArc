// SPDX-License-Identifier: MPL-2.0

//! Conversion of Desktop Duplication pointer shapes, design document 11.
//!
//! Every shape becomes ARGB with an optional 1-bit inversion mask, keyed by a
//! 64-bit hash, so the host sends the pixels of a shape only once.

/// Shape types of `DXGI_OUTDUPL_POINTER_SHAPE_TYPE`.
pub const SHAPE_MONOCHROME: u32 = 1;
pub const SHAPE_COLOR: u32 = 2;
pub const SHAPE_MASKED_COLOR: u32 = 4;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CursorImage {
    pub hash: u64,
    pub width: u32,
    pub height: u32,
    pub hotspot_x: i32,
    pub hotspot_y: i32,
    /// Width times height pixels in A, R, G, B order with premultiplied
    /// alpha, as Desktop Duplication delivers color shapes.
    pub argb: Vec<u8>,
    /// One bit per pixel, most significant bit first, rows padded to whole
    /// bytes. Empty when no pixel inverts.
    pub inversion_mask: Vec<u8>,
}

/// Raw shape as Desktop Duplication reports it.
pub struct RawShape<'a> {
    pub kind: u32,
    pub width: u32,
    /// For monochrome shapes this covers the AND mask and the XOR mask, twice the cursor height.
    pub height: u32,
    pub pitch: u32,
    pub hotspot_x: i32,
    pub hotspot_y: i32,
    pub data: &'a [u8],
}

struct Builder {
    width: u32,
    argb: Vec<u8>,
    mask: Vec<u8>,
    inverts: bool,
}

impl Builder {
    fn new(width: u32, height: u32) -> Builder {
        let mask_stride = width.div_ceil(8) as usize;
        Builder {
            width,
            argb: vec![0; (width * height * 4) as usize],
            mask: vec![0; mask_stride * height as usize],
            inverts: false,
        }
    }

    fn set(&mut self, x: u32, y: u32, [a, r, g, b]: [u8; 4]) {
        let at = ((y * self.width + x) * 4) as usize;
        self.argb[at..at + 4].copy_from_slice(&[a, r, g, b]);
    }

    fn invert(&mut self, x: u32, y: u32) {
        let stride = self.width.div_ceil(8);
        self.mask[(y * stride + x / 8) as usize] |= 0x80 >> (x % 8);
        self.inverts = true;
    }
}

const TRANSPARENT: [u8; 4] = [0, 0, 0, 0];

pub fn convert(shape: &RawShape<'_>) -> CursorImage {
    let height = if shape.kind == SHAPE_MONOCHROME { shape.height / 2 } else { shape.height };
    let mut builder = Builder::new(shape.width, height);
    let pitch = shape.pitch as usize;
    for y in 0..height {
        for x in 0..shape.width {
            match shape.kind {
                SHAPE_MONOCHROME => {
                    let bit = |row: u32| shape.data[row as usize * pitch + (x / 8) as usize] & (0x80 >> (x % 8)) != 0;
                    match (bit(y), bit(y + height)) {
                        (false, false) => builder.set(x, y, [255, 0, 0, 0]),
                        (false, true) => builder.set(x, y, [255, 255, 255, 255]),
                        (true, false) => builder.set(x, y, TRANSPARENT),
                        (true, true) => builder.invert(x, y),
                    }
                }
                SHAPE_COLOR => {
                    let at = y as usize * pitch + x as usize * 4;
                    let [b, g, r, a] = [shape.data[at], shape.data[at + 1], shape.data[at + 2], shape.data[at + 3]];
                    builder.set(x, y, [a, r, g, b]);
                }
                _ => {
                    // Masked color: an alpha byte of 0 replaces the screen
                    // pixel, 0xFF combines it with XOR. XOR with black leaves
                    // the screen as it is, and any other XOR color counts as inverting.
                    let at = y as usize * pitch + x as usize * 4;
                    let [b, g, r, mask] = [shape.data[at], shape.data[at + 1], shape.data[at + 2], shape.data[at + 3]];
                    if mask == 0 {
                        builder.set(x, y, [255, r, g, b]);
                    } else if (r, g, b) != (0, 0, 0) {
                        builder.invert(x, y);
                    }
                }
            }
        }
    }
    let inversion_mask = if builder.inverts { builder.mask } else { Vec::new() };
    let hash = hash_shape(shape.width, height, shape.hotspot_x, shape.hotspot_y, &builder.argb, &inversion_mask);
    CursorImage {
        hash,
        width: shape.width,
        height,
        hotspot_x: shape.hotspot_x,
        hotspot_y: shape.hotspot_y,
        argb: builder.argb,
        inversion_mask,
    }
}

const FNV_OFFSET: u64 = 0xcbf2_9ce4_8422_2325;
const FNV_PRIME: u64 = 0x0000_0100_0000_01b3;

/// FNV-1a over the size, hotspot, pixels, and mask.
fn hash_shape(width: u32, height: u32, hotspot_x: i32, hotspot_y: i32, argb: &[u8], mask: &[u8]) -> u64 {
    let parts: [&[u8]; 6] =
        [&width.to_le_bytes(), &height.to_le_bytes(), &hotspot_x.to_le_bytes(), &hotspot_y.to_le_bytes(), argb, mask];
    parts.iter().fold(FNV_OFFSET, |hash, part| extend_hash(hash, part))
}

/// Continues a shape's FNV-1a hash over more bytes, for properties that
/// change how the shape shows, such as the scale it was drawn for.
pub fn extend_hash(hash: u64, bytes: &[u8]) -> u64 {
    bytes.iter().fold(hash, |hash, byte| (hash ^ *byte as u64).wrapping_mul(FNV_PRIME))
}
