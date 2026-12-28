// SPDX-License-Identifier: MPL-2.0
#include "nearby.hpp"
#include "adapters.hpp"
#include <algorithm>
#include <boost/asio/io_context.hpp>
#include <cstring>
#include <iostream>
#include <tuple>

namespace arc::discovery {
namespace {
std::string fold(std::string text) {
    for (auto &ch : text)
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    return text;
}
// Reads the length-prefixed strings that make up names and text records.
bool take(std::span<const uint8_t> &data, std::string &text) {
    if (data.empty() || data.front() >= data.size())
        return false;
    auto bytes = data.subspan(1, data.front());
    text.assign(bytes.begin(), bytes.end());
    data = data.subspan(1 + bytes.size());
    return text.find('\0') == text.npos;
}
} // namespace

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

Network local_network() {
    Network result;
    visit_adapters([&](const ifaddrs &entry) {
        auto family = entry.ifa_addr->sa_family;
        if ((family != AF_INET && family != AF_INET6) || !entry.ifa_netmask)
            return;
        auto address = numeric(entry.ifa_addr, family), mask = numeric(entry.ifa_netmask, family);
        result.subnets.push_back({address, mask});
        if (family == AF_INET && entry.ifa_flags & IFF_BROADCAST) {
            ip::address_v4 target(address.to_v4().to_uint() | ~mask.to_v4().to_uint());
            result.broadcasts.push_back({address.to_v4(), {target, 9}});
        }
    });
    return result;
}

bool Subnet::contains(ip::address other) const {
    if (other.is_v4() != address.is_v4())
        return false;
    auto same = [](auto own, auto remote, auto mask) {
        for (size_t i = 0; i < own.size(); ++i)
            if ((own[i] ^ remote[i]) & mask[i])
                return false;
        return true;
    };
    if (address.is_v4())
        return same(address.to_v4().to_bytes(), other.to_v4().to_bytes(), mask.to_v4().to_bytes());
    return same(address.to_v6().to_bytes(), other.to_v6().to_bytes(), mask.to_v6().to_bytes());
}

std::optional<Location> location(std::span<const uint8_t> record) {
    if (record.size() < 6)
        return {};
    auto port = uint16_t(record[4] << 8 | record[5]);
    auto name = record.subspan(6);
    std::string target, label;
    unsigned labels = 0;
    for (;;) {
        if (!take(name, label) || label.find_first_of("./\\:[] \t\r\n") != label.npos)
            return {};
        if (label.empty())
            break;
        if (labels++)
            target += '.';
        target += fold(label);
    }
    if (!port || labels < 2 || !target.ends_with(".local") || !name.empty())
        return {};
    return Location{target, port};
}

std::optional<Text> attributes(std::span<const uint8_t> record) {
    Text values;
    std::string field;
    while (!record.empty()) {
        if (!take(record, field))
            return {};
        if (auto split = field.find('='); split != field.npos)
            values.try_emplace(fold(field.substr(0, split)), field.substr(split + 1));
    }
    return values;
}

std::vector<Change> Directory::update(std::span<const Advertisement> found,
                                      std::span<const Subnet> networks) {
    struct Listing {
        const Advertisement *record;
        std::set<ip::address> addresses;
    };
    std::map<std::string, Listing> listings;
    for (auto &item : found) {
        if (!item.location || !item.text || item.addresses.empty())
            continue;
        auto &listing = listings.try_emplace(fold(item.instance), Listing{&item, {}}).first->second;
        listing.addresses.insert(item.addresses.begin(), item.addresses.end());
    }
    auto order = [&](const ip::address &value) {
        bool local = std::ranges::any_of(networks, [&](auto &network) { return network.contains(value); });
        return std::tuple(!local, value.is_v6(), value);
    };
    std::vector<Change> changes;
    std::map<std::string, Host> current;
    for (auto &[key, listing] : listings) {
        auto &record = *listing.record;
        Host host{record.instance, record.location->target, record.location->port, {}, {}, {}, {}, {}};
        host.read(*record.text);
        std::vector<ip::address> sorted;
        // A link-local IPv6 address needs the interface number to connect.
        std::ranges::copy_if(listing.addresses, std::back_inserter(sorted),
                             [](auto &value) { return value.is_v4() || !value.to_v6().is_link_local(); });
        std::ranges::sort(sorted, {}, order);
        for (auto &value : sorted)
            host.addresses.push_back(value.to_string());
        auto known = hosts.find(key);
        if (known == hosts.end())
            changes.push_back({Change::Kind::Found, host});
        else if (known->second != host)
            changes.push_back({Change::Kind::Updated, host});
        current.emplace(key, std::move(host));
    }
    for (auto &[key, host] : hosts)
        if (!current.contains(key))
            changes.push_back({Change::Kind::Lost, host});
    hosts = std::move(current);
    return changes;
}

void wake(std::span<const std::string> adapters, std::span<const Broadcast> broadcasts) {
    if (adapters.empty())
        throw std::invalid_argument("No hardware addresses saved for this host");
    std::vector<std::array<uint8_t, 102>> packets;
    for (auto &address : adapters)
        packets.push_back(magic_packet(parse_mac(address)));
    boost::asio::io_context io;
    bool sent = false;
    for (auto &route : broadcasts) {
        try {
            ip::udp::socket socket(io, {route.local, 0});
            socket.set_option(boost::asio::socket_base::broadcast(true));
            for (auto &packet : packets)
                socket.send_to(boost::asio::buffer(packet), route.target);
            sent = true;
        } catch (const boost::system::system_error &error) {
            std::clog << "Cannot send wake packets on " << route.local << " (" << error.what() << ")\n";
        }
    }
    if (!sent)
        throw std::runtime_error("No local network interface could send the wake packets");
}
} // namespace arc::discovery
