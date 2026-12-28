// SPDX-License-Identifier: MPL-2.0
#include "identity_tls.hpp"
#include "windows_store.hpp"
#include <openssl/err.h>
#include <openssl/rand.h>
#include <windows.h>
#include <dpapi.h>
#include <ncrypt.h>
#include <sddl.h>
#include <fstream>
#include <iostream>
#include <vector>

namespace {
using namespace arc::identity;
using namespace arc::test;
namespace fs = std::filesystem;
bool is_system() {
    HANDLE token;
    require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size;
    auto ok = GetTokenInformation(token, TokenUser, buffer, sizeof buffer, &size);
    CloseHandle(token);
    require(ok);
    return IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buffer)->User.Sid, WinLocalSystemSid);
}
template <typename F> void reject(F attempt) {
    try {
        attempt();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("host key operation should have failed");
}
void prove(const HostIdentity &identity, HostStore expected, Fingerprint pin) {
    auto pub = identity.device.public_key();
    require(identity.store == expected && pub.fingerprint() == pin);
    auto proof = Proof::description(Role::Host, "a=fingerprint:sha-256 01:23:AB");
    require(pub.verify(proof, identity.device.sign(proof)));
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    require(bool(server));
    const std::string host = "localhost";
    identity.device.configure_server(server.get(), {&host, 1});
    handshake(server.get(), pin, TLS1_2_VERSION);
    handshake(server.get(), pin, TLS1_3_VERSION);
}
struct Fixture {
    std::wstring name;
    fs::path directory;
    const wchar_t *provider;
    bool created_key = false;
    explicit Fixture(const wchar_t *p) : provider(p) {
        std::array<unsigned char, 16> nonce;
        require(RAND_bytes(nonce.data(), int(nonce.size())) == 1);
        name = L"DesktopArc-Key-Test-";
        for (auto c : nonce) {
            name += L"0123456789abcdef"[c >> 4];
            name += L"0123456789abcdef"[c & 15];
        }
        directory = fs::temp_directory_path() / name;
        require(fs::create_directory(directory));
    }
    void check_key_permissions() const {
        NCRYPT_PROV_HANDLE storage;
        require(NCryptOpenStorageProvider(&storage, provider, 0) == ERROR_SUCCESS);
        NCRYPT_KEY_HANDLE key;
        auto opened =
            NCryptOpenKey(storage, &key, name.c_str(), 0, NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG);
        NCryptFreeObject(storage);
        require(opened == ERROR_SUCCESS);
        constexpr DWORD flags = DACL_SECURITY_INFORMATION | NCRYPT_SILENT_FLAG;
        DWORD size = 0;
        auto status = NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, nullptr, 0, &size, flags);
        std::vector<BYTE> bytes(size);
        if (status == ERROR_SUCCESS)
            status = NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, bytes.data(), size, &size, flags);
        NCryptFreeObject(key);
        require(status == ERROR_SUCCESS && size > 0);
        BOOL present, defaulted;
        PACL acl;
        require(GetSecurityDescriptorDacl(bytes.data(), &present, &acl, &defaulted));
        void *entry = nullptr;
        require(present && acl && acl->AceCount == 1 && GetAce(acl, 0, &entry));
        auto ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
        require(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
                IsWellKnownSid(&ace->SidStart, WinLocalSystemSid));
    }
    void cleanup() {
        if (created_key) {
            NCRYPT_PROV_HANDLE storage;
            require(NCryptOpenStorageProvider(&storage, provider, 0) == ERROR_SUCCESS);
            NCRYPT_KEY_HANDLE key;
            auto opened =
                NCryptOpenKey(storage, &key, name.c_str(), 0, NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG);
            NCryptFreeObject(storage);
            require(opened == ERROR_SUCCESS);
            auto result = NCryptDeleteKey(key, NCRYPT_SILENT_FLAG);
            if (result != ERROR_SUCCESS)
                NCryptFreeObject(key);
            require(result == ERROR_SUCCESS);
            created_key = false;
        }
        fs::remove_all(directory);
    }
};
void test(Fixture &fixture, bool hardware) {
    auto directory = fixture.directory;
    windows::Store store(directory, fixture.provider, fixture.name);
    auto path = directory / "host-key.dpapi";
    reject([&] { store.open(); });
    require(!fs::exists(path));
    std::string reason;
    for (auto file : {"paired-devices.json", "audit.log"}) {
        std::ofstream(directory / file) << "fixture";
        reject([&] { store.first_start(reason); });
        require(!fs::exists(path));
        fs::remove(directory / file);
    }
    windows::Store unavailable(directory, L"DesktopArc nonexistent test provider", fixture.name);
    auto fallback = unavailable.first_start(reason).device.public_key().fingerprint();
    require(!reason.empty());
    prove(unavailable.open(), HostStore::Dpapi, fallback);
    prove(store.first_start(reason), HostStore::Dpapi, fallback);
    fs::remove(path);
    // Seal a known scalar independently using the original file contract.
    std::array<unsigned char, 32> scalar;
    scalar.fill(0x35);
    auto known = Device::from_scalar(scalar).public_key().fingerprint();
    DATA_BLOB input{32, scalar.data()}, sealed{};
    require(CryptProtectData(&input, L"DesktopArc host key", nullptr, nullptr, nullptr,
                             CRYPTPROTECT_LOCAL_MACHINE | CRYPTPROTECT_UI_FORBIDDEN, &sealed));
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(sealed.pbData), sealed.cbData);
    LocalFree(sealed.pbData);
    auto permissions = [&](const wchar_t *sddl) {
        PSECURITY_DESCRIPTOR descriptor;
        require(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor,
                                                                     nullptr));
        auto ok = SetFileSecurityW(
            path.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor);
        LocalFree(descriptor);
        require(ok);
    };
    permissions(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    reject([&] { store.open(); });
    reject([&] { store.first_start(reason); });
    permissions(L"D:P(A;;GA;;;SY)");
    prove(store.open(), HostStore::Dpapi, known);
    reject([&] { store.provision(HostStore::Tpm); });
    fs::remove(path);

    auto sealed_pin = store.provision(HostStore::Dpapi).device.public_key().fingerprint();
    prove(store.open(), HostStore::Dpapi, sealed_pin);
    reject([&] { store.provision(HostStore::Dpapi); });
    auto saved = directory / "sealed";
    fs::rename(path, saved);
    auto cng_pin = [&] {
        auto identity = store.first_start(reason);
        require(identity.store == HostStore::Tpm && reason.empty());
        fixture.created_key = true;
        return identity.device.public_key().fingerprint();
    }();
    fixture.check_key_permissions();
    prove(store.first_start(reason), HostStore::Tpm, cng_pin);
    prove(store.open(), HostStore::Tpm, cng_pin);
    require(cng_pin != sealed_pin);
    reject([&] { store.provision(HostStore::Dpapi); });
    fs::rename(saved, path);
    prove(store.open(), HostStore::Dpapi, sealed_pin);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "corrupt";
    reject([&] { store.open(); });
    reject([&] { store.provision(HostStore::Dpapi); });
    reject([&] { store.first_start(reason); });
    require(fs::file_size(path) == 7);
    fs::remove(path);
    prove(store.open(), HostStore::Tpm, cng_pin);
    std::cout << (hardware ? "TPM" : "Software CNG fixture") << " and DPAPI tests passed\n";
}
} // namespace
int main(int argc, char **argv) {
    try {
        bool hardware = argc == 2 && std::string_view(argv[1]) == "--tpm";
        require(argc == 1 || hardware);
        if (!is_system()) {
            std::cerr << "The disposable protected machine-key test requires LocalSystem\n";
            return 77;
        }
        Fixture fixture(hardware ? MS_PLATFORM_CRYPTO_PROVIDER : MS_KEY_STORAGE_PROVIDER);
        try {
            test(fixture, hardware);
        } catch (...) {
            fixture.cleanup();
            throw;
        }
        fixture.cleanup();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        ERR_print_errors_fp(stderr);
        return 1;
    }
}
