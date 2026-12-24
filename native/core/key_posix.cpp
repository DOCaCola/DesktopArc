// SPDX-License-Identifier: MPL-2.0
#include "identity.hpp"
#include <openssl/core_names.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <system_error>
#include <optional>

namespace arc::identity {
namespace {
struct Secret {
    std::array<uint8_t, 32> bytes;
    ~Secret() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};
struct File {
    int fd;
    ~File() {
        if (fd >= 0)
            close(fd);
    }
};
[[noreturn]] void io_error(const char *operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}
std::optional<Device> read_key(const std::filesystem::path &path) {
    File file{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    if (file.fd < 0) {
        if (errno == ENOENT)
            return std::nullopt;
        io_error("open device key");
    }
    struct stat status;
    if (fstat(file.fd, &status))
        io_error("stat device key");
    Secret secret;
    if (!S_ISREG(status.st_mode) || status.st_size != off_t(secret.bytes.size()))
        throw std::runtime_error("invalid device key file");
    auto left = std::span<uint8_t>(secret.bytes);
    while (!left.empty()) {
        auto n = read(file.fd, left.data(), left.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            io_error("read device key");
        if (!n)
            throw std::runtime_error("truncated device key");
        left = left.subspan(n);
    }
    return Device::from_scalar(secret.bytes);
}
} // namespace
Device Device::load_or_create(const std::filesystem::path &path) {
    if (auto existing = read_key(path))
        return *existing;
    auto parent = path.parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent);
    auto created = generate();
    Secret secret;
    BIGNUM *number = nullptr;
    if (EVP_PKEY_get_bn_param(created.key.get(), OSSL_PKEY_PARAM_PRIV_KEY, &number) != 1)
        throw std::runtime_error("read private scalar");
    std::unique_ptr<BIGNUM, decltype(&BN_clear_free)> scalar(number, BN_clear_free);
    if (BN_bn2binpad(number, secret.bytes.data(), 32) != 32)
        throw std::runtime_error("export private scalar");
    auto name = (parent / ".device-XXXXXX").string();
    File file{mkstemp(name.data())};
    if (file.fd < 0)
        io_error("create temporary device key");
    struct Cleanup {
        const char *name;
        ~Cleanup() { unlink(name); }
    } cleanup{name.c_str()};
    if (fcntl(file.fd, F_SETFD, FD_CLOEXEC) < 0)
        io_error("protect device key descriptor");
    auto left = std::span<uint8_t>(secret.bytes);
    while (!left.empty()) {
        auto n = write(file.fd, left.data(), left.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            io_error("write device key");
        left = left.subspan(n);
    }
    if (fsync(file.fd))
        io_error("sync device key");
    // A concurrent first launch must see the same complete key, never a partial file.
    if (!link(name.c_str(), path.c_str()))
        return created;
    if (errno != EEXIST)
        io_error("publish device key");
    if (auto existing = read_key(path))
        return *existing;
    throw std::runtime_error("device key disappeared during creation");
}
} // namespace arc::identity
