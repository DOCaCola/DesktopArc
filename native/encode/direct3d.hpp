// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <d3d11_4.h>
#include <system_error>
#include <wrl/client.h>

namespace arc::encode {
using Microsoft::WRL::ComPtr;
inline void check(HRESULT result, const char *operation) {
    if (FAILED(result))
        throw std::system_error(result, std::system_category(), operation);
}
// Capture can issue copies on the immediate context while an encoder
// thread or the driver still uses it, including during CUDA interop.
inline void share_context(ID3D11DeviceContext &context) {
    ComPtr<ID3D11Multithread> sharing;
    check(context.QueryInterface(IID_PPV_ARGS(&sharing)), "share the D3D11 context with the encoder");
    sharing->SetMultithreadProtected(TRUE);
}
} // namespace arc::encode
