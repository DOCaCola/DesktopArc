// SPDX-License-Identifier: MPL-2.0
#include "link.hpp"
#include "dial_step.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/x509v3.h>
#ifdef __APPLE__
#include "apple_trust.hpp"
#elif defined(_WIN32)
#include "windows_trust.hpp"
#endif

namespace arc::broker {
namespace net = boost::asio;
namespace ssl = net::ssl;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using Tcp = net::ip::tcp;
Tcp::socket connect_tcp(net::io_context &io, const Address &broker) {
    Tcp::resolver resolver(io);
    Tcp::socket socket(io);
    net::connect(socket, resolver.resolve(broker.host, std::to_string(broker.port)));
    return socket;
}
using namespace std::chrono_literals;
void open_tunnel(Tcp::socket &socket, const std::string &request, std::stop_token stop) {
    dial_step(socket, stop, 10s, [&](auto done) { net::async_write(socket, net::buffer(request), std::move(done)); });
    boost::beast::flat_buffer data;
    http::response_parser<http::empty_body> response;
    response.skip(true);
    dial_step(socket, stop, 10s, [&](auto done) { http::async_read_header(socket, data, response, std::move(done)); });
    if (response.get().result_int() != 200 || data.size())
        throw ProxyRefused();
}

namespace {
struct Transport {
    net::io_context io;
#ifdef __APPLE__
    arc::tls::AppleTrust system_trust;
#elif defined(_WIN32)
    arc::tls::WindowsTrust system_trust;
#endif
    ssl::context context{ssl::context::tls_client};
    ssl::stream<Tcp::socket> connect(const Address &broker, const Dial &dial, std::stop_token stop = {}) {
        if (!broker.pin) {
#if defined(__APPLE__) || defined(_WIN32)
            system_trust.configure(context.native_handle(), broker.host);
#else
            context.set_default_verify_paths();
#endif
        }
        ssl::stream<Tcp::socket> stream(dial(io, broker), context);
        auto handle = stream.native_handle();
        if (SSL_set_min_proto_version(handle, TLS1_2_VERSION) != 1)
            throw std::runtime_error("broker TLS version");
        boost::system::error_code ec;
        net::ip::make_address(broker.host, ec);
        if (ec && SSL_set_tlsext_host_name(handle, broker.host.c_str()) != 1)
            throw std::runtime_error("broker SNI");
        stream.set_verify_mode(ssl::verify_peer);
        if (broker.pin) {
            stream.set_verify_callback([pin = *broker.pin](bool, ssl::verify_context &check) {
                auto ctx = check.native_handle();
                // Pin the complete DER leaf, never an intermediate certificate.
                if (X509_STORE_CTX_get_error_depth(ctx) > 0)
                    return true;
                identity::Fingerprint actual;
                unsigned len = 0;
                auto cert = X509_STORE_CTX_get_current_cert(ctx);
                return cert && X509_digest(cert, EVP_sha256(), actual.bytes.data(), &len) == 1 &&
                       len == actual.bytes.size() && actual == pin;
            });
        }
#if !defined(__APPLE__) && !defined(_WIN32)
        else
            stream.set_verify_callback(ssl::host_name_verification(broker.host));
#endif
        stream.next_layer().set_option(Tcp::no_delay(true));
        dial_step(stream.next_layer(), stop, 10s, [&](auto done) {
            stream.async_handshake(ssl::stream_base::client, std::move(done));
        });
        return stream;
    }
};
} // namespace
Json post(const Address &broker, const char *path, const Json &data, const Dial &dial) {
    Transport transport;
    auto stream = transport.connect(broker, dial);
    http::request<http::string_body> request(http::verb::post, path, 11);
    request.set(http::field::host, broker.authority);
    request.set(http::field::content_type, "application/json");
    request.set(http::field::accept, "application/json");
    request.keep_alive(false);
    request.body() = data.dump();
    request.prepare_payload();
    http::write(stream, request);
    http::response_parser<http::string_body> parser;
    parser.body_limit(body_limit);
    beast::flat_buffer buffer;
    http::read(stream, buffer, parser);
    auto response = parser.release();
    if (response.result_int() == 400) {
        auto error = Json::parse(response.body(), nullptr, false);
        if (error.is_object() && error.contains("error") && error.at("error").is_string())
            throw Refused(400, error.at("error").get<std::string>());
    }
    if (response.result_int() != 200)
        throw Refused(response.result_int(), "broker HTTP failure");
    return Json::parse(response.body());
}
Json authorize(const Address &broker, const Profile &profile, const Dial &dial) {
    return post(broker, authorize_path, profile.describe(), dial);
}
Json poll(const Address &broker, const Profile &profile, View code, const Dial &dial) {
    return post(broker, token_path, profile.poll(broker, code), dial);
}
Json enroll(const Address &broker, const Profile &profile, View token) {
    return post(broker, enroll_path, profile.enroll(broker, token), connect_tcp);
}
struct Link::Connection {
    Transport tls;
    beast::flat_buffer incoming;
    std::string outgoing;
    ws::stream<ssl::stream<Tcp::socket>, false> socket;
    std::stop_token stop;
    Connection(const Address &broker, const Dial &dial, std::stop_token token)
        : socket(tls.connect(broker, dial, token)), stop(token) {
        socket.read_message_max(max_frame);
        socket.text(true);
        dial_step(beast::get_lowest_layer(socket), stop, 10s, [&](auto done) {
            socket.async_handshake(broker.authority, connect_path, std::move(done));
        });
    }
};
Link::Link(const Address &broker, const Profile &profile, const Dial &dial)
    : Link(broker, [&profile](const Address &address, View nonce) {
          return profile.authenticate(address, nonce);
      }, dial) {}
Link::Link(const Address &broker, const Authenticate &authenticate, const Dial &dial, std::stop_token stop)
    : connection(std::make_unique<Connection>(broker, dial, stop)) {
    auto &socket = connection->socket;
    auto &tcp = beast::get_lowest_layer(socket);
    auto signal = [&] {
        beast::flat_buffer data;
        dial_step(tcp, stop, 20s, [&](auto done) { socket.async_read(data, std::move(done)); });
        if (!socket.got_text())
            throw std::invalid_argument("binary broker signal");
        return wire::parse(wire::Link::FromBroker, beast::buffers_to_string(data.data()));
    };
    auto request = signal();
    if (request.at("type") != "challenge")
        throw std::invalid_argument("expected broker challenge");
    auto response = authenticate(broker, request.at("nonce").get_ref<const std::string &>()).dump();
    wire::parse(wire::Link::ToBroker, response);
    dial_step(tcp, stop, 20s, [&](auto done) { socket.async_write(net::buffer(response), std::move(done)); });
    welcome = signal();
    if (welcome.at("type") == "unknown_device")
        throw Refused(403, "unknown device");
    if (welcome.at("type") != "welcome")
        throw std::invalid_argument("expected broker welcome");
}
Link::~Link() = default;
void Link::send(const Json &message) {
    auto text = message.dump();
    wire::parse(wire::Link::ToBroker, text);
    connection->socket.write(net::buffer(text));
}
Json Link::receive() {
    beast::flat_buffer buffer;
    connection->socket.read(buffer);
    if (!connection->socket.got_text())
        throw std::invalid_argument("binary broker signal");
    return wire::parse(wire::Link::FromBroker, beast::buffers_to_string(buffer.data()));
}
void Link::wake() {
    net::post(connection->tls.io, [] {});
}
void Link::dispatch(const std::function<std::optional<std::string>()> &next,
                    const std::function<void()> &delivered, const std::function<void(Json)> &received,
                    const std::function<std::vector<std::string>()> &departures) {
    using namespace std::chrono_literals;
    auto &io = connection->tls.io;
    auto &socket = connection->socket;
    auto &data = connection->incoming;
    auto &outgoing = connection->outgoing;
    // No sync operations follow this call. Throwing out of run_one
    // retires this link, including any pending operations, as a unit.
    io.restart();
    // On account withdrawal let the link thread finish its current write
    // and send the byes. Never wait for the socket on the service reader.
    net::steady_timer deadline(io);
    std::optional<std::vector<std::string>> final;
    std::stop_callback withdraw(connection->stop, [&] {
        if (!departures)
            return io.stop();
        net::post(io, [&] {
            deadline.expires_after(300ms);
            deadline.async_wait([&](auto) { io.stop(); });
            final = departures();
        });
    });
    socket.set_option(ws::stream_base::timeout{ws::stream_base::none(), 60s, false});
    net::steady_timer ping(io);
    bool reading = false, writing = false, scheduled = false, ping_due = false;
    for (;;) {
        if (!reading) {
            reading = true;
            socket.async_read(data, [&](boost::system::error_code ec, size_t) {
                if (ec)
                    throw boost::system::system_error(ec);
                if (!socket.got_text())
                    throw std::invalid_argument("binary broker signal");
                auto text = beast::buffers_to_string(data.data());
                data.consume(data.size());
                reading = false;
                if (!final)
                    if (auto message = wire::broker_update(text))
                        received(std::move(*message));
            });
        }
        if (!scheduled && !ping_due) {
            scheduled = true;
            ping.expires_after(25s);
            ping.async_wait([&](boost::system::error_code ec) {
                if (ec)
                    throw boost::system::system_error(ec);
                scheduled = false;
                ping_due = true;
            });
        }
        if (!writing) {
            if (final) {
                if (final->empty()) {
                    // Let the peer consume the final writes. The withdrawal
                    // deadline also bounds an unresponsive closing handshake.
                    socket.async_close(ws::close_code::normal, [&](auto) { io.stop(); });
                    while (io.run_one()) {}
                    return;
                }
                outgoing = std::move(final->back());
                final->pop_back();
                writing = true;
                socket.async_write(net::buffer(outgoing), [&](boost::system::error_code ec, size_t) {
                    if (ec)
                        throw boost::system::system_error(ec);
                    writing = false;
                });
            } else if (ping_due) {
                ping_due = false;
                writing = true;
                socket.async_ping({}, [&](boost::system::error_code ec) {
                    if (ec)
                        throw boost::system::system_error(ec);
                    writing = false;
                });
            } else if (auto packet = next()) {
                outgoing = std::move(*packet);
                writing = true;
                socket.async_write(net::buffer(outgoing), [&](boost::system::error_code ec, size_t) {
                    if (ec)
                        throw boost::system::system_error(ec);
                    writing = false;
                    delivered();
                });
            }
        }
        if (!io.run_one())
            throw boost::system::system_error(net::error::operation_aborted);
    }
}
CloseResult Link::close() {
    // Distinguish an acknowledged shutdown from a peer closing TCP before
    // TLS close_notify. Truncation during a data read remains an error.
    boost::system::error_code ec;
    connection->socket.close(ws::close_code::normal, ec);
    if (ec == ssl::error::stream_truncated)
        return CloseResult::Truncated;
    if (ec)
        throw boost::system::system_error(ec);
    return CloseResult::Confirmed;
}
} // namespace arc::broker
