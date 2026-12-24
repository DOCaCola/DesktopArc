// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <boost/asio/ssl/context.hpp>
#include <openssl/ssl.h>

namespace arc::direct {
inline void configure_tls(boost::asio::ssl::context &context) {
    auto native = context.native_handle();
    if (SSL_CTX_set_min_proto_version(native, TLS1_2_VERSION) != 1)
        throw std::runtime_error("direct TLS version");
    SSL_CTX_set_options(native, SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
}
} // namespace arc::direct
