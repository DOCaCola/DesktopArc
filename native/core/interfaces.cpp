// SPDX-License-Identifier: MPL-2.0
#include "ice.hpp"
#include "portmap.hpp"
#include "adapters.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <system_error>
#ifndef _WIN32
#include <netdb.h>
#endif

namespace arc::ice {
namespace {
// Use the same numeric spelling as libjuice, independent of DNS or the
// address chosen by the resolver for the signaling connection.
void collect(std::vector<std::string> &hosts, Platform platform, std::string_view name,
             std::string_view description, const sockaddr *address) {
    if (address->sa_family != AF_INET && address->sa_family != AF_INET6)
        return;
    auto length = address->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    std::array<char, NI_MAXHOST> text;
    auto status =
        getnameinfo(address, static_cast<int>(length), text.data(), text.size(), nullptr, 0, NI_NUMERICHOST);
    if (status)
        throw std::runtime_error("cannot read numeric ICE interface address");
    std::string host(text.data());
    if (usable(platform, name, description, ip::make_address(host)))
        hosts.push_back(std::move(host));
}
#ifdef _WIN32
std::string utf8(const wchar_t *text) {
    if (!text)
        return {};
    auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, nullptr, 0, nullptr, nullptr);
    if (!size)
        throw std::system_error(GetLastError(), std::system_category(), "adapter name length");
    std::string result(size, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, result.data(), size, nullptr, nullptr))
        throw std::system_error(GetLastError(), std::system_category(), "adapter name");
    result.pop_back();
    return result;
}
#endif
} // namespace

std::vector<std::string> host_addresses() {
    std::vector<std::string> hosts;
#ifdef _WIN32
    visit_adapters([&](const IP_ADAPTER_ADDRESSES &adapter) {
        auto name = utf8(adapter.FriendlyName);
        auto description = utf8(adapter.Description);
        for (auto *record = adapter.FirstUnicastAddress; record; record = record->Next)
            collect(hosts, Platform::Windows, name, description, record->Address.lpSockaddr);
    });
#else
#ifdef __APPLE__
    constexpr auto platform = Platform::Mac;
#else
    constexpr auto platform = Platform::Other;
#endif
    visit_adapters(
        [&](const ifaddrs &entry) { collect(hosts, platform, entry.ifa_name, {}, entry.ifa_addr); });
#endif
    std::sort(hosts.begin(), hosts.end());
    hosts.erase(std::unique(hosts.begin(), hosts.end()), hosts.end());
    return hosts;
}
} // namespace arc::ice
