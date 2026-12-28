// SPDX-License-Identifier: MPL-2.0
#include "direct_service.hpp"
#include "agent.hpp"
#include "build_info.hpp"
#include "log.hpp"
#include "sessions.hpp"
#include "supervisor.hpp"
#include "win_pipe.hpp"
#include "worker_process.hpp"
#include <atomic>
#include <bcrypt.h>
#include <ctime>
#include <sstream>

namespace arc::host {
namespace fs = std::filesystem;
namespace pipes = arc::ipc;
using namespace pipes::win;
using namespace std::chrono_literals;

// The preview service runs alongside an installation. Its identity and
// viewer grant live for one service run, and it never advertises.
wchar_t service_name[] = L"DesktopArcPreview";
SERVICE_STATUS_HANDLE registration;
Supervisor supervisor;

void status(DWORD state, DWORD error = 0) {
    SERVICE_STATUS info{};
    info.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    info.dwCurrentState = state;
    info.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    info.dwWin32ExitCode = error;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
        info.dwWaitHint = 20000;
    SetServiceStatus(registration, &info);
}
DWORD WINAPI control(DWORD code, DWORD, void *, void *) {
    if (code == SERVICE_CONTROL_STOP) {
        status(SERVICE_STOP_PENDING);
        supervisor.stop();
    } else if (code == SERVICE_CONTROL_SESSIONCHANGE) {
        supervisor.console_changed(WTSGetActiveConsoleSessionId());
    } else if (code != SERVICE_CONTROL_INTERROGATE)
        return ERROR_CALL_NOT_IMPLEMENTED;
    return NO_ERROR;
}

fs::path program_directory() {
    std::wstring path(32768, 0);
    DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    check(length && length < path.size(), "locate host executable");
    path.resize(length);
    return fs::path(path).parent_path();
}
std::shared_ptr<pipes::WorkerProcess> network(const fs::path &program) {
    HANDLE raw;
    check(LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE,
                     LOGON32_PROVIDER_DEFAULT, &raw), "open LocalService worker logon");
    Handle token(raw);
    alignas(SID) BYTE account[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof account;
    check(CreateWellKnownSid(WinLocalServiceSid, nullptr, account, &size), "identify worker account");
    return std::make_shared<pipes::WorkerProcess>(program, token.get(), account);
}

struct Agent {
    pipes::AgentListener listener;
    const DWORD session;
    Handle process;
    Agent(const fs::path &path, const fs::path &logs, DWORD active) : session(active) {
        HANDLE raw;
        check(OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &raw), "open service token");
        Handle current(raw);
        check(DuplicateTokenEx(current.get(), MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                               TokenPrimary, &raw), "create console token");
        Handle token(raw);
        check(SetTokenInformation(token.get(), TokenSessionId, &active, sizeof active), "select console session");
        std::wostringstream args;
        args << L'"' << path.native() << L'"' << L' ' << listener.names().suffix << L' '
             << GetCurrentProcessId() << L' ' << L'"' << logs.native() << L'"';
        // OpenH264 path, virtual adapter and microphone endpoint.
        args << LR"( "" "" "")";
        auto line = args.str();
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        wchar_t desktop[] = L"winsta0\\default";
        startup.lpDesktop = desktop;
        PROCESS_INFORMATION child{};
        check(CreateProcessAsUserW(token.get(), path.c_str(), line.data(), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW, nullptr, path.parent_path().c_str(), &startup, &child),
              "launch console agent");
        CloseHandle(child.hThread);
        process.reset(child.hProcess);
    }
    ~Agent() {
        if (WaitForSingleObject(process.get(), 5000) == WAIT_TIMEOUT) {
            log::write(log::Level::Warning, "console agent shutdown timed out");
            TerminateProcess(process.get(), ERROR_TIMEOUT);
            WaitForSingleObject(process.get(), 2000);
        }
    }
};

pb::Hello greeting() {
    pb::Hello hello;
    hello.set_device_name("DesktopArc Preview");
    hello.set_protocol_major(protocol_major);
    hello.set_protocol_minor(protocol_minor);
    hello.set_app_version(std::string(version));
    hello.set_platform(pb::PLATFORM_WINDOWS);
    hello.set_max_displays(1);
    hello.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    uint64_t instance;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&instance), sizeof instance,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("generate service instance identifier");
    hello.set_instance_id(instance);
    return hello;
}

void log_exit(const char *process, HANDLE handle) {
    DWORD code;
    if (WaitForSingleObject(handle, 1000) == WAIT_OBJECT_0 && GetExitCodeProcess(handle, &code)) {
        std::ostringstream line;
        line << process << " exited with 0x" << std::hex << code;
        log::write(log::Level::Error, line.str());
    }
}

