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
std::set<uint32_t> eligible(std::span<const Interface>);
std::vector<std::string> wake_mac_addresses();
std::wstring instance_label(std::string name);
std::jthread advertise(discovery::Service service);
} // namespace arc::host
