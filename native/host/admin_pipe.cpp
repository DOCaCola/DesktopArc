// SPDX-License-Identifier: MPL-2.0
#include "admin.hpp"
#include "installation.hpp"
#include "win_pipe.hpp"
#include <iostream>

namespace arc::host::admin {
namespace {
using namespace arc::ipc::win;
using namespace std::chrono_literals;
constexpr size_t line_limit = 64 * 1024;

Json read_line(Pipe &pipe, std::string &input, Deadline deadline, HANDLE stop = nullptr) {
    for (;;) {
        auto end = input.find('\n');
        if (end != input.npos) {
            auto line = input.substr(0, end);
            input.erase(0, end + 1);
            return Json::parse(line);
        }
        if (input.size() >= line_limit)
            throw std::length_error("admin request too large");
        char bytes[4096];
        auto size = pipe.transfer_some(std::span<char>(bytes, std::min(sizeof bytes, line_limit - input.size())),
                                       deadline, stop);
        input.append(bytes, size);
    }
}
void send(Pipe &pipe, const Json &value, HANDLE stop = nullptr) {
    auto line = value.dump() + '\n';
    if (line.size() > line_limit)
        throw std::length_error("admin message too large");
    pipe.transfer(std::span<const char>(line), steady_clock::now() + 5s, stop);
}

Handle endpoint(const std::wstring &name, bool first) {
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1,
          &security.lpSecurityDescriptor, nullptr), "admin pipe permissions");
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(security.lpSecurityDescriptor, LocalFree);
    DWORD flags = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (first)
        flags |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    return own(CreateNamedPipeW(name.c_str(), flags, PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                2, line_limit, line_limit, 0, &security), "create admin pipe");
}

void serve(Account &account, Pipe &pipe, HANDLE file, HANDLE shutdown, std::stop_token stopping) {
    std::string input;
    Json request;
    try {
        request = read_line(pipe, input, steady_clock::now() + 5s, shutdown);
        if (!input.empty())
            request = nullptr;
    } catch (const Json::exception &) {
        request = nullptr;
    }
    // A second read completes on disconnect (including Ctrl+C) or on
    // unexpected extra input. Use an independent OVERLAPPED for writes.
    HANDLE raw;
    check(DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &raw, 0, FALSE, DUPLICATE_SAME_ACCESS),
          "duplicate admin pipe");
    Pipe output{Handle(raw)};
    auto done = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "admin disconnected");
    auto cancel = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "admin read cancelled");
    std::stop_source source;
    std::jthread monitor([&](std::stop_token stop) {
        std::stop_callback wake(stop, [&] { SetEvent(cancel.get()); });
        try {
            char byte;
            pipe.transfer(std::span<char>(&byte, 1), Deadline::max(), cancel.get());
        } catch (const std::system_error &) {}
        source.request_stop();
        SetEvent(done.get());
    });
    auto reply = [&](const Json &value) { send(output, value, shutdown); };
    // A service stop must also interrupt enrollment, even during polling.
    std::stop_callback stopped(stopping, [&] { source.request_stop(); });
    auto result = account.handle(request, source.get_token(), reply);
    reply(result);
    // Give the client time to consume the final line. FlushFileBuffers
    // would wait without a deadline if the client stopped reading.
    HANDLE events[]{done.get(), shutdown};
    WaitForMultipleObjects(2, events, FALSE, 5000);
}

void listen(Account &account, Handle handle, std::stop_token stop) {
    auto shutdown = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "admin shutdown");
    auto file = handle.get();
    Pipe pipe(std::move(handle));
    std::stop_callback wake(stop, [&] { SetEvent(shutdown.get()); });
    while (!stop.stop_requested()) {
        try {
            pipe.accept(shutdown.get(), Deadline::max());
            serve(account, pipe, file, shutdown.get(), stop);
        } catch (const std::exception &) {
            // A disconnected or malformed request ends only this exchange.
        }
        DisconnectNamedPipe(file);
    }
}

