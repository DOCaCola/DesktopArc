// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "discovery.hpp"
#include <thread>
#include <set>

namespace arc::host {
struct Interface {
    uint32_t index;
    bool trusted;
    bool operator==(const Interface &) const = default;
};
// Registration data that can change while the listener stays up.
struct Advertisement {
    std::vector<std::string> macs;
    std::optional<uint32_t> v4;
    std::optional<std::array<uint8_t, 16>> v6;
    bool operator==(const Advertisement &) const = default;
};
std::set<uint32_t> eligible(std::span<const Interface>);
std::vector<std::string> wake_mac_addresses();
std::wstring instance_label(std::string name);
std::jthread advertise(discovery::Service service);
} // namespace arc::host
