// SPDX-License-Identifier: MPL-2.0
#include "turn.hpp"
#include "turn_socket.hpp"
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#ifdef __APPLE__
#include "apple_trust.hpp"
#elif defined(_WIN32)
#include "windows_trust.hpp"
#endif
#include <algorithm>
#include <chrono>
#include <deque>
#include <stdexcept>
#include <cstring>

namespace arc {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using turn::Socket;
std::string authority(const std::string &host, uint16_t port) {
    if (host.empty() ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.:_") !=
            std::string::npos)
        throw std::invalid_argument("invalid relay host");
    return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + std::to_string(port);
}
} // namespace
std::string proxy_request(const std::string &host, uint16_t port, const rtc::ProxyServer &proxy) {
    auto dest = authority(host, port);
    std::string s = "CONNECT " + dest + " HTTP/1.1\r\nHost: " + dest + "\r\n";
    if (proxy.type != rtc::ProxyServer::Type::Http)
        throw std::invalid_argument("expected HTTP proxy");
    if (proxy.username) {
        auto auth = *proxy.username + ":" + proxy.password.value_or("");
        if (auth.size() > 4096)
            throw std::length_error("proxy credentials too long");
        std::string encoded(4 * ((auth.size() + 2) / 3) + 1, '\0');
        auto n = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()),
                                 reinterpret_cast<const unsigned char *>(auth.data()), int(auth.size()));
        encoded.resize(n);
        s += "Proxy-Authorization: Basic " + encoded + "\r\n";
    }
    return s + "\r\n";
}

