// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <chrono>
#include <functional>
#include <optional>
#include <stop_token>

namespace arc::direct {
using Tcp = boost::asio::ip::tcp;
class Listener {
    boost::asio::ssl::context context;
    friend class Socket;

  public:
    Listener(const identity::Device &, const std::string &host);
};
// The caller owns the connection deadline and serializes access on a worker.
// On first use require an explicit comparison before sending any application data.
class Socket {
    struct Stream;
    std::unique_ptr<Stream> stream;
    explicit Socket(std::unique_ptr<Stream>);

  public:
    using Confirm = std::function<bool(identity::Fingerprint)>;
    static Socket accept(Listener &, Tcp::socket);
    static Socket connect(Tcp::socket, const std::string &authority, std::optional<identity::Fingerprint> pin,
                          Confirm first_use);
    identity::PublicKey host_key() const;
    Socket(Socket &&) noexcept;
    ~Socket();
    void send(std::string_view);
    std::string receive();
    // Client receive loop only. A stop leaves any outstanding read on the
    // executor so the last write can complete without a second socket owner.
    std::optional<std::string> receive(std::stop_token);
    void send_final(std::string, std::chrono::steady_clock::time_point);
};
} // namespace arc::direct
