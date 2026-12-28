// SPDX-License-Identifier: MPL-2.0
#include "windows_lookup.hpp"
#include "win_pipe.hpp"
#include <winhttp.h>
#include <map>
#include <cstring>

namespace arc::broker {
using ipc::win::check;
using ipc::win::fail;
namespace {
using Internet = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
auto event() {
    return ipc::win::own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "create lookup event");
}
DWORD wait(HANDLE complete, std::stop_token stop) {
    auto cancelled = event();
    std::stop_callback withdraw(stop, [&] { SetEvent(cancelled.get()); });
    HANDLE events[]{cancelled.get(), complete};
    switch (WaitForMultipleObjects(2, events, FALSE, 10'000)) {
    case WAIT_OBJECT_0:
        return ERROR_OPERATION_ABORTED;
    case WAIT_OBJECT_0 + 1:
        return ERROR_SUCCESS;
    case WAIT_TIMEOUT:
        return ERROR_TIMEOUT;
    default:
        return GetLastError();
    }
}
std::string utf8(const wchar_t *text) {
    auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, nullptr, 0, nullptr, nullptr);
    if (!count)
        fail("measure WinHTTP proxy");
    std::string result(count, '\0');
    check(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, result.data(), count, nullptr, nullptr),
          "convert WinHTTP proxy");
    result.pop_back();
    return result;
}

// WinHTTP may post a completion after the dial has been withdrawn. Pass an
// opaque number to the callback, never a pointer into a retired stack frame.
struct Lookup {
    inline static std::mutex mutex;
    inline static DWORD_PTR next = 0;
    inline static std::map<DWORD_PTR, Lookup *> active;
    DWORD_PTR id;
    ipc::win::Handle complete = event();
    DWORD error = ERROR_IO_PENDING;
    Lookup() {
        std::lock_guard lock(mutex);
        id = ++next;
        active.emplace(id, this);
    }
    ~Lookup() {
        std::lock_guard lock(mutex);
        active.erase(id);
    }
    static void CALLBACK finished(HINTERNET, DWORD_PTR id, DWORD status, void *info, DWORD) {
        std::lock_guard lock(mutex);
        auto it = active.find(id);
        if (it == active.end())
            return;
        auto &lookup = *it->second;
        lookup.error = status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR
                           ? static_cast<WINHTTP_ASYNC_RESULT *>(info)->dwError : ERROR_SUCCESS;
        SetEvent(lookup.complete.get());
    }
};
// A provider may complete after cancellation. Keep its buffers alive until
// the completion routine runs without holding up the withdrawing dial.
struct Resolution : OVERLAPPED {
    ipc::win::Handle complete = event();
    std::wstring name, service;
    ADDRINFOEXW hints{};
    ADDRINFOEXW *results = nullptr;
    DWORD error = ERROR_IO_PENDING;
    std::shared_ptr<Resolution> pending;

    Resolution(const std::string &host, uint16_t port)
        : OVERLAPPED{}, name(host.begin(), host.end()), service(std::to_wstring(port)) {
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
    }
    ~Resolution() {
        if (results)
            FreeAddrInfoExW(results);
    }
    static void CALLBACK finished(DWORD error, DWORD, OVERLAPPED *operation) {
        auto self = std::move(static_cast<Resolution *>(operation)->pending);
        self->error = error;
        SetEvent(self->complete.get());
    }
};
} // namespace

