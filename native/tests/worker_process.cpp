// SPDX-License-Identifier: MPL-2.0
#include <winsock2.h>
#include "agent.hpp"
#include "worker_process.hpp"
#include "log.hpp"
#include "temp.hpp"
#include "win_pipe.hpp"
#include <iostream>
#include <source_location>
#include <sstream>

namespace {
using namespace arc::ipc;
using namespace arc::ipc::win;
using namespace std::chrono_literals;
void require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok)
        throw std::runtime_error("worker process test at line " + std::to_string(where.line()));
}
Deadline deadline() {
    return std::chrono::steady_clock::now() + 8s;
}
bool current_user(WELL_KNOWN_SID_TYPE expected) {
    HANDLE raw;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "open test token");
    Handle token(raw);
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size;
    check(GetTokenInformation(raw, TokenUser, buffer, sizeof buffer, &size), "query test user");
    return IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buffer)->User.Sid, expected);
}
std::string block(std::string payload) {
    std::string header(4, '\0');
    for (unsigned i = 0; i < 4; i++)
        header[i] = char(payload.size() >> (8 * i));
    return header + payload;
}
void child(int argc, char **argv) {
    auto link = inherited_worker_channel(argc, argv);
    require(current_user(WinLocalServiceSid));
    require(GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_PIPE);
    std::cerr << "restricted worker ready" << std::endl;
    require(std::cerr.good());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    check(QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &info, sizeof info, nullptr),
          "read job limits");
    require(info.BasicLimitInformation.ActiveProcessLimit == 1 &&
            (info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE));
    require(!GetEnvironmentVariableW(L"ARC_TEST_SERVICE_SECRET", nullptr, 0) &&
            GetLastError() == ERROR_ENVVAR_NOT_FOUND);
    auto hello = link->receive(deadline());
    std::istringstream input(hello.substr(4));
    uintptr_t sentinel;
    std::string suffix;
    require(bool(input >> sentinel >> suffix));
    DWORD flags;
    require(!GetHandleInformation(reinterpret_cast<HANDLE>(sentinel), &flags) ||
            !(flags & HANDLE_FLAG_INHERIT));
    AgentNames names{std::wstring(suffix.begin(), suffix.end())};
    require(!OpenFileMappingW(FILE_MAP_READ, FALSE, names.ring().c_str()) &&
            GetLastError() == ERROR_ACCESS_DENIED);
    require(!OpenEventW(EVENT_MODIFY_STATE, FALSE, names.signal().c_str()) &&
            GetLastError() == ERROR_ACCESS_DENIED);
    auto account_event = names.signal() + L"-account";
    require(!OpenEventW(EVENT_MODIFY_STATE, FALSE, account_event.c_str()) &&
            GetLastError() == ERROR_ACCESS_DENIED);
    auto pipe = CreateFileW(names.commands().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                            SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    require(pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
    WSADATA data;
    require(!WSAStartup(MAKEWORD(2, 2), &data));
    auto udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    require(udp != INVALID_SOCKET);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(!bind(udp, reinterpret_cast<sockaddr *>(&local), sizeof local));
    closesocket(udp);
    WSACleanup();
    link->send(block("ready"), deadline());
    auto request = link->receive(deadline());
    if (request == block("wait")) {
        link->send(block("waiting"), deadline());
        Sleep(INFINITE);
    }
    require(request == block(std::string(arc::max_frame, 'v')));
    bool rejected = false;
    try {
        link->send(block(std::string(worker_request_limit - 3, 'x')), deadline());
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected);
    link->send(block(std::string(worker_request_limit - 4, 'c')), deadline());
}
void parent() {
    std::wstring exe(32768, L'\0');
    auto size = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
    require(size && size < exe.size());
    exe.resize(size);
    HANDLE raw;
    check(LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE,
                     LOGON32_PROVIDER_DEFAULT, &raw),
          "create isolated service test logon");
    Handle token(raw);
    alignas(SID) BYTE account[SECURITY_MAX_SID_SIZE];
    DWORD length = sizeof account;
    check(CreateWellKnownSid(WinLocalServiceSid, nullptr, account, &length), "identify LocalService fixture");
    auto denied = [&](HANDLE candidate, PSID expected) {
        try {
            WorkerProcess unexpected(exe, candidate, expected);
        } catch (const std::system_error &e) {
            require(e.code().value() == ERROR_ACCESS_DENIED);
            return;
        }
        throw std::runtime_error("unexpected worker account accepted");
    };
    alignas(SID) BYTE system[SECURITY_MAX_SID_SIZE];
    length = sizeof system;
    check(CreateWellKnownSid(WinLocalSystemSid, nullptr, system, &length), "identify LocalSystem fixture");
    denied(token.get(), system);
    HANDLE own_token;
    check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &own_token), "open service token");
    Handle self(own_token);
    denied(self.get(), system);
    AgentListener agent;
    // The LocalService account can signal this event. A write-restricted
    // worker must fail the additional access check.
    SECURITY_ATTRIBUTES grant{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              L"D:P(A;;GA;;;SY)(A;;0x2;;;LS)", SDDL_REVISION_1, &grant.lpSecurityDescriptor, nullptr),
          "create account-only test descriptor");
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(grant.lpSecurityDescriptor, LocalFree);
    auto name = agent.names().signal() + L"-account";
    auto account_event = created(CreateEventW(&grant, FALSE, FALSE, name.c_str()), "create account event");
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    auto sentinel = own(CreateEventW(&security, FALSE, FALSE, nullptr), "create unrelated inheritable event");
    check(SetEnvironmentVariableW(L"ARC_TEST_SERVICE_SECRET", L"private"), "set service-only environment");
    auto launch = [&] {
        auto worker = std::make_unique<WorkerProcess>(exe, token.get(), account);
        auto &name = agent.names().suffix;
        worker->send(block(std::to_string(reinterpret_cast<uintptr_t>(sentinel.get())) + " " +
                           std::string(name.begin(), name.end())),
                     deadline());
        try {
            require(worker->receive(deadline()) == block("ready"));
        } catch (...) {
            DWORD code;
            if (WaitForSingleObject(worker->process(), 1000) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(worker->process(), &code))
                std::cerr << "worker fixture exited with 0x" << std::hex << code << std::endl;
            throw;
        }
        return worker;
    };
    {
        auto worker = launch();
        worker->send(block("wait"), deadline());
        require(worker->receive(deadline()) == block("waiting"));
        HANDLE watch;
        check(DuplicateHandle(GetCurrentProcess(), worker->process(), GetCurrentProcess(), &watch,
                              SYNCHRONIZE, FALSE, 0),
              "watch child exit");
        Handle monitor(watch);
        worker.reset();
        require(WaitForSingleObject(watch, 5000) == WAIT_OBJECT_0);
    }
    auto restarted = launch();
    restarted->send(block(std::string(arc::max_frame, 'v')), deadline());
    require(restarted->receive(deadline()) == block(std::string(worker_request_limit - 4, 'c')));
    require(WaitForSingleObject(restarted->process(), 5000) == WAIT_OBJECT_0);
    DWORD code;
    require(GetExitCodeProcess(restarted->process(), &code) && !code);
}
} // namespace
int main(int argc, char **argv) try {
    if (argc > 1) {
        child(argc, argv);
        return 0;
    }
    if (!current_user(WinLocalSystemSid)) {
        std::cerr << "Transport worker launch requires an isolated LocalSystem runner\n";
        return 77;
    }
    _putenv_s("DESKTOPARC_LOG", "warn");
    arc::test::Temp temp;
    std::ostringstream result;
    {
        arc::log::Writer writer(temp.root, "arc-host.log", &result);
        parent();
    }
    const auto lines = result.str();
    const auto marker = " WARN arc-network stderr restricted worker ready\n";
    auto first = lines.find(marker);
    require(first != lines.npos && lines.find(marker, first + 1) != lines.npos);
    std::cout << "Worker isolation, job teardown and restart passed\n";
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
