// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <windows.h>
#include <sddl.h>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <type_traits>

namespace arc::ipc::win {
using Deadline = std::chrono::steady_clock::time_point;
using namespace std::chrono;
constexpr DWORD buffer_size = 256 * 1024;
[[noreturn]] inline void fail(const char *operation, DWORD error = GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}
inline void check(BOOL ok, const char *operation) {
    if (!ok)
        fail(operation);
}
struct Close {
    void operator()(HANDLE value) const { CloseHandle(value); }
};
using Handle = std::unique_ptr<void, Close>;
inline Handle own(HANDLE h, const char *operation) {
    if (!h || h == INVALID_HANDLE_VALUE)
        fail(operation);
    return Handle(h);
}
inline Handle created(HANDLE h, const char *operation) {
    auto error = GetLastError();
    auto result = own(h, operation);
    if (error == ERROR_ALREADY_EXISTS)
        fail(operation, error);
    return result;
}
struct SystemOnly {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    SystemOnly() {
        check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)", SDDL_REVISION_1,
                                                                   &attributes.lpSecurityDescriptor, nullptr),
              "create IPC security descriptor");
    }
    SystemOnly(const SystemOnly &) = delete;
    ~SystemOnly() { LocalFree(attributes.lpSecurityDescriptor); }
};
inline DWORD remaining(Deadline deadline) {
    if (deadline == Deadline::max())
        return INFINITE;
    auto ms = ceil<milliseconds>(deadline - steady_clock::now()).count();
    return static_cast<DWORD>(std::clamp<int64_t>(ms, 0, INFINITE - 1));
}

// Every pending operation has its own live OVERLAPPED until completion.
// Drain a cancellation even when the operation raced with the timeout.
class Pipe {
    Handle file;
    Handle event = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "create pipe event");

    DWORD finish(OVERLAPPED &operation, Deadline deadline, HANDLE process = nullptr) {
        HANDLE waits[]{event.get(), process};
        auto status = WaitForMultipleObjects(process ? 2 : 1, waits, FALSE, remaining(deadline));
        DWORD count = 0;
        if (status != WAIT_OBJECT_0) {
            DWORD error = status == WAIT_FAILED    ? GetLastError()
                          : status == WAIT_TIMEOUT ? ERROR_TIMEOUT
                                                   : ERROR_PROCESS_ABORTED;
            CancelIoEx(file.get(), &operation);
            GetOverlappedResult(file.get(), &operation, &count, TRUE);
            fail("wait for IPC pipe", error);
        }
        check(GetOverlappedResult(file.get(), &operation, &count, FALSE), "complete IPC pipe");
        return count;
    }

  public:
    Pipe(const std::wstring &name, bool writer, SECURITY_ATTRIBUTES *security)
        : file(own(CreateNamedPipeW(name.c_str(),
                                    (writer ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) |
                                        FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                    PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, buffer_size,
                                    buffer_size, 0, security),
                   "create IPC pipe")) {}
    Pipe(const std::wstring &name, bool writer, DWORD service_pid)
        : file(own(CreateFileW(name.c_str(), writer ? GENERIC_WRITE : GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                               nullptr),
                   "open IPC pipe")) {
        ULONG actual;
        check(GetNamedPipeServerProcessId(file.get(), &actual), "identify IPC pipe server");
        if (actual != service_pid)
            fail("wrong IPC pipe server", ERROR_ACCESS_DENIED);
    }
    Pipe(const std::wstring &name, bool writer, DWORD service_pid, DWORD server_session)
        : Pipe(name, writer, service_pid) {
        // A signed-in user cannot necessarily query a LocalSystem process.
        // Check the session on the same connected endpoint as the server PID.
        ULONG actual;
        check(GetNamedPipeServerSessionId(file.get(), &actual), "identify IPC server session");
        if (actual != server_session)
            fail("wrong IPC server session", ERROR_ACCESS_DENIED);
    }
    void accept(HANDLE process, Deadline deadline) {
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        if (!ConnectNamedPipe(file.get(), &operation)) {
            auto error = GetLastError();
            if (error == ERROR_IO_PENDING)
                finish(operation, deadline, process);
            else if (error != ERROR_PIPE_CONNECTED)
                fail("connect IPC pipe", error);
        }
    }
    void accept(HANDLE process, DWORD pid, Deadline deadline) {
        accept(process, deadline);
        ULONG actual;
        check(GetNamedPipeClientProcessId(file.get(), &actual), "identify IPC pipe client");
        if (actual != pid)
            fail("wrong IPC pipe client", ERROR_ACCESS_DENIED);
    }
    explicit Pipe(Handle endpoint) : file(std::move(endpoint)) {}
    Handle release() { return std::move(file); }
    void close() { file.reset(); }
    template <class T> DWORD transfer_some(std::span<T> bytes, Deadline deadline, HANDLE cancelled = nullptr) {
        if (steady_clock::now() >= deadline)
            fail("IPC pipe deadline", ERROR_TIMEOUT);
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        DWORD count = 0;
        BOOL ok;
        if constexpr (std::is_const_v<T>)
            ok = WriteFile(file.get(), bytes.data(), DWORD(bytes.size()), &count, &operation);
        else
            ok = ReadFile(file.get(), bytes.data(), DWORD(bytes.size()), &count, &operation);
        if (!ok) {
            auto error = GetLastError();
            if (error != ERROR_IO_PENDING)
                fail("IPC pipe transfer", error);
            count = finish(operation, deadline, cancelled);
        }
        if (!count)
            fail("IPC pipe closed", ERROR_BROKEN_PIPE);
        return count;
    }
    template <class T> void transfer(std::span<T> bytes, Deadline deadline, HANDLE cancelled = nullptr) {
        while (!bytes.empty())
            bytes = bytes.subspan(transfer_some(bytes, deadline, cancelled));
    }
};

} // namespace arc::ipc::win