void run_generation(const fs::path &root, const fs::path &logs, const identity::Device &device,
                    Access &store, DirectService::Endpoint endpoint, pb::Hello hello,
                    DWORD session, std::stop_token stopping) {
    Agent agent(root / "arc-agent.exe", logs, session);
    auto link = std::move(agent.listener).accept(agent.process.get(), Clock::now() + 10s);
    auto interrupted = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "agent reader shutdown");
    std::stop_callback interrupt(stopping, [&] { SetEvent(interrupted.get()); });
    auto initial = unframe<pb::AgentEvent>(link.receive(Clock::now() + 10s, interrupted.get()));
    const auto &ready = initial.ready();
    if (!initial.has_ready() || ready.session_id() != agent.session ||
        ready.process_id() != GetProcessId(agent.process.get()))
        throw std::runtime_error("unexpected console agent greeting");
    log::write(log::Level::Info, "monitors " + std::to_string(ready.monitors_size()) +
               ", encoder formats " + std::to_string(ready.encoders_size()));
    if (ready.monitors().empty() || ready.encoders().empty())
        throw std::runtime_error("console has no active monitor or video encoder");

    *hello.mutable_codecs() = ready.encoders();
    auto commands = std::make_shared<AgentCommandQueue>();
    Sessions sessions(commands, ready);
    sessions.log_directory = logs;
    WorkerBridge bridge(device, store, sessions);
    DirectService service(bridge, device, "desktoparc-preview", endpoint, std::move(hello), [] {
        return Context{Clock::now(), uint64_t(std::time(nullptr))};
    }, {});
    auto worker = network(root / "arc-network.exe");
    auto console = service.attach_console(commands);
    std::stop_callback stop(stopping, [&] { service.stop(); });
    std::atomic<bool> interrupted_by_shutdown = false;
    auto supervise = [&](auto work) {
        try {
            work();
        } catch (const std::exception &error) {
            if (!stopping.stop_requested() && !interrupted_by_shutdown.load()) {
                log::write(log::Level::Error, arc::diagnostic(error));
                log_exit("arc-agent.exe", agent.process.get());
            }
            service.stop();
        }
    };
    std::jthread reader([&](std::stop_token token) {
        std::stop_callback cancel(token, [&] { SetEvent(interrupted.get()); });
        supervise([&] {
            while (!token.stop_requested()) {
                auto event = unframe<pb::AgentEvent>(link.receive(pipes::Deadline::max(), interrupted.get()));
                if (event.has_stream_started() || event.has_encoder_statistics() ||
                    (event.has_error() && event.error().stream_id()))
                    service.stream_event(commands, std::move(event));
                else if (!console.dispatch(event))
                    sessions.event(event);
            }
        });
    });
    std::jthread media([&](std::stop_token token) {
        supervise([&] { link.forward_media(agent.process.get(), token, sessions.media); });
    });
    std::jthread writer([&](std::stop_token token) {
        std::stop_callback cancel(token, [&] { commands->close(); });
        supervise([&] { commands->forward(link, 5s); });
    });
    auto shutdown = [&] {
        interrupted_by_shutdown = true;
        pb::AgentCommand command;
        command.set_shutdown(true);
        commands->enqueue(std::move(command));
    };
    log::write(log::Level::Info, "preview listener ready");
    try {
        service.run(worker);
    } catch (...) {
        shutdown();
        log_exit("arc-network.exe", worker->process());
        throw;
    }
    shutdown();
    if (!stopping.stop_requested())
        throw std::runtime_error("console agent stopped");
}

void serve(const fs::path &root, const fs::path &logs, identity::Fingerprint viewer,
           DirectService::Endpoint endpoint) {
    auto device = identity::Device::generate();
    Access store([](auto, auto) -> Failure {
        return {pb::SIGN_IN_FAILURE_METHOD_DISABLED, "paired devices only"};
    });
    store.pair(viewer, {{"Viewer", pb::ROLE_VIEWER}, "Preview", uint64_t(std::time(nullptr))});
    const auto hello = greeting();
    log::write(log::Level::Info, "preview public fingerprint " + device.public_key().fingerprint().hex());
    status(SERVICE_RUNNING);
    supervisor.run(WTSGetActiveConsoleSessionId,
                   [&](DWORD session, std::stop_token stop) {
                       run_generation(root, logs, device, store, endpoint, hello, session, stop);
                   },
                   [](const std::exception &error) {
                       log::write(log::Level::Error, "restarting host processes after " + arc::diagnostic(error));
                   });
}

void WINAPI service_main(DWORD argc, wchar_t **argv) {
    registration = RegisterServiceCtrlHandlerExW(service_name, control, nullptr);
    if (!registration)
        return;
    status(SERVICE_START_PENDING);
    try {
        auto root = program_directory();
        auto logs = root / "logs";
        fs::create_directories(logs);
        log::Writer output(logs, "arc-host.log");
        log::write(log::Level::Info, "DesktopArc preview " + std::string(version));
        try {
            if (argc != 3)
                throw std::invalid_argument("expected bind address and paired viewer fingerprint");
            std::wstring address(argv[1]), pin(argv[2]);
            auto bind = boost::asio::ip::make_address_v4(std::string(address.begin(), address.end()));
            if (bind.is_unspecified())
                throw std::invalid_argument("preview needs an explicit local address");
            serve(root, logs, identity::Fingerprint::parse(std::string(pin.begin(), pin.end())), {bind, 41400});
        } catch (const std::exception &error) {
            log::write(log::Level::Error, arc::diagnostic(error));
            throw;
        }
    } catch (...) {
        status(SERVICE_STOPPED, ERROR_EXCEPTION_IN_SERVICE);
        return;
    }
    status(SERVICE_STOPPED);
}
} // namespace arc::host

int main() {
    SERVICE_TABLE_ENTRYW services[] = {{arc::host::service_name, arc::host::service_main}, {}};
    return StartServiceCtrlDispatcherW(services) ? 0 : int(GetLastError());
}
