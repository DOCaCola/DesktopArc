// SPDX-License-Identifier: MPL-2.0
#include "service.hpp"
#include <ntsecapi.h>
#include <nlohmann/json.hpp>
#include <array>
#include <cwctype>
#include <utility>

namespace arc::provider {
using namespace ipc::win;
using namespace std::chrono_literals;
namespace {
using Json = nlohmann::json;
Handle signal() { return own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "create provider event"); }

// Verify the server is running as the same Windows account (SYSTEM in
// LogonUI), including when a process claimed the name before service start.
struct User {
    alignas(TOKEN_USER) BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    PSID sid(HANDLE process) {
        HANDLE token;
        check(OpenProcessToken(process, TOKEN_QUERY, &token), "open pipe process token");
        Handle close(token);
        DWORD size;
        check(GetTokenInformation(token, TokenUser, bytes, sizeof(bytes), &size), "pipe process account");
        return reinterpret_cast<TOKEN_USER *>(bytes)->User.Sid;
    }
};
Pipe connect() {
#ifdef ARC_PROVIDER_FIXTURE
    auto name = fixture_pipe();
#else
    std::wstring name = pipe_name;
#endif
    auto endpoint = own(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                    nullptr), "open provider pipe");
    ULONG pid;
    check(GetNamedPipeServerProcessId(endpoint.get(), &pid), "identify provider pipe server");
    auto process = own(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), "open provider pipe server");
    User server, self;
    if (!EqualSid(server.sid(process.get()), self.sid(GetCurrentProcess())))
        fail("wrong provider pipe server", ERROR_ACCESS_DENIED);
    return Pipe(std::move(endpoint));
}

void send(Pipe &pipe, const Json &message, HANDLE stop) {
    auto line = message.dump();
    line += '\n';
    pipe.transfer(std::span<const char>(line), steady_clock::now() + 2s, stop);
}

struct Input {
    std::array<char, 65536> bytes;
    ~Input() { SecureZeroMemory(bytes.data(), bytes.size()); }
    std::string_view read(Pipe &pipe, HANDLE stop) {
        size_t used = 0;
        while (used < bytes.size()) {
            auto count = pipe.transfer_some(std::span<char>(bytes).subspan(used), Deadline::max(), stop);
            // The service waits for a result before sending another line.
            auto line = std::string_view(bytes.data() + used, count);
            used += count;
            if (line.find('\n') != line.npos) {
                if (line.find('\n') != line.size() - 1)
                    break;
                return {bytes.data(), used - 1};
            }
        }
        fail("invalid provider line", ERROR_INVALID_DATA);
    }
};
struct Fields {
    Json data;
    ~Fields() {
        for (auto &value : data) {
            if (auto text = value.get_ptr<std::string *>())
                SecureZeroMemory(text->data(), text->size());
        }
    }
};
bool decode(const Json &value, std::wstring &out) {
    auto text = value.get_ptr<const std::string *>();
    if (!text || text->empty() || text->find('\0') != text->npos)
        return false;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text->data(), int(text->size()), nullptr, 0);
    if (!count)
        return false;
    out.resize(count);
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text->data(), int(text->size()), out.data(), count) == count;
}
std::unique_ptr<Account> read_account(Pipe &pipe, HANDLE stop) {
    Input input;
    auto line = input.read(pipe, stop);
    try {
        Fields fields{Json::parse(line, [](int depth, auto, auto &) {
            if (depth > 2)
                throw std::invalid_argument("nested request");
            return true;
        })};
        const auto &data = fields.data;
        auto account = std::make_unique<Account>();
        if (data.at("type") == "sign_in" && decode(data.at("user_name"), account->name) &&
            decode(data.at("password"), account->password))
            return account;
    } catch (const Json::exception &) {
    } catch (const std::invalid_argument &) {}
    return {};
}

