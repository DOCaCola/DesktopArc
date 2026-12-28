// SPDX-License-Identifier: MPL-2.0
#include "service.hpp"
#include <ntsecapi.h>
#include <string_view>

namespace arc::provider {
namespace {
HRESULT negotiate(ULONG &id) noexcept {
    HANDLE lsa;
    auto status = LsaConnectUntrusted(&lsa);
    if (status < 0)
        return HRESULT_FROM_WIN32(LsaNtStatusToWinError(status));
    char name[] = "Negotiate";
    LSA_STRING package{sizeof(name) - 1, sizeof(name), name};
    status = LsaLookupAuthenticationPackage(lsa, &package, &id);
    LsaDeregisterLogonProcess(lsa);
    return status < 0 ? HRESULT_FROM_WIN32(LsaNtStatusToWinError(status)) : S_OK;
}
} // namespace

HRESULT pack(const Account &account, bool unlock, Serialization &output) noexcept {
    std::wstring_view user = account.name, domain;
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
    if (auto split = user.find(L'\\'); split != user.npos) {
        domain = user.substr(0, split);
        user.remove_prefix(split + 1);
    } else if (user.find(L'@') == user.npos) {
        DWORD length = std::size(computer);
        if (!GetComputerNameExW(ComputerNameNetBIOS, computer, &length))
            return HRESULT_FROM_WIN32(GetLastError());
        domain = {computer, length};
    }
    constexpr auto limit = USHRT_MAX / sizeof(wchar_t);
    if (user.empty() || user.size() > limit || domain.size() > limit || account.password.size() > limit)
        return E_INVALIDARG;
    ULONG package;
    auto hr = negotiate(package);
    if (FAILED(hr))
        return hr;

    // Complete all fallible work first. Pack directly into LogonUI's
    // allocation. After a successful return only the COM caller owns it.
    using Header = KERB_INTERACTIVE_UNLOCK_LOGON;
    auto size = sizeof(Header) + (domain.size() + user.size() + account.password.size()) * sizeof(wchar_t);
    auto bytes = static_cast<BYTE *>(CoTaskMemAlloc(size));
    if (!bytes)
        return E_OUTOFMEMORY;
    ZeroMemory(bytes, sizeof(Header));
    size_t offset = sizeof(Header);
    auto place = [&](std::wstring_view text) {
        auto count = static_cast<USHORT>(text.size() * sizeof(wchar_t));
        auto address = reinterpret_cast<PWSTR>(offset);
        if (count)
            memcpy(bytes + offset, text.data(), count);
        offset += count;
        return LSA_UNICODE_STRING{count, count, address};
    };
    auto &logon = reinterpret_cast<Header *>(bytes)->Logon;
    logon.MessageType = unlock ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    logon.LogonDomainName = place(domain);
    logon.UserName = place(user);
    logon.Password = place(account.password);
    output = {package, class_id, static_cast<ULONG>(size), bytes};
    return S_OK;
}
} // namespace arc::provider
