// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <boost/asio/ip/udp.hpp>
#include <chrono>
#include <functional>
#include <memory>
#include <string_view>
#include <span>
#include <stop_token>
#include <optional>
#include <variant>
#include <vector>

namespace arc::ice {
namespace ip = boost::asio::ip;
using Endpoint = ip::udp::endpoint;
enum class Platform { Mac, Windows, Other };
bool usable(Platform platform, std::string_view name, std::string_view description, ip::address address);
bool external_address(ip::address_v4 address);

enum class Protocol { PCP, NatPmp, Upnp };
struct Network {
    Endpoint gateway;
    Endpoint discovery{ip::make_address_v4("239.255.255.250"), 1900};
};
// Resolve the IPv4 gateway on the worker. Reading routes performs no network I/O.
Network default_network();
struct Lease {
    Endpoint local, external;
    std::chrono::milliseconds renew_after;
    Protocol protocol;
    std::string candidate() const;
};

// Use from the mapping worker, never on a media thread. The ICE socket
// stays with libjuice. The control socket and nonce live for the lease.
class Mapping {
    struct State;
    std::unique_ptr<State> state;

  public:
    Mapping(Network network, std::span<const Endpoint> hosts, std::stop_token stop = {});
    Mapping(const Mapping &) = delete;
    Mapping &operator=(const Mapping &) = delete;
    ~Mapping();
    const Lease &lease() const;
    const Lease &renew();
    void remove();
};
// The session polls the worker without blocking the ICE or media loops.
// The newest lease supersedes an earlier address after a port change.
class MappingWorker {
    struct State;
    std::unique_ptr<State> state;

  public:
    using Result = std::variant<Lease, std::string>;
    using Gateway = std::function<Network()>;
    MappingWorker(Gateway gateway, std::vector<Endpoint> hosts, std::function<void()> notify = {});
    ~MappingWorker();
    std::optional<Result> poll();
    struct Notices {
        bool renewal_failed = false;
        bool endpoint_changed = false;
    };
    Notices take_notices();
};
} // namespace arc::ice