namespace {
class Stream final : public rtc::TurnStream {
    Socket socket;
#ifdef __APPLE__
    arc::tls::AppleTrust system_trust;
#elif defined(_WIN32)
    arc::tls::WindowsTrust system_trust;
#endif
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> tls{nullptr, SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> session{nullptr, SSL_free};
    std::shared_ptr<StreamStats> stats;
    struct Write {
        std::string payload;
        Clock::time_point created;
        size_t pos = 0;
    };
    std::deque<Write> queue;
    std::string request, response, buffer;
    size_t written = 0;
    Clock::time_point started = Clock::now();
    enum class State { Connecting, Request, Reply, Handshake, Ready, Failed } state = State::Connecting;

    int fail() noexcept {
        if (state != State::Failed) {
            if (state == State::Handshake && session)
                stats->certificate_error = SSL_get_verify_result(session.get());
            state = State::Failed;
            stats->failed = true;
            stats->dropped += queue.size();
            queue.clear();
            socket.stop();
        }
        return -1;
    }
    int retry(int ret, bool secure) noexcept {
        if (ret > 0)
            return ret;
        if (secure) {
            int error = SSL_get_error(session.get(), ret);
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
                return 0;
        } else if (ret < 0 && Socket::retryable())
            return 0;
        return fail();
    }
    int advance() {
        if (state == State::Failed)
            return -1;
        if (state == State::Ready)
            return 1;
        if (Clock::now() - started > 10s)
            return fail();
        if (state == State::Connecting) {
            auto connection = socket.connection();
            if (connection == Socket::State::Pending)
                return 0;
            if (connection == Socket::State::Failed)
                return fail();
            state = request.empty() ? State::Handshake : State::Request;
        }
        if (state == State::Request) {
            int n = retry(socket.write(request.data() + written, int(request.size() - written)), false);
            if (n <= 0)
                return n;
            written += n;
            if (written < request.size())
                return 0;
            state = State::Reply;
        }
        if (state == State::Reply) {
            char chunk[1024];
            int n = retry(socket.read(chunk, sizeof chunk), false);
            if (n <= 0)
                return n;
            response.append(chunk, n);
            if (response.size() > 16384)
                return fail();
            if (response.find("\r\n\r\n") == response.npos)
                return 0;
            if (!(response.starts_with("HTTP/1.1 200 ") || response.starts_with("HTTP/1.0 200 ")) ||
                !response.ends_with("\r\n\r\n"))
                return fail();
            state = State::Handshake;
        }
        if (state == State::Handshake && session) {
            ERR_clear_error();
            int n = retry(SSL_connect(session.get()), true);
            if (n <= 0)
                return n;
        }
        state = State::Ready;
        return 1;
    }
    int pump(char *data, size_t capacity) {
        int ready = advance();
        if (ready <= 0)
            return ready;
        for (int batch = 0; batch < 128 && !queue.empty(); batch++) {
            auto &w = queue.front();
            auto age = Clock::now() - w.created;
            if (age > 10s)
                return fail();
            const auto *p = w.payload.data() + w.pos;
            int size = int(w.payload.size() - w.pos);
            ERR_clear_error();
            auto n =
                retry(session ? SSL_write(session.get(), p, size) : socket.write(p, size),
                      bool(session));
            if (n < 0)
                return -1;
            if (n == 0)
                break;
            w.pos += n;
            if (w.pos == w.payload.size()) {
                uint64_t delay = std::chrono::duration_cast<std::chrono::microseconds>(age).count();
                stats->max_delay_us = std::max(stats->max_delay_us.load(), delay);
                stats->written++;
                queue.pop_front();
            }
        }
        for (;;) {
            if (buffer.size() >= 4) {
                unsigned type = static_cast<unsigned char>(buffer[0]) >> 6;
                if (type > 1)
                    return fail();
                size_t len = (type ? 4 : 20) + 256 * uint8_t(buffer[2]) + uint8_t(buffer[3]);
                if (len > capacity || (!type && len % 4))
                    return fail();
                size_t padded = (len + 3) & ~size_t(3);
                if (buffer.size() >= padded) {
                    std::memcpy(data, buffer.data(), len);
                    buffer.erase(0, padded);
                    stats->received++;
                    return int(len);
                }
            }
            char block[8192];
            ERR_clear_error();
            int n = retry(session ? SSL_read(session.get(), block, sizeof block)
                                  : socket.read(block, sizeof block),
                          bool(session));
            if (n <= 0)
                return n;
            buffer.append(block, n);
        }
    }

  public:
    Stream(const RelayEndpoint &endpoint, std::shared_ptr<StreamStats> counts) : stats(std::move(counts)) {
        auto &host = endpoint.proxy ? endpoint.proxy->hostname : endpoint.host;
        auto port = endpoint.proxy ? endpoint.proxy->port : endpoint.port;
        authority(endpoint.host, endpoint.port);
        if (endpoint.proxy)
            request = proxy_request(endpoint.host, endpoint.port, *endpoint.proxy);
        socket.open(host, port);
        if (endpoint.transport == rtc::IceServer::RelayType::TurnTls) {
            tls.reset(SSL_CTX_new(TLS_client_method()));
            if (!tls || SSL_CTX_set_min_proto_version(tls.get(), TLS1_2_VERSION) != 1)
                throw std::runtime_error("TLS context");
            SSL_CTX_set_verify(tls.get(), SSL_VERIFY_PEER, nullptr);
            if (endpoint.ca_file.empty()) {
#if defined(__APPLE__) || defined(_WIN32)
                system_trust.configure(tls.get(), endpoint.host);
#else
                if (SSL_CTX_set_default_verify_paths(tls.get()) != 1)
                    throw std::runtime_error("TURN trust roots");
#endif
            } else if (SSL_CTX_load_verify_locations(tls.get(), endpoint.ca_file.c_str(), nullptr) != 1)
                throw std::runtime_error("TURN trust roots");
            session.reset(SSL_new(tls.get()));
            if (!session || SSL_set_fd(session.get(), socket.tls_fd()) != 1)
                throw std::runtime_error("TURN TLS socket");
            unsigned char ip[16];
            auto name = endpoint.host.c_str();
            if (inet_pton(AF_INET, name, ip) == 1 || inet_pton(AF_INET6, name, ip) == 1) {
                if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(session.get()), name) != 1)
                    throw std::invalid_argument("TLS IP address");
            } else if (SSL_set_tlsext_host_name(session.get(), name) != 1 ||
                       SSL_set1_host(session.get(), name) != 1)
                throw std::invalid_argument("TLS hostname");
        }
    }
    int enqueue(const char *data, size_t size) noexcept override {
        if (state == State::Failed || size > 65535) {
            stats->dropped++;
            return -1;
        }
        if (queue.size() >= 256) {
            stats->dropped++;
            return QueueFull;
        }
        try {
            std::string packet(data, size);
            packet.resize((size + 3) & ~size_t(3), '\0');
            queue.push_back({std::move(packet), Clock::now()});
            stats->enqueued++;
            return int(size);
        } catch (...) {
            return fail();
        }
    }
    int receive(char *data, size_t capacity) noexcept override {
        try {
            return pump(data, capacity);
        } catch (...) {
            return fail();
        }
    }
};
} // namespace
rtc::IceServer RelayEndpoint::configure(std::shared_ptr<StreamStats> stats) const {
    rtc::IceServer server(host, port, user, password, transport);
    if (transport == rtc::IceServer::RelayType::TurnUdp) {
        if (proxy)
            throw std::invalid_argument("HTTP CONNECT needs a stream");
    } else {
        server.openStream = [endpoint = *this, stats] { return std::make_shared<Stream>(endpoint, stats); };
    }
    return server;
}
} // namespace arc
