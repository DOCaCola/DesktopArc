// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "discovery.hpp"
#include <thread>

namespace arc::host {
struct Interface {
    uint32_t index;
    bool trusted;
    std::string mac;
    bool operator==(const Interface &) const = default;
};
std::map<uint32_t, std::vector<std::string>> eligible(std::span<const Interface>);
std::wstring instance_label(std::string name);
std::jthread advertise(discovery::Service service);
} // namespace arc::host
