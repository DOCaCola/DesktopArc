// SPDX-License-Identifier: MPL-2.0
#include "apple_trust.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <Security/SecCertificate.h>
#include <Security/SecPolicy.h>
#include <stdexcept>

namespace arc::tls {
namespace {
template <class T> auto retain_created(T value) {
    if (!value)
        throw std::runtime_error("creating macOS trust object");
    return std::unique_ptr<std::remove_pointer_t<T>, decltype(&CFRelease)>(value, &CFRelease);
}
void append(CFMutableArrayRef chain, X509 *certificate) {
    unsigned char *encoded = nullptr;
    int length = i2d_X509(certificate, &encoded);
    if (length <= 0)
        throw std::runtime_error("encoding server certificate");
    auto data = CFDataCreate(nullptr, encoded, length);
    OPENSSL_free(encoded);
    auto bytes = retain_created(data);
    auto item = retain_created(SecCertificateCreateWithData(nullptr, bytes.get()));
    CFArrayAppendValue(chain, item.get());
}
} // namespace

Trust server_trust(const std::string &host, X509_STORE_CTX *chain) {
    auto leaf = X509_STORE_CTX_get0_cert(chain);
    if (!leaf || host.empty() || host.find('\0') != std::string::npos)
        throw std::invalid_argument("missing server identity");
    auto certificates = retain_created(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
    append(certificates.get(), leaf);
    auto sent = X509_STORE_CTX_get0_untrusted(chain);
    for (int i = 0; i < sk_X509_num(sent); ++i) {
        auto item = sk_X509_value(sent, i);
        if (X509_cmp(item, leaf) != 0)
            append(certificates.get(), item);
    }
    auto name = retain_created(CFStringCreateWithCString(nullptr, host.c_str(), kCFStringEncodingUTF8));
    auto policy = retain_created(SecPolicyCreateSSL(true, name.get()));
    SecTrustRef raw = nullptr;
    if (SecTrustCreateWithCertificates(certificates.get(), policy.get(), &raw) != errSecSuccess)
        throw std::runtime_error("creating server trust");
    auto trust = retain_created(raw);
    // Keep connection checks local, including when a TURN proxy is required.
    if (SecTrustSetNetworkFetchAllowed(trust.get(), false) != errSecSuccess)
        throw std::runtime_error("configuring server trust");
    return trust;
}

int AppleTrust::verify(X509_STORE_CTX *chain, void *owner) noexcept {
    try {
        auto trust = server_trust(static_cast<AppleTrust *>(owner)->host, chain);
        if (SecTrustEvaluateWithError(trust.get(), nullptr)) {
            X509_STORE_CTX_set_error(chain, X509_V_OK);
            return 1;
        }
        X509_STORE_CTX_set_error(chain, X509_V_ERR_CERT_REJECTED);
    } catch (...) {
        X509_STORE_CTX_set_error(chain, X509_V_ERR_APPLICATION_VERIFICATION);
    }
    return 0;
}
void AppleTrust::configure(SSL_CTX *context, const std::string &server) {
    host = server;
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_cert_verify_callback(context, verify, this);
}
} // namespace arc::tls
