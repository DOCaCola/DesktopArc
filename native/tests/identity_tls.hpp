// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "identity.hpp"
#include <openssl/ssl.h>
#include <source_location>
#include <stdexcept>

namespace arc::test {
using namespace arc::identity;
inline void require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok)
        throw std::runtime_error("platform key check at line " + std::to_string(where.line()));
}
using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using Stream = std::unique_ptr<SSL, decltype(&SSL_free)>;
struct ServerHandshakeFailure : std::runtime_error {
    ServerHandshakeFailure() : std::runtime_error("server TLS handshake failed") {}
};
inline void handshake(SSL_CTX *server, const Fingerprint &pin, int version) {
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    require(client && SSL_CTX_set_min_proto_version(client.get(), version) == 1 &&
            SSL_CTX_set_max_proto_version(client.get(), version) == 1);
    Stream a(SSL_new(client.get()), SSL_free), b(SSL_new(server), SSL_free);
    BIO *left, *right;
    require(a && b);
    require(BIO_new_bio_pair(&left, 0, &right, 0) == 1);
    SSL_set_bio(a.get(), left, left);
    SSL_set_bio(b.get(), right, right);
    SSL_set_connect_state(a.get());
    SSL_set_accept_state(b.get());
    for (unsigned step = 0; step < 20; ++step) {
        for (auto ssl : {a.get(), b.get()}) {
            if (SSL_is_init_finished(ssl))
                continue;
            int result = SSL_do_handshake(ssl);
            if (result != 1) {
                int error = SSL_get_error(ssl, result);
                if (ssl == b.get() && error == SSL_ERROR_SSL)
                    throw ServerHandshakeFailure();
                require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE);
            }
        }
        if (SSL_is_init_finished(a.get()) && SSL_is_init_finished(b.get()))
            break;
    }
    require(SSL_is_init_finished(a.get()) && SSL_is_init_finished(b.get()));
    auto leaf = SSL_get0_peer_certificate(a.get());
    require(leaf && PublicKey::certificate(leaf).fingerprint() == pin &&
            X509_verify(leaf, X509_get0_pubkey(leaf)) == 1);
}
} // namespace arc::test
