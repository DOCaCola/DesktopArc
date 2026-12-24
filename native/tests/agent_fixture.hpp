// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "agent.hpp"
#include <source_location>
#include <stdexcept>
#include <system_error>

namespace agent_test {
using namespace arc::ipc;
using namespace std::chrono;
inline void require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok)
        throw std::runtime_error("agent IPC check failed at line " + std::to_string(where.line()));
}
inline bool system_user() {
    HANDLE token;
    require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size;
    auto ok = GetTokenInformation(token, TokenUser, buffer, sizeof buffer, &size);
    CloseHandle(token);
    require(ok);
    return IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buffer)->User.Sid, WinLocalSystemSid);
}

struct Child {
    PROCESS_INFORMATION process{};
    Child(const AgentNames &names, std::wstring mode) {
        std::wstring path(32768, L'\0');
        auto length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        require(length && length < path.size());
        path.resize(length);
        std::wstring args = L"\"" + path + L"\" " + names.suffix + L" " +
                            std::to_wstring(GetCurrentProcessId()) + L" " + mode;
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        require(CreateProcessW(path.c_str(), args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                               &startup, &process));
        CloseHandle(process.hThread);
    }
    Child(const Child &) = delete;
    ~Child() { CloseHandle(process.hProcess); }
    void join() const {
        require(WaitForSingleObject(process.hProcess, 8000) == WAIT_OBJECT_0);
        DWORD status;
        require(GetExitCodeProcess(process.hProcess, &status) && !status);
    }
};

inline Deadline deadline() {
    return steady_clock::now() + 5s;
}
} // namespace agent_test
