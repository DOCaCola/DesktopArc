// SPDX-License-Identifier: MPL-2.0
#include "agent_fixture.hpp"
#include "direct_service.hpp"
#include "log.hpp"
#include "temp.hpp"
#include "user_process.hpp"
#include "win_pipe.hpp"
#include <bcrypt.h>
#include <lm.h>
#include <userenv.h>
#include <wtsapi32.h>
#include <condition_variable>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace arc::host;
using namespace arc::ipc::win;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr wchar_t account_name[] = L"DesktopArcHelper";
HANDLE test_token;

void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
void status(NET_API_STATUS code, const char *operation) {
    if (code != NERR_Success)
        fail(operation, code);
}
template <class T> struct TokenData {
    std::vector<BYTE> bytes;
    TokenData(HANDLE token, TOKEN_INFORMATION_CLASS kind) {
        DWORD size = 0;
        GetTokenInformation(token, kind, nullptr, 0, &size);
        bytes.resize(size);
        check(GetTokenInformation(token, kind, bytes.data(), size, &size), "read token");
    }
    const T *operator->() const { return reinterpret_cast<const T *>(bytes.data()); }
};
struct Sid {
    alignas(SID) BYTE bytes[SECURITY_MAX_SID_SIZE];
    explicit Sid(WELL_KNOWN_SID_TYPE type) {
        DWORD size = sizeof bytes;
        check(CreateWellKnownSid(type, nullptr, bytes, &size), "create account SID");
    }
    PSID get() { return bytes; }
};

// A standard account with a profile of its own. The helper clears its Send To
// entries and paste directory when it starts, so it must not run in the
// profile of the person at the console.
class Account {
    bool created = false;
    std::wstring sid;
    HANDLE profile = nullptr;
    Handle logon;

    void open(const wchar_t *password, HANDLE console) {
        USER_INFO_1 user{};
        user.usri1_name = const_cast<wchar_t *>(account_name);
        user.usri1_password = const_cast<wchar_t *>(password);
        user.usri1_priv = USER_PRIV_USER;
        user.usri1_flags = UF_SCRIPT | UF_NORMAL_ACCOUNT | UF_DONT_EXPIRE_PASSWD | UF_PASSWD_CANT_CHANGE;
        status(NetUserAdd(nullptr, 1, reinterpret_cast<LPBYTE>(&user), nullptr),
               "create test account DesktopArcHelper");
        created = true;
        LPBYTE raw;
        status(NetUserGetInfo(nullptr, account_name, 23, &raw), "find test account");
        std::unique_ptr<void, decltype(&NetApiBufferFree)> info(raw, NetApiBufferFree);
        auto account = reinterpret_cast<USER_INFO_23 *>(raw)->usri23_user_sid;
        LPWSTR text;
        check(ConvertSidToStringSidW(account, &text), "format test account");
        sid = text;
        LocalFree(text);
        Sid users(WinBuiltinUsersSid);
        wchar_t group[256], domain[256];
        DWORD group_size = std::size(group), domain_size = std::size(domain);
        SID_NAME_USE use;
        check(LookupAccountSidW(nullptr, users.get(), group, &group_size, domain, &domain_size, &use),
              "find Users group");
        LOCALGROUP_MEMBERS_INFO_0 member{account};
        status(NetLocalGroupAddMembers(nullptr, group, 0, reinterpret_cast<LPBYTE>(&member), 1),
               "add test account to Users");

        // The window station and desktop of the console admit its logon SID.
        TokenData<TOKEN_GROUPS> groups(console, TokenGroups);
        auto end = groups->Groups + groups->GroupCount;
        auto owner = std::find_if(groups->Groups, end, [](const SID_AND_ATTRIBUTES &entry) {
            return (entry.Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID;
        });
        require(owner != end, "console token has no logon SID");
        Sid local(WinLocalSid);
        constexpr DWORD enabled = SE_GROUP_MANDATORY | SE_GROUP_ENABLED_BY_DEFAULT | SE_GROUP_ENABLED;
        alignas(TOKEN_GROUPS) BYTE buffer[sizeof(TOKEN_GROUPS) + sizeof(SID_AND_ATTRIBUTES)];
        auto extra = reinterpret_cast<TOKEN_GROUPS *>(buffer);
        extra->GroupCount = 2;
        SID_AND_ATTRIBUTES *entries = extra->Groups;
        entries[0] = {owner->Sid, enabled | DWORD(SE_GROUP_LOGON_ID)};
        entries[1] = {local.get(), enabled};
        // Windows exports this function without a header or import library.
        using Logon = BOOL(WINAPI *)(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, DWORD, PTOKEN_GROUPS, PHANDLE, PSID *,
                                     PVOID *, LPDWORD, PQUOTA_LIMITS);
        auto log_on = reinterpret_cast<Logon>(
            reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"advapi32.dll"), "LogonUserExExW")));
        check(log_on != nullptr, "find LogonUserExExW");
        HANDLE token;
        check(log_on(account_name, L".", password, LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, extra,
                     &token, nullptr, nullptr, nullptr, nullptr),
              "log on test account");
        logon.reset(token);
        auto session = WTSGetActiveConsoleSessionId();
        check(SetTokenInformation(token, TokenSessionId, &session, sizeof session), "select console session");
        PROFILEINFOW load{};
        load.dwSize = sizeof load;
        load.dwFlags = PI_NOUI;
        load.lpUserName = const_cast<wchar_t *>(account_name);
        check(LoadUserProfileW(token, &load), "load test profile");
        profile = load.hProfile;
    }

  public:
    explicit Account(HANDLE console) {
        BYTE random[16];
        require(!BCryptGenRandom(nullptr, random, sizeof random, BCRYPT_USE_SYSTEM_PREFERRED_RNG),
                "generate test password");
        std::wstring password = L"Ab8-";
        for (auto byte : random)
            password += {L"0123456789abcdef"[byte >> 4], L"0123456789abcdef"[byte & 15]};
        try {
            open(password.c_str(), console);
        } catch (...) {
            discard();
            throw;
        }
    }
    ~Account() { discard(); }
    HANDLE token() const { return logon.get(); }
    void remove() {
        if (profile) {
            check(UnloadUserProfile(logon.get(), profile), "unload test profile");
            profile = nullptr;
            // Windows can hold the profile for a moment after its last process.
            auto until = steady_clock::now() + 15s;
            while (!DeleteProfileW(sid.c_str(), nullptr, nullptr)) {
                auto error = GetLastError();
                if (steady_clock::now() >= until)
                    fail("delete test profile", error);
                std::this_thread::sleep_for(250ms);
            }
        }
        logon.reset();
        if (created) {
            status(NetUserDel(nullptr, account_name), "delete test account");
            created = false;
        }
    }

  private:
    // Reports what stays behind when the test has already failed.
    void discard() noexcept {
        try {
            remove();
        } catch (const std::exception &error) {
            std::cerr << error.what() << std::endl;
            if (created)
                NetUserDel(nullptr, account_name);
        }
    }
};

