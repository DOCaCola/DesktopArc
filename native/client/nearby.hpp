// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_nearby.h"
#include "discovery.hpp"
#include <boost/asio/ip/udp.hpp>
#include <functional>
#include <set>
#include <span>
#include <stop_token>

namespace arc::discovery {
namespace ip = boost::asio::ip;

struct Subnet {
    ip::address address, mask;
    bool contains(ip::address other) const;
};
struct Broadcast {
    ip::address_v4 local;
    ip::udp::endpoint target;
};
struct Network {
    std::vector<Subnet> subnets;
    std::vector<Broadcast> broadcasts;
};
Network local_network();
void wake(std::span<const std::string> adapters, std::span<const Broadcast> broadcasts);
ip::address numeric(const sockaddr *source, int family);

// The contents of an SRV and a TXT record. An invalid record gives no value.
struct Location {
    std::string target;
    uint16_t port;
    bool operator==(const Location &) const = default;
};
std::optional<Location> location(std::span<const uint8_t> record);
std::optional<Text> attributes(std::span<const uint8_t> record);

// The records of one computer that arrived on one network interface.
struct Advertisement {
    std::string instance;
    std::optional<Location> location;
    std::optional<Text> text;
    std::set<ip::address> addresses;
};
struct Change {
    enum class Kind { Found, Updated, Lost };
    Kind kind;
    Host host;
};
class Directory {
    std::map<std::string, Host> hosts;

  public:
    // Lists a computer once its service, text and address records arrived.
    // Addresses on the given networks come first.
    std::vector<Change> update(std::span<const Advertisement> found, std::span<const Subnet> networks);
};

using Report = std::function<void(const Change &)>;
// Reports changes on the calling thread until the stop.
void browse(std::stop_token stop, const Report &report);
} // namespace arc::discovery

struct ArcNearby {
    std::function<void(std::stop_token, const arc::discovery::Report &)> browse;
    std::stop_source stop;
    explicit ArcNearby(decltype(browse) browse) : browse(std::move(browse)) {}
};
