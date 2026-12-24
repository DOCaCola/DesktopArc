// SPDX-License-Identifier: MPL-2.0
#include "socket.hpp"
#include "tls_context.hpp"
#include "session.hpp"
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

namespace arc::direct {
namespace ssl = boost::asio::ssl;
namespace ws = boost::beast::websocket;
Listener::Listener(const identity::Device &device, const std::string &host)
    : context(ssl::context::tls_server) {
    configure_tls(context);
    device.configure_server(context.native_handle(), {&host, 1});
}
struct Socket::Stream {
    ws::stream<ssl::stream<Tcp::socket>, false> socket;
    std::optional<identity::PublicKey> peer;
    Stream(Tcp::socket transport, ssl::context &context) : socket(std::move(transport), context) {
        socket.read_message_max(max_frame);
        socket.text(true);
        boost::beast::get_lowest_layer(socket).set_option(Tcp::no_delay(true));
    }
};
Socket::Socket(std::unique_ptr<Stream> s) : stream(std::move(s)) {}
Socket::~Socket() = default;
Socket::Socket(Socket &&) noexcept = default;
Socket Socket::accept(Listener &listener, Tcp::socket tcp) {
    auto s = std::make_unique<Stream>(std::move(tcp), listener.context);
    s->socket.next_layer().handshake(ssl::stream_base::server);
    s->socket.accept();
    return Socket(std::move(s));
}
Socket Socket::connect(Tcp::socket tcp, const std::string &authority,
                       std::optional<identity::Fingerprint> pin, Confirm first_use) {
    ssl::context context(ssl::context::tls_client);
    configure_tls(context);
    auto s = std::make_unique<Stream>(std::move(tcp), context);
    auto &tls = s->socket.next_layer();
    tls.set_verify_mode(ssl::verify_peer);
    // The device certificate is self-signed. OpenSSL checks the signature,
    // lifetime and handshake. The peer key is the sole direct-mode trust anchor.
    if (X509_VERIFY_PARAM_set_flags(SSL_get0_param(tls.native_handle()), X509_V_FLAG_CHECK_SS_SIGNATURE) != 1)
        throw std::runtime_error("direct TLS verification");
    tls.set_verify_callback([](bool ok, ssl::verify_context &check) {
        auto ctx = check.native_handle();
        if (X509_STORE_CTX_get_error_depth(ctx) != 0)
            return false;
        return ok || X509_STORE_CTX_get_error(ctx) == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT;
    });
    tls.handshake(ssl::stream_base::client);
    auto leaf = SSL_get0_peer_certificate(tls.native_handle());
    if (!leaf)
        throw std::runtime_error("missing host certificate");
    s->peer = identity::PublicKey::certificate(leaf);
    auto observed = s->peer->fingerprint();
    if (pin) {
        if (observed != *pin)
            throw ChangedKey(observed);
    } else if (!first_use || !first_use(observed))
        throw std::runtime_error("host key was not approved");
    s->socket.handshake(authority, "/");
    return Socket(std::move(s));
}
identity::PublicKey Socket::host_key() const {
    return stream->peer.value();
}
void Socket::send(std::string_view message) {
    if (message.size() > max_frame)
        throw std::length_error("direct signal too large");
    stream->socket.write(boost::asio::buffer(message.data(), message.size()));
}
std::string Socket::receive() {
    boost::beast::flat_buffer data;
    stream->socket.read(data);
    if (!stream->socket.got_text())
        throw std::invalid_argument("direct signaling requires text");
    return boost::beast::buffers_to_string(data.data());
}
} // namespace arc::direct
