// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <openssl/ssl.h>
#include <string>

namespace arc::tls {
// The per-connection owner must outlive the TLS context and its sessions.
class WindowsTrust {
    std::wstring name;
    static int verify(X509_STORE_CTX *, void *) noexcept;

  public:
    WindowsTrust() = default;
    WindowsTrust(const WindowsTrust &) = delete;
    WindowsTrust &operator=(const WindowsTrust &) = delete;
    void configure(SSL_CTX *, const std::string &host);
};
} // namespace arc::tls
