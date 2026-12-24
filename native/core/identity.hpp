// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <openssl/evp.h>
#include <array>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace arc::identity {
struct Fingerprint {
    std::array<uint8_t, 32> bytes;
    std::string hex() const;
    std::string groups() const;
    std::string short_id() const;
    static Fingerprint parse(std::string_view hex);
    bool operator==(const Fingerprint &) const = default;
};
enum class Role { Host, Client };
void validate_dtls_fingerprint(std::string_view);
std::string_view dtls_fingerprint(std::string_view sdp);
class Proof {
    std::string payload;
    explicit Proof(std::string bytes) : payload(std::move(bytes)) {}
    friend class Device;
    friend class PublicKey;

  public:
    static Proof description(Role, std::string_view sdp);
    static Proof challenge(const Fingerprint &, std::string_view nonce);
    static Proof broker(std::string_view origin, std::string_view nonce);
    static Proof enrollment(std::string_view origin, std::string_view code);
};
class PublicKey {
    std::shared_ptr<EVP_PKEY> key;
    explicit PublicKey(std::shared_ptr<EVP_PKEY> value) : key(std::move(value)) {}
    friend class Device;

  public:
    static PublicKey certificate(X509 *leaf);
    static PublicKey parse(std::string_view base64);
    std::string encode() const;
    Fingerprint fingerprint() const;
    bool verify_der(const Proof &, std::string_view) const;
    bool verify(const Proof &message, std::string_view signature) const;
};
struct PlatformSigner;
class Device {
    std::shared_ptr<EVP_PKEY> key;
    explicit Device(EVP_PKEY *);
    explicit Device(std::shared_ptr<EVP_PKEY> platform) : key(std::move(platform)) {}
    friend Device platform_device(std::shared_ptr<const PlatformSigner>);

  public:
    static Device generate();
    static Device from_scalar(std::span<const uint8_t, 32> bytes);
    static Device load_or_create(const std::filesystem::path &);
    void configure_server(SSL_CTX *, std::span<const std::string> hosts) const;
    PublicKey public_key() const;
    std::string sign_der(const Proof &) const;
    std::string sign(const Proof &) const;
};
} // namespace arc::identity
