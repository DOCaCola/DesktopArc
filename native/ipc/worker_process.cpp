// SPDX-License-Identifier: MPL-2.0
#include "worker_process.hpp"
#include "worker_errors.hpp"
#include "win_pipe.hpp"
#include <bcrypt.h>
#include <userenv.h>
#include <charconv>
#include <vector>

namespace arc::ipc {
namespace {
using namespace win;
void require(bool condition, const char *reason) {
    if (!condition)
        fail(reason, ERROR_ACCESS_DENIED);
}
std::vector<BYTE> information(HANDLE token, TOKEN_INFORMATION_CLASS type) {
    DWORD length;
    if (GetTokenInformation(token, type, nullptr, 0, &length) || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        fail("measure worker token information");
    std::vector<BYTE> bytes(length);
    check(GetTokenInformation(token, type, bytes.data(), length, &length), "read worker token information");
    return bytes;
}
void verify_identity(HANDLE token, PSID expected) {
    auto owner = information(token, TokenUser);
    auto sid = reinterpret_cast<TOKEN_USER *>(owner.data())->User.Sid;
    require(EqualSid(sid, expected) && !IsWellKnownSid(sid, WinLocalSystemSid) &&
                !IsWellKnownSid(sid, WinNetworkServiceSid),
            "unexpected transport service account");
    auto type = information(token, TokenType);
    auto session = information(token, TokenSessionId);
    require(*reinterpret_cast<TOKEN_TYPE *>(type.data()) == TokenPrimary &&
                *reinterpret_cast<DWORD *>(session.data()) == 0,
            "worker requires a session-zero primary token");
    auto groups = information(token, TokenGroups);
    auto list = reinterpret_cast<TOKEN_GROUPS *>(groups.data());
    bool service = false;
    for (DWORD i = 0; i < list->GroupCount; ++i) {
        auto &g = list->Groups[i];
        require(!IsWellKnownSid(g.Sid, WinBuiltinAdministratorsSid), "administrative worker token");
        if ((g.Attributes & SE_GROUP_ENABLED) && IsWellKnownSid(g.Sid, WinServiceSid))
            service = true;
    }
    require(service, "worker requires a service logon");
}
// Delete unnecessary privileges so the child cannot enable them later.
std::vector<LUID_AND_ATTRIBUTES> excess_privileges(HANDLE token) {
    LUID traverse;
    check(LookupPrivilegeValueW(nullptr, L"SeChangeNotifyPrivilege", &traverse),
          "identify traverse privilege");
    auto privileges = information(token, TokenPrivileges);
    auto entries = reinterpret_cast<TOKEN_PRIVILEGES *>(privileges.data());
    std::vector<LUID_AND_ATTRIBUTES> remove;
    for (DWORD i = 0; i < entries->PrivilegeCount; ++i) {
        auto id = entries->Privileges[i].Luid;
        if (id.LowPart != traverse.LowPart || id.HighPart != traverse.HighPart)
            remove.push_back(entries->Privileges[i]);
    }
    return remove;
}
// Match the three general restricting SIDs of a Windows restricted service.
// The logon SID, unlike the account SID, identifies this service logon.
struct Restrictions {
    alignas(SID) BYTE write[SECURITY_MAX_SID_SIZE], world[SECURITY_MAX_SID_SIZE];
    std::vector<BYTE> groups;
    SID_AND_ATTRIBUTES entries[3]{{write, 0}, {world, 0}, {}};

    explicit Restrictions(HANDLE token) : groups(information(token, TokenGroups)) {
        DWORD size = sizeof write;
        check(CreateWellKnownSid(WinWriteRestrictedCodeSid, nullptr, write, &size), "create write restriction");
        size = sizeof world;
        check(CreateWellKnownSid(WinWorldSid, nullptr, world, &size), "create world SID");
        auto list = reinterpret_cast<TOKEN_GROUPS *>(groups.data());
        for (DWORD i = 0; i < list->GroupCount; ++i) {
            const auto &group = list->Groups[i];
            if ((group.Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID)
                entries[2].Sid = group.Sid;
        }
        require(entries[2].Sid != nullptr, "missing worker logon SID");
    }
};

void verify_restrictions(HANDLE token) {
    Restrictions expected(token);
    auto restrictions = information(token, TokenRestrictedSids);
    auto list = reinterpret_cast<TOKEN_GROUPS *>(restrictions.data());
    require(list->GroupCount == std::size(expected.entries), "unexpected worker restrictions");
    for (auto &entry : expected.entries) {
        auto match = [&](const auto &group) { return EqualSid(group.Sid, entry.Sid); };
        require(std::any_of(list->Groups, list->Groups + list->GroupCount, match),
                "worker write restriction missing");
    }
    require(excess_privileges(token).empty(), "unexpected privilege on restricted worker token");
}
Handle restrict_token(HANDLE token, PSID account) {
    verify_identity(token, account);
    Restrictions restricted(token);
    HANDLE result;
    auto remove = excess_privileges(token);
    check(CreateRestrictedToken(token, WRITE_RESTRICTED, 0, nullptr, DWORD(remove.size()), remove.data(),
                                DWORD(std::size(restricted.entries)), restricted.entries, &result),
          "restrict worker account");
    Handle child(result);
    verify_identity(child.get(), account);
    verify_restrictions(child.get());
    return child;
}
Handle create_job() {
    auto job = own(CreateJobObjectW(nullptr, nullptr), "create transport job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    check(SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits),
          "set transport job limits");
    return job;
}
struct Attributes {
    std::vector<BYTE> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list;
    Attributes() {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
        storage.resize(size);
        list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        check(InitializeProcThreadAttributeList(list, 2, 0, &size), "create worker launch attributes");
    }
    Attributes(const Attributes &) = delete;
    ~Attributes() { DeleteProcThreadAttributeList(list); }
    void add(DWORD_PTR key, HANDLE *values, SIZE_T bytes) {
        check(UpdateProcThreadAttribute(list, 0, key, values, bytes, nullptr, nullptr),
              "set worker launch attribute");
    }
};
struct Environment {
    void *block;
    explicit Environment(HANDLE token) {
        check(CreateEnvironmentBlock(&block, token, FALSE), "build worker environment");
    }
    ~Environment() { DestroyEnvironmentBlock(block); }
};
std::wstring pipe_name() {
    uint64_t nonce;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof nonce,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("worker pipe name generation failed");
    return L"\\\\.\\pipe\\DesktopArc-Transport-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(nonce);
}
struct Pair {
    Pipe service;
    Handle child;
    Pair(const std::wstring &name, bool writer, SystemOnly &acl)
        : service(name, writer, &acl.attributes),
          child(Pipe(name, !writer, GetCurrentProcessId()).release()) {
        // Both endpoints are connected by the service before launch. The
        // worker inherits the client handle and never opens a named pipe.
        service.accept(GetCurrentProcess(), GetCurrentProcessId(),
                       std::chrono::steady_clock::now() + std::chrono::seconds(5));
        check(SetHandleInformation(child.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT),
              "make transport endpoint inheritable");
    }
};
Handle launch(const std::filesystem::path &program, HANDLE token, HANDLE job, HANDLE input, HANDLE output,
              HANDLE errors) {
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    auto nul = own(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &inherit, OPEN_EXISTING, 0, nullptr), "open worker null device");
    HANDLE endpoints[]{input, output, nul.get(), errors};
    Attributes attributes;
    attributes.add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, endpoints, sizeof endpoints);
    attributes.add(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = startup.StartupInfo.hStdOutput = nul.get();
    startup.StartupInfo.hStdError = errors;
    startup.lpAttributeList = attributes.list;
    auto directory = program.parent_path();
    auto arg = [](HANDLE h) { return std::to_wstring(reinterpret_cast<uintptr_t>(h)); };
    auto args = L"\"" + program.native() + L"\" --transport-worker " + arg(input) + L" " + arg(output);
    Environment environment(token);
    PROCESS_INFORMATION process{};
    // The worker communicates over pipes and needs no console in the restricted service logon.
    check(CreateProcessAsUserW(token, program.c_str(), args.data(), nullptr, nullptr, TRUE,
                               EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | DETACHED_PROCESS,
                               environment.block, directory.c_str(), &startup.StartupInfo, &process),
          "start restricted transport worker");
    CloseHandle(process.hThread);
    return Handle(process.hProcess);
}
Handle endpoint(std::string_view text) {
    uintptr_t raw;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, raw);
    require(result.ec == std::errc{} && result.ptr == end, "invalid worker endpoint");
    auto handle = own(reinterpret_cast<HANDLE>(raw), "missing worker pipe");
    DWORD flags;
    check(GetHandleInformation(handle.get(), &flags), "read inherited pipe flags");
    require((flags & HANDLE_FLAG_INHERIT) && GetFileType(handle.get()) == FILE_TYPE_PIPE,
            "expected inherited worker pipe");
    check(SetHandleInformation(handle.get(), HANDLE_FLAG_INHERIT, 0), "clear worker pipe inheritance");
    return handle;
}
struct ChildChannel final : WorkerChannel {
    Pipe rx, tx;
    Handle cancelled = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "worker stop event");
    void interrupt() noexcept override { SetEvent(cancelled.get()); }
    ChildChannel(Handle input, Handle output)
        : WorkerChannel(Side::Transport), rx(std::move(input)), tx(std::move(output)) {}
    void read(std::span<char> bytes, Deadline deadline) override {
        rx.transfer(bytes, deadline, cancelled.get());
    }
    void write(std::span<const char> bytes, Deadline deadline) override {
        tx.transfer(bytes, deadline, cancelled.get());
    }
};
} // namespace

