// SPDX-License-Identifier: MPL-2.0
#include "apple_trust.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <Security/SecCertificate.h>
#include <openssl/pem.h>
#include <iostream>
#include <source_location>
#include <stdexcept>

namespace {
void require(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok)
        throw std::runtime_error("server trust check at line " + std::to_string(at.line()));
}
auto load(const char *file) {
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_file(file, "r"), BIO_free);
    require(bool(bio));
    std::unique_ptr<X509, decltype(&X509_free)> cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr),
                                                     X509_free);
    require(bool(cert));
    return cert;
}
} // namespace

int main() try {
    auto root = load("root.pem");
    auto intermediate = load("issuer.pem");
    auto server = load("server.pem");
    auto client = load("client.pem");
    unsigned char *encoded = nullptr;
    auto size = i2d_X509(root.get(), &encoded);
    require(size > 0);
    auto data = CFDataCreate(nullptr, encoded, size);
    OPENSSL_free(encoded);
    auto anchor = SecCertificateCreateWithData(nullptr, data);
    CFRelease(data);
    require(anchor);
    const void *certificates[] = {anchor};
    auto roots = CFArrayCreate(nullptr, certificates, 1, &kCFTypeArrayCallBacks);
    CFRelease(anchor);
    auto evaluate = [&](X509 *leaf, const char *name, bool trusted) {
        auto release = [](STACK_OF(X509) *items) { sk_X509_free(items); };
        std::unique_ptr<STACK_OF(X509), decltype(release)> chain(sk_X509_new_null(), release);
        require(sk_X509_push(chain.get(), leaf) && sk_X509_push(chain.get(), intermediate.get()) &&
                sk_X509_push(chain.get(), root.get()));
        std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(X509_STORE_CTX_new(),
                                                                                X509_STORE_CTX_free);
        require(X509_STORE_CTX_init(context.get(), nullptr, leaf, chain.get()) == 1);
        auto trust = arc::tls::server_trust(name, context.get());
        if (trusted) {
            require(SecTrustSetAnchorCertificates(trust.get(), roots) == errSecSuccess);
            require(SecTrustSetAnchorCertificatesOnly(trust.get(), true) == errSecSuccess);
        }
        return SecTrustEvaluateWithError(trust.get(), nullptr);
    };
    require(!evaluate(server.get(), "media.example.test", false));
    require(evaluate(server.get(), "media.example.test", true));
    require(evaluate(server.get(), "127.0.0.1", true));
    require(!evaluate(server.get(), "other.example.test", true));
    require(!evaluate(server.get(), "127.0.0.2", true));
    require(!evaluate(client.get(), "media.example.test", true));
    CFRelease(roots);
    std::cout << "Checked native trust, explicit test anchor, DNS, IP and certificate usage\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
