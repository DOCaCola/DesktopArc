// SPDX-License-Identifier: MPL-2.0
#include "platform_signer.hpp"
#include <openssl/core_dispatch.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/params.h>
#include <openssl/provider.h>
#include <openssl/rand.h>
#include <algorithm>
#include <cstring>
#include <new>
#include <stdexcept>

namespace arc::identity {
namespace {
// Keep this provider in a private library context so that general EC key
// generation, verification and key agreement still use the normal providers.
using Signer = std::shared_ptr<const PlatformSigner>;
struct Key {
    Signer signer;
    PlatformSigner::Point point;
};

// EVP_PKEY_fromdata imports synchronously. An import can only bind the
// service-held signer in this scope and must match its public point.
thread_local const Key *loading = nullptr;
void *new_key(void *) {
    return new (std::nothrow) Key{};
}
void free_key(void *p) {
    delete static_cast<Key *>(p);
}
int import_key(void *p, int selection, const OSSL_PARAM *params) {
    auto pub = OSSL_PARAM_locate_const(params, OSSL_PKEY_PARAM_PUB_KEY);
    if (!loading || !(selection & OSSL_KEYMGMT_SELECT_PRIVATE_KEY) || !pub ||
        pub->data_type != OSSL_PARAM_OCTET_STRING || pub->data_size != loading->point.size() ||
        std::memcmp(pub->data, loading->point.data(), pub->data_size) != 0)
        return 0;
    *static_cast<Key *>(p) = *loading;
    return 1;
}
const OSSL_PARAM *key_types(int) {
    static const OSSL_PARAM fields[] = {OSSL_PARAM_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, nullptr, 0),
                                        OSSL_PARAM_octet_string(OSSL_PKEY_PARAM_PUB_KEY, nullptr, 0),
                                        OSSL_PARAM_END};
    return fields;
}
int export_key(void *p, int selection, OSSL_CALLBACK *callback, void *arg) {
    if (selection & OSSL_KEYMGMT_SELECT_PRIVATE_KEY)
        return 0;
    auto &key = *static_cast<Key *>(p);
    char group[] = "prime256v1";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, group, 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, key.point.data(), key.point.size()),
        OSSL_PARAM_construct_end()};
    return callback(params, arg);
}
int has(const void *p, int) {
    return static_cast<const Key *>(p)->signer != nullptr;
}
int match(const void *a, const void *b, int) {
    return static_cast<const Key *>(a)->point == static_cast<const Key *>(b)->point;
}
const OSSL_PARAM *gettable(void *) {
    static const OSSL_PARAM fields[] = {
        OSSL_PARAM_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, nullptr, 0),
        OSSL_PARAM_octet_string(OSSL_PKEY_PARAM_PUB_KEY, nullptr, 0),
        OSSL_PARAM_octet_string(OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, nullptr, 0),
        OSSL_PARAM_int(OSSL_PKEY_PARAM_BITS, nullptr),
        OSSL_PARAM_int(OSSL_PKEY_PARAM_SECURITY_BITS, nullptr),
        OSSL_PARAM_int(OSSL_PKEY_PARAM_MAX_SIZE, nullptr),
        OSSL_PARAM_utf8_string(OSSL_PKEY_PARAM_DEFAULT_DIGEST, nullptr, 0),
        OSSL_PARAM_END};
    return fields;
}
int key_params(void *p, OSSL_PARAM *params) {
    auto &point = static_cast<Key *>(p)->point;
    auto number = [&](const char *name, int v) {
        auto field = OSSL_PARAM_locate(params, name);
        return !field || OSSL_PARAM_set_int(field, v);
    };
    auto text = [&](const char *name, const char *v) {
        auto field = OSSL_PARAM_locate(params, name);
        return !field || OSSL_PARAM_set_utf8_string(field, v);
    };
    auto bytes = [&](const char *name) {
        auto field = OSSL_PARAM_locate(params, name);
        return !field || OSSL_PARAM_set_octet_string(field, point.data(), point.size());
    };
    return number(OSSL_PKEY_PARAM_BITS, 256) && number(OSSL_PKEY_PARAM_SECURITY_BITS, 128) &&
           number(OSSL_PKEY_PARAM_MAX_SIZE, 72) && text(OSSL_PKEY_PARAM_DEFAULT_DIGEST, "SHA256") &&
           text(OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1") && bytes(OSSL_PKEY_PARAM_PUB_KEY) &&
           bytes(OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY);
}
const char *operation(int id) {
    return id == OSSL_OP_SIGNATURE ? "ECDSA" : nullptr;
}

struct Digest {
    Signer signer;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash{EVP_MD_CTX_new(), EVP_MD_CTX_free};
};
void *new_digest(void *, const char *) {
    auto result = std::unique_ptr<Digest>(new (std::nothrow) Digest);
    return result && result->hash ? result.release() : nullptr;
}
void free_digest(void *p) {
    delete static_cast<Digest *>(p);
}
void *copy_digest(void *p) {
    auto &ctx = *static_cast<Digest *>(p);
    auto copy = static_cast<Digest *>(new_digest(nullptr, nullptr));
    if (copy && !EVP_MD_CTX_copy_ex(copy->hash.get(), ctx.hash.get())) {
        delete copy;
        return nullptr;
    }
    if (copy)
        copy->signer = ctx.signer;
    return copy;
}
int start_digest(void *p, const char *algorithm, void *key, const OSSL_PARAM *) {
    auto &ctx = *static_cast<Digest *>(p);
    if (algorithm && !EVP_MD_is_a(EVP_sha256(), algorithm))
        return 0;
    if (key)
        ctx.signer = static_cast<Key *>(key)->signer;
    return ctx.signer && EVP_DigestInit_ex(ctx.hash.get(), EVP_sha256(), nullptr) == 1;
}
int update_digest(void *p, const unsigned char *data, size_t length) {
    return EVP_DigestUpdate(static_cast<Digest *>(p)->hash.get(), data, length);
}
int finish_digest(void *p, unsigned char *out, size_t *written, size_t capacity) {
    if (!out) {
        *written = 72;
        return 1;
    }
    auto &ctx = *static_cast<Digest *>(p);
    std::array<unsigned char, 32> digest;
    if (EVP_DigestFinal_ex(ctx.hash.get(), digest.data(), nullptr) != 1)
        return 0;
    try {
        auto raw = ctx.signer->sign(digest);
        std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)> sig(ECDSA_SIG_new(), ECDSA_SIG_free);
        std::unique_ptr<BIGNUM, decltype(&BN_free)> r(BN_bin2bn(raw.data(), 32, nullptr), BN_free);
        std::unique_ptr<BIGNUM, decltype(&BN_free)> s(BN_bin2bn(raw.data() + 32, 32, nullptr), BN_free);
        if (!sig || !r || !s || !ECDSA_SIG_set0(sig.get(), r.get(), s.get()))
            return 0;
        r.release();
        s.release();
        int len = i2d_ECDSA_SIG(sig.get(), nullptr);
        if (len <= 0 || size_t(len) > capacity || i2d_ECDSA_SIG(sig.get(), &out) != len)
            return 0;
        *written = size_t(len);
        return 1;
    } catch (...) {
        // C dispatch boundary. Any platform failure terminates the operation.
        return 0;
    }
}
int digest_params(void *, OSSL_PARAM *params) {
    // DER AlgorithmIdentifier for ecdsa-with-SHA256 (1.2.840.10045.4.3.2).
    static constexpr unsigned char id[] = {0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86,
                                           0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
    auto alg = OSSL_PARAM_locate(params, OSSL_SIGNATURE_PARAM_ALGORITHM_ID);
    auto hash = OSSL_PARAM_locate(params, OSSL_SIGNATURE_PARAM_DIGEST);
    return (!alg || OSSL_PARAM_set_octet_string(alg, id, sizeof id)) &&
           (!hash || OSSL_PARAM_set_utf8_string(hash, "SHA256"));
}
const OSSL_PARAM *digest_fields(void *, void *) {
    static const OSSL_PARAM fields[] = {
        OSSL_PARAM_octet_string(OSSL_SIGNATURE_PARAM_ALGORITHM_ID, nullptr, 0),
        OSSL_PARAM_utf8_string(OSSL_SIGNATURE_PARAM_DIGEST, nullptr, 0), OSSL_PARAM_END};
    return fields;
}

#define ARC_FUNCTION(id, fn) {OSSL_FUNC_##id, reinterpret_cast<void (*)(void)>(fn)}
const OSSL_ALGORITHM *query(void *, int id, int *no_cache) {
    static const OSSL_DISPATCH keys[] = {ARC_FUNCTION(KEYMGMT_NEW, new_key),
                                         ARC_FUNCTION(KEYMGMT_FREE, free_key),
                                         ARC_FUNCTION(KEYMGMT_IMPORT, import_key),
                                         ARC_FUNCTION(KEYMGMT_IMPORT_TYPES, key_types),
                                         ARC_FUNCTION(KEYMGMT_EXPORT, export_key),
                                         ARC_FUNCTION(KEYMGMT_EXPORT_TYPES, key_types),
                                         ARC_FUNCTION(KEYMGMT_HAS, has),
                                         ARC_FUNCTION(KEYMGMT_MATCH, match),
                                         ARC_FUNCTION(KEYMGMT_GET_PARAMS, key_params),
                                         ARC_FUNCTION(KEYMGMT_GETTABLE_PARAMS, gettable),
                                         ARC_FUNCTION(KEYMGMT_QUERY_OPERATION_NAME, operation),
                                         {0, nullptr}};
    static const OSSL_DISPATCH signatures[] = {ARC_FUNCTION(SIGNATURE_NEWCTX, new_digest),
                                               ARC_FUNCTION(SIGNATURE_FREECTX, free_digest),
                                               ARC_FUNCTION(SIGNATURE_DUPCTX, copy_digest),
                                               ARC_FUNCTION(SIGNATURE_DIGEST_SIGN_INIT, start_digest),
                                               ARC_FUNCTION(SIGNATURE_DIGEST_SIGN_UPDATE, update_digest),
                                               ARC_FUNCTION(SIGNATURE_DIGEST_SIGN_FINAL, finish_digest),
                                               ARC_FUNCTION(SIGNATURE_GET_CTX_PARAMS, digest_params),
                                               ARC_FUNCTION(SIGNATURE_GETTABLE_CTX_PARAMS, digest_fields),
                                               {0, nullptr}};
    static const OSSL_ALGORITHM keymgmt[] = {
        {"EC:id-ecPublicKey:1.2.840.10045.2.1", "provider=desktoparc", keys, "Host P-256"},
        {nullptr, nullptr, nullptr, nullptr}};
    static const OSSL_ALGORITHM signing[] = {{"ECDSA", "provider=desktoparc", signatures, "Host ECDSA"},
                                             {nullptr, nullptr, nullptr, nullptr}};
    *no_cache = 0;
    if (id == OSSL_OP_KEYMGMT)
        return keymgmt;
    return id == OSSL_OP_SIGNATURE ? signing : nullptr;
}
int initialize(const OSSL_CORE_HANDLE *, const OSSL_DISPATCH *, const OSSL_DISPATCH **out, void **context) {
    static const OSSL_DISPATCH functions[] = {ARC_FUNCTION(PROVIDER_QUERY_OPERATION, query), {0, nullptr}};
    *context = nullptr;
    *out = functions;
    return 1;
}
#undef ARC_FUNCTION

struct Provider {
    std::unique_ptr<OSSL_LIB_CTX, decltype(&OSSL_LIB_CTX_free)> context{OSSL_LIB_CTX_new(),
                                                                        OSSL_LIB_CTX_free};
    std::unique_ptr<OSSL_PROVIDER, decltype(&OSSL_PROVIDER_unload)> provider{nullptr, OSSL_PROVIDER_unload};
    Provider() {
        if (!context || !OSSL_PROVIDER_add_builtin(context.get(), "desktoparc", initialize))
            throw std::runtime_error("register platform signer");
        provider.reset(OSSL_PROVIDER_load(context.get(), "desktoparc"));
        if (!provider)
            throw std::runtime_error("load platform signer");
    }
};
} // namespace

