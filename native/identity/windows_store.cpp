// SPDX-License-Identifier: MPL-2.0
#include "windows_store.hpp"
#include "platform_signer.hpp"
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <ncrypt.h>
#include <sddl.h>
#include <openssl/core_names.h>
#include <cstring>
#include <system_error>
#include <vector>

namespace arc::identity {
namespace {
constexpr wchar_t key_name[] = L"DesktopArc Host Key";
[[noreturn]] void error(const char *where, DWORD status = GetLastError()) {
    throw std::system_error(static_cast<int>(status), std::system_category(), where);
}
void check(SECURITY_STATUS status, const char *where) {
    if (status != ERROR_SUCCESS)
        error(where, status);
}
struct Close {
    void operator()(HANDLE file) const { CloseHandle(file); }
};
using File = std::unique_ptr<void, Close>;
struct Local {
    void operator()(void *p) const { LocalFree(p); }
};
using Buffer = std::unique_ptr<void, Local>;
struct Blob {
    DATA_BLOB data{};
    ~Blob() {
        if (data.pbData) {
            SecureZeroMemory(data.pbData, data.cbData);
            LocalFree(data.pbData);
        }
    }
};
struct CngHandle {
    NCRYPT_HANDLE value{};
    CngHandle() = default;
    CngHandle(const CngHandle &) = delete;
    ~CngHandle() {
        if (value)
            NCryptFreeObject(value);
    }
};
class MachineSigner final : public PlatformSigner {
  public:
    CngHandle provider, handle;
    Point point() const override {
        std::array<unsigned char, sizeof(BCRYPT_ECCKEY_BLOB) + 64> blob{};
        DWORD size;
        check(NCryptExportKey(handle.value, 0, BCRYPT_ECCPUBLIC_BLOB, nullptr, blob.data(),
                              DWORD(blob.size()), &size, NCRYPT_SILENT_FLAG),
              "read TPM public key");
        BCRYPT_ECCKEY_BLOB header;
        std::memcpy(&header, blob.data(), sizeof header);
        if (size != blob.size() || header.dwMagic != BCRYPT_ECDSA_PUBLIC_P256_MAGIC || header.cbKey != 32)
            throw std::runtime_error("expected a P-256 host key");
        Point result{4};
        std::memcpy(result.data() + 1, blob.data() + sizeof header, 64);
        return result;
    }
    Signature sign(Hash digest) const override {
        Signature signature;
        DWORD size;
        check(NCryptSignHash(handle.value, nullptr, const_cast<BYTE *>(digest.data()), DWORD(digest.size()),
                             signature.data(), DWORD(signature.size()), &size, NCRYPT_SILENT_FLAG),
              "sign with TPM device key");
        if (size != signature.size())
            throw std::runtime_error("unexpected platform signature size");
        return signature;
    }
};

// Machine-scope DPAPI permits any local account with the blob to decrypt it.
// Check the file through the same handle used to read its contents.
void require_system_only(HANDLE file) {
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR raw = nullptr;
    DWORD status = GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl,
                                   nullptr, &raw);
    if (status != ERROR_SUCCESS)
        error("read device key permissions", status);
    Buffer descriptor(raw);
    SECURITY_DESCRIPTOR_CONTROL control;
    DWORD revision;
    void *entry = nullptr;
    if (!GetSecurityDescriptorControl(raw, &control, &revision) || !(control & SE_DACL_PROTECTED) || !acl ||
        acl->AceCount != 1 || !GetAce(acl, 0, &entry))
        throw std::runtime_error("expected protected SYSTEM-only host key file");
    auto ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || !IsWellKnownSid(&ace->SidStart, WinLocalSystemSid))
        throw std::runtime_error("host key file grants access outside SYSTEM");
}
Buffer system_only() {
    PSECURITY_DESCRIPTOR descriptor;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)", SDDL_REVISION_1,
                                                              &descriptor, nullptr))
        error("create host key permissions");
    return Buffer(descriptor);
}
File exclusive(const std::filesystem::path &path, DWORD flags) {
    auto descriptor = system_only();
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    auto handle = CreateFileW(path.c_str(), GENERIC_WRITE | READ_CONTROL | DELETE, 0, &security, CREATE_NEW,
                              flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        error("create exclusive identity file");
    return File(handle);
}
} // namespace

namespace windows {
Store::Store(const std::filesystem::path &directory, std::wstring provider, std::wstring name)
    : file(directory / L"host-key.dpapi"), provider(std::move(provider)), name(std::move(name)) {
}

std::optional<Device> Store::platform(bool create, std::string *unavailable) const {
    auto signer = std::make_shared<MachineSigner>();
    auto opened = NCryptOpenStorageProvider(&signer->provider.value, provider.c_str(), 0);
    if (opened != ERROR_SUCCESS && unavailable) {
        *unavailable = "platform provider unavailable (" + std::to_string(opened) + ")";
        return {};
    }
    check(opened, "open host key provider");
    if (create) {
        check(NCryptCreatePersistedKey(signer->provider.value, &signer->handle.value,
                                       BCRYPT_ECDSA_P256_ALGORITHM, name.c_str(), 0, NCRYPT_MACHINE_KEY_FLAG),
              "create host machine key");
        auto &key = signer->handle.value;
        check(NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG), "finalize host machine key");
        // Only a key created by this call can be rolled back. Never modify
        // permissions or delete a previously provisioned machine key.
        try {
            auto descriptor = system_only();
            check(NCryptSetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY,
                                    static_cast<BYTE *>(descriptor.get()),
                                    GetSecurityDescriptorLength(descriptor.get()),
                                    DACL_SECURITY_INFORMATION | NCRYPT_PERSIST_FLAG | NCRYPT_SILENT_FLAG),
                  "restrict new host machine key to SYSTEM");
            return platform_device(signer);
        } catch (...) {
            check(NCryptDeleteKey(key, NCRYPT_SILENT_FLAG), "roll back new host machine key");
            key = 0;
            throw;
        }
    }
    auto status = NCryptOpenKey(signer->provider.value, &signer->handle.value, name.c_str(), 0,
                                NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG);
    if (status == NTE_BAD_KEYSET)
        return {};
    check(status, "open existing host machine key");
    return platform_device(std::move(signer));
}