struct WorkerProcess::State {
    Pipe tx, rx;
    WorkerErrorPipe errors;
    Handle process, job; // Close the job before joining the stderr reader.
    Handle cancelled = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "service stop event");
    State(Pair commands, Pair replies, const std::filesystem::path &path, HANDLE token, SystemOnly &acl)
        : tx(std::move(commands.service)), rx(std::move(replies.service)),
          errors(pipe_name(), acl.attributes), job(create_job()) {
        process = launch(path, token, job.get(), commands.child.get(), replies.child.get(), errors.writer());
        errors.launched();
    }
};
WorkerProcess::WorkerProcess(const std::filesystem::path &program, HANDLE logon, PSID account)
    : WorkerChannel(Side::Service) {
    if (!program.is_absolute())
        throw std::invalid_argument("worker path must be absolute");
    auto token = restrict_token(logon, account);
    SystemOnly acl;
    state = std::make_unique<State>(Pair(pipe_name(), true, acl), Pair(pipe_name(), false, acl), program,
                                    token.get(), acl);
}
WorkerProcess::~WorkerProcess() = default;
HANDLE WorkerProcess::process() const {
    return state->process.get();
}
void WorkerProcess::interrupt() noexcept {
    SetEvent(state->cancelled.get());
}
void WorkerProcess::read(std::span<char> bytes, Deadline deadline) {
    state->rx.transfer(bytes, deadline, state->cancelled.get());
}
void WorkerProcess::write(std::span<const char> bytes, Deadline deadline) {
    state->tx.transfer(bytes, deadline, state->cancelled.get());
}
std::unique_ptr<WorkerChannel> inherited_worker_channel(int argc, char **argv) {
    if (argc != 4 || std::string_view(argv[1]) != "--transport-worker")
        throw std::invalid_argument("expected service transport endpoints");
    HANDLE token;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "inspect worker token");
    Handle own_token(token);
    verify_restrictions(token);
    BOOL assigned;
    check(IsProcessInJob(GetCurrentProcess(), nullptr, &assigned), "inspect worker job");
    require(assigned, "transport job missing");
    return std::make_unique<ChildChannel>(endpoint(argv[2]), endpoint(argv[3]));
}
} // namespace arc::ipc
