// SPDX-License-Identifier: MPL-2.0
#include "server.hpp"
#include "web.hpp"
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <charconv>
#include <csignal>
#include <iostream>

namespace arc::broker {
namespace {
namespace net = boost::asio;
namespace ssl = net::ssl;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using Tcp = net::ip::tcp;
using Error = boost::system::error_code;
using namespace std::chrono_literals;
Timestamp now() {
    return {std::chrono::steady_clock::now(), std::time(nullptr)};
}
Tcp::endpoint endpoint(View input) {
    auto split = input.rfind(':');
    if (split == input.npos)
        throw std::invalid_argument("missing listener port");
    auto host = input.substr(0, split);
    if (host.starts_with('[') && host.ends_with(']'))
        host = host.substr(1, host.size() - 2);
    auto end = input.data() + input.size();
    uint16_t port;
    auto [p, ec] = std::from_chars(input.data() + split + 1, end, port);
    if (ec != std::errc{} || p != end || !port)
        throw std::invalid_argument("invalid listener port");
    return {net::ip::make_address(std::string(host)), port};
}
using Secure = ssl::stream<Tcp::socket>;
struct Peer {
    virtual ~Peer() = default;
    virtual void send(const Json &) = 0;
    virtual void stop() = 0;
};
struct Service {
    const Config &config;
    net::io_context io;
    ssl::context tls{ssl::context::tls_server};
    Store store;
    Hub hub;
    Tcp::acceptor acceptor;
    net::steady_timer sweep_timer{io};
    std::map<uint64_t, std::weak_ptr<Peer>> peers;
    Web web{config};
    unsigned pending_forms = 0;
    net::thread_pool forms{1};
    explicit Service(const Config &cfg)
        : config(cfg), store(cfg.database), hub(cfg.address, store, cfg.relay), acceptor(io) {
        auto address = endpoint(cfg.listen);
        if (!cfg.certificate.empty()) {
            if (SSL_CTX_set_min_proto_version(tls.native_handle(), TLS1_2_VERSION) != 1)
                throw std::runtime_error("broker TLS version");
            tls.use_certificate_chain_file(cfg.certificate);
            tls.use_private_key_file(cfg.key, ssl::context::pem);
            if (SSL_CTX_check_private_key(tls.native_handle()) != 1)
                throw std::runtime_error("broker certificate and key mismatch");
        } else if (!address.address().is_loopback() && cfg.proxies.empty())
            throw std::invalid_argument("HTTP requires loopback or a trusted reverse proxy");
        acceptor.open(address.protocol());
        acceptor.set_option(Tcp::acceptor::reuse_address(true));
        acceptor.bind(address);
        acceptor.listen();
    }
    void flush();
    void accept();
    void sweep();
};
template <class Stream>
class Channel final : public Peer, public std::enable_shared_from_this<Channel<Stream>> {
    using std::enable_shared_from_this<Channel<Stream>>::shared_from_this;
    Service &service;
    ws::stream<Stream, false> stream;
    net::steady_timer deadline;
    beast::flat_buffer data;
    http::request_parser<http::string_body> parser;
    http::response<http::string_body> reply;
    std::deque<std::string> pending;
    size_t queued = 0;
    std::string nonce;
    std::optional<Connection> link;
    bool closed = false, closing = false;
    void arm(std::chrono::seconds duration) {
        deadline.expires_after(duration);
        deadline.async_wait([self = shared_from_this()](Error error) {
            if (!error)
                self->stop();
        });
    }
    void web() {
        auto &request = parser.get();
        if (service.pending_forms >= 32)
            return respond(http::status::service_unavailable, {});
        if (request.body().size() > 16384)
            return respond(http::status::payload_too_large, {});
        Error ec;
        auto remote = beast::get_lowest_layer(stream).remote_endpoint(ec);
        if (ec)
            return stop();
        WebRequest form{std::string(request.method_string()),
                        std::string(request.target()),
                        std::move(request.body()),
                        std::string(request[http::field::cookie]),
                        remote.address().to_string(),
                        {}};
        for (auto &header : request)
            if (beast::iequals(header.name_string(), "X-Forwarded-For"))
                form.forwarded = std::string(header.value());
        ++service.pending_forms;
        net::post(service.forms, [self = shared_from_this(), form = std::move(form)] {
            Page result;
            try {
                result = self->service.web.request(form, now());
            } catch (const std::invalid_argument &) {
                result = {400, "Invalid form", {}, {}};
            } catch (const std::exception &) {
                result = {500, "Could not complete the request", {}, {}};
            }
            net::post(self->service.io, [self, page = std::move(result)] {
                --self->service.pending_forms;
                if (self->closed)
                    return;
                auto &reply = self->reply;
                reply.version(11);
                reply.keep_alive(false);
                reply.result(page.status);
                reply.set(http::field::content_type, "text/html; charset=utf-8");
                reply.set(http::field::cache_control, "no-store");
                reply.set("Content-Security-Policy",
                          "default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'; "
                          "form-action 'self'; base-uri 'none'");
                reply.set("Referrer-Policy", "no-referrer");
                reply.set("X-Content-Type-Options", "nosniff");
                if (!page.location.empty())
                    reply.set(http::field::location, page.location);
                if (!page.cookie.empty())
                    reply.set(http::field::set_cookie, page.cookie);
                reply.body() = std::move(page.html);
                self->write_reply();
            });
        });
    }
    void route() {
        auto &request = parser.get();
        auto origin = request.find(http::field::origin);
        if (origin != request.end() && std::string(origin->value()) != service.config.address.origin)
            return respond(http::status::forbidden, {{"error", "invalid_origin"}});
        if (request.target().substr(0, 4) != "/v1/")
            return web();
        if (request.target() == connect_path && ws::is_upgrade(request)) {
            stream.read_message_max(max_frame);
            stream.text(true);
            stream.set_option(ws::stream_base::timeout{10s, 60s, true});
            stream.async_accept(request, [self = shared_from_this()](Error e) {
                if (e)
                    return self->stop();
                self->arm(10s);
                self->nonce = challenge();
                self->send({{"type", "challenge"}, {"nonce", self->nonce}});
                self->read();
            });
            return;
        }
        if (request.method() != http::verb::post)
            return respond(http::status::not_found, {});
        try {
            auto body = Json::parse(request.body(), [](int depth, Json::parse_event_t, Json &) {
                if (depth > 32)
                    throw std::invalid_argument("JSON nesting");
                return true;
            });
            auto &broker = service.config.address;
            auto time = now().unix_seconds;
            Json result;
            if (request.target() == authorize_path)
                result = service.store.authorize(broker, body, time);
            else if (request.target() == token_path)
                result = service.store.poll(broker, body, time);
            else if (request.target() == enroll_path)
                result = service.store.enroll(broker, body, time);
            else
                return respond(http::status::not_found, {});
            respond(http::status::ok, result);
        } catch (const Rejection &why) {
            respond(http::status::bad_request, {{"error", why.what()}});
        } catch (const Json::exception &) {
            respond(http::status::bad_request, {{"error", "invalid_request"}});
        } catch (const std::invalid_argument &) {
            respond(http::status::bad_request, {{"error", "invalid_request"}});
        } catch (const std::exception &e) {
            std::cerr << "Enrollment failed " << e.what() << '\n';
            respond(http::status::internal_server_error, {});
        }
    }
    void respond(http::status status, const Json &value) {
        reply.version(11);
        reply.result(status);
        reply.keep_alive(false);
        reply.set(http::field::content_type, "application/json");
        reply.set(http::field::cache_control, "no-store");
        reply.body() = value.dump();
        write_reply();
    }
    void write_reply() {
        reply.prepare_payload();
        http::async_write(stream.next_layer(), reply, [self = shared_from_this()](Error ec, size_t) {
            if (ec)
                return self->stop();
            if constexpr (std::is_same_v<Stream, Secure>)
                self->stream.next_layer().async_shutdown([self](Error) { self->stop(); });
            else
                self->stop();
        });
    }
    void read() {
        stream.async_read(data, [self = shared_from_this()](Error ec, size_t) {
            if (ec || self->closed || !self->stream.got_text())
                return self->stop();
            try {
                auto message = wire::parse(wire::Link::ToBroker, beast::buffers_to_string(self->data.data()));
                self->data.consume(self->data.size());
                auto &service = self->service;
                if (!self->link) {
                    self->link = service.hub.authenticate(self->nonce, message, now());
                    self->nonce.clear();
                    if (!self->link) {
                        self->closing = true;
                        self->send({{"type", "unknown_device"}});
                        return;
                    }
                    self->deadline.cancel();
                    service.peers.emplace(self->link->generation, self);
                } else
                    service.hub.handle(*self->link, message, now());
                service.flush();
                if (!self->closed && !self->closing)
                    self->read();
            } catch (const std::exception &) {
                self->stop();
            }
        });
    }
    void write() {
        stream.async_write(net::buffer(pending.front()), [self = shared_from_this()](Error ec, size_t) {
            if (ec || self->closed)
                return self->stop();
            self->queued -= self->pending.front().size();
            self->pending.pop_front();
            if (!self->pending.empty())
                self->write();
            else if (self->closing)
                self->stream.async_close(ws::close_code::normal, [self](Error) { self->stop(); });
        });
    }

