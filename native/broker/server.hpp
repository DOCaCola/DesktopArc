// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "hub.hpp"

namespace arc::broker {
struct Config {
    std::string listen, database, certificate, key;
    Address address;
    std::optional<RelayConfig> relay;
    bool registration = false;
    std::vector<std::string> proxies;
};
std::string certificate(const std::vector<std::string> &names, const std::string &cert,
                        const std::string &key);
Config load(const std::string &path);
void serve(const Config &config);
} // namespace arc::broker
