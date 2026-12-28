// SPDX-License-Identifier: MPL-2.0
#include "windows_lookup.hpp"
#include "turn.hpp"
#include "installation.hpp"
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
        Tcp::socket socket(io);
        std::optional<boost::system::error_code> status;
        server.async_accept(socket, [&](auto error) { status = error; });
        io.run_for(6s);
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
    Listener pac;
    auto script = pac.url + "/fixture.pac";
    auto request = std::async(std::launch::async, [&] {
        return select_proxy(address, {}, {}, [&](const Address &target, std::stop_token stop) {
            return win::automatic(target, stop, std::wstring(script.begin(), script.end()).c_str());
        }, machine);
    });
    auto socket = pac.accept();
    check(header(socket) == "GET /fixture.pac");
    std::string body = R"(function FindProxyForURL(url,host){return "PROXY 127.0.0.1:8123";})";
    write(socket, "HTTP/1.1 200 OK\r\nContent-Type: application/x-ns-proxy-autoconfig\r\nConnection: close\r\nContent-Length: " +
                  std::to_string(body.size()) + "\r\n\r\n" + body);
    check(request.get() == "http://127.0.0.1:8123" && defaults == 1);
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
void serve(Tcp::socket socket, Server &server, const std::string &name, bool turn, bool accept) {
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
    if (argc == 1) {
        run(std::cout);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--service") {
        if (!agent_test::system_user())
            return 77;
        wchar_t path[32768];
        auto size = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
        check(size && size < std::size(path));
        auto worker = arc::host::network(path);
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
