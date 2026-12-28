// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct3d.hpp"
#include "encoder.hpp"
#include <dxgi1_2.h>
#include <map>

namespace arc::encode {
struct Adapter {
    ComPtr<IDXGIAdapter1> gpu;
    DXGI_ADAPTER_DESC1 description;
    UINT index;
    explicit Adapter(LUID luid);
    std::string name() const;
};

enum class Layout { Planes, Y410 };
// One frame in flight. NVENC consumes the three stacked planes through
// CUDA. Intel's 10-bit surface takes a copy of the packed Y410 texture.
class Yuv444 {
    ID3D11Device &device;
    ID3D11DeviceContext &context;
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11UnorderedAccessView> output;
    std::map<ID3D11Texture2D *, ComPtr<ID3D11ShaderResourceView>> inputs;
    UINT width, height;

  public:
    Yuv444(ID3D11Device &, ID3D11DeviceContext &, const Settings &, Layout);
    ID3D11Texture2D &convert(ID3D11Texture2D &picture);
    ID3D11Texture2D &result() const { return *texture.Get(); }
};

std::vector<Candidate> nvenc_encoders(const Adapter &);
std::vector<Candidate> vpl_encoders(const Adapter &);
} // namespace arc::encode
