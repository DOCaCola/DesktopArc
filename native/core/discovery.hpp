// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <map>
#include <vector>

namespace arc::discovery {
using Mac = std::array<uint8_t, 6>;
Mac parse_mac(std::string_view text);
std::array<uint8_t, 102> magic_packet(Mac address);
enum class OS { Windows, MacOS };
using Text = std::map<std::string, std::string>;
struct Service {
    std::string instance, computer;
    uint16_t port;
    std::string key;
    OS os;
    std::vector<std::string> adapters;
    std::string hostname() const;
    Text text() const;
};
struct Host {
    std::string instance, hostname;
    uint16_t port;
    std::vector<std::string> addresses, adapters;
    std::optional<std::string> key;
    std::optional<OS> os;
    std::optional<uint32_t> version;
    bool operator==(const Host &) const = default;
    void read(const Text &txt);
};
struct Change {
    enum class Kind { Found, Updated, Lost };
    Kind kind;
    Host host;
};
class Browser {
    struct Entry {
        Host host;
        unsigned missed;
    };
    std::map<std::string, Entry> hosts;

  public:
    // Complete one discovery round after the initial and follow-up queries.
    std::vector<Change> update(std::span<const Host> found);
};
} // namespace arc::discovery
