// SPDX-License-Identifier: MPL-2.0
#include <openssl/pem.h>
#include "windows_policy.hpp"
#include <iostream>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <vector>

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
    int length = i2d_X509(root.get(), nullptr);
    require(length > 0);
    std::vector<unsigned char> bytes(length);
    auto cursor = bytes.data();
    require(i2d_X509(root.get(), &cursor) == length);
    auto close_store = [](HCERTSTORE store) { CertCloseStore(store, 0); };
    std::unique_ptr<void, decltype(close_store)> anchors(
        CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr), close_store);
    require(anchors && CertAddEncodedCertificateToStore(anchors.get(), X509_ASN_ENCODING, bytes.data(),
                                                        length, CERT_STORE_ADD_NEW, nullptr));
    CERT_CHAIN_ENGINE_CONFIG options{};
    options.cbSize = sizeof options;
    options.hExclusiveRoot = anchors.get();
    options.dwFlags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL;
    HCERTCHAINENGINE engine = nullptr;
    require(CertCreateCertificateChainEngine(&options, &engine));
    std::unique_ptr<void, decltype(&CertFreeCertificateChainEngine)> owner(engine,
                                                                           CertFreeCertificateChainEngine);
    auto evaluate = [&](X509 *leaf, const wchar_t *name, HCERTCHAINENGINE verifier) {
        auto release = [](STACK_OF(X509) *items) { sk_X509_free(items); };
        std::unique_ptr<STACK_OF(X509), decltype(release)> chain(sk_X509_new_null(), release);
        require(sk_X509_push(chain.get(), leaf) && sk_X509_push(chain.get(), intermediate.get()) &&
                sk_X509_push(chain.get(), root.get()));
        std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(X509_STORE_CTX_new(),
                                                                                X509_STORE_CTX_free);
        require(X509_STORE_CTX_init(context.get(), nullptr, leaf, chain.get()) == 1);
        return arc::tls::evaluate_server(context.get(), name, verifier);
    };
    require(!evaluate(server.get(), L"media.example.test", HCCE_CURRENT_USER));
    require(evaluate(server.get(), L"media.example.test", engine));
    require(evaluate(server.get(), L"127.0.0.1", engine));
    require(!evaluate(server.get(), L"other.example.test", engine));
    require(!evaluate(server.get(), L"127.0.0.2", engine));
    require(!evaluate(client.get(), L"media.example.test", engine));
    std::cout << "Checked Windows trust, isolated root, DNS, IP and certificate usage\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
