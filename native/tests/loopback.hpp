// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "socket.hpp"
#include <boost/asio/io_context.hpp>
#include <future>
namespace arc::test {
struct Loopback {
    boost::asio::io_context io;
    direct::Listener listener;
    std::optional<direct::Socket> client, host;
    Loopback(const identity::Device &device, std::optional<identity::Fingerprint> pin,
             direct::Socket::Confirm confirm = {})
        : listener(device, "host.test") {
        using namespace direct;
        Tcp::acceptor acceptor(io, {boost::asio::ip::address_v4::loopback(), 0});
        auto endpoint = acceptor.local_endpoint();
        Tcp::socket socket(io);
        socket.connect(endpoint);
        auto accepted = acceptor.accept();
        auto server =
            std::async(std::launch::async, [&] { return Socket::accept(listener, std::move(accepted)); });
        client.emplace(Socket::connect(std::move(socket), "host.test:" + std::to_string(endpoint.port()), pin,
                                       std::move(confirm)));
        host.emplace(server.get());
    }
};
} // namespace arc::test