struct IdleWorker final : arc::ipc::WorkerChannel {
    std::mutex mutex;
    std::condition_variable changed;
    bool closed = false;
    IdleWorker() : WorkerChannel(Side::Service) {}
    void interrupt() noexcept override {
        std::lock_guard lock(mutex);
        closed = true;
        changed.notify_all();
    }

  private:
    void write(std::span<const char>, arc::ipc::Deadline) override {}
    void read(std::span<char>, arc::ipc::Deadline) override {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return closed; });
        fail("idle worker closed", ERROR_BROKEN_PIPE);
    }
};
struct NoClients : ServiceEvents {
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage) override { return {}; }
    void action(ConnectionId, Action) override {}
    void input(ConnectionId, std::span<const arc::Input>) override {}
    void release(ConnectionId) noexcept override {}
};

void greeting(const fs::path &program, DWORD session, HANDLE token) {
    test_token = token;
    auto device = arc::identity::Device::generate();
    Access store({});
    NoClients events;
    WorkerBridge bridge(device, store, events);
    std::promise<void> greeted;
    std::once_flag once;
    // Without a client, only an accepted greeting asks the service for its context.
    DirectService service(bridge, device, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, {},
                          [&] {
                              std::call_once(once, [&] { greeted.set_value(); });
                              return Context{arc::Clock::now(), 0};
                          },
                          {});
    auto loop = std::async(std::launch::async, [&] { service.run(std::make_shared<IdleWorker>()); });
    auto ready = greeted.get_future();
    bool ok;
    {
        std::jthread supervisor(
            [&](std::stop_token cancel) { supervise_user(program, service, session, cancel); });
        ok = ready.wait_for(20s) == std::future_status::ready;
    }
    service.stop();
    loop.get();
    require(ok, "arc-user.exe sent no greeting");
}

int run(const fs::path &program) {
    if (!agent_test::system_user())
        return 77;
    auto session = WTSGetActiveConsoleSessionId();
    HANDLE raw;
    if (session == DWORD(-1) || !WTSQueryUserToken(session, &raw)) {
        auto error = GetLastError();
        if (session != DWORD(-1) && error != ERROR_NO_TOKEN)
            fail("query console user", error);
        std::cout << "Nobody is signed in at the console" << std::endl;
        return 77;
    }
    Handle console(raw);
    require(fs::is_regular_file(program), "arc-user.exe is missing");
    arc::test::Temp logs;
    try {
        arc::log::Writer writer(logs.root, "user-helper-test");
        Account account(console.get());
        greeting(program, session, account.token());
        account.remove();
    } catch (...) {
        for (auto &file : fs::directory_iterator(logs.root))
            std::cerr << arc::test::read(file.path());
        throw;
    }
    std::cout << "arc-user.exe greeted the service from a standard account" << std::endl;
    return 0;
}
} // namespace

// user_process.cpp is compiled for this test with this function in place of
// WTSQueryUserToken. Everything after it is the code of the host.
extern "C" BOOL WINAPI signed_in_token(ULONG, PHANDLE token) {
    return DuplicateHandle(GetCurrentProcess(), test_token, GetCurrentProcess(), token, 0, FALSE,
                           DUPLICATE_SAME_ACCESS);
}

int wmain(int argc, wchar_t **argv) try {
    require(argc == 3 && std::wstring_view(argv[1]) == L"--service",
            "usage: user-helper-test --service <arc-user.exe>");
    return run(fs::absolute(argv[2]));
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
