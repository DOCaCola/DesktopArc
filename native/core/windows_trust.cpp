// SPDX-License-Identifier: MPL-2.0
#include "windows_trust.hpp"
#include "windows_policy.hpp"
#include <memory>
#include <stdexcept>
#include <vector>

namespace arc::tls {
namespace {
using Certificate = std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>;
Certificate decode(X509 *certificate) {
    auto length = i2d_X509(certificate, nullptr);
    if (length <= 0)
        throw std::runtime_error("encoding server certificate");
    std::vector<unsigned char> bytes(length);
    auto cursor = bytes.data();
    if (i2d_X509(certificate, &cursor) != length)
        throw std::runtime_error("encoding server certificate");
    Certificate item(CertCreateCertificateContext(X509_ASN_ENCODING, bytes.data(), length),
                     CertFreeCertificateContext);
    if (!item)
        throw std::runtime_error("reading server certificate");
    return item;
}
} // namespace

bool evaluate_server(X509_STORE_CTX *context, std::wstring name, HCERTCHAINENGINE engine) {
    auto leaf = X509_STORE_CTX_get0_cert(context);
    if (!leaf || name.empty() || name.find(L'\0') != name.npos)
        throw std::invalid_argument("missing server identity");
    auto server = decode(leaf);
    auto close_store = [](HCERTSTORE store) { CertCloseStore(store, 0); };
    std::unique_ptr<void, decltype(close_store)> additional(
        CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr), close_store);
    if (!additional)
        throw std::runtime_error("opening temporary certificate store");
    auto sent = X509_STORE_CTX_get0_untrusted(context);
    for (int i = 0; i < sk_X509_num(sent); ++i) {
        auto item = sk_X509_value(sent, i);
        if (X509_cmp(item, leaf) != 0 &&
            !CertAddCertificateContextToStore(additional.get(), decode(item).get(), CERT_STORE_ADD_ALWAYS,
                                              nullptr))
            throw std::runtime_error("adding intermediate certificate");
    }
    // Never use the certificates supplied by the peer as trust anchors.
    char usage[] = szOID_PKIX_KP_SERVER_AUTH;
    char *usages[] = {usage};
    CERT_CHAIN_PARA options{};
    options.cbSize = sizeof options;
    options.RequestedUsage = {USAGE_MATCH_TYPE_AND, {1, usages}};
    PCCERT_CHAIN_CONTEXT raw = nullptr;
    // Keep an explicit proxy boundary. Chain building and revocation checks
    // use local information only, including when a proxy is required.
    constexpr DWORD flags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL | CERT_CHAIN_REVOCATION_CHECK_END_CERT |
                            CERT_CHAIN_REVOCATION_CHECK_CACHE_ONLY;
    if (!CertGetCertificateChain(engine, server.get(), nullptr, additional.get(), &options, flags, nullptr,
                                 &raw))
        throw std::runtime_error("building server certificate chain");
    std::unique_ptr<const CERT_CHAIN_CONTEXT, decltype(&CertFreeCertificateChain)> chain(
        raw, CertFreeCertificateChain);
    SSL_EXTRA_CERT_CHAIN_POLICY_PARA target{};
    target.cbSize = sizeof target;
    target.dwAuthType = AUTHTYPE_SERVER;
    target.pwszServerName = name.data();
    CERT_CHAIN_POLICY_PARA policy{};
    policy.cbSize = sizeof policy;
    // Match the existing platform verifier on unavailable revocation data.
    // A positive revocation result still rejects the connection.
    policy.dwFlags = CERT_CHAIN_POLICY_IGNORE_ALL_REV_UNKNOWN_FLAGS;
    policy.pvExtraPolicyPara = &target;
    CERT_CHAIN_POLICY_STATUS result{};
    result.cbSize = sizeof result;
    return CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain.get(), &policy, &result) &&
           result.dwError == ERROR_SUCCESS;
}

int WindowsTrust::verify(X509_STORE_CTX *context, void *owner) noexcept {
    try {
        bool ok = evaluate_server(context, static_cast<WindowsTrust *>(owner)->name, server_chain_engine());
        X509_STORE_CTX_set_error(context, ok ? X509_V_OK : X509_V_ERR_CERT_REJECTED);
        return ok;
    } catch (...) {
        X509_STORE_CTX_set_error(context, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }
}

void WindowsTrust::configure(SSL_CTX *context, const std::string &host) {
    if (host.empty() || host.find('\0') != host.npos)
        throw std::invalid_argument("missing server identity");
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host.c_str(), -1, nullptr, 0);
    if (!count)
        throw std::invalid_argument("invalid server identity");
    name.resize(count);
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host.c_str(), -1, name.data(), count))
        throw std::invalid_argument("invalid server identity");
    name.pop_back();
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_cert_verify_callback(context, verify, this);
}
} // namespace arc::tls
