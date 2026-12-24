// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "discovery.hpp"
#include <boost/asio/ip/udp.hpp>
#include <set>
#include <stop_token>

namespace arc::discovery {
namespace ip = boost::asio::ip;
using Endpoint = ip::udp::endpoint;
using Datagram = std::vector<uint8_t>;
inline constexpr size_t packet_limit = 9000;

// Keep subnet membership separate from transport selection. Multiple IPv6
// addresses on an interface share one multicast query.
struct Subnet {
    ip::address address, mask;
    bool contains(ip::address other) const;
};
struct Route {
    ip::address local;
    Endpoint destination;
};
struct Network {
    std::vector<Subnet> subnets;
    std::vector<Route> queries, broadcasts;
};
Network local_network();

class Answers {
    // The instance is one DNS label, including any literal dots.
    std::map<std::string, std::string> instances;
    std::map<std::string, std::pair<std::string, uint16_t>> services;
    std::map<std::string, Text> texts;
    std::map<std::string, std::set<ip::address>> addresses;
    size_t records = 0;
    bool decode(std::span<const uint8_t> packet);

  public:
    static Datagram question();
    bool add(std::span<const uint8_t> packet);
    std::vector<Datagram> missing() const;
    std::vector<Host> hosts(std::span<const Subnet> networks) const;
};

// Each query uses fresh sockets, also after a change of network.
std::vector<Host> query(const Network &, std::stop_token);
void wake(std::span<const std::string> adapters, std::span<const Route> broadcasts);
} // namespace arc::discovery
