// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "platform_signer.hpp"
#include "identity_tls.hpp"
#include <openssl/core_names.h>
#include <atomic>
#include <optional>

namespace arc::test {
// The hardware interface exposes only the public point and a fixed-size
// ECDSA result. Use an ephemeral OpenSSL key as the test implementation.
struct TestKey final : PlatformSigner {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{
        EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free};
    mutable std::atomic_uint calls = 0;
    bool fail = false;
    std::optional<Point> advertised;
    Point point() const override {
        if (advertised)
            return *advertised;
        Point result;
        size_t length;
        require(key &&
                EVP_PKEY_get_octet_string_param(key.get(), OSSL_PKEY_PARAM_PUB_KEY, result.data(),
                                                result.size(), &length) == 1 &&
                length == result.size());
        return result;
    }
    Signature sign(Hash digest) const override {
        ++calls;
        if (fail)
            throw std::runtime_error("signer unavailable");
        std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(EVP_PKEY_CTX_new(key.get(), nullptr),
                                                                        EVP_PKEY_CTX_free);
        unsigned char encoded[72];
        size_t n = sizeof encoded;
        require(ctx && EVP_PKEY_sign_init(ctx.get()) == 1 &&
                EVP_PKEY_CTX_set_signature_md(ctx.get(), EVP_sha256()) == 1 &&
                EVP_PKEY_sign(ctx.get(), encoded, &n, digest.data(), digest.size()) == 1);
        const unsigned char *p = encoded;
        std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)> sig(d2i_ECDSA_SIG(nullptr, &p, long(n)),
                                                                  ECDSA_SIG_free);
        Signature raw;
        require(sig && BN_bn2binpad(ECDSA_SIG_get0_r(sig.get()), raw.data(), 32) == 32 &&
                BN_bn2binpad(ECDSA_SIG_get0_s(sig.get()), raw.data() + 32, 32) == 32);
        return raw;
    }
};
} // namespace arc::test
