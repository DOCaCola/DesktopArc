// SPDX-License-Identifier: MPL-2.0
#include "identity.hpp"
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/params.h>
#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <vector>

namespace arc::identity {
using View = std::string_view;
namespace {
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("device identity operation failed");
}
std::string base64(std::span<const uint8_t> bytes) {
    std::string out(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    int size =
        EVP_EncodeBlock(reinterpret_cast<unsigned char *>(out.data()), bytes.data(), int(bytes.size()));
    require(size > 0);
    out.resize(size);
    return out;
}
std::vector<uint8_t> unbase64(View s) {
    if (s.empty() || s.size() > 128 || s.size() % 4)
        throw std::invalid_argument("identity encoding length");
    std::vector<uint8_t> out(s.size());
    auto size = EVP_DecodeBlock(out.data(), reinterpret_cast<const uint8_t *>(s.data()), int(s.size()));
    if (size < 3)
        throw std::invalid_argument("identity encoding");
    out.resize(size - s.ends_with('=') - s.ends_with("=="));
    if (base64(out) != s)
        throw std::invalid_argument("noncanonical identity encoding");
    return out;
}
std::array<uint8_t, 65> point(EVP_PKEY *key) {
    std::array<uint8_t, 65> bytes{};
    size_t size;
    require(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, bytes.data(), bytes.size(),
                                            &size) == 1 &&
            size == bytes.size() && bytes.front() == 4);
    return bytes;
}
std::string bound(View context, View origin, View value) {
    if (origin.empty() || origin.find('\0') != View::npos)
        throw std::invalid_argument("invalid broker origin");
    return std::string(context) + '\0' + std::string(origin) + '\0' + std::string(value);
}
View trim(View s) {
    auto start = s.find_first_not_of(" \r\n\t");
    if (start == s.npos)
        return {};
    return s.substr(start, s.find_last_not_of(" \r\n\t") - start + 1);
}
using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using Digest = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
} // namespace
std::string Fingerprint::hex() const {
    constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (unsigned b : bytes) {
        text += digits[b >> 4];
        text += digits[b & 15];
    }
    return text;
}
Fingerprint Fingerprint::parse(View input) {
    if (input.size() != 64)
        throw std::invalid_argument("fingerprint length");
    Fingerprint result;
    for (auto &byte : result.bytes) {
        auto first = input.data();
        auto [p, error] = std::from_chars(first, first + 2, byte, 16);
        if (error != std::errc{} || p != first + 2)
            throw std::invalid_argument("fingerprint digit");
        input.remove_prefix(2);
    }
    return result;
}
std::string Fingerprint::groups() const {
    auto text = hex();
    std::string result;
    for (unsigned i = 0; i < 40; i++) {
        if (i && !(i % 4))
            result += ' ';
        result += text[i] >= 'a' ? char(text[i] - 32) : text[i];
    }
    return result;
}
std::string Fingerprint::short_id() const {
    constexpr char symbols[] = "abcdefghijklmnopqrstuvwxyz234567";
    unsigned buffer = 0, count = 0;
    std::string text;
    for (unsigned i = 0; i < 16; i++) {
        buffer = (buffer << 8) | bytes[i];
        count += 8;
        while (count >= 5) {
            count -= 5;
            text += symbols[(buffer >> count) & 31];
        }
    }
    text += symbols[(buffer << (5 - count)) & 31];
    return text;
}
void validate_dtls_fingerprint(View fingerprint) {
    auto check=[](bool ok){if(!ok) throw std::invalid_argument("invalid SHA-256 DTLS fingerprint");};
    constexpr std::string_view prefix = "sha-256 ";
    check(fingerprint.starts_with(prefix) && fingerprint.size() == prefix.size() + 95);
    auto bytes = fingerprint.substr(prefix.size());
    for (size_t i = 0; i < bytes.size(); ++i) {
        char c = bytes[i];
        check(i % 3 == 2 ? c == ':'
                           : (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'));
    }
}
View dtls_fingerprint(View sdp) {
    constexpr View header = "a=fingerprint:";
    View fingerprint;
    while (!sdp.empty()) {
        auto end = sdp.find('\n');
        auto line = trim(sdp.substr(0, end));
        if (line.starts_with(header)) {
            auto current = trim(line.substr(header.size()));
            if (current.empty() || (!fingerprint.empty() && current != fingerprint))
                throw std::invalid_argument("ambiguous DTLS fingerprint");
            fingerprint = current;
        }
        if (end == sdp.npos)
            break;
        sdp.remove_prefix(end + 1);
    }
    if (fingerprint.empty())
        throw std::invalid_argument("missing DTLS fingerprint");
    return fingerprint;
}
Proof Proof::description(Role role, View sdp) {
    auto fingerprint=dtls_fingerprint(sdp);
    return Proof(std::string("DesktopArc DTLS fingerprint v1") + '\0' + (role == Role::Host ? 'H' : 'C') +
                 std::string(fingerprint));
}
Proof Proof::challenge(const Fingerprint &host, View nonce) {
    std::string message = "DesktopArc sign-in challenge v1";
    message += '\0';
    message.append(reinterpret_cast<const char *>(host.bytes.data()), host.bytes.size());
    return Proof(message + std::string(nonce));
}
Proof Proof::broker(View origin, View nonce) {
    return Proof(bound("DesktopArc broker v1", origin, nonce));
}
Proof Proof::enrollment(View origin, View code) {
    return Proof(bound("DesktopArc enrollment v1", origin, code));
}

PublicKey PublicKey::parse(View data) {
    auto bytes = unbase64(data);
    if (bytes.size() != 65 || bytes.front() != 4)
        throw std::invalid_argument("expected uncompressed P-256 point");
    Context ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr), EVP_PKEY_CTX_free);
    require(ctx && EVP_PKEY_fromdata_init(ctx.get()) == 1);
    char group[] = "prime256v1";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, group, 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, bytes.data(), bytes.size()),
        OSSL_PARAM_construct_end()};
    EVP_PKEY *key = nullptr;
    auto status = EVP_PKEY_fromdata(ctx.get(), &key, EVP_PKEY_PUBLIC_KEY, params);
    auto result = std::shared_ptr<EVP_PKEY>(key, EVP_PKEY_free);
    require(status == 1);
    ctx.reset(EVP_PKEY_CTX_new(key, nullptr));
    require(ctx && EVP_PKEY_public_check(ctx.get()) == 1);
    return PublicKey(std::move(result));
}
std::string PublicKey::encode() const {
    return base64(point(key.get()));
}
Fingerprint PublicKey::fingerprint() const {
    auto bytes = point(key.get());
    Fingerprint fp;
    require(EVP_Digest(bytes.data(), bytes.size(), fp.bytes.data(), nullptr, EVP_sha256(), nullptr) == 1);
    return fp;
}
bool PublicKey::verify(const Proof &proof, View signature) const {
    std::vector<uint8_t> der;
    try {
        der = unbase64(signature);
    } catch (const std::invalid_argument &) {
        return false;
    }
    return verify_der(proof, {reinterpret_cast<const char *>(der.data()), der.size()});
}
bool PublicKey::verify_der(const Proof &proof, View der) const {
    Digest ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(ctx && EVP_DigestVerifyInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key.get()) == 1);
    int status =
        EVP_DigestVerify(ctx.get(), reinterpret_cast<const uint8_t *>(der.data()), der.size(),
                         reinterpret_cast<const uint8_t *>(proof.payload.data()), proof.payload.size());
    if (status != 1)
        ERR_clear_error();
    return status == 1;
}
Device::Device(EVP_PKEY *value) : key(value, EVP_PKEY_free) {
    require(value != nullptr);
    Context ctx(EVP_PKEY_CTX_new(value, nullptr), EVP_PKEY_CTX_free);
    require(ctx && EVP_PKEY_pairwise_check(ctx.get()) == 1);
}
Device Device::generate() {
    return Device(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"));
}
Device Device::from_scalar(std::span<const uint8_t, 32> bytes) {
    // RFC 5915 ECPrivateKey with the named curve prime256v1. The existing
    // client files contain just the fixed-width privateKey OCTET STRING.
    std::array<uint8_t, 51> der{0x30, 0x31, 0x02, 0x01, 0x01, 0x04, 0x20};
    constexpr uint8_t curve[] = {0xa0, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07};
    std::copy(bytes.begin(), bytes.end(), der.begin() + 7);
    std::copy(std::begin(curve), std::end(curve), der.begin() + 39);
    const uint8_t *input = der.data();
    auto key = d2i_PrivateKey(EVP_PKEY_EC, nullptr, &input, der.size());
    OPENSSL_cleanse(der.data(), der.size());
    return Device(key);
}
PublicKey Device::public_key() const {
    return PublicKey::parse(base64(point(key.get())));
}
std::string Device::sign(const Proof &proof) const {
    auto der = sign_der(proof);
    return base64({reinterpret_cast<const uint8_t *>(der.data()), der.size()});
}
std::string Device::sign_der(const Proof &proof) const {
    Digest ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(ctx && EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key.get()) == 1);
    std::array<uint8_t, 80> der;
    size_t len = der.size();
    require(EVP_DigestSign(ctx.get(), der.data(), &len,
                           reinterpret_cast<const uint8_t *>(proof.payload.data()),
                           proof.payload.size()) == 1);
    return {reinterpret_cast<const char *>(der.data()), len};
}
} // namespace arc::identity
