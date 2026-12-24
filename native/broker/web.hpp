// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "server.hpp"
namespace arc::broker {
struct WebRequest {
    std::string method, target, form, cookies, peer, forwarded;
};
struct Page {
    unsigned status;
    std::string html, location, cookie;
};
class Web {
    const Config &config;
    Store store;
    struct Attempts {
        std::deque<std::chrono::steady_clock::time_point> failures;
        std::chrono::steady_clock::time_point until{};
    };
    std::map<std::string, Attempts> attempts;
    std::string address(const WebRequest &) const;

  public:
    explicit Web(const Config &config) : config(config), store(config.database) {}
    Page request(const WebRequest &, Timestamp);
};
} // namespace arc::broker
