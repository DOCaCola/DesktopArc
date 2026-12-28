// SPDX-License-Identifier: MPL-2.0
#include "user_process.hpp"
#include "user_link.hpp"
#include "paste_report.hpp"
#include "process_exit.hpp"
#include "supervisor.hpp"
#include "log.hpp"
#include <bcrypt.h>
#include <userenv.h>
#include <wtsapi32.h>

namespace arc::host {
namespace {
using namespace arc::ipc::win;
using namespace std::chrono_literals;
struct Permissions {
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    explicit Permissions(HANDLE token) {
        DWORD length;
        GetTokenInformation(token, TokenUser, nullptr, 0, &length);
        std::vector<BYTE> buffer(length);
        check(GetTokenInformation(token, TokenUser, buffer.data(), length, &length), "read helper account");
        auto sid = reinterpret_cast<TOKEN_USER *>(buffer.data())->User.Sid;
        LPWSTR name;
        check(ConvertSidToStringSidW(sid, &name), "format helper account");
        auto descriptor = std::wstring(L"D:P(A;;GA;;;SY)(A;;GRGW;;;") + name + L")";
        LocalFree(name);
        check(ConvertStringSecurityDescriptorToSecurityDescriptorW(descriptor.c_str(), SDDL_REVISION_1,
              &security.lpSecurityDescriptor, nullptr), "restrict helper pipes");
    }
    ~Permissions() { LocalFree(security.lpSecurityDescriptor); }
};
class Sender : public UserCommands {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::deque<Packet> pending;
    PasteReport paste;
    size_t bytes = 0;
    Handle stop = own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "helper stop event");
  public:
    const DWORD session;
    explicit Sender(DWORD session) : session(session) {}
    std::optional<std::string> unlocked_user() const override {
        LPWSTR buffer;
        DWORD bytes;
        if (WTSGetActiveConsoleSessionId() != session ||
            !WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &buffer, &bytes))
            return {};
        std::unique_ptr<void, decltype(&WTSFreeMemory)> info(buffer, WTSFreeMemory);
        auto data = reinterpret_cast<WTSINFOEXW *>(buffer);
        if (bytes < sizeof(WTSINFOEXW) || data->Level != 1)
            return {};
        auto &state = data->Data.WTSInfoExLevel1;
        if (state.SessionId != session || state.SessionFlags != WTS_SESSIONSTATE_UNLOCK || !state.UserName[0])
            return {};
        auto length = wcsnlen(state.UserName, std::size(state.UserName));
        auto user = std::filesystem::path(std::wstring(state.UserName, length)).u8string();
        return std::string(user.begin(), user.end());
    }
    HANDLE cancelled() const { return stop.get(); }
    void interrupt() { SetEvent(stop.get()); }
    bool enqueue(Packet packet) override {
        pb::UserCommand command;
        bool bulk = packet.has_command() && command.ParseFromString(packet.command()) && command.has_files();
        std::lock_guard lock(mutex);
        if (command.has_place_client_files())
            paste.offer(packet);
        if (command.has_file_policy() || command.has_session_ended() || command.has_cancel_files())
            paste.cancel();
        auto size = packet.ByteSizeLong();
        if (bulk && (pending.size() >= 256 || bytes + size > max_frame / 2))
            return false;
        if (pending.size() >= 512 || bytes + size > max_frame) {
            interrupt();
            return false;
        }
        pending.push_back(std::move(packet));
        bytes += size;
        ready.notify_one();
        return true;
    }
    void paste_failure(const Packet &packet) {
        std::lock_guard lock(mutex);
        if (auto message = paste.take(packet))
            log::write(log::Level::Warning, *message);
    }
    void forward(Pipe &pipe, std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::unique_lock lock(mutex);
            if (!ready.wait(lock, stop, [&] { return !pending.empty(); }))
                break;
            auto packet = std::move(pending.front());
            pending.pop_front();
            bytes -= packet.ByteSizeLong();
            lock.unlock();
            send_user(pipe, packet, cancelled());
        }
    }
};
struct Child {
    Handle process;
    Child(const std::filesystem::path &program, HANDLE token, uint64_t nonce) {
        std::wstring command = L"\"" + program.native() + L"\" --helper " + std::to_wstring(GetCurrentProcessId()) +
                               L" " + std::to_wstring(nonce);
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        wchar_t desktop[] = LR"(winsta0\default)";
        startup.lpDesktop = desktop;
        PROCESS_INFORMATION child{};
        LPVOID environment;
        check(CreateEnvironmentBlock(&environment, token, FALSE), "build user environment");
        auto ok = CreateProcessAsUserW(token, program.c_str(), command.data(), nullptr, nullptr, FALSE,
                    CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, environment,
                    program.parent_path().c_str(), &startup, &child);
        auto error = GetLastError();
        DestroyEnvironmentBlock(environment);
        if (!ok)
            fail("launch signed-in user helper", error);
        CloseHandle(child.hThread);
        process.reset(child.hProcess);
    }
    ~Child() {
        if (WaitForSingleObject(process.get(), 3000) == WAIT_TIMEOUT)
            TerminateProcess(process.get(), ERROR_TIMEOUT);
    }
};

