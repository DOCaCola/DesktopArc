// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
namespace arc::address {
struct Proxy {
    std::string host;
    uint16_t port;
    std::string user, password;
};
std::pair<std::string, uint16_t> split(std::string_view, uint16_t default_port);
Proxy proxy(std::string_view);
} // namespace arc::address