std::string describe(Result result) {
    if (result.reason == Reason::Closed)
        return "the sign-in screen closed";
    if (result.reason == Reason::Timeout)
        return "the sign-in screen did not submit the account";
    if (SUCCEEDED(result.code))
        return {};
    std::string message;
    if (result.reason == Reason::Packing)
        message = "the account could not be packed for Windows: ";
    if (result.reason == Reason::Notification)
        message = "the sign-in screen did not take the account: ";
    wchar_t buffer[1024];
    auto code = HRESULT_FACILITY(result.code) == FACILITY_WIN32 ? HRESULT_CODE(result.code) : DWORD(result.code);
    auto size = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                               buffer, DWORD(std::size(buffer)), nullptr);
    while (size && std::iswspace(buffer[size - 1]))
        --size;
    char utf8[3072];
    auto count = WideCharToMultiByte(CP_UTF8, 0, buffer, size, utf8, sizeof(utf8), nullptr, nullptr);
    if (count)
        return message.append(utf8, count);
    return message + "Windows error " + std::to_string(code);
}
} // namespace

Offer::Offer(std::unique_ptr<Account> value)
    : account(std::move(value)), deadline(steady_clock::now() + 50s), answered(signal()) {}
// The worker may still be waiting for the STA to dispatch CredentialsChanged.
// Both enumeration and a previously issued credential must enforce expiry.
bool Offer::available() noexcept {
    if (stage == Stage::Offered && steady_clock::now() >= deadline)
        finish({Reason::Timeout, E_ABORT});
    return stage == Stage::Offered;
}
bool Offer::waiting() noexcept {
    std::lock_guard guard(lock);
    return available();
}
void Offer::finish(Result value) noexcept {
    result = value;
    stage = Stage::Answered;
    account.reset();
    SetEvent(answered.get());
}
CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE Offer::serialize(bool unlock, Serialization &out) noexcept {
    std::lock_guard guard(lock);
    if (!available())
        return CPGSR_NO_CREDENTIAL_NOT_FINISHED;
    auto hr = pack(*account, unlock, out);
    account.reset();
    if (FAILED(hr)) {
        finish({Reason::Packing, hr});
        return CPGSR_NO_CREDENTIAL_FINISHED;
    }
    stage = Stage::Submitted;
    return CPGSR_RETURN_CREDENTIAL_FINISHED;
}
void Offer::report(NTSTATUS status) noexcept {
    std::lock_guard guard(lock);
    if (stage == Stage::Submitted) {
        auto error = status < 0 ? LsaNtStatusToWinError(status) : ERROR_SUCCESS;
        finish({Reason::Windows, HRESULT_FROM_WIN32(error)});
    }
}
void Offer::rejected(HRESULT hr) noexcept {
    std::lock_guard guard(lock);
    if (stage == Stage::Offered || stage == Stage::Submitted)
        finish({Reason::Notification, hr});
}
Result Offer::withdraw(bool expired) noexcept {
    std::lock_guard guard(lock);
    account.reset();
    if (stage != Stage::Answered)
        result = {expired ? Reason::Timeout : Reason::Closed, E_ABORT};
    stage = Stage::Withdrawn;
    return result;
}

void Offer::cancel() noexcept {
    std::lock_guard guard(lock);
    if (stage == Stage::Offered || stage == Stage::Submitted)
        finish({Reason::Closed, E_ABORT});
}

