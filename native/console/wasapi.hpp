// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <string>
#include <wrl/client.h>
#include <system_error>

namespace arc::console::wasapi {
using Microsoft::WRL::ComPtr;
inline void check(HRESULT result, const char *operation) {
    if (FAILED(result))
        throw std::system_error(result, std::system_category(), operation);
}
struct Apartment {
    Apartment() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "initialize console audio"); }
    Apartment(const Apartment &) = delete;
    Apartment &operator=(const Apartment &) = delete;
    ~Apartment() { CoUninitialize(); }
};
inline ComPtr<IMMDeviceEnumerator> enumerator() {
    ComPtr<IMMDeviceEnumerator> devices;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)),
          "create audio endpoint enumerator");
    return devices;
}
inline ComPtr<IAudioClient> render_endpoint(const std::string &id) {
    ComPtr<IAudioClient> client;
    std::wstring name(id.size() + 1, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, id.c_str(), -1, name.data(), int(name.size())))
        throw std::system_error(GetLastError(), std::system_category(), "convert audio endpoint ID");
    auto devices = enumerator();
    ComPtr<IMMDevice> device;
    check(devices->GetDevice(name.c_str(), &device), "find render endpoint");
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void **>(client.GetAddressOf())),
          "activate audio endpoint");
    return client;
}
} // namespace arc::console::wasapi
