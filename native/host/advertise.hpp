// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "discovery.hpp"
#include <future>
#include <thread>
#include <set>

namespace arc::host {
struct Interface {
    uint32_t index;
    bool trusted;
    bool operator==(const Interface &) const = default;
};
class IPv6Choice {
    enum class Rank { None, LinkLocal, Temporary, Stable };
    Rank best = Rank::None;
  public:
    std::optional<std::array<uint8_t, 16>> address;
    void consider(const std::array<uint8_t, 16> &, bool link_local, bool random_suffix);
};
// Registration data that can change while the listener stays up.
struct Advertisement {
    std::vector<std::string> macs;
    std::optional<uint32_t> v4;
    std::optional<std::array<uint8_t, 16>> v6;
    bool operator==(const Advertisement &) const = default;
};
// The old goodbye must finish before the same interface can announce again.
class PendingRemovals {
    std::map<uint32_t, std::future<void>> pending;
  public:
    void add(uint32_t index, std::future<void> completed);
    bool contains(uint32_t index) const { return pending.contains(index); }
    bool drain(std::chrono::steady_clock::time_point deadline);
};
std::set<uint32_t> eligible(std::span<const Interface>);
std::vector<std::string> wake_mac_addresses();
std::wstring instance_label(std::string name);
std::jthread advertise(discovery::Service service);
} // namespace arc::host
