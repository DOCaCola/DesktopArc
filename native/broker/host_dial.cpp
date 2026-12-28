// SPDX-License-Identifier: MPL-2.0
#include "windows_lookup.hpp"
#include "turn.hpp"
#include "dial_step.hpp"
#include <boost/asio/connect.hpp>

namespace arc::broker {
namespace {
using Tcp = boost::asio::ip::tcp;
using namespace std::chrono_literals;
void check_stop(std::stop_token stop) {
    if (stop.stop_requested())
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
}
} // namespace

Proxy select_proxy(const Address &address, const std::string &configured, std::stop_token stop,
                   const DetectProxy &detect, const std::function<Proxy()> &machine) {
    check_stop(stop);
    Proxy proxy;
    if (!configured.empty()) {
        proxy = configured;
    } else {
        try {
            // A successful DIRECT decision overrides the machine proxy.
            proxy = detect(address, stop);
        } catch (const std::system_error &) {
            check_stop(stop);
            proxy = machine();
        }
    }
    check_stop(stop);
    if (proxy)
        http_proxy(*proxy);
    return proxy;
}

Tcp::socket HostDial::connect(boost::asio::io_context &io, const Address &address) {
    check_stop(stop);
    std::optional<rtc::ProxyServer> tunnel;
    if (proxy)
        tunnel = http_proxy(*proxy);
    auto endpoints = win::resolve(tunnel ? tunnel->hostname : address.host,
                                  tunnel ? tunnel->port : address.port, stop);
    Tcp::socket socket(io);
    dial_step(socket, stop, 10s, [&](auto done) {
        boost::asio::async_connect(socket, endpoints, std::move(done));
    });
    if (tunnel)
        open_tunnel(socket, proxy_request(address.host, address.port, *tunnel), stop);
    return socket;
}

Json HostDial::post(const char *path, const Json &body) {
    return broker::post(address, path, body, [this](auto &io, const auto &target) {
        return connect(io, target);
    });
}

std::unique_ptr<Link> HostDial::open(const Authenticate &authenticate) {
    return std::make_unique<Link>(address, authenticate, [this](auto &io, const auto &target) {
        return connect(io, target);
    }, stop);
}
} // namespace arc::broker
