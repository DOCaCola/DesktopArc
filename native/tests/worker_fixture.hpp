// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker_bridge.hpp"
#include "test_signer.hpp"
#include <cerrno>
#include <csignal>
#include <iostream>
#ifdef _WIN32
#include "worker_process.hpp"
#include "win_pipe.hpp"
#else
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace worker_test {
using namespace std::chrono_literals;
using namespace arc::host;
using namespace arc::identity;
using arc::ipc::WorkerChannel;
using arc::test::require;
inline std::string sdp(char c) {
    std::string value = "v=0\r\na=fingerprint:sha-256 ";
    for (unsigned i = 0; i < 32; ++i) {
        if (i)
            value += ':';
        value += c;
        value += 'F';
    }
    return value + "\r\na=mid:0\r\n";
}
inline Time deadline() {
    return arc::Clock::now() + 3s;
}
// The child receives only a synthetic peer proof and the public host key.
#ifdef _WIN32
using arc::ipc::win::Handle;
inline bool is_service() {
    HANDLE raw;
    require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw));
    Handle token(raw);
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size;
    require(GetTokenInformation(raw, TokenUser, buffer, sizeof buffer, &size));
    return IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buffer)->User.Sid, WinLocalSystemSid);
}
struct Child {
    std::unique_ptr<arc::ipc::WorkerProcess> service;
    Handle process;
    Child(char *, std::string mode, std::string proof, std::string public_key) {
        std::wstring path(32768, L'\0');
        auto length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        require(length && length < path.size());
        path.resize(length);
        HANDLE raw;
        require(LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE,
                           LOGON32_PROVIDER_DEFAULT, &raw));
        Handle token(raw);
        alignas(SID) BYTE account[SECURITY_MAX_SID_SIZE];
        DWORD size = sizeof account;
        require(CreateWellKnownSid(WinLocalServiceSid, nullptr, account, &size));
        service = std::make_unique<arc::ipc::WorkerProcess>(path, token.get(), account);
        HANDLE watch;
        require(DuplicateHandle(GetCurrentProcess(), service->process(), GetCurrentProcess(), &watch,
                                SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0));
        process.reset(watch);
        ipc::Controls setup;
        setup.add_messages(mode);
        setup.add_messages(proof);
        setup.add_messages(public_key);
        service->send(arc::frame(setup), deadline());
    }
    void join() {
        require(WaitForSingleObject(process.get(), 5000) == WAIT_OBJECT_0);
        DWORD status;
        require(GetExitCodeProcess(process.get(), &status) && !status);
    }
};
constexpr auto disconnected = ERROR_BROKEN_PIPE;
#else
constexpr auto disconnected = EPIPE;
struct Stream final : WorkerChannel {
    int rx, tx;
    // Force short writes in parser tests. Load tests use normal socket writes.
    size_t write_limit = 7;
    Stream(Side side, int in, int out) : WorkerChannel(side), rx(in), tx(out) {}
    void interrupt() noexcept override { shutdown(rx, SHUT_RDWR); }
    ~Stream() override {
        close(rx);
        if (tx != rx)
            close(tx);
    }
    template <class T> void transfer(int fd, std::span<T> bytes, Time until) {
        while (!bytes.empty()) {
            auto left = std::chrono::ceil<std::chrono::milliseconds>(until - arc::Clock::now());
            constexpr short ready = std::is_const_v<T> ? POLLOUT : POLLIN;
            pollfd watch{fd, ready, 0};
            int status =
                left.count() <= 0 ? 0 : poll(&watch, 1, until == Time::max() ? -1 : int(left.count()));
            if (status < 0 && errno == EINTR)
                continue;
            if (status == 0)
                throw std::system_error(ETIMEDOUT, std::generic_category());
            require(status == 1);
            ssize_t n;
            if constexpr (std::is_const_v<T>)
                n = ::send(fd, bytes.data(), std::min(bytes.size(), write_limit), MSG_DONTWAIT);
            else
                n = recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0)
                throw std::system_error(n == 0 ? EPIPE : errno, std::generic_category());
            bytes = bytes.subspan(size_t(n));
        }
    }
    void read(std::span<char> bytes, Time deadline) override { transfer(rx, bytes, deadline); }
    void write(std::span<const char> bytes, Time deadline) override { transfer(tx, bytes, deadline); }
};
struct Child {
    pid_t pid;
    std::unique_ptr<Stream> service;
    Child(char *exe, std::string mode, std::string proof, std::string public_key) {
        int fds[2];
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        service = std::make_unique<Stream>(WorkerChannel::Side::Service, fds[0], fds[0]);
        posix_spawn_file_actions_t actions;
        require(!posix_spawn_file_actions_init(&actions));
        require(!posix_spawn_file_actions_addclose(&actions, fds[0]));
        require(!posix_spawn_file_actions_adddup2(&actions, fds[1], STDIN_FILENO));
        require(!posix_spawn_file_actions_addclose(&actions, fds[1]));
        char *args[] = {exe, mode.data(), proof.data(), public_key.data(), nullptr};
        int result = posix_spawn(&pid, exe, &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        close(fds[1]);
        require(result == 0);
    }
    Child(const Child &) = delete;
    ~Child() {
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    }
    void join() {
        int status;
        require(waitpid(pid, &status, 0) == pid);
        pid = -1;
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
};
#endif
} // namespace worker_test
