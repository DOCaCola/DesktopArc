// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct3d.hpp"
#include "encoder.hpp"
#include <array>
#include <d3d11_1.h>
#include <map>

namespace arc::encode {
// Converts pictures to YUV on the GPU, with NV12 for 8 bits, P010 for 10 bits
// and AYUV for 4:4:4. It crops an odd last row or column and does not scale.
class Converter {
    struct Result {
        ComPtr<ID3D11Texture2D> picture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
    };
    ComPtr<ID3D11VideoDevice> device;
    ComPtr<ID3D11VideoContext1> context;
    ComPtr<ID3D11VideoProcessorEnumerator1> formats;
    ComPtr<ID3D11VideoProcessor> processor;
    // The encoder can still read one while the next picture arrives.
    std::array<Result, 2> results;
    size_t next = 0;
    // The capture uses the same few pictures again.
    std::map<ID3D11Texture2D *, ComPtr<ID3D11VideoProcessorInputView>> inputs;

  public:
    // Throws if the video processor lacks the conversion.
    Converter(ID3D11Device &device, ID3D11DeviceContext &context, const Settings &settings);
    ID3D11Texture2D &convert(ID3D11Texture2D &picture);
};
bool can_convert(ID3D11Device &device, const Settings &settings);
} // namespace arc::encode
