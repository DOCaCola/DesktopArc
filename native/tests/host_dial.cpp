// SPDX-License-Identifier: MPL-2.0
#include "windows_lookup.hpp"
#include "turn.hpp"
#include "installation.hpp"
#include "admin.hpp"
#include "log.hpp"
#include "enrollment.hpp"
#include "rtc_loop.hpp"
#include "direct_service.hpp"
#include "host_link.hpp"
#include "broker_failure.hpp"
#include "temp.hpp"
#include "agent_fixture.hpp"
#include "windows_policy.hpp"
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <future>
#include <iostream>
#include <source_location>
#include <sstream>
#include <thread>

namespace {
namespace net = boost::asio;
namespace ssl = net::ssl;
namespace beast = boost::beast;
using Tcp = net::ip::tcp;
using namespace std::chrono_literals;
using namespace arc::broker;
using Clock = std::chrono::steady_clock;
HCERTCHAINENGINE engine = nullptr;
void check(bool valid, std::source_location at = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("host dial test at line " + std::to_string(at.line()));
}
struct Listener {
    net::io_context io;
    Tcp::acceptor server{io, {net::ip::address_v4::loopback(), 0}};
    std::string url = "http://127.0.0.1:" + std::to_string(server.local_endpoint().port());
    Tcp::socket accept() {
        io.restart();
        Tcp::socket socket(io);
        std::optional<boost::system::error_code> status;
        server.async_accept(socket, [&](auto error) { status = error; });
        io.run_for(9s);
        check(status && !*status);
        const DWORD timeout = 6000;
        for (auto option : {SO_SNDTIMEO, SO_RCVTIMEO})
            check(!setsockopt(socket.native_handle(), SOL_SOCKET, option,
                              reinterpret_cast<const char *>(&timeout), sizeof timeout));
        return socket;
    }
};
std::string header(Tcp::socket &socket) {
    beast::flat_buffer data;
    beast::http::request<beast::http::empty_body> request;
    beast::http::read(socket, data, request);
    return std::string(request.method_string()) + " " + std::string(request.target());
}
void write(Tcp::socket &socket, const std::string &message) {
    net::write(socket, net::buffer(message));
}
void selection() {
    auto address = Address::parse("https://media.example.test");
    unsigned auto_calls = 0, defaults = 0;
    auto machine = [&] {
        ++defaults;
        return proxy_url("http=other.test:80;https=machine.test:3128");
    };
    auto direct = [&](const Address &, std::stop_token) -> Proxy {
        ++auto_calls;
        return {};
    };
    auto missing = [](const Address &, std::stop_token) -> Proxy {
        throw std::system_error(ERROR_NOT_FOUND, std::system_category());
    };
    auto explicit_url = "http://explicit.test:8080";
    check(select_proxy(address, explicit_url, {}, direct, machine) == explicit_url && !auto_calls && !defaults);
    check(!select_proxy(address, {}, {}, direct, machine) && auto_calls == 1 && !defaults);
    check(select_proxy(address, {}, {}, missing, machine) == "http://machine.test:3128" && defaults == 1);
    // Read the machine configuration without using it for a connection.
    (void)machine_proxy();
    for (bool usable : {false, true}) {
        Listener pac;
        auto script = pac.url + "/fixture.pac";
        auto request = std::async(std::launch::async, [&] {
            return select_proxy(address, {}, {}, [&](const Address &target, std::stop_token stop) {
                return win::automatic(target, stop, std::wstring(script.begin(), script.end()).c_str());
            }, machine);
        });
        auto socket = pac.accept();
        check(header(socket) == "GET /fixture.pac");
        std::string body = R"(function FindProxyForURL(url,host){return "SOCKS 127.0.0.1:1080)" + std::string(usable ? "; PROXY 127.0.0.1:8123; DIRECT" : "") + R"(";})";
        write(socket, "HTTP/1.1 200 OK\r\nContent-Type: application/x-ns-proxy-autoconfig\r\nConnection: close\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\n\r\n" + body);
        if (usable) {
            check(request.get() == "http://127.0.0.1:8123" && defaults == 1);
        } else {
            try {
                request.get();
                check(false);
            } catch (const std::invalid_argument &) {
                check(failure_kind(std::current_exception(), true) == desktoparc::worker::v1::BrokerEvent::PROXY);
            }
        }
    }
}

// A deterministic outstanding Winsock operation. Never send a DNS query
// outside the fixture to induce a timeout.
std::promise<void> resolving;
LPOVERLAPPED deferred;
LPLOOKUPSERVICE_COMPLETION_ROUTINE complete;
bool cancelled = false;
int WSAAPI pending(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW *, PADDRINFOEXW *, timeval *,
                   LPOVERLAPPED operation, LPLOOKUPSERVICE_COMPLETION_ROUTINE callback, LPHANDLE query) {
    deferred = operation;
    complete = callback;
    *query = operation;
    resolving.set_value();
    return WSA_IO_PENDING;
}
int WSAAPI cancel(LPHANDLE query) {
    cancelled = *query == deferred;
    return 0;
}
void withdrawn(std::stop_source &source, std::future<void> &task, const char *phase, std::ostream &out) {
    check(task.wait_for(0s) == std::future_status::timeout);
    auto start = Clock::now();
    source.request_stop();
    check(task.wait_for(1500ms) == std::future_status::ready);
    try {
        task.get();
        throw std::runtime_error("withdrawn dial succeeded");
    } catch (const boost::system::system_error &error) {
        check(error.code() == net::error::operation_aborted);
    } catch (const std::system_error &error) {
        check(error.code().value() == ERROR_OPERATION_ABORTED || error.code() == std::errc::operation_canceled);
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    out << phase << " cancelled in " << ms.count() << " ms\n";
}
void cancellation(std::ostream &out) {
    {
        std::stop_source source;
        auto task = std::async(std::launch::async, [&] {
            win::resolve("fixture.test", 443, source.get_token(), {pending, cancel});
        });
        check(resolving.get_future().wait_for(2s) == std::future_status::ready);
        withdrawn(source, task, "DNS", out);
        check(cancelled);
        complete(ERROR_OPERATION_ABORTED, 0, deferred);
    }
    auto target = Address::parse("https://media.example.test");
    for (std::string_view phase : {"PAC", "CONNECT", "TLS"}) {
        bool script = phase == "PAC";
        Listener stall;
        auto url = stall.url + "/stall.pac";
        std::stop_source source;
        auto task = std::async(std::launch::async, [&] {
            auto stop = source.get_token();
            if (script) {
                select_proxy(target, {}, stop, [&](const Address &address, std::stop_token token) {
                    return win::automatic(address, token, std::wstring(url.begin(), url.end()).c_str());
                }, []() -> Proxy { throw std::logic_error("machine lookup after withdrawal"); });
            } else {
                HostDial dial(target, stall.url, stop);
                dial.open({});
            }
        });
        auto socket = stall.accept();
        check(header(socket) == (script ? "GET /stall.pac" : "CONNECT media.example.test:443"));
        if (phase == "TLS") {
            write(socket, "HTTP/1.1 200 OK\r\n\r\n");
            std::array<char, 5> hello;
            net::read(socket, net::buffer(hello));
            check(hello.front() == 22);
        }
        withdrawn(source, task, phase.data(), out);
    }
}

struct Server {
    ssl::context context{ssl::context::tls_server};
    Server() {
        const std::string name = "media.example.test";
        arc::identity::Device::generate().configure_server(context.native_handle(), {&name, 1});
    }
    X509 *leaf() { return SSL_CTX_get0_certificate(context.native_handle()); }
    std::string pin() {
        arc::identity::Fingerprint digest;
        unsigned length;
        check(X509_digest(leaf(), EVP_sha256(), digest.bytes.data(), &length) && length == digest.bytes.size());
        return digest.hex();
    }
};
struct Roots {
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
    explicit Roots(Server &server) {
        auto length = i2d_X509(server.leaf(), nullptr);
        check(store && length > 0);
        std::vector<unsigned char> bytes(length);
        auto cursor = bytes.data();
        check(i2d_X509(server.leaf(), &cursor) == length);
        check(CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, bytes.data(), length, CERT_STORE_ADD_NEW, nullptr));
        CERT_CHAIN_ENGINE_CONFIG config{};
        config.cbSize = sizeof config;
        config.hExclusiveRoot = store;
        config.dwFlags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL;
        check(CertCreateCertificateChainEngine(&config, &engine));
    }
    ~Roots() {
        CertFreeCertificateChainEngine(engine);
        engine = nullptr;
        CertCloseStore(store, 0);
    }
};
using WebSocket = beast::websocket::stream<ssl::stream<Tcp::socket>, false>;
void serve(Tcp::socket socket, Server &server, const std::string &name, bool turn, bool accept,
           const std::function<void(WebSocket &, const Json &)> &exchange = {}) {
    check(header(socket) == "CONNECT " + name + (turn ? ":5349" : ":443"));
    write(socket, "HTTP/1.1 200 OK\r\n\r\n");
    ssl::stream<Tcp::socket> stream(std::move(socket), server.context);
    boost::system::error_code error;
    stream.handshake(ssl::stream_base::server, error);
    if (!accept) {
        check(bool(error));
        return;
    }
    if (error)
        throw boost::system::system_error(error);
    if (turn) {
        std::array<char, 8> packet;
        net::read(stream, net::buffer(packet));
        net::write(stream, net::buffer(packet));
        return;
    }
    beast::websocket::stream<ssl::stream<Tcp::socket>, false> ws(std::move(stream));
    ws.accept();
    ws.text(true);
    auto nonce = challenge();
    ws.write(net::buffer(Json{{"type", "challenge"}, {"nonce", nonce}}.dump()));
    beast::flat_buffer data;
    ws.read(data);
    auto response = arc::wire::parse(arc::wire::Link::ToBroker, beast::buffers_to_string(data.data()));
    auto key = arc::identity::PublicKey::parse(response.at("key").get<std::string>());
    check(key.verify(arc::identity::Proof::broker("https://" + name, decode_nonce(nonce)),
                     response.at("signature").get<std::string>()));
    Json welcome{{"type", "welcome"}, {"device_id", "fixture"},
                 {"account", {{"email", "fixture@example.test"}, {"display_name", "Fixture"}}},
                 {"relays", relays_for({}, "fixture", 100)}};
    if (exchange)
        exchange(ws, welcome);
    else
        ws.write(net::buffer(welcome.dump()));
}
bool relay(const std::string &name, const std::string &proxy) {
    arc::RelayEndpoint endpoint{name, 5349, "test", "fixture", rtc::IceServer::RelayType::TurnTls,
                                arc::http_proxy(proxy), {}};
    auto stats = std::make_shared<arc::StreamStats>();
    auto stream = endpoint.configure(stats).openStream();
    const std::string packet("\x40\x01\x00\x03" "abc", 7);
    check(stream->enqueue(packet.data(), packet.size()) == 7);
    auto until = Clock::now() + 5s;
    while (Clock::now() < until) {
        char bytes[128];
        auto size = stream->receive(bytes, sizeof bytes);
        if (size < 0) {
            check(stats->certificate_error && !stats->written);
            return false;
        }
        if (size)
            return std::string_view(bytes, size) == packet;
        std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("TURN echo timed out");
}
void certificates() {
    Server trusted, other;
    Roots roots(trusted);
    for (bool turn : {false, true}) {
        for (auto mode : {"trusted", "wrong-name", "wrong-issuer", "pin", "wrong-pin"}) {
            std::string_view test = mode;
            if (turn && test.ends_with("pin"))
                continue;
            bool accept = test == "trusted" || test == "pin";
            auto &server = test == "wrong-issuer" || test == "pin" ? other : trusted;
            std::string name = test == "wrong-name" ? "wrong.example.test" : "media.example.test";
            Listener proxy;
            auto serving = std::async(std::launch::async, [&] {
                serve(proxy.accept(), server, name, turn, accept);
            });
            if (turn) {
                check(relay(name, proxy.url) == accept);
            } else {
                auto url = "https://" + name;
                if (test.ends_with("pin"))
                    url += "#sha256=" + other.pin();
                auto address = Address::parse(url);
                HostDial dial(address, proxy.url, {});
                check(dial.selected_proxy() == proxy.url);
                Profile profile{arc::identity::Device::generate(), arc::wire::DeviceRole::Host, "Fixture", "windows"};
                bool authenticated = false;
                try {
                    auto link = dial.open([&](const Address &target, View nonce) {
                        authenticated = true;
                        return profile.authenticate(target, nonce);
                    });
                    check(accept && link->registration().at("device_id") == "fixture");
                } catch (const boost::system::system_error &) {
                    if (accept)
                        throw;
                }
                check(authenticated == accept);
            }
            serving.get();
        }
    }
}
namespace admin = arc::host::admin;
using arc::host::HostConfig;
using arc::test::LocalLink;

// Exercise the same framed enrollment worker in-process on an ordinary
// account. The service test runs the real restricted executable instead.
struct EnrollmentLoop {
    LocalLink::Queue commands, replies;
    LocalLink service{LocalLink::Side::Service, replies, commands};
    LocalLink worker{LocalLink::Side::Transport, commands, replies};
    std::jthread run{[this] {
        try {
            auto setup = arc::unframe<desktoparc::worker::v1::NetworkSettings>(worker.receive(Clock::now() + 5s));
            serve_enrollment(worker, setup.enrollment());
        } catch (const LocalLink::Closed &) {}
    }};
    ~EnrollmentLoop() { service.interrupt(); }
};
std::shared_ptr<arc::ipc::WorkerChannel> local_worker() {
    auto link = std::make_shared<EnrollmentLoop>();
    return {link, &link->service};
}

struct Registration {
    arc::test::Temp temp;
    Listener proxy;
    Server server;
    arc::identity::Device identity = arc::identity::Device::generate();
    const std::string origin = "https://media.example.test";
    std::string url = origin + "#sha256=" + server.pin();
    const std::filesystem::path file = temp.root / "host.toml";
    std::atomic_int changes{0};
    const std::wstring name = std::wstring(admin::pipe_name) + L"-test-" + std::to_wstring(GetCurrentProcessId());
    arc::host::BrokerState status{""};
    admin::Account account;
    std::optional<admin::Server> pipe;
    explicit Registration(admin::Launch launch, bool system)
        : account(temp.root, identity, "Host fixture", launch, [this](const HostConfig &current) {
              check(current == HostConfig::load(temp.root));
              ++changes;
              status.publish(current.broker_url.empty()
                  ? arc::host::BrokerStatus{arc::host::BrokerStatus::Stopped, Clock::time_point::max(), "Not enrolled."}
                  : arc::host::BrokerStatus{arc::host::BrokerStatus::Connecting});
          }, [this] { return status.status(); }) {
        std::ofstream(file) << "proxy_url = '" << proxy.url << "'\n# unmanaged\nfuture_option = 0xff\n";
        if (system)
            pipe.emplace(account, name);
    }
    Json call(std::string type, const admin::Reply &show = {}, bool token = false) {
        Json command{{"type", type}};
        if (type == "enroll") {
            command["broker"] = url;
            if (token)
                command["token"] = "fixture-token";
        }
        if (!pipe)
            return account.handle(command, {}, show);
        check(WaitNamedPipeW(name.c_str(), 2000) != FALSE);
        return admin::request(name, GetCurrentProcessId(), command, show);
    }
    void respond(View path, const Json &reply, bool oversized = false) {
        auto socket = proxy.accept();
        check(header(socket) == "CONNECT media.example.test:443");
        write(socket, "HTTP/1.1 200 OK\r\n\r\n");
        ssl::stream<Tcp::socket> stream(std::move(socket), server.context);
        stream.handshake(ssl::stream_base::server);
        beast::flat_buffer data;
        beast::http::request<beast::http::string_body> post;
        beast::http::read(stream, data, post);
        check(post.method() == beast::http::verb::post && post.target() == path);
        auto body = Json::parse(post.body());
        if (path != token_path)
            check(body.at("key") == identity.public_key().encode() && body.at("role") == "host" &&
                  body.at("platform") == "windows" && body.at("name") == "Host fixture");
        if (path != authorize_path) {
            std::string proof = path == token_path ? "fixture-device" : "fixture-token";
            check(body.at(path == token_path ? "device_code" : "token") == proof);
            check(identity.public_key().verify(arc::identity::Proof::enrollment(origin, proof),
                                               body.at("signature").get<std::string>()));
        }
        if (reply.is_null()) {
            // Complete CONNECT, TLS and request upload, then withhold the
            // response until the service terminates the dedicated job.
            const DWORD timeout = 36000;
            check(!setsockopt(stream.next_layer().native_handle(), SOL_SOCKET, SO_RCVTIMEO,
                              reinterpret_cast<const char *>(&timeout), sizeof timeout));
            std::array<char, 1> byte;
            boost::system::error_code error;
            stream.next_layer().read_some(net::buffer(byte), error);
            check(error == net::error::eof || error == net::error::connection_reset);
            return;
        }
        auto bytes = reply.dump();
        if (path == enroll_path)
            bytes.resize(body_limit + (oversized ? 1 : 0), ' ');
        std::string status = reply.contains("error") ? "400 Bad Request" : "200 OK";
        auto response = "HTTP/1.1 " + status + "\r\nContent-Length: " +
                        std::to_string(bytes.size()) +
                        "\r\nConnection: close\r\n\r\n" + bytes;
        boost::system::error_code error;
        net::write(stream, net::buffer(response), error);
        if (!oversized)
            check(!error);
    }
    Json grant{{"device_id", "fixture-id"}, {"account", {{"display_name", "Local"}, {"email", "a@example.test"}}}};
    Json code{{"device_code", "fixture-device"}, {"user_code", "ABCD"}, {"expires_in", 40}, {"interval", 0},
              {"verification_uri", origin + "/device"}, {"verification_uri_complete", origin + "/device?code=ABCD"}};
};

void registrations(Registration &r) {
    check(r.call("status").at("broker") == "");
    auto initial = arc::test::read(r.file);
    auto failed = [&](std::string_view expected) {
        auto result = r.call("enroll", {}, true);
        check(result.at("type") == "failed" && result.at("message").get<std::string>().find(expected) != View::npos &&
              result.dump().find("private-error") == View::npos && !r.changes && arc::test::read(r.file) == initial);
    };
    auto target = r.url;
    r.url = "http://invalid.test";
    failed("Invalid broker address");
    r.url = target;
    {
        Listener offline;
        offline.server.close();
        std::ofstream(r.file) << "proxy_url = '" << offline.url << "'\n";
        auto result = r.call("enroll", {}, true);
        check(result.at("type") == "failed" && result.at("message").get<std::string>().find("connect") != View::npos);
        std::ofstream(r.file, std::ios::binary) << initial;
    }
    auto proxy = std::async(std::launch::async, [&] {
        auto socket = r.proxy.accept();
        check(header(socket) == "CONNECT media.example.test:443");
        write(socket, "HTTP/1.1 407 private-error\r\nContent-Length: 0\r\n\r\n");
    });
    failed("proxy refused");
    proxy.get();
    r.url = r.origin + "#sha256=" + std::string(64, '0');
    auto cert = std::async(std::launch::async, [&] {
        serve(r.proxy.accept(), r.server, "media.example.test", false, false);
    });
    failed("certificate");
    cert.get();
    r.url = target;
    auto reject = std::async(std::launch::async, [&] { r.respond(enroll_path, {{"error", "private-error"}}); });
    failed("HTTP 400");
    reject.get();
    for (bool oversized : {true, false}) {
        auto serve = std::async(std::launch::async, [&] { r.respond(enroll_path, r.grant, oversized); });
        auto reply = r.call("enroll", {}, true);
        serve.get();
        if (oversized)
            check(reply.at("type") == "failed" && !r.changes && arc::test::read(r.file) == initial);
        else
            check(reply.at("type") == "enrolled" && r.changes == 1 && r.call("status").at("broker") == r.url);
    }
    check(r.call("leave").at("type") == "left" && r.changes == 2);
    auto serving = std::async(std::launch::async, [&] {
        r.respond(authorize_path, r.code);
        auto start = Clock::now();
        r.respond(token_path, {{"error", "authorization_pending"}});
        check(Clock::now() - start >= 950ms);
        start = Clock::now();
        r.respond(token_path, {{"error", "slow_down"}});
        check(Clock::now() - start >= 950ms);
        start = Clock::now();
        r.respond(token_path, r.grant);
        check(Clock::now() - start >= 5950ms);
    });
    bool shown = false;
    auto reply = r.call("enroll", [&](const Json &code) {
        shown = true;
        check(code.at("user_code") == "ABCD" && !code.contains("device_code") &&
              r.call("status").at("pending") && r.call("status").at("broker") == "");
        std::ofstream(r.file, std::ios::app) << "advertise = false # during approval\n";
    });
    serving.get();
    check(shown && reply.at("type") == "enrolled" && r.changes == 3);
    auto saved = arc::test::read(r.file);
    check(saved.find(initial) != saved.npos && saved.find("advertise = false # during approval") != saved.npos &&
          saved.find("fixture-device") == saved.npos && saved.find("fixture-token") == saved.npos);
    using arc::host::BrokerStatus;
    check(r.call("status").at("state") == "connecting");
    r.status.publish({BrokerStatus::Waiting, Clock::now() + 30s});
    auto waiting = r.call("status");
    check(waiting.at("state") == "waiting" && waiting.at("retry_in") > 0 && waiting.at("retry_in") <= 30);
    r.status.publish({BrokerStatus::Stopped, Clock::time_point::max(), "Unknown device."});
    auto stopped = r.call("status");
    check(stopped.at("state") == "stopped" && stopped.at("reason") == "Unknown device.");
    r.status.publish({BrokerStatus::Connected});
    auto status = r.call("status");
    check(status.at("state") == "connected");
    check(status.at("email") == "a@example.test" && status.at("device_id") == "fixture-id" &&
          !status.at("pending") && status.at("broker") == r.url);
    r.code["interval"] = 25;
    auto code = std::async(std::launch::async, [&] { r.respond(authorize_path, r.code); });
    auto cancelled = r.call("enroll", [&](const Json &) { check(r.call("leave").at("type") == "left"); });
    code.get();
    check(cancelled.at("type") == "failed" && r.changes == 4 && r.call("status").at("broker") == "");
    if (r.pipe) {
        auto serve = std::async(std::launch::async, [&] { r.respond(authorize_path, r.code); });
        struct Drop {};
        try {
            r.call("enroll", [](const Json &) { throw Drop{}; });
            check(false);
        } catch (const Drop &) {}
        serve.get();
        auto end = Clock::now() + 2s;
        while (r.call("status").at("pending")) {
            check(Clock::now() < end);
            std::this_thread::sleep_for(10ms);
        }
        check(r.changes == 4);

        auto stall = std::async(std::launch::async, [&] { r.respond(enroll_path, nullptr); });
        auto start = Clock::now();
        auto timeout = r.call("enroll", {}, true);
        stall.get();
        auto elapsed = Clock::now() - start;
        check(timeout.at("message") == "Broker request timed out." && elapsed >= 29900ms && elapsed < 35s && r.changes == 4);
        std::cout << "Stalled HTTPS request terminated in "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms" << std::endl;
    }
}

void persistent(std::shared_ptr<arc::ipc::WorkerChannel> channel) {
    using namespace arc::host;
    struct Events final : ServiceEvents {
        ServiceResponse dispatch(ConnectionId, pb::ControlMessage) override { return {}; }
        void action(ConnectionId, Action) override {}
        void input(ConnectionId, std::span<const arc::Input>) override {}
        void release(ConnectionId) noexcept override {}
    } events;
    Listener proxy;
    Server server;
    const std::string name = "media.example.test";
    auto key = arc::identity::Device::generate();
    Access store({});
    WorkerBridge bridge(key, store, events);
    pb::Hello hello;
    hello.set_device_name("Fixture");
    DirectService service(bridge, key, "localhost", {net::ip::address_v4::loopback(), 0}, hello,
                          [] { return Context{Clock::now(), 124}; }, {});
    auto settings = [&] {
        return std::make_shared<BrokerState>("https://" + name + "#sha256=" + server.pin(),
                                              proxy.url, "old-id", false, ipc::BrokerOpen::DIRECT_ONLY);
    };
    auto state = settings();
    auto expect = [&](BrokerStatus::Phase phase) {
        auto until = Clock::now() + 2s;
        while (state->status().phase != phase) {
            check(Clock::now() < until);
            std::this_thread::sleep_for(5ms);
        }
    };
    service.set_broker(state, BrokerStart::Startup);
    auto loop = std::async(std::launch::async, [&] { service.run(channel); });
    try {
        serve(proxy.accept(), server, name, false, true, [&](WebSocket &ws, const Json &welcome) {
            auto receive = [&] {
                beast::flat_buffer data;
                ws.read(data);
                return arc::wire::parse(arc::wire::Link::ToBroker, beast::buffers_to_string(data.data()));
            };
            ws.write(net::buffer(welcome.dump()));
            ws.write(net::buffer(Json{{"type", "future_extension"}}.dump()));
            auto resume = receive();
            check(resume.at("type") == "resume" && resume.at("session_ids").empty());
            auto presence = receive();
            check(presence.at("type") == "presence" && presence.at("users").empty() &&
                  presence.at("user_count") == 0);
            expect(BrokerStatus::Connected);
            Json request{{"type", "incoming"}, {"session_id", "sid"}, {"mode", "relay_only"},
                         {"client", {{"key", "fixture"}, {"device_id", "client"}, {"name", "Local"},
                                     {"account_name", "Local"}}}, {"relays", relays_for({}, "fixture", 100)}};
            ws.write(net::buffer(request.dump()));
            auto bye = receive();
            check(bye.at("type") == "signal" && bye.at("session_id") == "sid" &&
                  bye.at("signal").at("type") == "bye" && bye.at("signal").at("reason") == "error" &&
                  bye.at("signal").at("message").get<std::string>().find("incompatible") != View::npos);
        });
        expect(BrokerStatus::Waiting);
        check(!state->status().reason.empty());
        auto retry = state->status().retry;
        serve(proxy.accept(), server, name, false, true, [&](WebSocket &ws, const Json &) {
            check(Clock::now() >= retry);
            ws.write(net::buffer(Json{{"type", "unknown_device"}}.dump()));
            expect(BrokerStatus::Stopped);
            check(!state->status().reason.empty());
        });
        service.set_broker(state = settings());
        auto stalled = proxy.accept();
        check(header(stalled) == "CONNECT media.example.test:443");
        service.stop();
        check(loop.wait_for(2s) == std::future_status::ready);
        boost::system::error_code error;
        std::array<char, 1> byte;
        stalled.read_some(net::buffer(byte), error);
        check(error == net::error::eof || error == net::error::connection_reset);
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    loop.get();
    std::cout << "Broker welcome, resume, presence, incompatible modes, retry, unknown device and stop passed\n";
}

// Read the masked WebSocket ping frames directly from TLS. Beast would
// automatically send pong replies and keep the link alive.
void silence() {
    Listener proxy;
    Server server;
    const std::string name = "media.example.test";
    auto address = Address::parse("https://" + name + "#sha256=" + server.pin());
    auto client = std::async(std::launch::async, [&] {
        Profile profile{arc::identity::Device::generate(), arc::wire::DeviceRole::Host, "Fixture", "windows"};
        HostDial dial(address, proxy.url, {});
        auto link = dial.open([&](auto &target, View nonce) { return profile.authenticate(target, nonce); });
        try {
            link->dispatch([] { return std::optional<std::string>{}; }, [] {}, [](Json) {});
            check(false);
        } catch (const boost::system::system_error &failure) {
            check(failure.code() == beast::error::timeout);
        }
    });
    serve(proxy.accept(), server, name, false, true, [&](WebSocket &ws, const Json &welcome) {
        auto &tls = ws.next_layer();
        const DWORD timeout = 33000;
        check(!setsockopt(tls.next_layer().native_handle(), SOL_SOCKET, SO_RCVTIMEO,
                          reinterpret_cast<const char *>(&timeout), sizeof timeout));
        auto start = Clock::now();
        ws.write(net::buffer(welcome.dump()));
        for (auto due : {25s, 50s}) {
            std::array<unsigned char, 6> ping;
            net::read(tls, net::buffer(ping));
            auto elapsed = Clock::now() - start;
            check(ping[0] == 0x89 && ping[1] == 0x80 && elapsed >= due - 100ms && elapsed < due + 4s);
            std::cout << "Ping at " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                      << " ms" << std::endl;
        }
        check(client.wait_for(15s) == std::future_status::ready);
        client.get();
        auto elapsed = Clock::now() - start;
        check(elapsed >= 59900ms && elapsed < 65s);
        std::cout << "Silence timeout at " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                  << " ms" << std::endl;
    });
}

void run(std::ostream &out) {
    selection();
    out << "WinHTTP local PAC, explicit and machine precedence passed\n";
    cancellation(out);
    certificates();
    out << "Broker and TURN TLS through CONNECT, isolated trust, names, issuers and broker pins passed\n";
}
} // namespace

// Only this fixture links the private engine in place of windows_chain.cpp.
namespace arc::tls {
HCERTCHAINENGINE server_chain_engine() { return engine; }
} // namespace arc::tls

int main(int argc, char **argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--silence") {
        silence();
        return 0;
    }
    if (argc == 1) {
        run(std::cout);
        arc::test::LoopTransport loop({}, arc::direct::host_link);
        persistent(loop.service);
        loop.join();
        Registration local(local_worker, false);
        arc::test::Temp logs;
        {
            arc::log::Writer writer(logs.root, "enrollment.log");
            registrations(local);
        }
        std::string lines;
        for (auto &file : std::filesystem::directory_iterator(logs.root))
            lines += arc::test::read(file.path());
        check(lines.find("Enrolled with broker origin=https://media.example.test device_id=fixture-id") != lines.npos &&
              lines.find("Left broker origin=https://media.example.test device_id=fixture-id") != lines.npos &&
              lines.find("fixture-token") == lines.npos && lines.find("private-error") == lines.npos);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--service") {
        if (!agent_test::system_user())
            return 77;
        wchar_t path[32768];
        auto size = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
        check(size && size < std::size(path));
        auto executable = std::filesystem::path(path).parent_path() / "arc-network.exe";
        {
            auto process = arc::host::network(executable);
            process->send(arc::frame(desktoparc::worker::v1::NetworkSettings{}), Clock::now() + 5s);
            persistent(process);
        }
        Registration registration([&] { return arc::host::network(executable); }, true);
        registrations(registration);
        std::cout << "SYSTEM admin pipe, token and device enrollment via DesktopArcNetwork passed" << std::endl;
        auto worker = arc::host::network(path);
        desktoparc::worker::v1::NetworkSettings test;
        test.mutable_enrollment()->set_url(std::string(registration.name.begin(), registration.name.end()));
        worker->send(arc::frame(test), Clock::now() + 5s);
        auto result = worker->receive(Clock::now() + 40s);
        std::cout << result.substr(4);
        check(WaitForSingleObject(worker->process(), 3000) == WAIT_OBJECT_0);
        DWORD code;
        check(GetExitCodeProcess(worker->process(), &code));
        return int(code);
    }
    auto channel = arc::ipc::inherited_worker_channel(argc, argv);
    std::ostringstream out;
    int code = 0;
    try {
        wchar_t name[256];
        DWORD size = std::size(name);
        check(GetUserNameW(name, &size) && std::wstring_view(name) == arc::host::account_name);
        out << "DesktopArcNetwork restricted worker\n";
        auto test = arc::unframe<desktoparc::worker::v1::NetworkSettings>(channel->receive(Clock::now() + 5s));
        auto pipe = test.enrollment().url();
        auto denied = CreateFileW(std::wstring(pipe.begin(), pipe.end()).c_str(), GENERIC_READ | GENERIC_WRITE,
                                  0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        check(denied == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED);
        out << "Restricted worker denied admin pipe access" << std::endl;
        run(out);
    } catch (const std::exception &error) {
        out << error.what() << '\n';
        code = 1;
    }
    auto message = out.str();
    auto size = uint32_t(message.size());
    channel->send(std::string(reinterpret_cast<const char *>(&size), 4) + message, Clock::now() + 2s);
    return code;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
