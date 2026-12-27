// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <rtc/rtc.hpp>
#include <atomic>
namespace arc {
struct StreamStats {
    std::atomic_uint64_t enqueued{}, written{}, received{}, dropped{}, max_delay_us{};
    std::atomic_bool failed{};
    std::atomic_long certificate_error{};
};
struct IceAddress {
    std::string host;
    uint16_t port;
    std::optional<rtc::IceServer::RelayType> relay;
    static IceAddress parse(std::string_view url);
    bool operator==(const IceAddress &) const = default;
};
rtc::ProxyServer http_proxy(std::string_view url);
std::string proxy_request(const std::string &host, uint16_t port, const rtc::ProxyServer &);
struct RelayEndpoint {
    std::string host;
    uint16_t port;
    std::string user, password;
    rtc::IceServer::RelayType transport;
    std::optional<rtc::ProxyServer> proxy;
    std::string ca_file;
    rtc::IceServer configure(std::shared_ptr<StreamStats> stats) const;
};
} // namespace arc
