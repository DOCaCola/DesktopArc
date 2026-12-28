// SPDX-License-Identifier: MPL-2.0
#include "installation.hpp"
#include "state_file.hpp"
#include "win_pipe.hpp"
#include <bcrypt.h>
#include <lm.h>
#include <ntsecapi.h>
#include <wincrypt.h>
#include <type_traits>

namespace arc::host {
namespace {
using namespace arc::ipc::win;
constexpr wchar_t record[] = L"worker-account.dpapi";
struct Record {
    wchar_t password[65]{};
    DWORD sid_bytes = 0;
    alignas(SID) BYTE sid[SECURITY_MAX_SID_SIZE]{};
};
static_assert(std::is_trivially_copyable_v<Record>);
struct Secret : Record {
    Secret() : Record{} {}
    Secret(const Secret &) = delete;
    ~Secret() { SecureZeroMemory(static_cast<Record *>(this), sizeof(Record)); }
    void generate() {
        // Fresh local service account, never an existing person's credentials.
        constexpr wchar_t alphabet[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        BYTE random[64];
        if (BCryptGenRandom(nullptr, random, sizeof random, BCRYPT_USE_SYSTEM_PREFERRED_RNG))
            throw std::runtime_error("generate network account credential");
        for (size_t i = 0; i < sizeof random; ++i)
            password[i] = alphabet[random[i] & 63];
        SecureZeroMemory(random, sizeof random);
        password[0] = L'A';
        password[1] = L'b';
        password[2] = L'8';
        password[3] = L'-';
    }
    void save(const fs::path &path) {
        DATA_BLOB input{sizeof(Record), reinterpret_cast<BYTE *>(static_cast<Record *>(this))}, output{};
        check(CryptProtectData(&input, L"DesktopArc network service", nullptr, nullptr, nullptr,
                               CRYPTPROTECT_UI_FORBIDDEN | CRYPTPROTECT_LOCAL_MACHINE, &output),
              "protect network account");
        std::unique_ptr<void, decltype(&LocalFree)> memory(output.pbData, LocalFree);
        state::publish(path, {reinterpret_cast<const char *>(output.pbData), output.cbData});
    }
    void load(const std::string &sealed) {
        DATA_BLOB input{DWORD(sealed.size()), reinterpret_cast<BYTE *>(const_cast<char *>(sealed.data()))};
        DATA_BLOB output{};
        check(CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output),
              "open network account");
        if (output.cbData == sizeof(Record))
            std::memcpy(static_cast<Record *>(this), output.pbData, sizeof(Record));
        SecureZeroMemory(output.pbData, output.cbData);
        LocalFree(output.pbData);
        if (output.cbData != sizeof(Record) || password[64] != 0 || !password[0] ||
            sid_bytes > sizeof sid || !IsValidSid(sid) || GetLengthSid(sid) != sid_bytes)
            throw std::runtime_error("invalid network account record");
    }
};
void status(NET_API_STATUS code, const char *operation) {
    if (code != NERR_Success)
        fail(operation, code);
}
enum class Lookup { Created, Installed, Optional };
[[nodiscard]] bool identify(Secret &account, Lookup lookup) {
    LPBYTE raw;
    auto result = NetUserGetInfo(nullptr, account_name, 23, &raw);
    if (lookup == Lookup::Optional && result == NERR_UserNotFound)
        return false;
    status(result, "find installed network account");
    std::unique_ptr<void, decltype(&NetApiBufferFree)> info(raw, NetApiBufferFree);
    auto sid = reinterpret_cast<USER_INFO_23 *>(raw)->usri23_user_sid;
    if (lookup == Lookup::Created) {
        account.sid_bytes = GetLengthSid(sid);
        check(CopySid(sizeof account.sid, account.sid, sid), "save network account SID");
    } else if (!EqualSid(account.sid, sid))
        throw std::runtime_error("network account has changed identity");
    return true;
}
struct Rights {
    LSA_HANDLE handle{};
    static void success(NTSTATUS result) {
        if (result)
            fail("set service logon rights", LsaNtStatusToWinError(result));
    }
    Rights() {
        LSA_OBJECT_ATTRIBUTES attributes{};
        success(LsaOpenPolicy(nullptr, &attributes, POLICY_CREATE_ACCOUNT | POLICY_LOOKUP_NAMES, &handle));
    }
    ~Rights() { LsaClose(handle); }
    void apply(PSID sid, bool add) {
        std::vector<LSA_UNICODE_STRING> rights;
        for (auto name : {L"SeServiceLogonRight", L"SeDenyInteractiveLogonRight", L"SeDenyRemoteInteractiveLogonRight",
                          L"SeDenyNetworkLogonRight", L"SeDenyBatchLogonRight"}) {
            auto bytes = USHORT(wcslen(name) * sizeof(wchar_t));
            rights.push_back({bytes, USHORT(bytes + sizeof(wchar_t)), const_cast<wchar_t *>(name)});
        }
        if (add)
            success(LsaAddAccountRights(handle, sid, rights.data(), ULONG(rights.size())));
        else
            success(LsaRemoveAccountRights(handle, sid, FALSE, rights.data(), ULONG(rights.size())));
    }
};
} // namespace

void install_account(const fs::path &data) {
    Secret account;
    if (auto saved = state::read(data / record)) {
        account.load(*saved);
        if (identify(account, Lookup::Optional)) {
            Rights().apply(account.sid, true);
            return;
        }
        fs::remove(data / record);
    }
    account.generate();
    USER_INFO_1 user{};
    user.usri1_name = const_cast<wchar_t *>(account_name);
    user.usri1_password = account.password;
    user.usri1_priv = USER_PRIV_USER;
    user.usri1_flags = UF_SCRIPT | UF_NORMAL_ACCOUNT | UF_DONT_EXPIRE_PASSWD | UF_PASSWD_CANT_CHANGE;
    status(NetUserAdd(nullptr, 1, reinterpret_cast<LPBYTE>(&user), nullptr), "create dedicated network account");
    try {
        (void)identify(account, Lookup::Created);
        account.save(data / record);
    } catch (...) {
        status(NetUserDel(nullptr, account_name), "remove incomplete network account");
        throw;
    }
    Rights().apply(account.sid, true);
}
void uninstall_account(const fs::path &data) {
    if (auto saved = state::read(data / record)) {
        Secret account;
        account.load(*saved);
        if (identify(account, Lookup::Optional)) {
            Rights().apply(account.sid, false);
            auto result = NetUserDel(nullptr, account_name);
            if (result != NERR_UserNotFound)
                status(result, "remove installed network account");
        }
        fs::remove(data / record);
    }
}
std::shared_ptr<arc::ipc::WorkerProcess> network(const fs::path &program) {
    auto saved = state::read(host_directory() / record);
    if (!saved)
        throw std::runtime_error("network account has not been installed");
    Secret account;
    account.load(*saved);
    (void)identify(account, Lookup::Installed);
    HANDLE raw;
    check(LogonUserW(account_name, L".", account.password, LOGON32_LOGON_SERVICE, LOGON32_PROVIDER_DEFAULT, &raw),
          "open network service logon");
    Handle token(raw);
    return std::make_shared<arc::ipc::WorkerProcess>(program, token.get(), account.sid);
}
} // namespace arc::host
