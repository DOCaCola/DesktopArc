// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "protocol.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <functional>
#include <stop_token>

namespace arc::broker {
// The dialer supplies an already-connected byte stream. TLS, certificate
// verification and authentication always remain the link's responsibility.
using Dial = std::function<boost::asio::ip::tcp::socket(boost::asio::io_context &, const Address &)>;
boost::asio::ip::tcp::socket connect_tcp(boost::asio::io_context &, const Address &);
void open_tunnel(boost::asio::ip::tcp::socket &, const std::string &request, std::stop_token);
struct ProxyRefused : std::runtime_error {
    ProxyRefused() : std::runtime_error("broker proxy refused CONNECT") {}
};
class Refused : public std::runtime_error {
  public:
    unsigned status;
    Refused(unsigned status, const std::string &reason) : std::runtime_error(reason), status(status) {}
};
enum class CloseResult { Confirmed, Truncated };
class Link {
    struct Connection;
    std::unique_ptr<Connection> connection;
    Json welcome;

  public:
    Link(const Address &, const Profile &, const Dial & = connect_tcp);
    Link(const Address &, const Authenticate &, const Dial & = connect_tcp, std::stop_token = {});
    Link(const Link &) = delete;
    Link &operator=(const Link &) = delete;
    ~Link();
    const Json &registration() const { return welcome; }
    void send(const Json &);
    Json receive();
    // One I/O thread owns the WebSocket. The producer retains its first
    // packet until a successful write calls delivered(). wake() is the
    // only call allowed from other threads while dispatch is running.
    void dispatch(const std::function<std::optional<std::string>()> &next,
                  const std::function<void()> &delivered, const std::function<void(Json)> &received,
                  const std::function<std::vector<std::string>()> &departures = {});
    void wake();
    [[nodiscard]] CloseResult close();
};
Json post(const Address &, const char *path, const Json &, const Dial &);
Json authorize(const Address &, const Profile &, const Dial & = connect_tcp);
Json poll(const Address &, const Profile &, View code, const Dial & = connect_tcp);
Json enroll(const Address &, const Profile &, View token);
} // namespace arc::broker
