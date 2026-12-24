// SPDX-License-Identifier: MPL-2.0
#include "endpoints.hpp"
#include "wasapi.hpp"
#include <propsys.h>
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>
#include <memory>

namespace arc::console {
namespace {
using namespace wasapi;

std::string utf8(PCWSTR text) {
    auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, nullptr, 0, nullptr, nullptr);
    if (!count)
        throw std::system_error(GetLastError(), std::system_category(), "measure endpoint name");
    std::string result(count, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, result.data(), count, nullptr, nullptr))
        throw std::system_error(GetLastError(), std::system_category(), "convert endpoint name");
    result.pop_back();
    return result;
}
std::string device_id(IMMDevice &device) {
    LPWSTR text;
    check(device.GetId(&text), "read audio endpoint ID");
    std::unique_ptr<WCHAR, decltype(&CoTaskMemFree)> id(text, CoTaskMemFree);
    return utf8(id.get());
}
std::string property(IPropertyStore &store, const PROPERTYKEY &key) {
    struct Value {
        PROPVARIANT value{};
        ~Value() { PropVariantClear(&value); }
    } data;
    check(store.GetValue(key, &data.value), "read audio endpoint property");
    if (data.value.vt == VT_EMPTY)
        return {};
    if (data.value.vt != VT_LPWSTR)
        throw std::system_error(ERROR_INVALID_DATA, std::system_category(), "audio endpoint property type");
    return utf8(data.value.pwszVal);
}
std::vector<AudioDevice> list(IMMDeviceEnumerator &devices, EDataFlow flow) {
    ComPtr<IMMDeviceCollection> collection;
    check(devices.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection), "list active audio endpoints");
    UINT count;
    check(collection->GetCount(&count), "count active audio endpoints");
    std::vector<AudioDevice> endpoints;
    endpoints.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        check(collection->Item(i, &device), "select audio endpoint");
        ComPtr<IPropertyStore> properties;
        check(device->OpenPropertyStore(STGM_READ, &properties), "open audio endpoint properties");
        endpoints.push_back({device_id(*device.Get()), property(*properties.Get(), PKEY_Device_FriendlyName),
                             property(*properties.Get(), PKEY_DeviceInterface_FriendlyName)});
    }
    return endpoints;
}
} // namespace

AudioDevices audio_devices() {
    wasapi::Apartment apartment;
    auto devices = wasapi::enumerator();
    AudioDevices inventory;
    wasapi::ComPtr<IMMDevice> output;
    auto result = devices->GetDefaultAudioEndpoint(eRender, eConsole, &output);
    if (result != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
        wasapi::check(result, "read default render endpoint");
        inventory.default_render = device_id(*output.Get());
    }
    inventory.capture = list(*devices.Get(), eCapture);
    inventory.render = list(*devices.Get(), eRender);
    return inventory;
}
} // namespace arc::console
