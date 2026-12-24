// SPDX-License-Identifier: MPL-2.0
#include "identity.hpp"
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <algorithm>
#include <stdexcept>

namespace arc::identity {
namespace {
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("TLS certificate");
}
} // namespace
PublicKey PublicKey::certificate(X509 *leaf) {
    auto key = X509_get0_pubkey(leaf);
    char group[64];
    size_t size;
    require(key && EVP_PKEY_is_a(key, "EC") &&
            EVP_PKEY_get_group_name(key, group, sizeof group, &size) == 1 &&
            OBJ_txt2nid(group) == NID_X9_62_prime256v1);
    require(EVP_PKEY_up_ref(key) == 1);
    return PublicKey({key, EVP_PKEY_free});
}
void Device::configure_server(SSL_CTX *ctx, std::span<const std::string> hosts) const {
    require(!hosts.empty());
    std::string san;
    for (auto &host : hosts) {
        require(!host.empty() && host.size() <= 253 && host.find('\0') == host.npos);
        std::unique_ptr<ASN1_OCTET_STRING, decltype(&ASN1_OCTET_STRING_free)> address(
            a2i_IPADDRESS(host.c_str()), ASN1_OCTET_STRING_free);
        if (!san.empty())
            san += ',';
        if (address) {
            require(std::ranges::all_of(host, [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
                       c == '.' || c == ':';
            }));
            san += "IP:" + host;
        } else {
            auto remaining = std::string_view(host);
            while (!remaining.empty()) {
                auto split = remaining.find('.');
                auto label = remaining.substr(0, split);
                require(!label.empty() && label.size() <= 63 && label.front() != '-' && label.back() != '-' &&
                        std::ranges::all_of(label, [](unsigned char c) {
                            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                   (c >= '0' && c <= '9') || c == '-';
                        }));
                if (split == remaining.npos)
                    break;
                remaining.remove_prefix(split + 1);
            }
            san += "DNS:" + host;
        }
    }
    auto public_part = public_key();
    auto fingerprint = public_part.fingerprint();
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    auto leaf = cert.get();
    require(leaf && X509_set_version(leaf, 2) == 1 && X509_set_pubkey(leaf, public_part.key.get()) == 1);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> serial(BN_bin2bn(fingerprint.bytes.data(), 16, nullptr),
                                                       BN_free);
    require(serial && BN_to_ASN1_INTEGER(serial.get(), X509_get_serialNumber(leaf)));
    require(X509_gmtime_adj(X509_getm_notBefore(leaf), -300) &&
            X509_gmtime_adj(X509_getm_notAfter(leaf), 365L * 86400));
    auto subject = X509_get_subject_name(leaf);
    auto cn = "DesktopArc host " + fingerprint.short_id();
    require(X509_NAME_add_entry_by_NID(subject, NID_commonName, MBSTRING_ASC,
                                       reinterpret_cast<const unsigned char *>(cn.data()), int(cn.size()), -1,
                                       0) == 1 &&
            X509_set_issuer_name(leaf, subject) == 1);
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> ext(
        X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, san.data()), X509_EXTENSION_free);
    require(ext && X509_add_ext(leaf, ext.get(), -1) == 1 && X509_sign(leaf, key.get(), EVP_sha256()) > 0);
    require(SSL_CTX_use_certificate(ctx, leaf) == 1 && SSL_CTX_use_PrivateKey(ctx, key.get()) == 1 &&
            SSL_CTX_check_private_key(ctx) == 1);
}
} // namespace arc::identity
