// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "host_dial.hpp"
#include <source_location>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

namespace broker_fixture {
namespace net = boost::asio;
namespace ssl = net::ssl;
namespace beast = boost::beast;
using Tcp = net::ip::tcp;
using namespace std::chrono_literals;
using namespace arc::broker;
using Clock = std::chrono::steady_clock;
inline void check(bool valid, std::source_location at = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("broker fixture check failed at line " + std::to_string(at.line()));
}
struct Listener {
    net::io_context io;
    Tcp::acceptor server{io, {net::ip::address_v4::loopback(), 0}};
    std::string url = "http://127.0.0.1:" + std::to_string(server.local_endpoint().port());
    Tcp::socket accept() {
        io.restart();
        Tcp::socket socket(io);
        std::optional<boost::system::error_code> status;
        server.async_accept(socket, [&](auto error) { status = error; });
        io.run_for(9s);
        check(status && !*status);
        const DWORD timeout = 6000;
        for (auto option : {SO_SNDTIMEO, SO_RCVTIMEO})
            check(!setsockopt(socket.native_handle(), SOL_SOCKET, option,
                              reinterpret_cast<const char *>(&timeout), sizeof timeout));
        return socket;
    }
};
inline std::string header(Tcp::socket &socket) {
    beast::flat_buffer data;
    beast::http::request<beast::http::empty_body> request;
    beast::http::read(socket, data, request);
    return std::string(request.method_string()) + " " + std::string(request.target());
}
inline void write(Tcp::socket &socket, const std::string &message) {
    net::write(socket, net::buffer(message));
}
struct FixtureServer {
    ssl::context context{ssl::context::tls_server};
    FixtureServer() {
        const std::string name = "media.example.test";
        arc::identity::Device::generate().configure_server(context.native_handle(), {&name, 1});
    }
    X509 *leaf() { return SSL_CTX_get0_certificate(context.native_handle()); }
    std::string pin() {
        arc::identity::Fingerprint digest;
        unsigned length;
        check(X509_digest(leaf(), EVP_sha256(), digest.bytes.data(), &length) && length == digest.bytes.size());
        return digest.hex();
    }
};
using WebSocket = beast::websocket::stream<ssl::stream<Tcp::socket>, false>;
inline void serve(Tcp::socket socket, FixtureServer &server, const std::string &name, bool turn, bool accept,
                  const std::function<void(WebSocket &, const Json &)> &exchange = {}) {
    check(header(socket) == "CONNECT " + name + (turn ? ":5349" : ":443"));
    write(socket, "HTTP/1.1 200 OK\r\n\r\n");
    ssl::stream<Tcp::socket> stream(std::move(socket), server.context);
    boost::system::error_code error;
    stream.handshake(ssl::stream_base::server, error);
    if (!accept) {
        check(bool(error));
        return;
    }
    if (error)
        throw boost::system::system_error(error);
    if (turn) {
        std::array<char, 8> packet;
        net::read(stream, net::buffer(packet));
        net::write(stream, net::buffer(packet));
        return;
    }
    beast::websocket::stream<ssl::stream<Tcp::socket>, false> ws(std::move(stream));
    ws.accept();
    ws.text(true);
    auto nonce = challenge();
    ws.write(net::buffer(Json{{"type", "challenge"}, {"nonce", nonce}}.dump()));
    beast::flat_buffer data;
    ws.read(data);
    auto response = arc::wire::parse(arc::wire::Link::ToBroker, beast::buffers_to_string(data.data()));
    auto key = arc::identity::PublicKey::parse(response.at("key").get<std::string>());
    check(key.verify(arc::identity::Proof::broker("https://" + name, decode_nonce(nonce)),
                     response.at("signature").get<std::string>()));
    Json welcome{{"type", "welcome"}, {"device_id", "fixture"},
                 {"account", {{"email", "fixture@example.test"}, {"display_name", "Fixture"}}},
                 {"relays", relays_for({}, "fixture", 100)}};
    if (exchange)
        exchange(ws, welcome);
    else
        ws.write(net::buffer(welcome.dump()));
}
} // namespace broker_fixture
