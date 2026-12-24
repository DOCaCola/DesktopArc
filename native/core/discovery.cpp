// SPDX-License-Identifier: MPL-2.0
#include "discovery.hpp"
#include <charconv>
#include <set>
namespace arc::discovery {
namespace {
char lower(char c) {
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}
} // namespace
Mac parse_mac(std::string_view s) {
    Mac result{};
    if (s.size() != 17)
        throw std::invalid_argument("MAC address length");
    for (size_t i = 0; i < 6; i++) {
        auto first = s.data() + 3 * i;
        if (i && first[-1] != ':' && first[-1] != '-')
            throw std::invalid_argument("MAC address separator");
        auto [end, error] = std::from_chars(first, first + 2, result[i], 16);
        if (error != std::errc{} || end != first + 2)
            throw std::invalid_argument("MAC address byte");
    }
    return result;
}
std::array<uint8_t, 102> magic_packet(Mac address) {
    std::array<uint8_t, 102> out;
    std::fill_n(out.begin(), 6, 255);
    for (auto at = out.begin() + 6; at != out.end();)
        at = std::copy(address.begin(), address.end(), at);
    return out;
}
std::string Service::hostname() const {
    std::string label;
    for (char c : computer) {
        if ((uint8_t(c) & 0xc0) == 0x80)
            continue;
        c = lower(c);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            label += c;
        else if (!label.empty())
            label += '-';
    }
    while (label.ends_with('-'))
        label.pop_back();
    if (label.empty())
        label = "desktoparc-host";
    return label + "-desktoparc.local.";
}
Text Service::text() const {
    std::string macs;
    for (auto &mac : adapters) {
        if (!macs.empty())
            macs += ',';
        macs += mac;
    }
    return {{"v", std::to_string(protocol_major)},
            {"id", key},
            {"os", os == OS::Windows ? "win" : "mac"},
            {"mac", macs}};
}
void Host::read(const Text &txt) {
    key.reset();
    os.reset();
    version.reset();
    adapters.clear();
    if (auto it = txt.find("id"); it != txt.end())
        key = it->second;
    if (auto it = txt.find("os"); it != txt.end()) {
        if (it->second == "win")
            os = OS::Windows;
        if (it->second == "mac")
            os = OS::MacOS;
    }
    if (auto it = txt.find("v"); it != txt.end()) {
        auto &value = it->second;
        uint32_t v;
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), v);
        if (error == std::errc{} && end == value.data() + value.size())
            version = v;
    }
    if (auto it = txt.find("mac"); it != txt.end()) {
        std::string_view s = it->second;
        while (!s.empty()) {
            auto n = s.find(',');
            if (n != 0)
                adapters.emplace_back(s.substr(0, n));
            if (n == s.npos)
                break;
            s.remove_prefix(n + 1);
        }
    }
}
std::vector<Change> Browser::update(std::span<const Host> found) {
    std::set<std::string> seen;
    std::vector<Change> changes;
    for (auto &host : found) {
        auto name = host.instance;
        std::ranges::transform(name, name.begin(), lower);
        seen.insert(name);
        auto [it, inserted] = hosts.try_emplace(name, Entry{host, 0});
        it->second.missed = 0;
        if (inserted)
            changes.push_back({Change::Kind::Found, host});
        else if (it->second.host != host) {
            changes.push_back({Change::Kind::Updated, host});
            it->second.host = host;
        }
    }
    std::erase_if(hosts, [&](auto &item) {
        if (seen.contains(item.first) || ++item.second.missed < 3)
            return false;
        changes.push_back({Change::Kind::Lost, item.second.host});
        return true;
    });
    return changes;
}
} // namespace arc::discovery
