// SPDX-License-Identifier: MPL-2.0
#include "portmap.hpp"
#include <cstring>
#include <limits>
#include <stdexcept>
#include <system_error>
#ifdef _WIN32
#include <iphlpapi.h>
#elif defined(__APPLE__)
#include <net/route.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <fstream>
#include <net/route.h>
#include <sstream>
#endif

namespace arc::ice {
namespace {
struct Routes {
    uint64_t metric = std::numeric_limits<uint64_t>::max();
    ip::address_v4 gateway;

    void consider(uint32_t network_order, uint64_t cost) {
        auto address = ip::address_v4(ntohl(network_order));
        if (cost < metric && !address.is_unspecified() && !address.is_multicast() && !address.is_loopback()) {
            gateway = address;
            metric = cost;
        }
    }
};

#ifdef _WIN32
void read_routes(Routes &routes) {
    MIB_IPFORWARD_TABLE2 *table;
    if (auto status = GetIpForwardTable2(AF_INET, &table); status != NO_ERROR)
        throw std::system_error(status, std::system_category(), "reading IPv4 routes");
    std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> owner(table, FreeMibTable);
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto &row = table->Table[i];
        if (row.DestinationPrefix.PrefixLength || row.Loopback || !row.ValidLifetime)
            continue;
        MIB_IPINTERFACE_ROW adapter{};
        adapter.Family = AF_INET;
        adapter.InterfaceLuid = row.InterfaceLuid;
        if (GetIpInterfaceEntry(&adapter) == NO_ERROR && adapter.Connected)
            routes.consider(row.NextHop.Ipv4.sin_addr.s_addr, uint64_t(row.Metric) + adapter.Metric);
    }
}
#elif defined(__APPLE__)
void read_routes(Routes &routes) {
    int mib[] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0};
    std::vector<unsigned char> data;
    size_t size;
    for (;;) {
        if (sysctl(mib, 6, nullptr, &size, nullptr, 0))
            throw std::system_error(errno, std::generic_category(), "sizing IPv4 routing table");
        if (!size)
            return;
        data.resize(size);
        if (!sysctl(mib, 6, data.data(), &size, nullptr, 0))
            break;
        // The kernel routing snapshot may have grown between the two calls.
        if (errno != ENOMEM)
            throw std::system_error(errno, std::generic_category(), "reading IPv4 routing table");
    }
    for (size_t pos = 0; pos < size;) {
        rt_msghdr header;
        if (size - pos < sizeof header)
            throw std::runtime_error("short routing message");
        std::memcpy(&header, data.data() + pos, sizeof header);
        if (header.rtm_msglen < sizeof header || header.rtm_msglen > size - pos)
            throw std::runtime_error("invalid routing message length");
        const auto *fields = data.data() + pos + sizeof header;
        size_t bytes = header.rtm_msglen - sizeof header;
        pos += header.rtm_msglen;
        const auto flags = header.rtm_flags;
        if (header.rtm_version != RTM_VERSION || (flags & (RTF_UP | RTF_GATEWAY)) != (RTF_UP | RTF_GATEWAY) ||
            (flags & (RTF_REJECT | RTF_BLACKHOLE | RTF_HOST | RTF_IFSCOPE)) ||
            (header.rtm_addrs & (RTA_DST | RTA_GATEWAY)) != (RTA_DST | RTA_GATEWAY))
            continue;
        // Darwin routing messages store the destination and gateway first,
        // with each sockaddr rounded up to a 4-byte boundary.
        auto take_address = [&](sockaddr_in &value) {
            if (bytes < sizeof value || fields[0] < sizeof value || fields[1] != AF_INET)
                return false;
            size_t length = (fields[0] + 3u) & ~3u;
            if (length > bytes)
                return false;
            std::memcpy(&value, fields, sizeof value);
            fields += length;
            bytes -= length;
            return true;
        };
        sockaddr_in destination, gateway;
        if (!take_address(destination) || destination.sin_addr.s_addr || !take_address(gateway))
            continue;
        if (header.rtm_addrs & RTA_NETMASK) {
            if (!bytes || fields[0] > bytes)
                throw std::runtime_error("invalid route mask");
            bool nonzero = false;
            for (size_t i = offsetof(sockaddr_in, sin_addr); i < fields[0]; ++i)
                nonzero |= fields[i] != 0;
            if (nonzero)
                continue;
        }
        routes.consider(gateway.sin_addr.s_addr, header.rtm_rmx.rmx_hopcount);
    }
}
#elif defined(__linux__)
void read_routes(Routes &routes) {
    std::ifstream table("/proc/net/route");
    std::string line;
    if (!std::getline(table, line))
        throw std::runtime_error("cannot read IPv4 routing table");
    while (std::getline(table, line)) {
        std::istringstream row(line);
        std::string name;
        uint32_t destination, gateway, flags, mask;
        uint64_t refs, uses, metric;
        if (!(row >> name >> std::hex >> destination >> gateway >> flags >> std::dec >> refs >> uses >>
              metric >> std::hex >> mask))
            throw std::runtime_error("invalid IPv4 routing table entry");
        if (!destination && !mask && (flags & (RTF_UP | RTF_GATEWAY)) == (RTF_UP | RTF_GATEWAY) &&
            !(flags & RTF_REJECT))
            routes.consider(gateway, metric);
    }
    if (table.bad())
        throw std::runtime_error("error reading IPv4 routing table");
}
#endif
} // namespace

Network default_network() {
    Routes routes;
    read_routes(routes);
    if (routes.gateway.is_unspecified())
        throw std::runtime_error("no IPv4 default gateway");
    return {{routes.gateway, 5351}};
}
} // namespace arc::ice
