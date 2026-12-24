// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <memory>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace arc {
// The OS owns each address for the duration of the callback.
template <class Visit> void visit_adapters(Visit visit) {
#ifdef _WIN32
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 15 * 1024;
    std::vector<std::max_align_t> storage;
    IP_ADAPTER_ADDRESSES *adapters;
    for (;;) {
        storage.resize((size + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data());
        auto status = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, adapters, &size);
        if (status == ERROR_BUFFER_OVERFLOW)
            continue;
        if (status == ERROR_NO_DATA)
            return;
        if (status != NO_ERROR)
            throw std::system_error(status, std::system_category(), "enumerating network interfaces");
        break;
    }
    for (auto *adapter = adapters; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp)
            continue;
        visit(*adapter);
    }
#else
    ifaddrs *list;
    if (getifaddrs(&list))
        throw std::system_error(errno, std::generic_category(), "enumerating network interfaces");
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owner(list, freeifaddrs);
    for (auto *entry = list; entry; entry = entry->ifa_next)
        if (entry->ifa_addr && (entry->ifa_flags & IFF_UP) && !(entry->ifa_flags & IFF_LOOPBACK))
            visit(*entry);
#endif
}
} // namespace arc