Device platform_device(std::shared_ptr<const PlatformSigner> signer) {
    static Provider provider;
    Key material{signer, signer->point()};
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        EVP_PKEY_CTX_new_from_name(provider.context.get(), "EC", "provider=desktoparc"), EVP_PKEY_CTX_free);
    if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) != 1)
        throw std::runtime_error("initialize platform device key");
    auto params = std::array{OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, material.point.data(),
                                                               material.point.size()),
                             OSSL_PARAM_construct_end()};
    EVP_PKEY *key = nullptr;
    loading = &material;
    int result = EVP_PKEY_fromdata(ctx.get(), &key, EVP_PKEY_KEYPAIR, params.data());
    loading = nullptr;
    if (result != 1)
        throw std::runtime_error("load platform device key");
    Device device(std::shared_ptr<EVP_PKEY>(key, EVP_PKEY_free));
    // The provider cannot export a private scalar for a software pairwise check.
    // Validate the point with the regular provider and prove possession.
    auto pub = device.public_key();
    std::array<unsigned char, 32> nonce;
    if (RAND_bytes(nonce.data(), nonce.size()) != 1)
        throw std::runtime_error("platform key challenge");
    auto proof =
        Proof::challenge(pub.fingerprint(), {reinterpret_cast<const char *>(nonce.data()), nonce.size()});
    if (!pub.verify(proof, device.sign(proof)))
        throw std::runtime_error("platform key does not match the public point");
    return device;
}
} // namespace arc::identity
