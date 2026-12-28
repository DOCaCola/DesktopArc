// SPDX-License-Identifier: MPL-2.0
#include "control_secrets.hpp"
#include "direct_service.hpp"
#include "tls_context.hpp"
#include "log.hpp"
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <set>
#include <utility>

namespace arc::host {
namespace asio = boost::asio;
using Tcp = asio::ip::tcp;
using Error = boost::system::error_code;
using namespace std::chrono_literals;
namespace {
Time pipe_deadline() {
    return Clock::now() + 5s;
}
} // namespace

struct DirectService::State {
    struct Client;
    WorkerBridge &bridge;
    std::shared_ptr<arc::ipc::WorkerChannel> channel;
    pb::Hello policy;
    std::weak_ptr<AgentCommands> active_agent;
    std::function<Context()> context;
    Limits limits;
    asio::io_context loop;
    asio::ssl::context tls{asio::ssl::context::tls_server};
    struct Listener {
        Tcp::acceptor socket;
        asio::steady_timer retry;
        explicit Listener(asio::io_context &loop) : socket(loop), retry(loop) {}
        void close() {
            Error ignored;
            socket.close(ignored);
            retry.cancel();
        }
    };
    Listener primary{loop}, ipv6{loop};
    asio::steady_timer motors{loop}, timer{loop};
    asio::steady_timer shutdown_timer{loop};
    bool stopping = false, timer_armed = false;
    void stop() {
        if (!stopping) {
            stopping = true;
            primary.close();
            ipv6.close();
            bridge.shutdown_clients(pipe_deadline());
        }
        if (bridge.shutdown_displays() && !bridge.departing())
            return loop.stop();
        if (timer_armed)
            return;
        timer_armed = true;
        shutdown_timer.expires_after(limits.display_restore);
        shutdown_timer.async_wait([this](Error error) {
            if (!error)
                loop.stop();
        });
    }
    Time scheduled_deadline = Time::max();
    asio::thread_pool reader{1};
    std::set<std::shared_ptr<Client>> clients;
    size_t pending = 0;
    State(WorkerBridge &bridge, const identity::Device &identity, std::string host, Endpoint local,
          pb::Hello policy, std::function<Context()> context, Limits limits)
        : bridge(bridge), policy(std::move(policy)), context(std::move(context)), limits(limits) {
        direct::configure_tls(tls);
        identity.configure_server(tls.native_handle(), {&host, 1});
        // The wildcard host endpoint requires IPv4. A specific address
        // (including preview and loopback) never widens the bind scope.
        bool wildcard = local.protocol() == Tcp::v6() && local.address().is_unspecified();
        primary.socket.open(wildcard ? Tcp::v4() : local.protocol());
        primary.socket.bind(wildcard ? Endpoint(Tcp::v4(), local.port()) : local);
        primary.socket.listen();
        if (wildcard) {
            Error error;
            ipv6.socket.open(Tcp::v6(), error);
            if (!error)
                ipv6.socket.set_option(asio::ip::v6_only(true), error);
            if (!error)
                ipv6.socket.bind(Endpoint(Tcp::v6(), primary.socket.local_endpoint().port()), error);
            if (!error)
                ipv6.socket.listen(asio::socket_base::max_listen_connections, error);
            if (error) {
                ipv6.close();
                log::write(log::Level::Warning, "IPv6 listener unavailable: " + error.message());
            }
        }
    }
    void feedback() {
        auto due = bridge.feedback(Clock::now(), pipe_deadline());
        motors.cancel();
        if (due != Time::max()) {
            motors.expires_at(due);
            motors.async_wait([this](Error error) {
                if (!error)
                    feedback();
            });
        }
    }
    void schedule_deadline() {
        auto due = bridge.deadline();
        // Continuous pointer input pushes the deadline out. Keep the earlier
        // wakeup and check it once instead of replacing a timer per sample.
        if (due >= scheduled_deadline)
            return;
        scheduled_deadline = due;
        timer.expires_at(due);
        timer.async_wait([this](Error error) {
            if (!error) {
                scheduled_deadline = Time::max();
                bridge.expire(context(), pipe_deadline());
                schedule_deadline();
            }
        });
    }
    void accept(Listener &);
    void next() {
        // Queue one receive only. The reader cannot accumulate an unbounded
        // list of requests while the owner is processing another operation.
        asio::post(reader, [this] {
            try {
                // The event loop can stop with an unread control frame in
                // its queue. Carry the wipe through cancellation as well.
                struct Command {
                    std::string bytes;
                    explicit Command(std::string frame) : bytes(std::move(frame)) {}
                    Command(Command &&) = default;
                    ~Command() { ControlSecrets::wipe(bytes); }
                };
                asio::post(loop, [this, command = Command(channel->receive_next(5s))] {
                    auto current = context();
                    if (!stopping)
                        current.policy = &policy;
                    bridge.handle(command.bytes, current, pipe_deadline());
                    if (stopping)
                        stop();
                    schedule_deadline();
                    next();
                });
            } catch (...) {
                asio::post(loop, [error = std::current_exception()] { std::rethrow_exception(error); });
            }
        });
    }
    void shutdown();
};

struct DirectService::State::Client final : DirectEndpoint, std::enable_shared_from_this<Client> {
    State &owner;
    asio::ssl::stream<Tcp::socket> socket;
    asio::steady_timer stage, write_timer;
    std::array<char, arc::ipc::plaintext_limit> incoming;
    std::string outgoing;
    std::optional<WorkerConnection> connection;
    bool closed = false, pending = true;
    uint64_t reading = 0;
    Time accepted = Clock::now();
    std::optional<Time> hello;
    static void tls_message(int writing, int, int type, const void *data, size_t size, SSL *,
                            void *context) noexcept {
        auto &client = *static_cast<Client *>(context);
        if (!writing && type == SSL3_RT_HANDSHAKE && size && !client.hello &&
            *static_cast<const unsigned char *>(data) == SSL3_MT_CLIENT_HELLO)
            client.hello = Clock::now();
    }
    Client(State &service, Tcp::socket tcp)
        : owner(service), socket(std::move(tcp), service.tls), stage(service.loop),
          write_timer(service.loop) {}
    void deadline() {
        stage.expires_after(owner.limits.stage);
        stage.async_wait([self = shared_from_this()](Error error) {
            if (!error)
                self->disconnect();
        });
    }
    void start() {
        deadline();
        SSL_set_msg_callback_arg(socket.native_handle(), this);
        SSL_set_msg_callback(socket.native_handle(), tls_message);
        socket.async_handshake(asio::ssl::stream_base::server, [self = shared_from_this()](Error error) {
            SSL_set_msg_callback(self->socket.native_handle(), nullptr);
            if (self->closed)
                return;
            if (error)
                return self->cancel();
            if (self->hello) {
                using std::chrono::duration_cast;
                using std::chrono::microseconds;
                const auto wait = duration_cast<microseconds>(*self->hello - self->accepted);
                const auto handshake = duration_cast<microseconds>(Clock::now() - *self->hello);
                log::write(log::Level::Info, "direct TLS completed accept_to_client_hello_us=" +
                               std::to_string(wait.count()) + " client_hello_to_tls_us=" +
                               std::to_string(handshake.count()));
            }
            auto peer = self->socket.next_layer().remote_endpoint(error);
            if (error)
                return self->cancel();
            self->deadline();
            auto address = peer.address().to_string();
            self->origin = (peer.address().is_v6() ? "[" + address + "]" : address) +
                           ":" + std::to_string(peer.port());
            self->connection = self->owner.bridge.attach(self, self->owner.policy, peer.address().to_string(),
                                                         pipe_deadline());
        });
    }
    void upgraded() override { deadline(); }
    void identified() override { deadline(); }
    void negotiating() override { deadline(); }
    void confirmed() override { stage.cancel(); }
    uint64_t ending() override {
        stage.expires_after(2s);
        stage.async_wait([self = shared_from_this()](Error error) {
            if (!error)
                self->disconnect();
        });
        // Leave TLS available for the final write. The owner thread
        // completes the read with the reason and discards any late bytes.
        return std::exchange(reading, 0);
    }
    void verified() override {
        stage.cancel();
        pending = false;
        --owner.pending;
    }
    void cancel() noexcept override {
        if (closed)
            return;
        closed = true;
        Error ignored;
        socket.next_layer().close(ignored);
        stage.cancel();
        write_timer.cancel();
        if (pending)
            --owner.pending;
        owner.clients.erase(shared_from_this());
    }
    void disconnect() {
        if (closed)
            return;
        if (connection) {
            owner.bridge.disconnected(*connection, pipe_deadline());
            owner.schedule_deadline();
            if (owner.stopping)
                owner.stop();
        } else
            cancel();
    }
    void read(ipc::Header header) override {
        if (reading)
            throw std::invalid_argument("overlapping direct read");
        reading = header.request();
        socket.async_read_some(
            asio::buffer(incoming),
            [self = shared_from_this(), header = std::move(header)](Error error, size_t bytes) {
                if (self->closed || !self->reading)
                    return;
                self->reading = 0;
                if (error || !bytes)
                    return self->disconnect();
                ipc::Reply reply;
                *reply.mutable_header() = header;
                reply.set_direct_data(self->incoming.data(), bytes);
                self->owner.bridge.complete(*self->connection, std::move(reply), pipe_deadline());
            });
    }
    void write(ipc::Header header, std::string data) override {
        if (!outgoing.empty())
            throw std::invalid_argument("overlapping direct write");
        outgoing = std::move(data);
        write_timer.expires_after(10s);
        write_timer.async_wait([self = shared_from_this()](Error error) {
            if (!error)
                self->disconnect();
        });
        asio::async_write(socket, asio::buffer(outgoing),
                          [self = shared_from_this(), header = std::move(header)](Error error, size_t) {
                              if (self->closed)
                                  return;
                              if (error)
                                  return self->disconnect();
                              self->write_timer.cancel();
                              self->outgoing.clear();
                              ipc::Reply reply;
                              *reply.mutable_header() = header;
                              reply.set_accepted(true);
                              self->owner.bridge.complete(*self->connection, std::move(reply),
                                                          pipe_deadline());
                          });
    }
};
void DirectService::State::accept(Listener &listener) {
    if (stopping)
        return;
    listener.socket.async_accept([this, &listener](Error error, Tcp::socket tcp) {
        if (stopping)
            return;
        if (error) {
            if (error == asio::error::operation_aborted)
                return;
            listener.retry.expires_after(100ms);
            listener.retry.async_wait([this, &listener](Error ec) {
                if (!ec)
                    accept(listener);
            });
            return;
        }
        if (pending < limits.pending && clients.size() < limits.connections) {
            tcp.set_option(Tcp::no_delay(true), error);
            if (!error) {
                auto client = std::make_shared<Client>(*this, std::move(tcp));
                clients.insert(client);
                ++pending;
                client->start();
            }
        }
        accept(listener);
    });
}
void DirectService::State::shutdown() {
    loop.stop();
    bridge.stop();
    while (!clients.empty()) {
        auto client = *clients.begin();
        client->cancel();
    }
    primary.close();
    ipv6.close();
    channel->interrupt();
    reader.join();
    channel.reset();
}
DirectService::DirectService(WorkerBridge &bridge, const identity::Device &identity, std::string host,
                             Endpoint local, pb::Hello policy, std::function<Context()> context,
                             Limits limits)
    : state(std::make_shared<State>(bridge, identity, std::move(host), local, std::move(policy),
                                    std::move(context), limits)) {
}
DirectService::~DirectService() = default;
DirectService::Endpoint DirectService::endpoint() const {
    return state->primary.socket.local_endpoint();
}
void DirectService::run(std::shared_ptr<arc::ipc::WorkerChannel> worker) {
    auto &s = *state;
    s.channel = std::move(worker);
    s.bridge.start(s.channel);
    try {
        s.bridge.on_media([weak = std::weak_ptr<State>(state)](WorkerConnection link, uint64_t request) {
            if (auto owner = weak.lock())
                asio::post(owner->loop, [service = owner.get(), link, request] {
                    service->bridge.media_ready(link, request, pipe_deadline());
                });
        });
        s.bridge.on_motors([owner = &s] { asio::post(owner->loop, [owner] { owner->feedback(); }); });
        s.accept(s.primary);
        if (s.ipv6.socket.is_open())
            s.accept(s.ipv6);
        s.next();
        s.loop.run();
    } catch (...) {
        s.shutdown();
        throw;
    }
    s.shutdown();
}
void DirectService::set_broker(std::shared_ptr<BrokerState> broker, BrokerStart start) {
    asio::post(state->loop, [owner = state.get(), broker = std::move(broker), start]() mutable {
        if (!owner->stopping) {
            owner->bridge.set_broker(std::move(broker), owner->policy.device_name(), start, pipe_deadline());
            owner->schedule_deadline();
        }
    });
}
std::function<void(pb::ConsoleSignInResult)> DirectService::console_reply(ConnectionId id) {
    return [weak = std::weak_ptr<State>(state), peer = state->bridge.current(id)](pb::ConsoleSignInResult result) {
        if (auto service = weak.lock())
            asio::post(service->loop, [owner = service.get(), peer, result = std::move(result)] {
                owner->bridge.console_result(peer, result, pipe_deadline());
            });
    };
}
void DirectService::answer(ApprovalId id, std::variant<Allow, Deny> decision) {
    auto owner = state.get();
    asio::post(owner->loop, [owner, id, decision = std::move(decision)]() mutable {
        owner->bridge.answer(id, std::move(decision), owner->context(), pipe_deadline());
        owner->schedule_deadline();
    });
}
ConsoleEvents DirectService::attach_console(std::shared_ptr<AgentCommands> commands,
                                            std::optional<pb::AgentReady> ready) {
    asio::post(state->loop, [owner = state.get(), commands, ready = std::move(ready)] {
        if (ready) {
            owner->active_agent = commands;
            *owner->policy.mutable_codecs() = ready->encoders();
        }
        owner->bridge.attach_console(commands, pipe_deadline(), ready ? &*ready : nullptr);
        owner->schedule_deadline();
    });
    return ConsoleEvents([weak = std::weak_ptr<State>(state), commands](std::optional<AudioReport> report) {
        if (auto service = weak.lock())
            asio::post(service->loop, [owner = service.get(), commands, report = std::move(report)]() mutable {
                if (!report && commands == owner->active_agent.lock()) {
                    owner->active_agent.reset();
                    owner->policy.clear_codecs();
                }
                owner->bridge.audio_endpoints(*commands, std::move(report), pipe_deadline());
                if (owner->stopping)
                    owner->stop();
            });
    });
}
void DirectService::user_event(std::shared_ptr<UserCommands> source, ipc::UserPacket packet) {
    auto owner = state.get();
    asio::post(owner->loop, [owner, source = std::move(source), packet = std::move(packet)]() mutable {
        owner->bridge.user_event(std::move(source), std::move(packet), owner->context(), pipe_deadline());
        owner->schedule_deadline();
    });
}
void DirectService::stream_event(std::shared_ptr<AgentCommands> source, pb::AgentEvent event) {
    auto owner = state.get();
    asio::post(owner->loop, [owner, source = std::move(source), event = std::move(event)] {
        if (event.has_ready() && source == owner->active_agent.lock())
            *owner->policy.mutable_codecs() = event.ready().encoders();
        owner->bridge.stream_event(*source, event, pipe_deadline());
        owner->schedule_deadline();
        if (owner->stopping)
            owner->stop();
    });
}
void DirectService::stop() {
    asio::post(state->loop, [owner = state.get()] { owner->stop(); });
}
} // namespace arc::host
