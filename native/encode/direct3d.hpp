// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <d3d11.h>
#include <system_error>
#include <wrl/client.h>

namespace arc::encode {
using Microsoft::WRL::ComPtr;
inline void check(HRESULT result, const char *operation) {
    if (FAILED(result))
        throw std::system_error(result, std::system_category(), operation);
}
} // namespace arc::encode