    void read_request() {
        http::async_read(stream.next_layer(), data, parser, [self = shared_from_this()](Error ec, size_t) {
            if (ec || self->closed)
                return self->stop();
            self->route();
        });
    }

  public:
    template <class... Args>
    Channel(Service &service, Tcp::socket tcp, Args &...args)
        : service(service), stream(std::move(tcp), args...), deadline(service.io) {}
    void start() {
        arm(10s);
        parser.body_limit(body_limit);
        if constexpr (std::is_same_v<Stream, Secure>) {
            stream.next_layer().async_handshake(ssl::stream_base::server,
                                                [self = shared_from_this()](Error ec) {
                                                    if (ec || self->closed)
                                                        return self->stop();
                                                    self->read_request();
                                                });
        } else
            read_request();
    }
    void send(const Json &message) override {
        if (closed)
            return;
        auto bytes = message.dump();
        if (bytes.size() > max_frame || queued + bytes.size() > 2 * max_frame || pending.size() >= 256)
            return stop();
        queued += bytes.size();
        pending.emplace_back(std::move(bytes));
        if (pending.size() == 1)
            write();
    }
    void stop() override {
        if (closed)
            return;
        closed = true;
        deadline.cancel();
        Error error;
        beast::get_lowest_layer(stream).close(error);
        if (link) {
            service.peers.erase(link->generation);
            service.hub.detach(*link, now());
            net::post(service.io, [&s = service] { s.flush(); });
        }
    }
};
void Service::flush() {
    for (auto &delivery : hub.take()) {
        auto it = peers.find(delivery.target.generation);
        if (it == peers.end())
            continue;
        if (auto peer = it->second.lock()) {
            if (delivery.message)
                peer->send(*delivery.message);
            else
                peer->stop();
        }
    }
}
void Service::accept() {
    acceptor.async_accept([this](Error error, Tcp::socket socket) {
        if (!error) {
            if (!config.certificate.empty())
                std::make_shared<Channel<Secure>>(*this, std::move(socket), tls)->start();
            else {
                auto peer = socket.remote_endpoint(error).address();
                if (!error && (config.proxies.empty() ? peer.is_loopback()
                                                      : std::ranges::find(config.proxies, peer.to_string()) !=
                                                            config.proxies.end()))
                    std::make_shared<Channel<Tcp::socket>>(*this, std::move(socket))->start();
            }
        }
        if (acceptor.is_open())
            accept();
    });
}
void Service::sweep() {
    sweep_timer.expires_after(5s);
    sweep_timer.async_wait([this](Error error) {
        if (error)
            return;
        try {
            auto time = now();
            hub.sweep(time);
            flush();
            store.purge(time.unix_seconds);
        } catch (const std::exception &e) {
            std::cerr << "Broker maintenance failed " << e.what() << '\n';
        }
        sweep();
    });
}
} // namespace
void serve(const Config &config) {
    Service service(config);
    net::signal_set signals(service.io, SIGINT, SIGTERM);
    signals.async_wait([&](Error, int) { service.io.stop(); });
    service.accept();
    service.sweep();
    service.io.run();
}
} // namespace arc::broker
