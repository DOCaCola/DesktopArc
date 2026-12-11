// SPDX-License-Identifier: MPL-2.0

//! RGB to 4:4:4 YUV with a compute shader, for NVENC and Intel VPL, design document 04.
//!
//! The video processor has no 10-bit 4:4:4 output, and on NVIDIA GPUs no
//! 8-bit 4:4:4 output either. NVENC takes 4:4:4 as planes, which the shader
//! writes one below the other into a texture three times the frame's
//! height, an R8 texture with 8-bit studio range values or an R16 texture
//! with each 10-bit studio range value in the upper 10 bits. CUDA copies
//! the texture into the device memory NVENC reads.
//! Intel VPL takes 10-bit 4:4:4 as Y410, one 32-bit pixel with 10 bits each
//! of U, Y, and V, which the shader writes through a R10G10B10A2 view. BGRA
//! frames convert in BT.709. FP16 scRGB frames from a display in HDR mode,
//! linear light with BT.709 primaries and 1.0 at 80 nits, convert to PQ with
//! BT.2020 primaries, as the video processor converts them for P010.

use std::collections::HashMap;

use windows::Win32::Graphics::Direct3D::Fxc::{D3DCOMPILE_OPTIMIZATION_LEVEL3, D3DCompile};
use windows::Win32::Graphics::Direct3D::{D3D_SHADER_MACRO, ID3DBlob};
use windows::Win32::Graphics::Direct3D11::{
    D3D11_BIND_UNORDERED_ACCESS, D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW, D3D11_TEX2D_UAV,
    D3D11_TEXTURE2D_DESC, D3D11_UAV_DIMENSION_TEXTURE2D, D3D11_UNORDERED_ACCESS_VIEW_DESC,
    D3D11_UNORDERED_ACCESS_VIEW_DESC_0, D3D11_USAGE_DEFAULT, ID3D11ComputeShader, ID3D11Device, ID3D11DeviceContext,
    ID3D11ShaderResourceView, ID3D11Texture2D, ID3D11UnorderedAccessView,
};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_FORMAT, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_Y410,
    DXGI_SAMPLE_DESC,
};
use windows::core::{Interface, PCSTR, s};

use crate::EncoderSettings;

/// Output textures in flight. The encoder may still read one while the next frame converts.
const OUTPUT_POOL: usize = 2;

/// Threads per group in each direction, as in `numthreads` of the shader.
const GROUP_SIZE: u32 = 8;

/// How the converter lays out the picture.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Layout {
    /// Y, U, and V planes in one R8 or R16 texture, for NVENC.
    Planes,
    /// Packed Y410 pixels, for Intel VPL in 10-bit.
    Y410,
}

const SHADER: &str = r#"
Texture2D<float4> frame : register(t0);
#if PACKED
// The view of a Y410 texture reads U, Y, and V as red, green, and blue.
RWTexture2D<unorm float4> picture : register(u0);
#else
RWTexture2D<unorm float> picture : register(u0);
#endif

#if BITS == 8
// The 8-bit code of a 10-bit studio range value.
float code(float value) {
    return round(clamp(value / 4.0, 0.0, 255.0)) / 255.0;
}
#else
// A 10-bit code in the upper 10 bits of a 16-bit value.
float code(float value) {
    return round(clamp(value, 0.0, 1023.0)) * 64.0 / 65535.0;
}
#endif

// A 10-bit code in a 10-bit channel.
float packed(float value) {
    return round(clamp(value, 0.0, 1023.0)) / 1023.0;
}

// SMPTE ST 2084 from nits.
float3 pq(float3 nits) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 l = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * l) / (1.0 + c3 * l), m2);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint width;
    uint rows;
    picture.GetDimensions(width, rows);
#if PACKED
    uint height = rows;
#else
    uint height = rows / 3;
#endif
    if (id.x >= width || id.y >= height) {
        return;
    }
    float3 rgb = frame[id.xy].rgb;