Proxy win::automatic(const Address &address, std::stop_token stop, const wchar_t *script) {
    Internet session(WinHttpOpen(L"DesktopArc", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr,
                                 WINHTTP_FLAG_ASYNC), WinHttpCloseHandle);
    if (!session)
        fail("open WinHTTP proxy session");
    auto flags = WINHTTP_CALLBACK_FLAG_REQUEST_ERROR | WINHTTP_CALLBACK_FLAG_GETPROXYFORURL_COMPLETE;
    if (WinHttpSetStatusCallback(session.get(), Lookup::finished, flags, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
        fail("set WinHTTP callback");
    HINTERNET handle;
    if (auto error = WinHttpCreateProxyResolver(session.get(), &handle))
        fail("create WinHTTP resolver", error);
    Internet resolver(handle, WinHttpCloseHandle);
    WINHTTP_AUTOPROXY_OPTIONS options{};
    if (script) {
        options.dwFlags = WINHTTP_AUTOPROXY_CONFIG_URL;
        options.lpszAutoConfigUrl = script;
    } else {
        options.dwFlags = WINHTTP_AUTOPROXY_AUTO_DETECT;
        options.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
    }
    std::wstring url(address.origin.begin(), address.origin.end());
    Lookup lookup;
    auto error = WinHttpGetProxyForUrlEx(handle, url.c_str(), &options, lookup.id);
    if (error != ERROR_IO_PENDING)
        fail("start WinHTTP discovery", error);
    if (auto result = wait(lookup.complete.get(), stop))
        fail("wait for WinHTTP discovery", result);
    if (lookup.error)
        fail("WinHTTP discovery", lookup.error);
    WINHTTP_PROXY_RESULT result{};
    if (auto code = WinHttpGetProxyResult(handle, &result))
        fail("get WinHTTP proxy", code);
    std::unique_ptr<WINHTTP_PROXY_RESULT, decltype(&WinHttpFreeProxyResult)> cleanup(&result, WinHttpFreeProxyResult);
    if (!result.cEntries)
        return {};
    for (DWORD i = 0; i < result.cEntries; ++i) {
        const auto &entry = result.pEntries[i];
        if (!entry.fProxy || entry.fBypass)
            return {};
        if (entry.ProxyScheme != INTERNET_SCHEME_HTTP || !entry.pwszProxy)
            continue;
        auto host = utf8(entry.pwszProxy);
        if (host.find(':') != host.npos && !host.starts_with('['))
            host = "[" + host + "]";
        return "http://" + host + ":" + std::to_string(entry.ProxyPort);
    }
    throw std::invalid_argument("expected HTTP proxy from WinHTTP");
}
Proxy detect_proxy(const Address &address, std::stop_token stop) {
    return win::automatic(address, stop, nullptr);
}
Proxy machine_proxy() {
    WINHTTP_PROXY_INFO info{};
    if (!WinHttpGetDefaultProxyConfiguration(&info))
        fail("read machine proxy");
    std::unique_ptr<void, decltype(&GlobalFree)> list(info.lpszProxy, GlobalFree), bypass(info.lpszProxyBypass, GlobalFree);
    if (info.dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && info.lpszProxy)
        return proxy_url(utf8(info.lpszProxy));
    return {};
}

std::vector<boost::asio::ip::tcp::endpoint> win::resolve(const std::string &host, uint16_t port,
                                                         std::stop_token stop, Resolver api) {
    auto request = std::make_shared<Resolution>(host, port);
    HANDLE query{};
    request->pending = request;
    auto status = api.start(request->name.c_str(), request->service.c_str(), NS_DNS, nullptr, &request->hints,
                            &request->results, nullptr, request.get(), Resolution::finished, &query);
    if (status == WSA_IO_PENDING) {
        if (auto error = wait(request->complete.get(), stop)) {
            api.cancel(&query);
            fail("wait for broker endpoint", error);
        }
        status = int(request->error);
    } else {
        request->pending.reset();
    }
    if (status)
        fail("resolve broker endpoint", status);
    std::vector<boost::asio::ip::tcp::endpoint> endpoints;
    for (auto item = request->results; item; item = item->ai_next) {
        boost::asio::ip::tcp::endpoint endpoint;
        endpoint.resize(item->ai_addrlen);
        std::memcpy(endpoint.data(), item->ai_addr, item->ai_addrlen);
        endpoints.push_back(endpoint);
    }
    return endpoints;
}
} // namespace arc::broker
