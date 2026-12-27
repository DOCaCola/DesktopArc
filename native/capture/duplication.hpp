// SPDX-License-Identifier: MPL-2.0
// Desktop Duplication of one output. Each frame is copied to a texture and
// goes back to Windows at once. The pointer arrives with the frames.
#pragma once
#include "capture.hpp"
#include <array>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <string>
#include <wrl/client.h>

namespace arc::capture {
using Microsoft::WRL::ComPtr;
class Duplicator : public Capture {
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutputDuplication> duplication;
    // The encoder reads one while the next picture arrives in the other.
    std::array<ComPtr<ID3D11Texture2D>, 2> pictures;
    size_t next = 0;
    DXGI_OUTPUT_DESC1 output;
    LUID adapter_;
    D3D11_TEXTURE2D_DESC format{};
    bool changed(const DXGI_OUTDUPL_FRAME_INFO &) const;
    CursorImage shape(UINT size) const;

  public:
    // Takes the GDI name of the output, such as \\.\DISPLAY1. With hdr an
    // output in HDR mode gives pictures in floats. Otherwise Windows converts
    // them to BGRA.
    Duplicator(const std::wstring &name, bool hdr);
    ID3D11Device &device() const override { return *device_.Get(); }
    ID3D11DeviceContext &context() const override { return *context_.Get(); }
    LUID adapter() const { return adapter_; }
    uint32_t width() const override { return format.Width; }
    uint32_t height() const override { return format.Height; }
    // The place of the output on the virtual desktop
    RECT area() const { return output.DesktopCoordinates; }
    bool hdr() const override { return format.Format == DXGI_FORMAT_R16G16B16A16_FLOAT; }
    std::optional<Captured> next_frame(uint32_t timeout_ms) override;
    bool device_lost() const override { return FAILED(device_->GetDeviceRemovedReason()); }
};
// The adapter of an output, to look for encoders before the capture starts
LUID adapter_of(const std::wstring &name);
} // namespace arc::capture
