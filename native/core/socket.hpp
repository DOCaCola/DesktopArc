// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <functional>
#include <optional>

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
};
} // namespace arc::direct