std::optional<Device> Store::unseal() const {
    auto handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        auto status = GetLastError();
        if (status == ERROR_FILE_NOT_FOUND)
            return {};
        error("open sealed host key", status);
    }
    File input(handle);
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info))
        error("inspect host key");
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow > 65536)
        throw std::runtime_error("invalid sealed host key file");
    require_system_only(handle);
    std::vector<unsigned char> bytes(info.nFileSizeLow);
    DWORD count;
    if (!ReadFile(handle, bytes.data(), DWORD(bytes.size()), &count, nullptr))
        error("read sealed host key");
    if (count != bytes.size())
        throw std::runtime_error("truncated host key");
    DATA_BLOB sealed{count, bytes.data()};
    Blob scalar;
    if (!CryptUnprotectData(&sealed, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &scalar.data))
        error("unseal existing host key");
    if (scalar.data.cbData != 32)
        throw std::runtime_error("invalid unsealed host key");
    return Device::from_scalar(std::span<const uint8_t, 32>(scalar.data.pbData, 32));
}

Device Store::seal() const {
    // Use the same scalar format as the existing machine-scope key file.
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> generated(
        EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
    BIGNUM *value = nullptr;
    if (!generated || !EVP_PKEY_get_bn_param(generated.get(), OSSL_PKEY_PARAM_PRIV_KEY, &value))
        throw std::runtime_error("generate software host key");
    std::unique_ptr<BIGNUM, decltype(&BN_clear_free)> number(value, BN_clear_free);
    struct Secret {
        std::array<unsigned char, 32> bytes;
        ~Secret() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
    } scalar;
    if (BN_bn2binpad(value, scalar.bytes.data(), 32) != 32)
        throw std::runtime_error("encode host key");
    auto device = Device::from_scalar(scalar.bytes);
    DATA_BLOB plain{32, scalar.bytes.data()};
    Blob sealed;
    if (!CryptProtectData(&plain, L"DesktopArc host key", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_LOCAL_MACHINE | CRYPTPROTECT_UI_FORBIDDEN, &sealed.data))
        error("seal host key");
    auto temporary = file;
    temporary += L".new";
    auto out = exclusive(temporary, FILE_ATTRIBUTE_NORMAL);
    try {
        require_system_only(out.get());
        DWORD written;
        if (!WriteFile(out.get(), sealed.data.pbData, sealed.data.cbData, &written, nullptr))
            error("write sealed host key");
        if (written != sealed.data.cbData)
            throw std::runtime_error("incomplete host key write");
        if (!FlushFileBuffers(out.get()))
            error("flush sealed host key");
        out.reset();
        if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_WRITE_THROUGH))
            error("publish sealed host key");
    } catch (...) {
        out.reset();
        DeleteFileW(temporary.c_str());
        throw;
    }
    return device;
}

HostIdentity Store::open() const {
    if (auto key = unseal())
        return {std::move(*key), HostStore::Dpapi};
    if (auto key = platform(false))
        return {std::move(*key), HostStore::Tpm};
    throw std::runtime_error("host identity has not been provisioned");
}
HostIdentity Store::first_start(std::string &reason) const {
    auto data = file.parent_path();
    auto lock = exclusive(data / L"host-key.lock", FILE_FLAG_DELETE_ON_CLOSE);
    if (auto key = unseal()) {
        reason = "existing sealed identity";
        return {std::move(*key), HostStore::Dpapi};
    }
    reason.clear();
    if (auto key = platform(false, &reason))
        return {std::move(*key), HostStore::Tpm};
    if (std::filesystem::exists(data / L"paired-devices.json") || std::filesystem::exists(data / L"audit.log"))
        throw std::runtime_error("refusing to provision a new identity for a previously used host");
    if (reason.empty()) {
        try {
            return {std::move(platform(true).value()), HostStore::Tpm};
        } catch (const std::system_error &failure) {
            // A concurrent creation or partially finalized key must never be
            // shadowed by a second identity. Read errors propagate unchanged.
            if (auto existing = platform(false))
                return {std::move(*existing), HostStore::Tpm};
            reason = failure.what();
        }
    }
    return {seal(), HostStore::Dpapi};
}
HostIdentity first_start(const std::filesystem::path &data, std::string &reason) {
    return Store(data, MS_PLATFORM_CRYPTO_PROVIDER, key_name).first_start(reason);
}
HostIdentity Store::provision(HostStore kind) const {
    auto lock = exclusive(file.parent_path() / L"host-key.lock", FILE_FLAG_DELETE_ON_CLOSE);
    std::string unavailable;
    if (unseal() || platform(false, kind == HostStore::Dpapi ? &unavailable : nullptr))
        throw std::runtime_error("host identity already exists");
    if (kind == HostStore::Tpm)
        return {std::move(platform(true).value()), kind};
    return {seal(), kind};
}
} // namespace windows
HostIdentity HostIdentity::open(const std::filesystem::path &data) {
    return windows::Store(data, MS_PLATFORM_CRYPTO_PROVIDER, key_name).open();
}
HostIdentity HostIdentity::provision(const std::filesystem::path &data, HostStore store) {
    return windows::Store(data, MS_PLATFORM_CRYPTO_PROVIDER, key_name).provision(store);
}
} // namespace arc::identity
