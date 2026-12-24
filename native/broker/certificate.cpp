// SPDX-License-Identifier: MPL-2.0
#include "server.hpp"
#include "identity.hpp"
#include <openssl/ssl.h>
#include <fcntl.h>
#include <system_error>
#include <unistd.h>
namespace arc::broker {
namespace {
// Keep both outputs private and remove incomplete files if either fails.
struct Output {
    const std::string &path;
    int fd;
    bool complete = false;
    explicit Output(const std::string &path)
        : path(path), fd(open(path.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600)) {
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "create " + path);
    }
    Output(const Output &) = delete;
    ~Output() {
        close(fd);
        if (!complete)
            unlink(path.c_str());
    }
    void write(auto serialize) {
        std::unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_fd(fd, BIO_NOCLOSE), BIO_free);
        if (!file || serialize(file.get()) != 1 || BIO_flush(file.get()) != 1 || fsync(fd))
            throw std::runtime_error("writing PEM file " + path);
    }
};
} // namespace
std::string certificate(const std::vector<std::string> &names, const std::string &cert,
                        const std::string &key) {
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    if (!server)
        throw std::runtime_error("broker TLS context");
    identity::Device::generate().configure_server(server.get(), names);
    auto leaf = SSL_CTX_get0_certificate(server.get());
    identity::Fingerprint fingerprint;
    unsigned length;
    if (X509_digest(leaf, EVP_sha256(), fingerprint.bytes.data(), &length) != 1 ||
        length != fingerprint.bytes.size())
        throw std::runtime_error("broker fingerprint");
    Output secret(key), chain(cert);
    secret.write([&](BIO *out) {
        return PEM_write_bio_PrivateKey(out, SSL_CTX_get0_privatekey(server.get()), nullptr, nullptr, 0,
                                        nullptr, nullptr);
    });
    chain.write([&](BIO *out) { return PEM_write_bio_X509(out, leaf); });
    secret.complete = chain.complete = true;
    return fingerprint.hex();
}
} // namespace arc::broker
