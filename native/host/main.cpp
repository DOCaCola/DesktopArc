// SPDX-License-Identifier: MPL-2.0
#include "direct_service.hpp"
#include "console_sign_in.hpp"
#include "agent.hpp"
#include "config.hpp"
#include "worker_settings.hpp"
#include "build_info.hpp"
#include "log.hpp"
#include "sessions.hpp"
#include "supervisor.hpp"
#include "service_config.hpp"
#include "win_pipe.hpp"
#include "worker_process.hpp"
#include "user_process.hpp"
#include "process_exit.hpp"
#include "installation.hpp"
#ifndef ARC_PREVIEW
#include "advertise.hpp"
#include "setup.hpp"
#include "../identity/windows_store.hpp"
#include <shellapi.h>
#include "admin.hpp"
#include "auth.hpp"
#include <sas.h>
#include <iostream>
#endif
#include <atomic>
#include <bcrypt.h>
#include <ctime>
#include <sstream>

namespace arc::host {
namespace fs = std::filesystem;
namespace pipes = arc::ipc;
using namespace pipes::win;
using namespace std::chrono_literals;

#ifdef ARC_PREVIEW
// The preview service runs alongside an installation. Its identity and
// viewer grant live for one service run, and it never advertises.
wchar_t preview_name[] = L"DesktopArcPreview";
#endif
SERVICE_STATUS_HANDLE registration;
std::stop_source stopping;
std::mutex console_mutex;
std::weak_ptr<Supervisor> active_console, active_helper;

void status(DWORD state, DWORD error = 0) {
    if (!registration)
        return;
    SERVICE_STATUS info{};
    info.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    info.dwCurrentState = state;
    info.dwControlsAccepted = state == SERVICE_RUNNING
        ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SESSIONCHANGE | SERVICE_ACCEPT_PRESHUTDOWN : 0;
    info.dwWin32ExitCode = error;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
        info.dwWaitHint = 20000;
    SetServiceStatus(registration, &info);
}
DWORD WINAPI control(DWORD code, DWORD, void *, void *) {
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_PRESHUTDOWN) {
        status(SERVICE_STOP_PENDING);
        stopping.request_stop();
    } else if (code == SERVICE_CONTROL_SESSIONCHANGE) {
        std::lock_guard lock(console_mutex);
        auto session = WTSGetActiveConsoleSessionId();
        if (auto supervisor = active_console.lock())
            supervisor->console_changed(session);
        if (auto helper = active_helper.lock())
            helper->console_changed(session);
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
#ifdef ARC_PREVIEW
std::shared_ptr<pipes::WorkerProcess> local_network(const fs::path &program) {
    HANDLE raw;
    check(LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE,
                     LOGON32_PROVIDER_DEFAULT, &raw), "open LocalService worker logon");
    Handle token(raw);
    alignas(SID) BYTE account[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof account;
    check(CreateWellKnownSid(WinLocalServiceSid, nullptr, account, &size), "identify worker account");
    return std::make_shared<pipes::WorkerProcess>(program, token.get(), account);
}

#endif

struct Agent {
    pipes::AgentListener listener;
    const DWORD session;
    Handle process;
    // Quote each argument for the Windows C runtime, including backslashes before a closing quote.
    static std::wstring argument(const std::string &value) {
        if (value.find(char(0)) != std::string::npos)
            throw std::invalid_argument("invalid console setting");
        auto text = fs::path(std::u8string(value.begin(), value.end())).native();
        std::wstring result(1, L'"');
        size_t slashes = 0;
        for (auto c : text) {
            if (c == wchar_t(92)) {
                ++slashes;
                continue;
            }
            result.append(c == L'"' ? 2 * slashes + 1 : slashes, wchar_t(92));
            result.push_back(c);
            slashes = 0;
        }
        result.append(2 * slashes, wchar_t(92));
        result.push_back(L'"');
        return result;
    }
    Agent(const fs::path &path, const fs::path &logs, DWORD active, const std::wstring &adapter,
          const HostConfig &config) : session(active) {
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
        args << L' ' << argument(config.openh264_path) << L' ' << L'"' << adapter << L'"'
             << L' ' << argument(config.microphone_endpoint_id);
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
    hello.set_max_displays(max_displays);
    hello.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    uint64_t instance;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&instance), sizeof instance,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("generate service instance identifier");
    hello.set_instance_id(instance);
    return hello;
}

void run_agent(const fs::path &root, const fs::path &logs, Sessions &sessions, DirectService &service,
               DWORD session, std::stop_token cancel, const HostConfig &config) {
    Agent agent(root / "arc-agent.exe", logs, session, sessions.adapter(), config);
    auto link = std::move(agent.listener).accept(agent.process.get(), Clock::now() + 10s);
    auto interrupted = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "agent reader shutdown");
    std::stop_callback interrupt(cancel, [&] { SetEvent(interrupted.get()); });
    auto initial = unframe<pb::AgentEvent>(link.receive(Clock::now() + 10s, interrupted.get()));
    const auto &ready = initial.ready();
    if (!initial.has_ready() || ready.session_id() != agent.session ||
        ready.process_id() != GetProcessId(agent.process.get()))
        throw std::runtime_error("unexpected console agent greeting");
    log::write(log::Level::Info, "monitors " + std::to_string(ready.monitors_size()) +
               ", encoder formats " + std::to_string(ready.encoders_size()));
    auto commands = std::make_shared<AgentCommandQueue>();
    auto console = service.attach_console(commands, ready);
    std::atomic<bool> closing = false;
    auto pump = [&](auto work) {
        try {
            work();
        } catch (const std::exception &error) {
            if (!closing.load() && !cancel.stop_requested())
                log::write(log::Level::Error, arc::diagnostic(error));
        }
        SetEvent(interrupted.get());
    };
    std::jthread media([&](std::stop_token token) {
        pump([&] { link.forward_media(agent.process.get(), token, sessions.media); });
    });
    std::jthread writer([&](std::stop_token token) {
        std::stop_callback close(token, [&] { commands->close(); });
        pump([&] { commands->forward(link, 5s); });
    });
    pump([&] {
        while (!cancel.stop_requested()) {
            auto event = unframe<pb::AgentEvent>(link.receive(pipes::Deadline::max(), interrupted.get()));
            if (event.has_ready() || event.has_local_input_age_ms() || event.has_client_file_list() || event.has_clipboard() || event.has_stream_started() || event.has_encoder_statistics() ||
                event.has_topology_saved() || event.has_topology_applied() || event.has_topology_restored() ||
                event.has_local_restore_requested() || event.has_cursor() || event.has_cursor_position() ||
                event.has_capture_hint() || event.has_lock_keys() || (event.has_error() &&
                    (event.error().stream_id() || event.error().code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE)))
                service.stream_event(commands, std::move(event));
            else if (!console.dispatch(event) && event.has_error())
                log::write(log::Level::Error, event.error().message());
        }
    });
    closing = true;
    pb::AgentCommand shutdown;
    shutdown.set_shutdown(true);
    commands->enqueue(std::move(shutdown));
    commands->close();
    if (!cancel.stop_requested()) {
        log_exit("arc-agent.exe", agent.process.get());
        throw std::runtime_error("console agent stopped");
    }
}

#ifndef ARC_PREVIEW
std::string computer_name();
#endif
std::shared_ptr<BrokerState> broker_settings(const HostConfig &config) {
    auto mode = config.connection_mode == ConnectionMode::RelayOnly ? ipc::BrokerOpen::RELAY_ONLY
              : config.connection_mode == ConnectionMode::DirectOnly ? ipc::BrokerOpen::DIRECT_ONLY
                                                                      : ipc::BrokerOpen::AUTOMATIC;
    return std::make_shared<BrokerState>(config.broker_url, config.proxy_url, config.broker_device_id,
                                         config.presence_names, mode, config.port_mapping);
}
void run_transport(const fs::path &root, const fs::path &logs, const identity::Device &device,
                   Access &store, DirectService::Endpoint endpoint, const pb::Hello &hello,
                   WorkerSettings settings, const HostConfig &config, Audit *audit, bool &started_once,
                   decltype(&network) launch, std::shared_ptr<BrokerState> &broker, ConsoleSignIn *sign_in) {
    const bool preview = !audit;
    // A side-by-side preview must never claim the installed host's driver,
    // including the orphan recovery path.
    Sessions sessions = preview ? Sessions{} : Sessions(config, logs.parent_path(), VirtualDriver::find);
    sessions.audit = audit;
#ifndef ARC_PREVIEW
    sessions.wake_addresses = wake_mac_addresses;
    sessions.attention = [] {
        auto library = LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (library) {
            auto send = reinterpret_cast<decltype(&SendSAS)>(GetProcAddress(library, "SendSAS"));
            if (send)
                send(FALSE);
            FreeLibrary(library);
            if (send)
                return;
        }
        log::write(log::Level::Error, "Windows secure attention is unavailable");
    };
#endif
    sessions.log_directory = logs;
    sessions.clipboard = config.clipboard(!preview);
    sessions.attended_helper = !preview && config.attended_approval;
    sessions.files.set_allowed(!preview && config.receives_files());
    sessions.files.set_may_send(!preview && config.sends_files());
    sessions.files.set_max_bytes(config.file_transfer_max_bytes);
    sessions.files.set_refusal(pb::FILE_REFUSAL_OFF);
    sessions.files.set_message("File reception is disabled on this host.");
    WorkerBridge bridge(device, store, sessions);
    DirectService service(bridge, device, preview ? "desktoparc-preview" : "desktoparc", endpoint, hello, [&] {
        return session_context(config, Clock::now(), sessions.local_activity, uint64_t(std::time(nullptr)));
    }, {});
    auto worker = launch(root / "arc-network.exe");
#ifndef ARC_PREVIEW
    if (sign_in) {
        sessions.console_sign_in = [&](ConnectionId id, const Fingerprint &device, const std::string &name,
                                       const pb::ConsoleSignIn &credentials) {
            sign_in->request(device, name, credentials, service.console_reply(id));
        };
    }
    auto data = logs.parent_path();
    auto configure = [&](const HostConfig &current) {
        broker = broker_settings(current);
        service.set_broker(broker);
    };
    service.set_broker(broker, BrokerStart::Startup);
    admin::Account account(data, device, hello.device_name(), [&] { return launch(root / "arc-network.exe"); },
                           configure, [&] { return broker->status(); });
    std::optional<admin::Server> admin_pipe;
    try {
        admin_pipe.emplace(account);
    } catch (const std::system_error &error) {
        log::write(log::Level::Warning, "admin pipe unavailable: " + arc::diagnostic(error));
    }
    std::jthread advertising;
    if (config.advertise)
        advertising = advertise({hello.device_name(), computer_name(), service.endpoint().port(),
                                 device.public_key().fingerprint().short_id(), discovery::OS::Windows, {}});
#endif
    worker->send(frame(settings.encode()), Clock::now() + 5s);
    std::stop_callback stop(stopping.get_token(), [&] { service.stop(); });
    auto supervisor = std::make_shared<Supervisor>();
    auto helper = preview ? nullptr : std::make_shared<Supervisor>();
    {
        std::lock_guard lock(console_mutex);
        active_console = supervisor;
        active_helper = helper;
    }
    // A capture restart must not dismiss a prompt or break a file transfer.
    std::jthread user;
    if (helper)
        user = std::jthread([&](std::stop_token token) {
            std::stop_callback cancel(token, [&] { helper->stop(); });
            helper->run(WTSGetActiveConsoleSessionId,
                        [&](DWORD session, std::stop_token stop) {
                            supervise_user(root / "arc-user.exe", service, session, stop);
                        },
                        [](const std::exception &error) {
                            log::write(log::Level::Error, "restarting user helper after " + arc::diagnostic(error));
                        });
        });
    std::jthread monitor([&](std::stop_token token) {
        std::stop_callback cancel(token, [&] { supervisor->stop(); });
        supervisor->run(WTSGetActiveConsoleSessionId,
                        [&](DWORD session, std::stop_token stop) {
                            run_agent(root, logs, sessions, service, session, stop, config);
                        },
                        [](const std::exception &error) {
                            log::write(log::Level::Error, "restarting console agent after " + arc::diagnostic(error));
                        });
    });
    if (!started_once && !stopping.stop_requested()) {
        status(SERVICE_RUNNING);
        started_once = true;
    }
    log::write(log::Level::Info, preview ? "preview listener ready" : "host listener ready");
    try {
        service.run(worker);
    } catch (...) {
        monitor.request_stop();
        log_exit("arc-network.exe", worker->process());
        throw;
    }
}

void supervise(const fs::path &root, const fs::path &logs, const identity::Device &device, Access &store,
               DirectService::Endpoint endpoint, const pb::Hello &hello, WorkerSettings settings,
               const HostConfig &config, Audit *audit, decltype(&network) launch = network,
               ConsoleSignIn *sign_in = nullptr) {
    auto broker = broker_settings(config);
    bool started_once = false;
    RestartDelay retry;
    std::mutex mutex;
    std::condition_variable_any wait;
    while (!stopping.stop_requested()) {
        auto started = Clock::now();
        try {
            run_transport(root, logs, device, store, endpoint, hello, settings, config, audit, started_once, launch, broker, sign_in);
        } catch (const std::exception &error) {
            if (!started_once)
                throw;
            if (!stopping.stop_requested())
                log::write(log::Level::Error, "restarting network worker after " + arc::diagnostic(error));
        }
        std::unique_lock lock(mutex);
        wait.wait_for(lock, stopping.get_token(), retry.failed(Clock::now() - started), [] { return false; });
    }
}

#ifdef ARC_PREVIEW
void serve(const fs::path &root, const fs::path &logs, identity::Fingerprint viewer,
           boost::asio::ip::address_v4 bind, bool installed_worker) {
    HostConfig preview;
    preview.signaling_port = 41400;
    preview.ice_port_first = 41401;
    preview.ice_port_last = 41499;
    preview.advertise = false;
    preview.virtual_displays = false;
    preview.port_mapping = false;
    const DirectService::Endpoint endpoint{bind, preview.signaling_port};
    const WorkerSettings settings{preview.ice_port_first, preview.ice_port_last};
    auto device = identity::Device::generate();
    Access store([](auto, auto) -> Failure {
        return {pb::SIGN_IN_FAILURE_METHOD_DISABLED, "paired devices only"};
    });
    store.pair(viewer, {{"Viewer", pb::ROLE_VIEWER}, "Preview", uint64_t(std::time(nullptr))});
    const auto hello = greeting();
    log::write(log::Level::Info, "preview public fingerprint " + device.public_key().fingerprint().hex());
    supervise(root, logs, device, store, endpoint, hello, settings, preview, nullptr,
              installed_worker ? network : local_network);
}

void WINAPI service_main(DWORD argc, wchar_t **argv) {
    registration = RegisterServiceCtrlHandlerExW(preview_name, control, nullptr);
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
            bool installed_worker = argc == 4 && std::wstring_view(argv[3]) == L"--installed-worker";
            if (argc != 3 && !installed_worker)
                throw std::invalid_argument("expected bind address, paired viewer fingerprint and optional --installed-worker");
            if (installed_worker) {
                check_directory(host_directory());
                log::write(log::Level::Info, "preview using installed worker account");
            }
            std::wstring address(argv[1]), pin(argv[2]);
            auto bind = boost::asio::ip::make_address_v4(std::string(address.begin(), address.end()));
            if (bind.is_unspecified())
                throw std::invalid_argument("preview needs an explicit local address");
            serve(root, logs, identity::Fingerprint::parse(std::string(pin.begin(), pin.end())), bind, installed_worker);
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
#else
std::string computer_name() {
    DWORD size = 0;
    GetComputerNameExW(ComputerNameDnsHostname, nullptr, &size);
    check(size != 0, "measure DNS host name");
    std::wstring buffer(size, 0);
    check(GetComputerNameExW(ComputerNameDnsHostname, buffer.data(), &size), "read DNS host name");
    buffer.resize(size);
    auto name = fs::path(buffer).u8string();
    return {name.begin(), name.end()};
}
void production(bool first_install, std::ostream *terminal) {
    require_system();
    auto root = program_directory(), data = host_directory();
    check_directory(data);
    auto logs = data / "logs";
    fs::create_directories(logs);
    log::Writer output(logs, "arc-host.log", terminal);
    log::write(log::Level::Info, "DesktopArc host " + std::string(version));
    try {
        InstalledHost host(data, windows_account, [first_install](const fs::path &directory) {
            std::string reason;
            auto key = first_install ? identity::windows::first_start(directory, reason)
                                     : identity::HostIdentity::open(directory);
            std::string store = key.store == identity::HostStore::Tpm ? "TPM" : "DPAPI";
            if (key.store == identity::HostStore::Dpapi && reason.empty())
                reason = "existing sealed identity";
            log::write(log::Level::Info, "Host identity " + store + " fingerprint " +
                       key.device.public_key().fingerprint().hex() + (reason.empty() ? "" : " (" + reason + ")"));
            return key;
        });
        auto &config = host.config;
        auto hello = greeting();
        configure_greeting(hello, config, computer_name());
        const DirectService::Endpoint endpoint{boost::asio::ip::address_v6::any(), config.signaling_port};
        const WorkerSettings settings{config.ice_port_first, config.ice_port_last};
        host.audit.lifecycle(true);
        std::optional<ConsoleSignIn> sign_in;
        if (console_provider_registered()) {
            try {
                sign_in.emplace(host.audit);
                hello.set_console_sign_in(true);
            } catch (const std::exception &error) {
                log::write(log::Level::Warning, "Console sign-in pipe unavailable: " + arc::diagnostic(error));
            }
        }
        supervise(root, logs, host.identity.device, host.access, endpoint, hello, settings, config, &host.audit,
                  network, sign_in ? &*sign_in : nullptr);
        sign_in.reset();
        host.audit.lifecycle(false);
    } catch (const std::exception &error) {
        log::write(log::Level::Error, arc::diagnostic(error));
        throw;
    }
}
void WINAPI service_main(DWORD count, wchar_t **arguments) {
    registration = RegisterServiceCtrlHandlerExW(service_name, control, nullptr);
    if (!registration)
        return;
    status(SERVICE_START_PENDING);
    try {
        production(count == 2 && std::wstring_view(arguments[1]) == first_install_argument, nullptr);
        status(SERVICE_STOPPED);
    } catch (const std::exception &) {
        status(SERVICE_STOPPED, ERROR_EXCEPTION_IN_SERVICE);
    }
}
BOOL WINAPI console_event(DWORD code) {
    if (code != CTRL_C_EVENT && code != CTRL_BREAK_EVENT && code != CTRL_CLOSE_EVENT)
        return FALSE;
    stopping.request_stop();
    return TRUE;
}
int command(std::string_view verb) {
    if (verb == "run") {
        SERVICE_TABLE_ENTRYW services[] = {{service_name, service_main}, {}};
        return StartServiceCtrlDispatcherW(services) ? 0 : int(GetLastError());
    }
    if (verb == "console") {
        check(SetConsoleCtrlHandler(console_event, TRUE), "install console stop handler");
        production(false, &std::cerr);
    } else if (verb == "prepare-worker") {
        auto data = host_directory();
        check_directory(data);
        install_account(data);
    } else if (verb == "restore-displays") {
        auto driver = VirtualDriver::find();
        if (driver && !driver->disabled())
            driver->stop();
    } else if (verb == "--version") {
        std::cout << version << std::endl;
    } else {
        std::cerr << "arc-host run | console | prepare-worker | stop | install [options] | uninstall | "
                     "vdd add --package DIR --sha256 HASH | vdd remove | restore-displays | "
                     "enroll <url> [--token T] | leave | status | --version" << std::endl;
        return 2;
    }
    return 0;
}
#endif
} // namespace arc::host

int main(int argc, char **argv) {
#ifndef ARC_PREVIEW
    try {
        std::string_view verb = argc >= 2 ? argv[1] : "";
        if (verb == "enroll" || verb == "status" || verb == "leave")
            return arc::host::admin::command(argc, argv);
        if (verb == "install" || verb == "uninstall" || verb == "stop" || verb == "vdd") {
            int count;
            auto wide = CommandLineToArgvW(GetCommandLineW(), &count);
            if (!wide)
                arc::ipc::win::fail("read setup arguments");
            std::unique_ptr<void, decltype(&LocalFree)> release(wide, LocalFree);
            std::vector<std::wstring_view> args(wide + 1, wide + count);
            arc::host::setup::command(arc::host::program_directory(), args);
            return 0;
        }
        return arc::host::command(argc == 2 ? verb : "");
    } catch (const std::exception &error) {
        std::cerr << arc::diagnostic(error) << std::endl;
        return 1;
    }
#else
    if (argc == 2 && std::string_view(argv[1]) == "--configure-service") {
        try {
            arc::host::configure_installed_service(arc::host::preview_name);
            return 0;
        } catch (const std::system_error &failure) {
            return failure.code().value();
        }
    }
    SERVICE_TABLE_ENTRYW services[] = {{arc::host::preview_name, arc::host::service_main}, {}};
    return StartServiceCtrlDispatcherW(services) ? 0 : int(GetLastError());
#endif
}