// Runs until the helper or the console session ends. The pipes stay open, so
// the caller can tell a helper that ended by itself.
void serve(Pipe &commands, Pipe &events, HANDLE process, const std::shared_ptr<Sender> &sender,
           DirectService &service, std::stop_token cancel, bool &greeted) {
    auto until = Clock::now() + 10s;
    auto pid = GetProcessId(process);
    commands.accept(process, pid, until);
    events.accept(process, pid, until);
    auto ready = receive_user(events, sender->cancelled(), until);
    pb::UserEvent event;
    if (!ready.has_event() || !event.ParseFromString(ready.event()) || !event.has_ready() ||
        event.ready().session_id() != sender->session || event.ready().process_id() != pid)
        throw std::runtime_error("invalid user helper greeting");
    greeted = true;
    std::jthread writer([&](std::stop_token close) {
        try {
            sender->forward(commands, close);
        } catch (const std::exception &) {
            sender->interrupt();
        }
    });
    service.user_event(sender, std::move(ready));
    try {
        while (!cancel.stop_requested()) {
            auto packet = receive_user(events, sender->cancelled());
            if (packet.has_paste_failure()) {
                sender->paste_failure(packet);
                continue;
            }
            pb::UserEvent update;
            if (!packet.has_event() || !update.ParseFromString(packet.event()) || update.has_ready() ||
                update.has_copied_files())
                throw std::runtime_error("invalid user helper event");
            service.user_event(sender, std::move(packet));
        }
    } catch (...) {
        sender->interrupt();
        service.user_event(sender, {});
        throw;
    }
    service.user_event(sender, {});
}

void run(const std::filesystem::path &program, DirectService &service, uint32_t session, HANDLE token,
         std::stop_token cancel) {
    Permissions acl(token);
    uint64_t nonce;
    if (BCryptGenRandom(nullptr, PUCHAR(&nonce), sizeof nonce, BCRYPT_USE_SYSTEM_PREFERRED_RNG))
        throw std::runtime_error("create helper pipe name");
    std::optional<Child> child;
    auto sender = std::make_shared<Sender>(session);
    std::stop_callback stop(cancel, [&] { sender->interrupt(); });
    Pipe commands(user_pipe(nonce) + L"-commands", true, &acl.security);
    Pipe events(user_pipe(nonce) + L"-events", false, &acl.security);
    child.emplace(program, token, nonce);
    auto process = child->process.get();
    bool greeted = false;
    try {
        serve(commands, events, process, sender, service, cancel, greeted);
    } catch (...) {
        if (!cancel.stop_requested())
            log_exit("arc-user.exe", process, greeted ? " after its greeting" : " before its greeting");
        throw;
    }
}
} // namespace

void supervise_user(const std::filesystem::path &program, DirectService &service, uint32_t session,
                    std::stop_token cancel) {
    RestartDelay retry;
    std::condition_variable_any wait;
    std::mutex mutex;
    while (!cancel.stop_requested()) {
        auto start = Clock::now();
        auto delay = 1s;
        try {
            HANDLE raw;
            if (WTSQueryUserToken(session, &raw)) {
                Handle token(raw);
                run(program, service, session, token.get(), cancel);
            } else if (GetLastError() != ERROR_NO_TOKEN)
                fail("query signed-in console user");
        } catch (const std::exception &error) {
            if (!cancel.stop_requested())
                log::write(log::Level::Warning, "user helper stopped " + arc::diagnostic(error));
            delay = retry.failed(Clock::now() - start);
        }
        std::unique_lock lock(mutex);
        wait.wait_for(lock, cancel, delay, [] { return false; });
    }
}
} // namespace arc::host
