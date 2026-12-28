// SPDX-License-Identifier: MPL-2.0
#include "console_sign_in.hpp"
#include "control_secrets.hpp"
#include "log.hpp"
#include "diagnostic.hpp"
#include "win_pipe.hpp"
#include <boost/asio/post.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/windows/overlapped_ptr.hpp>
#include <boost/asio/windows/stream_handle.hpp>
#include <boost/asio/write.hpp>
#include <nlohmann/json.hpp>
#include <atomic>
#include <utility>
#include <array>
#include <set>
#include <thread>

namespace arc::host {
namespace {
namespace asio = boost::asio;
using Error = boost::system::error_code;
using Json = nlohmann::json;
using Pipe = asio::windows::stream_handle;
constexpr size_t line_limit = 64 * 1024;
constexpr auto unavailable = "The remote computer shows neither its sign-in screen nor its lock screen.";
constexpr auto disconnected = "The sign-in screen closed before it answered.";
constexpr auto timeout = "The sign-in screen did not answer in time.";
constexpr auto invalid = "The sign-in screen sent an invalid response.";
struct Line {
    std::string bytes;
    ~Line() { ControlSecrets::wipe(bytes); }
};
std::shared_ptr<Line> encode(const pb::ConsoleSignIn &credentials) {
    auto line = std::make_shared<Line>();
    Json request{{"type", "sign_in"}, {"user_name", credentials.user_name()}};
    auto &secret = request["password"];
    secret = credentials.password();
    Wipe erase(secret.get_ref<std::string &>());
    line->bytes = request.dump();
    return line;
}
} // namespace

bool console_provider_registered() {
    constexpr auto key = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{EB52D84A-28C4-4B7A-A57C-6CE3330F4F0A})";
    HKEY handle;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_READ, &handle) != ERROR_SUCCESS)
        return false;
    RegCloseKey(handle);
    return true;
}

// The pipe and the single outstanding submission belong to the service,
// independent of transport generations and desktop agent replacements.
struct ConsoleSignIn::State {
    struct Request {
        Audit::ConsoleRequest identity;
        Reply reply;
        Time deadline;
    };
    struct Provider;
    Audit &audit;
    Settings settings;
    std::atomic_bool busy = false;
    asio::io_context loop;
    asio::executor_work_guard<asio::io_context::executor_type> work{loop.get_executor()};
    std::unique_ptr<Pipe> listener;
    std::set<std::shared_ptr<Provider>> peers;
    std::map<uint32_t, Provider *> ready;
    bool stopping = false;
    std::thread thread;

    State(Audit &audit, Settings settings) : audit(audit), settings(std::move(settings)) {
        accept(true);
        thread = std::thread([this] { loop.run(); });
    }
    ~State();
    void accept(bool first);
    void submit(Request, std::shared_ptr<Line>);
    void complete(Request request, bool success, std::string message, bool owns_slot = true) {
        pb::ConsoleSignInResult result;
        result.set_signed_in(success);
        result.set_message(std::move(message));
        audit.console(request.identity, &result);
        if (owns_slot)
            busy = false;
        request.reply(std::move(result));
    }
};

struct ConsoleSignIn::State::Provider : std::enable_shared_from_this<Provider> {
    State &owner;
    Pipe pipe;
    asio::steady_timer timer;
    std::string input;
    std::optional<uint32_t> session;
    std::optional<Request> pending;
    Provider(State &owner, Pipe connection)
        : owner(owner), pipe(std::move(connection)), timer(owner.loop) {}

    void close(const char *reason) {
        if (!pipe.is_open())
            return;
        Error ignored;
        pipe.close(ignored);
        timer.cancel();
        if (session) {
            auto current = owner.ready.find(*session);
            if (current != owner.ready.end() && current->second == this)
                owner.ready.erase(current);
        }
        if (pending)
            owner.complete(std::move(*pending), false, reason);
        owner.peers.erase(shared_from_this());
    }
    void arm(Time until) {
        timer.expires_at(until);
        timer.async_wait([self = shared_from_this(), until](Error error) {
            if (!error && self->timer.expiry() == until)
                self->close(timeout);
        });
    }
    void read() {
        asio::async_read_until(pipe, asio::dynamic_buffer(input, line_limit), '\n',
            [self = shared_from_this()](Error error, size_t count) {
                if (!self->pipe.is_open())
                    return;
                if (error || count != self->input.size())
                    return self->close(error == asio::error::not_found || !error ? invalid : disconnected);
                try {
                    auto value = Json::parse(self->input, [](int depth, auto, auto &) {
                        if (depth > 2)
                            throw std::invalid_argument("nested provider reply");
                        return true;
                    });
                    self->input.clear();
                    self->receive(value);
                } catch (const Json::exception &) {
                    self->close(invalid);
                } catch (const std::invalid_argument &) {
                    self->close(invalid);
                }
            });
    }
    void receive(const Json &value) {
        if (!session) {
            ULONG actual;
            if (value.at("type") != "ready" || !value.at("session").is_number_unsigned() ||
                !GetNamedPipeClientSessionId(pipe.native_handle(), &actual) ||
                value.at("session").get<uint64_t>() != actual)
                return close(invalid);
            session = actual;
            // LogonUI can be replaced while its predecessor is still
            // reporting a submitted account. Only new work moves over.
            owner.ready.insert_or_assign(actual, this);
        } else {
            if (!pending || value.at("type") != "result" || !value.at("signed_in").is_boolean() ||
                !value.at("message").is_string() || value.at("message").get_ref<const std::string &>().size() > 4096)
                return close(invalid);
            // The read completion can beat the final write callback.
            if (writing) {
                early = value;
                return;
            }
            if (Clock::now() >= pending->deadline)
                return close(timeout);
            owner.complete(std::move(*pending), value.at("signed_in"), value.at("message"));
            pending.reset();
        }
        timer.cancel();
        read();
    }
    bool writing = false;
    std::optional<Json> early;
    void submit(Request request, std::shared_ptr<Line> line) {
        pending = std::move(request);
        arm(std::min(pending->deadline, Clock::now() + owner.settings.io_timeout));
        writing = true;
        std::array<asio::const_buffer, 2> data{asio::buffer(line->bytes), asio::buffer("\n", 1)};
        asio::async_write(pipe, data, [self = shared_from_this(), line = std::move(line)](Error error, size_t) mutable {
            // Keep the storage until even a cancelled write has completed.
            line.reset();
            if (!self->pipe.is_open())
                return;
            if (error)
                return self->close(disconnected);
            self->writing = false;
            self->arm(self->pending->deadline);
            if (self->early)
                self->receive(*std::exchange(self->early, {}));
        });
    }
};