#if HDR
    const float3x3 bt709_to_bt2020 = {
        0.6274040, 0.3292820, 0.0433136,
        0.0690970, 0.9195400, 0.0113612,
        0.0163916, 0.0880132, 0.8955950
    };
    rgb = pq(mul(bt709_to_bt2020, rgb) * 80.0);
    const float kr = 0.2627;
    const float kb = 0.0593;
#else
    rgb = saturate(rgb);
    const float kr = 0.2126;
    const float kb = 0.0722;
#endif
    float y = kr * rgb.r + (1.0 - kr - kb) * rgb.g + kb * rgb.b;
    float cb = (rgb.b - y) / (2.0 * (1.0 - kb));
    float cr = (rgb.r - y) / (2.0 * (1.0 - kr));
#if PACKED
    picture[id.xy] = float4(packed(512.0 + 896.0 * cb), packed(64.0 + 876.0 * y), packed(512.0 + 896.0 * cr), 1.0);
#else
    picture[id.xy] = code(64.0 + 876.0 * y);
    picture[uint2(id.x, id.y + height)] = code(512.0 + 896.0 * cb);
    picture[uint2(id.x, id.y + 2 * height)] = code(512.0 + 896.0 * cr);
#endif
}
"#;

pub struct PlanarConverter {
    device: ID3D11Device,
    context: ID3D11DeviceContext,
    shader: ID3D11ComputeShader,
    size: (u32, u32),
    outputs: Vec<(ID3D11Texture2D, ID3D11UnorderedAccessView)>,
    next: usize,
    input_views: HashMap<usize, ID3D11ShaderResourceView>,
}

impl PlanarConverter {
    /// Whether a compute shader on the device writes the layout's texture in the bit depth.
    pub fn supports(device: &ID3D11Device, layout: Layout, bit_depth: u32) -> windows::core::Result<bool> {
        let support = unsafe { device.CheckFormatSupport(texture_format(layout, bit_depth))? };
        Ok(support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW.0 as u32 != 0)
    }

    pub fn new(
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
        layout: Layout,
    ) -> windows::core::Result<PlanarConverter> {
        let bytecode = compile(settings, layout)?;
        let bytecode =
            unsafe { std::slice::from_raw_parts(bytecode.GetBufferPointer().cast::<u8>(), bytecode.GetBufferSize()) };
        let mut shader = None;
        unsafe { device.CreateComputeShader(bytecode, None, Some(&mut shader))? };
        let (width, height) = settings.coded_size();
        let format = texture_format(layout, settings.bit_depth);
        let (rows, view_format) = match layout {
            Layout::Planes => (height * 3, None),
            Layout::Y410 => (height, Some(DXGI_FORMAT_R10G10B10A2_UNORM)),
        };
        let view_desc = view_format.map(|format| D3D11_UNORDERED_ACCESS_VIEW_DESC {
            Format: format,
            ViewDimension: D3D11_UAV_DIMENSION_TEXTURE2D,
            Anonymous: D3D11_UNORDERED_ACCESS_VIEW_DESC_0 { Texture2D: D3D11_TEX2D_UAV { MipSlice: 0 } },
        });
        let mut outputs = Vec::with_capacity(OUTPUT_POOL);
        for _ in 0..OUTPUT_POOL {
            let desc = D3D11_TEXTURE2D_DESC {
                Width: width,
                Height: rows,
                MipLevels: 1,
                ArraySize: 1,
                Format: format,
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                Usage: D3D11_USAGE_DEFAULT,
                BindFlags: D3D11_BIND_UNORDERED_ACCESS.0 as u32,
                CPUAccessFlags: 0,
                MiscFlags: 0,
            };
            let mut texture = None;
            unsafe { device.CreateTexture2D(&desc, None, Some(&mut texture))? };
            let texture = texture.expect("CreateTexture2D succeeded without a texture");
            let mut view = None;
            unsafe {
                device.CreateUnorderedAccessView(
                    &texture,
                    view_desc.as_ref().map(|desc| desc as *const _),
                    Some(&mut view),
                )?
            };
            outputs.push((texture, view.expect("CreateUnorderedAccessView succeeded without a view")));
        }
        Ok(PlanarConverter {
            device: device.clone(),
            context: context.clone(),
            shader: shader.expect("CreateComputeShader succeeded without a shader"),
            size: (width, height),
            outputs,
            next: 0,
            input_views: HashMap::new(),
        })
    }