DWORD service_pid() {
    struct Service {
        SC_HANDLE handle;
        ~Service() { if (handle) CloseServiceHandle(handle); }
    };
    Service manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    check(manager.handle != nullptr, "open service manager");
    Service host{OpenServiceW(manager.handle, service_name, SERVICE_QUERY_STATUS)};
    check(host.handle != nullptr, "open DesktopArc service");
    SERVICE_STATUS_PROCESS status{};
    DWORD size;
    check(QueryServiceStatusEx(host.handle, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE *>(&status),
                               sizeof status, &size), "query DesktopArc service");
    if (status.dwCurrentState != SERVICE_RUNNING)
        throw std::runtime_error("DesktopArc host is not running");
    return status.dwProcessId;
}
} // namespace

Server::Server(Account &account, const std::wstring &name) {
    for (bool first : {true, false})
        listeners.emplace_back([&account, handle = endpoint(name, first)](std::stop_token stop) mutable {
            listen(account, std::move(handle), stop);
        });
}

Json request(const std::wstring &name, uint32_t pid, const Json &command, const Reply &show) {
    auto handle = own(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                 nullptr), "open admin pipe from an elevated console");
    ULONG actual;
    check(GetNamedPipeServerProcessId(handle.get(), &actual), "identify admin pipe");
    if (actual != pid)
        fail("wrong admin pipe server", ERROR_ACCESS_DENIED);
    Pipe pipe(std::move(handle));
    send(pipe, command);
    std::string input;
    for (;;) {
        auto reply = read_line(pipe, input, Deadline::max());
        if (reply.at("type") != "code")
            return reply;
        show(reply);
    }
}

int command(int argc, char **argv) {
    auto verb = std::string_view(argv[1]);
    Json message{{"type", verb}};
    if (verb == "enroll") {
        if (argc != 3 && !(argc == 5 && std::string_view(argv[3]) == "--token"))
            throw std::invalid_argument("usage: arc-host enroll <url> [--token T]");
        message["broker"] = argv[2];
        if (argc == 5)
            message["token"] = argv[4];
    } else if (argc != 2) {
        throw std::invalid_argument("usage: arc-host leave | status");
    }
    auto result = request(pipe_name, service_pid(), message, [](const Json &code) {
        std::cout << "Open " << code.at("verification_uri_complete").get<std::string>()
                  << "\nor open " << code.at("verification_uri").get<std::string>() << " and enter "
                  << code.at("user_code").get<std::string>() << ". Waiting for approval for "
                  << code.at("expires_in") << " seconds. Press Ctrl+C to cancel." << std::endl;
    });
    if (result.at("type") == "failed")
        throw std::runtime_error(result.at("message").get<std::string>());
    if (result.at("type") == "left") {
        std::cout << "This host left its account. Remove it on the account's web page as well." << std::endl;
    } else if (result.at("type") == "enrolled") {
        std::cout << "This host now belongs to " << result.at("display_name").get<std::string>()
                  << " (" << result.at("email").get<std::string>() << "), device ID "
                  << result.at("device_id").get<std::string>() << "." << std::endl;
    } else {
        if (result.at("broker") == "")
            std::cout << "This host is not enrolled." << std::endl;
        else
            std::cout << "This host is enrolled with " << result.at("broker").get<std::string>()
                      << " as " << result.at("email").get<std::string>() << ", device ID "
                      << result.at("device_id").get<std::string>() << "." << std::endl;
        if (result.at("state") == "waiting")
            std::cout << result.at("reason").get<std::string>() << " Waiting to reconnect in " << result.at("retry_in") << " seconds." << std::endl;
        else if (result.at("state") == "connected")
            std::cout << "Connected to the broker." << std::endl;
        else if (result.at("state") == "connecting")
            std::cout << "Connecting to the broker." << std::endl;
        else if (result.at("broker") != "")
            std::cout << "The broker link stopped. " << result.at("reason").get<std::string>() << std::endl;
        if (result.at("pending").get<bool>())
            std::cout << "Enrollment is in progress." << std::endl;
    }
    return 0;
}
} // namespace arc::host::admin
