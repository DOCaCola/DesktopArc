// SPDX-License-Identifier: MPL-2.0
#include "yuv444.hpp"
#include "yuv444_shader.hpp"
#include <d3dcompiler.h>

namespace arc::encode {
Adapter::Adapter(LUID luid) {
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "list encoder GPUs");
    for (index = 0;; ++index) {
        check(factory->EnumAdapters1(index, gpu.ReleaseAndGetAddressOf()), "find the capture adapter");
        check(gpu->GetDesc1(&description), "describe the capture adapter");
        auto id = description.AdapterLuid;
        if (id.LowPart == luid.LowPart && id.HighPart == luid.HighPart)
            return;
    }
}
std::string Adapter::name() const {
    char text[sizeof(description.Description) * 2];
    auto size = WideCharToMultiByte(CP_UTF8, 0, description.Description, -1, text, sizeof(text), nullptr, nullptr);
    return {text, size_t(size ? size - 1 : 0)};
}
Yuv444::Yuv444(ID3D11Device &device, ID3D11DeviceContext &context, const Settings &settings, Layout layout)
    : device(device), context(context), width(settings.coded_width()), height(settings.coded_height()) {
    const bool packed = layout == Layout::Y410;
    const D3D_SHADER_MACRO flags[]{{"PACKED", packed ? "1" : "0"}, {"HDR", settings.hdr ? "1" : "0"},
                                   {"BITS", settings.bit_depth == 10 ? "10" : "8"}, {}};
    ComPtr<ID3DBlob> code, errors;
    auto hr = D3DCompile(yuv444_shader, sizeof(yuv444_shader) - 1, "yuv444.hlsl", flags, nullptr, "main",
                         "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr) && errors)
        throw std::runtime_error(static_cast<const char *>(errors->GetBufferPointer()));
    check(hr, "compile the 4:4:4 conversion shader");
    check(device.CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader),
          "create the 4:4:4 conversion shader");
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = packed ? height : 3 * height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = packed ? DXGI_FORMAT_Y410 : settings.bit_depth == 10 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    check(device.CreateTexture2D(&desc, nullptr, &texture), "create the 4:4:4 texture");
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = packed ? DXGI_FORMAT_R10G10B10A2_UNORM : desc.Format;
    view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    check(device.CreateUnorderedAccessView(texture.Get(), &view, &output), "open the 4:4:4 texture");
}

ID3D11Texture2D &Yuv444::convert(ID3D11Texture2D &picture) {
    auto &view = inputs[&picture];
    if (!view)
        check(device.CreateShaderResourceView(&picture, nullptr, &view), "read the captured picture");
    context.CSSetShader(shader.Get(), nullptr, 0);
    context.CSSetShaderResources(0, 1, view.GetAddressOf());
    context.CSSetUnorderedAccessViews(0, 1, output.GetAddressOf(), nullptr);
    context.Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    ID3D11UnorderedAccessView *no_output = nullptr;
    ID3D11ShaderResourceView *no_input = nullptr;
    context.CSSetUnorderedAccessViews(0, 1, &no_output, nullptr);
    context.CSSetShaderResources(0, 1, &no_input);
    context.CSSetShader(nullptr, nullptr, 0);
    return result();
}
} // namespace arc::encode
