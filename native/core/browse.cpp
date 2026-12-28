// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "mdns.hpp"
#include "adapters.hpp"
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/multicast.hpp>
#include <cstring>
#include <iostream>

namespace arc::discovery {
namespace {
namespace net = boost::asio;
using Udp = ip::udp;
using namespace std::chrono_literals;

ip::address numeric(const sockaddr *source, int family) {
    auto copy = [&](auto &bytes, size_t offset) {
        size_t length = bytes.size();
#ifdef __APPLE__
        // Compact netmasks on Darwin can omit their trailing zero bytes.
        length = std::min(length, source->sa_len > offset ? source->sa_len - offset : size_t{});
#endif
        std::memcpy(bytes.data(), reinterpret_cast<const uint8_t *>(source) + offset, length);
    };
    if (family == AF_INET) {
        ip::address_v4::bytes_type bytes{};
        copy(bytes, offsetof(sockaddr_in, sin_addr));
        return ip::address_v4(bytes);
    }
    ip::address_v6::bytes_type bytes{};
    copy(bytes, offsetof(sockaddr_in6, sin6_addr));
    return ip::address_v6(bytes);
}

#ifdef _WIN32
template <class Address> Address netmask(unsigned prefix) {
    typename Address::bytes_type bytes{};
    for (auto &byte : bytes) {
        auto bits = std::min(8u, prefix);
        byte = uint8_t(0xff00u >> bits);
        prefix -= bits;
    }
    return Address(bytes);
}
#endif

class Listener {
    Answers &answers;
    Udp::socket socket;
    Endpoint destination;
    std::array<uint8_t, packet_limit + 1> buffer;

  public:
    Listener(net::io_context &io, Answers &answers, const Route &route)
        : answers(answers), socket(io, Endpoint(route.local, 0)), destination(route.destination) {
        if (destination.address().is_multicast()) {
            if (route.local.is_v4())
                socket.set_option(ip::multicast::outbound_interface(route.local.to_v4()));
            else
                socket.set_option(ip::multicast::outbound_interface(
                    static_cast<unsigned>(destination.address().to_v6().scope_id())));
        }
    }
    bool send(const Datagram &packet) {
        boost::system::error_code error;
        socket.send_to(net::buffer(packet), destination, 0, error);
        if (error)
            std::clog << "Local discovery send failed on " << destination << " (" << error.message() << ")\n";
        return !error;
    }
    void listen() {
        socket.async_receive(net::buffer(buffer), [this](boost::system::error_code error, size_t count) {
            if (!error)
                answers.add(std::span(buffer).first(count));
            else if (error != net::error::message_size && error != net::error::connection_reset) {
                std::clog << "Local discovery receive failed (" << error.message() << ")\n";
                return;
            }
            listen();
        });
    }
};
} // namespace

Network local_network() {
    Network result;
    std::set<unsigned> v6;
    auto add = [&](ip::address address, ip::address mask, unsigned index, bool broadcast, bool multicast) {
        if (address.is_loopback() || address.is_unspecified())
            return;
        result.subnets.push_back({address, mask});
        if (address.is_v4()) {
            if (broadcast) {
                auto target = ip::address_v4(address.to_v4().to_uint() | ~mask.to_v4().to_uint());
                result.broadcasts.push_back({address, {target, 9}});
            }
            if (multicast)
                result.queries.push_back({address, {ip::make_address_v4("224.0.0.251"), 5353}});
        } else if (multicast && index && v6.insert(index).second) {
            auto group = ip::make_address_v6("ff02::fb");
            group.scope_id(index);
            result.queries.push_back({ip::address_v6::any(), {group, 5353}});
        }
    };
#ifdef _WIN32
    visit_adapters([&](const IP_ADAPTER_ADDRESSES &adapter) {
        if (adapter.IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            return;
        bool broadcast = adapter.IfType == IF_TYPE_ETHERNET_CSMACD || adapter.IfType == IF_TYPE_IEEE80211;
        for (auto *record = adapter.FirstUnicastAddress; record; record = record->Next) {
            auto addr = record->Address.lpSockaddr;
            auto prefix = record->OnLinkPrefixLength;
            if (addr->sa_family == AF_INET && prefix <= 32)
                add(numeric(addr, AF_INET), netmask<ip::address_v4>(prefix), adapter.IfIndex,
                    broadcast && prefix < 31, !(adapter.Flags & IP_ADAPTER_NO_MULTICAST));
            if (addr->sa_family == AF_INET6 && prefix <= 128)
                add(numeric(addr, AF_INET6), netmask<ip::address_v6>(prefix), adapter.Ipv6IfIndex, false,
                    !(adapter.Flags & IP_ADAPTER_NO_MULTICAST));
        }
    });
#else
    visit_adapters([&](const ifaddrs &entry) {
        auto family = entry.ifa_addr->sa_family;
        if ((family != AF_INET && family != AF_INET6) || !entry.ifa_netmask)
            return;
        add(numeric(entry.ifa_addr, family), numeric(entry.ifa_netmask, family),
            if_nametoindex(entry.ifa_name), entry.ifa_flags & IFF_BROADCAST, entry.ifa_flags & IFF_MULTICAST);
    });
#endif
    return result;
}

std::vector<Host> query(const Network &network, std::stop_token stop) {
    net::io_context io;
    Answers answers;
    std::vector<std::unique_ptr<Listener>> sockets;
    std::stop_callback cancel(stop, [&] { io.stop(); });
    auto question = Answers::question();
    for (auto &route : network.queries) {
        if (stop.stop_requested())
            return {};
        try {
            auto socket = std::make_unique<Listener>(io, answers, route);
            if (socket->send(question)) {
                socket->listen();
                sockets.push_back(std::move(socket));
            }
        } catch (const boost::system::system_error &error) {
            std::clog << "Cannot open discovery socket (" << arc::diagnostic(error) << ")\n";
        }
    }
    io.run_for(1s);
    if (stop.stop_requested())
        return {};
    auto missing = answers.missing();
    if (!missing.empty()) {
        for (auto &packet : missing)
            for (auto &socket : sockets)
                socket->send(packet);
        io.run_for(500ms);
    }
    return answers.hosts(network.subnets);
}

void wake(std::span<const std::string> adapters, std::span<const Route> broadcasts) {
    if (adapters.empty())
        throw std::invalid_argument("No hardware addresses saved for this host");
    std::vector<std::array<uint8_t, 102>> packets;
    for (auto &address : adapters)
        packets.push_back(magic_packet(parse_mac(address)));
    net::io_context io;
    bool sent = false;
    for (auto &route : broadcasts) {
        try {
            Udp::socket socket(io, Endpoint(route.local, 0));
            socket.set_option(net::socket_base::broadcast(true));
            for (auto &packet : packets)
                socket.send_to(net::buffer(packet), route.destination);
            sent = true;
        } catch (const boost::system::system_error &error) {
            std::clog << "Cannot send wake packets on " << route.local << " (" << arc::diagnostic(error) << ")\n";
        }
    }
    if (!sent)
        throw std::runtime_error("No local network interface could send the wake packets");
}
} // namespace arc::discovery
