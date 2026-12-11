// SPDX-License-Identifier: MPL-2.0

//! RGB to planar 10-bit 4:4:4 YUV with a compute shader, for NVENC, design document 04.
//!
//! The video processor has no planar 4:4:4 output, and NVENC takes 10-bit
//! 4:4:4 only as planes. The shader writes Y, U, and V one below the other
//! into an R16 texture three times the frame's height, with each 10-bit
//! studio range value in the upper 10 bits. BGRA frames convert in BT.709.
//! FP16 scRGB frames from a display in HDR mode, linear light with BT.709
//! primaries and 1.0 at 80 nits, convert to PQ with BT.2020 primaries, as
//! the video processor converts them for P010.

use std::collections::HashMap;

use windows::Win32::Graphics::Direct3D::Fxc::{D3DCOMPILE_OPTIMIZATION_LEVEL3, D3DCompile};
use windows::Win32::Graphics::Direct3D::{D3D_SHADER_MACRO, ID3DBlob};
use windows::Win32::Graphics::Direct3D11::{
    D3D11_BIND_UNORDERED_ACCESS, D3D11_TEXTURE2D_DESC, D3D11_USAGE_DEFAULT, ID3D11ComputeShader, ID3D11Device,
    ID3D11DeviceContext, ID3D11ShaderResourceView, ID3D11Texture2D, ID3D11UnorderedAccessView,
};
use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_R16_UNORM, DXGI_SAMPLE_DESC};
use windows::core::{Interface, PCSTR, s};

use crate::EncoderSettings;

/// Output textures in flight. The encoder may still read one while the next frame converts.
const OUTPUT_POOL: usize = 2;

/// Threads per group in each direction, as in `numthreads` of the shader.
const GROUP_SIZE: u32 = 8;

const SHADER: &str = r#"
Texture2D<float4> frame : register(t0);
RWTexture2D<unorm float> planes : register(u0);

// A 10-bit code in the upper 10 bits of a 16-bit value.
float code(float value) {
    return round(clamp(value, 0.0, 1023.0)) * 64.0 / 65535.0;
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
    planes.GetDimensions(width, rows);
    uint height = rows / 3;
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
    planes[id.xy] = code(64.0 + 876.0 * y);
    planes[uint2(id.x, id.y + height)] = code(512.0 + 896.0 * cb);
    planes[uint2(id.x, id.y + 2 * height)] = code(512.0 + 896.0 * cr);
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
    pub fn new(
        device: &ID3D11Device,
        context: &ID3D11DeviceContext,
        settings: &EncoderSettings,
    ) -> windows::core::Result<PlanarConverter> {
        let bytecode = compile(settings.hdr)?;
        let bytecode =
            unsafe { std::slice::from_raw_parts(bytecode.GetBufferPointer().cast::<u8>(), bytecode.GetBufferSize()) };
        let mut shader = None;
        unsafe { device.CreateComputeShader(bytecode, None, Some(&mut shader))? };
        let (width, height) = settings.coded_size();
        let mut outputs = Vec::with_capacity(OUTPUT_POOL);
        for _ in 0..OUTPUT_POOL {
            let desc = D3D11_TEXTURE2D_DESC {
                Width: width,
                Height: height * 3,
                MipLevels: 1,
                ArraySize: 1,
                Format: DXGI_FORMAT_R16_UNORM,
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
            unsafe { device.CreateUnorderedAccessView(&texture, None, Some(&mut view))? };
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

    /// Converts a captured texture and returns the R16 texture that holds the three planes.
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

/// Compiles the shader with the system's d3dcompiler_47.dll for frames in HDR mode or BGRA.
fn compile(hdr: bool) -> windows::core::Result<ID3DBlob> {
    let defines = [
        D3D_SHADER_MACRO { Name: s!("HDR"), Definition: if hdr { s!("1") } else { s!("0") } },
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