HRESULT Notifications::CredentialsChanged(UINT_PTR) noexcept {
    // UnAdvise may detach us from inside this call.
    auto sink = events;
    try {
        return sink ? sink->CredentialsChanged(context) : S_OK;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

Connection::Connection() : stopped(signal()) {}
HRESULT Connection::start(Notifications *notifications, Threads &threads, std::shared_ptr<Connection> &out) {
    auto connection = std::make_shared<Connection>();
    auto hr = RoGetAgileReference(AGILEREFERENCE_DEFAULT, __uuidof(ICredentialProviderEvents),
                                  notifications, connection->reference.GetAddressOf());
    if (FAILED(hr))
        return hr;
    // A worker can outlive the last COM apartment and the provider itself.
    HMODULE module;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&run), &module))
        return HRESULT_FROM_WIN32(GetLastError());
    std::erase_if(threads, [](auto &h) { return WaitForSingleObject(h->get(), 0) == WAIT_OBJECT_0; });
    connection->previous = threads;
    auto argument = std::make_unique<std::shared_ptr<Connection>>(connection);
    auto thread = std::make_shared<Handle>();
    threads.reserve(threads.size() + 1);
    thread->reset(CreateThread(nullptr, 0, run, argument.get(), 0, nullptr));
    if (!*thread)
        return HRESULT_FROM_WIN32(GetLastError());
    argument.release();
    threads.push_back(std::move(thread));
    out = std::move(connection);
    return S_OK;
}
void Connection::stop() noexcept {
    SetEvent(stopped.get());
    if (auto offer = current())
        offer->cancel();
}
std::shared_ptr<Offer> Connection::current() noexcept {
    std::lock_guard guard(lock);
    return active;
}
DWORD WINAPI Connection::run(void *raw) noexcept {
    std::unique_ptr<std::shared_ptr<Connection>> argument(static_cast<std::shared_ptr<Connection> *>(raw));
    auto self = std::move(*argument);
    SetThreadDescription(GetCurrentThread(), L"DesktopArc credential provider");
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return 1;
    // A cancelled successor may finish before an earlier worker. Wait
    // for every outstanding predecessor before advertising this session.
    for (auto &prior : self->previous) {
        HANDLE waits[]{self->stopped.get(), prior->get()};
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
            self->reference.Reset();
            CoUninitialize();
            return 0;
        }
    }
    self->previous.clear();
    {
        ComPtr<ICredentialProviderEvents> events;
        DWORD session;
        if (SUCCEEDED(self->reference->Resolve(IID_PPV_ARGS(events.GetAddressOf()))) &&
            ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
            do {
                if (self->stopping())
                    break;
                try {
                    self->serve(events.Get(), session);
                } catch (...) {
                    // A broken pipe or failed exchange ends this connection.
                    // Never propagate an exception into LogonUI.
                }
            } while (WaitForSingleObject(self->stopped.get(), 2000) == WAIT_TIMEOUT);
        }
        self->reference.Reset();
    }
    CoUninitialize();
    return 0;
}
void Connection::serve(ICredentialProviderEvents *events, DWORD session) {
    auto pipe = connect();
    auto stop = stopped.get();
    send(pipe, {{"type", "ready"}, {"session", session}}, stop);
    while (!stopping()) {
        auto account = read_account(pipe, stop);
        if (!account) {
            send(pipe, {{"type", "result"}, {"signed_in", false},
                        {"message", "the provider did not understand the request"}}, stop);
            continue;
        }
        auto result = submit(events, std::move(account));
        // A reported result must survive UnAdvise. This final write has
        // its own deadline even when the host has stopped reading.
        auto refresh = [&] {
            if (!stopping() && result.reason != Reason::Notification)
                events->CredentialsChanged(0);
        };
        try {
            send(pipe, {{"type", "result"}, {"signed_in", SUCCEEDED(result.code)},
                        {"message", describe(result)}}, nullptr);
        } catch (...) {
            // The tile belongs to LogonUI even when the host has left.
            refresh();
            throw;
        }
        refresh();
    }
}
Result Connection::submit(ICredentialProviderEvents *events, std::unique_ptr<Account> account) {
    auto offer = std::make_shared<Offer>(std::move(account));
    {
        std::lock_guard guard(lock);
        if (stopping())
            return {};
        active = offer;
    }
    if (!stopping()) {
        auto hr = events->CredentialsChanged(0);
        if (FAILED(hr))
            offer->rejected(hr);
    }
    HANDLE signals[]{offer->answered.get(), stopped.get()};
    auto status = WaitForMultipleObjects(2, signals, FALSE, remaining(offer->deadline));
    auto result = offer->withdraw(status == WAIT_TIMEOUT);
    {
        std::lock_guard guard(lock);
        active.reset();
    }
    return result;
}
} // namespace arc::provider
