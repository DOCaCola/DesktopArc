// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "link.hpp"

namespace arc::broker {
using Proxy = std::optional<std::string>;
using DetectProxy = std::function<Proxy(const Address &, std::stop_token)>;
Proxy detect_proxy(const Address &, std::stop_token);
Proxy machine_proxy();
Proxy select_proxy(const Address &, const std::string &configured, std::stop_token,
                   const DetectProxy &detect = detect_proxy, const std::function<Proxy()> &machine = machine_proxy);

// Select once per attempt, and pass the same selection to ICE for TURN streams.
class HostDial {
    Address address;
    std::stop_token stop;
    Proxy proxy;
    boost::asio::ip::tcp::socket connect(boost::asio::io_context &, const Address &);

  public:
    HostDial(const Address &target, const std::string &configured, std::stop_token token)
        : address(target), stop(token), proxy(select_proxy(target, configured, token)) {}
    const Proxy &selected_proxy() const { return proxy; }
    Json post(const char *path, const Json &body);
    std::unique_ptr<Link> open(const Authenticate &);
};
} // namespace arc::broker
