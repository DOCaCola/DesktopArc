// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <openssl/ssl.h>
#include <Security/SecTrust.h>
#include <memory>
#include <type_traits>
#include <string>

namespace arc::tls {
using Trust = std::unique_ptr<std::remove_pointer_t<SecTrustRef>, decltype(&CFRelease)>;
Trust server_trust(const std::string &host, X509_STORE_CTX *chain);

// Certificates are evaluated during the handshake. The hostname belongs to
// this connection and must outlive the SSL context and its sessions.
class AppleTrust {
    std::string host;
    static int verify(X509_STORE_CTX *, void *) noexcept;

  public:
    AppleTrust() = default;
    AppleTrust(const AppleTrust &) = delete;
    AppleTrust &operator=(const AppleTrust &) = delete;
    void configure(SSL_CTX *context, const std::string &server);
};
} // namespace arc::tls