void ConsoleSignIn::State::accept(bool first) {
    using namespace arc::ipc::win;
    SystemOnly security;
    DWORD flags = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (first)
        flags |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    auto handle = own(CreateNamedPipeW(settings.pipe.c_str(), flags,
                      PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES,
                      line_limit, line_limit, 0, &security.attributes), "create console provider pipe");
    listener = std::make_unique<Pipe>(loop, handle.get());
    handle.release();
    asio::windows::overlapped_ptr operation(loop, [this](Error error, size_t) {
        if (stopping)
            return;
        auto connected = std::move(listener);
        try {
            // Keep the pipe name owned throughout the handoff.
            accept(false);
        } catch (const std::exception &error) {
            log::write(log::Level::Error, "Console provider listener unavailable: " + arc::diagnostic(error));
            return;
        }
        if (error || peers.size() >= 16)
            return;
        auto provider = std::make_shared<Provider>(*this, std::move(*connected));
        peers.insert(provider);
        provider->arm(Clock::now() + settings.io_timeout);
        provider->read();
    });
    if (ConnectNamedPipe(listener->native_handle(), operation.get())) {
        operation.release();
        return;
    }
    auto error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED)
        operation.complete({}, 0);
    else if (error == ERROR_NO_DATA)
        // The client connected and left before ConnectNamedPipe.
        operation.complete(Error(error, boost::system::system_category()), 0);
    else if (error == ERROR_IO_PENDING)
        operation.release();
    else
        fail("accept console provider", error);
}
ConsoleSignIn::State::~State() {
    asio::post(loop, [this] {
        stopping = true;
        listener.reset();
        while (!peers.empty()) {
            auto provider = *peers.begin();
            provider->close(disconnected);
        }
        work.reset();
    });
    thread.join();
}
void ConsoleSignIn::State::submit(Request request, std::shared_ptr<Line> line) {
    auto active = settings.active_session();
    auto found = ready.find(active);
    if (active == UINT32_MAX || found == ready.end())
        return complete(std::move(request), false, unavailable);
    if (Clock::now() >= request.deadline)
        return complete(std::move(request), false, timeout);
    found->second->submit(std::move(request), std::move(line));
}

ConsoleSignIn::ConsoleSignIn(Audit &audit)
    : ConsoleSignIn(audit, {LR"(\\.\pipe\DesktopArcConsoleSignIn)", WTSGetActiveConsoleSessionId}) {}
ConsoleSignIn::ConsoleSignIn(Audit &audit, Settings settings)
    : state(std::make_unique<State>(audit, std::move(settings))) {}
ConsoleSignIn::~ConsoleSignIn() = default;
void ConsoleSignIn::request(const Fingerprint &device, const std::string &name,
                            const pb::ConsoleSignIn &credentials, Reply reply) {
    State::Request request{{device.hex(), name, credentials.user_name()}, std::move(reply),
                           Clock::now() + state->settings.result_timeout};
    state->audit.console(request.identity);
    if (state->busy.exchange(true))
        return state->complete(std::move(request), false, "Another console sign-in is under way.", false);
    if (credentials.user_name().empty() || credentials.password().empty() ||
        credentials.user_name().find(char(0)) != std::string::npos ||
        credentials.password().find(char(0)) != std::string::npos)
        return state->complete(std::move(request), false, "Enter a Windows user name and password.");
    auto line = encode(credentials);
    if (line->bytes.size() >= line_limit)
        return state->complete(std::move(request), false, "The sign-in request is too large.");
    asio::post(state->loop, [owner = state.get(), request = std::move(request), line = std::move(line)]() mutable {
        owner->submit(std::move(request), std::move(line));
    });
}
} // namespace arc::host