    /// Converts a captured texture and returns the texture that holds the picture.
    pub fn convert(&mut self, input: &ID3D11Texture2D) -> windows::core::Result<ID3D11Texture2D> {
        let key = input.as_raw() as usize;
        if !self.input_views.contains_key(&key) {
            let mut view = None;
            unsafe { self.device.CreateShaderResourceView(input, None, Some(&mut view))? };
            self.input_views.insert(key, view.expect("CreateShaderResourceView succeeded without a view"));
        }
        let input_view = self.input_views[&key].clone();
        let (texture, output_view) = &self.outputs[self.next];
        self.next = (self.next + 1) % self.outputs.len();
        let (width, height) = self.size;
        unsafe {
            self.context.CSSetShader(&self.shader, None);
            self.context.CSSetShaderResources(0, Some(&[Some(input_view)]));
            self.context.CSSetUnorderedAccessViews(0, 1, Some(&Some(output_view.clone())), None);
            self.context.Dispatch(width.div_ceil(GROUP_SIZE), height.div_ceil(GROUP_SIZE), 1);
            // Capture writes the input again and the encoder reads the output, so neither stays bound.
            self.context.CSSetShaderResources(0, Some(&[None]));
            self.context.CSSetUnorderedAccessViews(0, 1, Some(&None), None);
        }
        Ok(texture.clone())
    }
}

fn texture_format(layout: Layout, bit_depth: u32) -> DXGI_FORMAT {
    match (layout, bit_depth) {
        (Layout::Planes, 8) => DXGI_FORMAT_R8_UNORM,
        (Layout::Planes, _) => DXGI_FORMAT_R16_UNORM,
        (Layout::Y410, _) => DXGI_FORMAT_Y410,
    }
}

/// Compiles the shader with the system's d3dcompiler_47.dll for frames in
/// HDR mode or BGRA, for the layout, and for the bit depth.
fn compile(settings: &EncoderSettings, layout: Layout) -> windows::core::Result<ID3DBlob> {
    let defines = [
        D3D_SHADER_MACRO { Name: s!("HDR"), Definition: if settings.hdr { s!("1") } else { s!("0") } },
        D3D_SHADER_MACRO { Name: s!("PACKED"), Definition: if layout == Layout::Y410 { s!("1") } else { s!("0") } },
        D3D_SHADER_MACRO { Name: s!("BITS"), Definition: if settings.bit_depth > 8 { s!("10") } else { s!("8") } },
        D3D_SHADER_MACRO { Name: PCSTR::null(), Definition: PCSTR::null() },
    ];
    let mut code = None;
    let mut errors = None;
    let result = unsafe {
        D3DCompile(
            SHADER.as_ptr().cast(),
            SHADER.len(),
            s!("planar.hlsl"),
            Some(defines.as_ptr()),
            None,
            s!("main"),
            s!("cs_5_0"),
            D3DCOMPILE_OPTIMIZATION_LEVEL3,
            0,
            &mut code,
            Some(&mut errors),
        )
    };
    if let Err(error) = result {
        let message = errors.map_or_else(String::new, |errors| {
            let text =
                unsafe { std::slice::from_raw_parts(errors.GetBufferPointer().cast::<u8>(), errors.GetBufferSize()) };
            String::from_utf8_lossy(text).into_owned()
        });
        return Err(windows::core::Error::new(error.code(), format!("the 4:4:4 shader did not compile: {message}")));
    }
    Ok(code.expect("D3DCompile succeeded without code"))
}
