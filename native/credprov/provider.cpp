// SPDX-License-Identifier: MPL-2.0
#include "service.hpp"
#include <shlwapi.h>
#include <utility>

namespace arc::provider {
namespace {
constexpr wchar_t label[] = L"DesktopArc";
void clear_status(PWSTR *text, CREDENTIAL_PROVIDER_STATUS_ICON *icon) noexcept {
    if (text)
        *text = nullptr;
    if (icon)
        *icon = CPSI_NONE;
}

class Credential final : public Object<ICredentialProviderCredential> {
    std::shared_ptr<Offer> offer;
    bool unlock;
  public:
    Credential(std::shared_ptr<Offer> offer, bool unlock) : offer(std::move(offer)), unlock(unlock) {}
    bool belongs_to(const std::shared_ptr<Offer> &value) const noexcept { return value == offer; }
    HRESULT STDMETHODCALLTYPE Advise(ICredentialProviderCredentialEvents *) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UnAdvise() noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSelected(BOOL *automatic) noexcept override {
        if (!automatic)
            return E_POINTER;
        *automatic = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetDeselected() noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFieldState(DWORD field, CREDENTIAL_PROVIDER_FIELD_STATE *state,
                                             CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE *interaction) noexcept override {
        if (field)
            return E_INVALIDARG;
        if (!state || !interaction)
            return E_POINTER;
        *state = CPFS_DISPLAY_IN_BOTH;
        *interaction = CPFIS_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStringValue(DWORD field, PWSTR *value) noexcept override {
        if (!value)
            return E_POINTER;
        return field ? E_INVALIDARG : SHStrDupW(label, value);
    }
    HRESULT STDMETHODCALLTYPE GetBitmapValue(DWORD, HBITMAP *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCheckboxValue(DWORD, BOOL *, PWSTR *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSubmitButtonValue(DWORD, DWORD *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetComboBoxValueCount(DWORD, DWORD *, DWORD *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetComboBoxValueAt(DWORD, DWORD, PWSTR *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetStringValue(DWORD, PCWSTR) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetCheckboxValue(DWORD, BOOL) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetComboBoxSelectedValue(DWORD, DWORD) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CommandLinkClicked(DWORD) noexcept override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE *response,
                                                Serialization *out, PWSTR *text,
                                                CREDENTIAL_PROVIDER_STATUS_ICON *icon) noexcept override {
        clear_status(text, icon);
        if (!response || !out)
            return E_POINTER;
        *out = {};
        *response = offer->serialize(unlock, *out);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReportResult(NTSTATUS status, NTSTATUS, PWSTR *text,
                                            CREDENTIAL_PROVIDER_STATUS_ICON *icon) noexcept override {
        clear_status(text, icon);
        offer->report(status);
        return S_OK;
    }
};

// The provider and notifications live on LogonUI's apartment. A worker
// holds neither the provider nor a direct reference to LogonUI.
class Provider final : public Object<ICredentialProvider> {
    bool unlock = false;
    Threads threads;
    std::shared_ptr<Connection> connection;
    ComPtr<Notifications> notifications;
    ComPtr<Credential> credential;

    void disconnect() noexcept {
        auto old = std::move(connection);
        auto sink = std::move(notifications);
        credential.Reset();
        if (old)
            old->stop();
        if (sink)
            sink->detach();
    }
  public:
    ~Provider() override { disconnect(); }
    HRESULT STDMETHODCALLTYPE SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO usage, DWORD) noexcept override {
        if (usage != CPUS_LOGON && usage != CPUS_UNLOCK_WORKSTATION)
            return E_NOTIMPL;
        unlock = usage == CPUS_UNLOCK_WORKSTATION;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSerialization(const Serialization *) noexcept override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Advise(ICredentialProviderEvents *events, UINT_PTR context) noexcept override {
        if (!events)
            return E_POINTER;
        try {
            ComPtr<Notifications> next;
            next.Attach(new Notifications(events, context));
            disconnect();
            auto hr = Connection::start(next.Get(), threads, connection);
            if (SUCCEEDED(hr))
                notifications = std::move(next);
            return hr;
        } catch (const std::bad_alloc &) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE UnAdvise() noexcept override {
        disconnect();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFieldDescriptorCount(DWORD *count) noexcept override {
        if (!count)
            return E_POINTER;
        *count = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFieldDescriptorAt(DWORD index,
            CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR **out) noexcept override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (index)
            return E_INVALIDARG;
        using Field = CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR;
        auto field = static_cast<Field *>(CoTaskMemAlloc(sizeof(Field)));
        if (!field)
            return E_OUTOFMEMORY;
        *field = {0, CPFT_LARGE_TEXT, nullptr, GUID_NULL};
        auto hr = SHStrDupW(label, &field->pszLabel);
        if (FAILED(hr)) {
            CoTaskMemFree(field);
            return hr;
        }
        *out = field;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCredentialCount(DWORD *count, DWORD *selected, BOOL *automatic) noexcept override {
        if (!count || !selected || !automatic)
            return E_POINTER;
        auto offer = connection ? connection->current() : nullptr;
        bool waiting = offer && offer->waiting();
        *count = waiting ? 1 : 0;
        *selected = waiting ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT;
        *automatic = waiting;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCredentialAt(DWORD index, ICredentialProviderCredential **out) noexcept override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        auto offer = connection ? connection->current() : nullptr;
        if (index || !offer || !offer->waiting())
            return E_INVALIDARG;
        if (!credential || !credential->belongs_to(offer)) {
            auto next = new (std::nothrow) Credential(std::move(offer), unlock);
            if (!next)
                return E_OUTOFMEMORY;
            credential.Attach(next);
        }
        *out = credential.Get();
        (*out)->AddRef();
        return S_OK;
    }
};

template<class T> HRESULT create(REFIID id, void **out) noexcept {
    if (!out)
        return E_POINTER;
    *out = nullptr;
    auto object = new (std::nothrow) T;
    if (!object)
        return E_OUTOFMEMORY;
    auto hr = object->QueryInterface(id, out);
    object->Release();
    return hr;
}
class Factory final : public Object<IClassFactory> {
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID id, void **out) noexcept override {
        if (outer)
            return CLASS_E_NOAGGREGATION;
        return create<Provider>(id, out);
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) noexcept override { return S_OK; }
};
} // namespace
} // namespace arc::provider

STDAPI DllGetClassObject(REFCLSID clsid, REFIID id, void **out) {
    using namespace arc::provider;
    if (clsid != class_id)
        return CLASS_E_CLASSNOTAVAILABLE;
    return create<Factory>(id, out);
}
STDAPI DllCanUnloadNow() { return S_FALSE; }
