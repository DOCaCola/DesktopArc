// SPDX-License-Identifier: MPL-2.0
#include "turn.hpp"
#include <array>
#include <openssl/x509_vfy.h>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;
int main(int argc, char **argv) try {
    if (argc != 3)
        throw std::invalid_argument("expected mode and port");
    auto port = static_cast<uint16_t>(std::stoi(argv[2]));
    std::string mode = argv[1];
    bool tls = mode == "tls" || mode == "untrusted";
    bool failure = mode == "denied" || mode == "untrusted";
    using Type = rtc::IceServer::RelayType;
    arc::RelayEndpoint endpoint{"127.0.0.1",
                                port,
                                "user",
                                "secret",
                                tls ? Type::TurnTls : Type::TurnTcp,
                                {},
                                tls ? (mode == "tls" ? "root.pem" : "other.pem") : ""};
    if (mode != "direct")
        endpoint.proxy = arc::http_proxy("http://127.0.0.1:" + std::to_string(port));
    auto stats = std::make_shared<arc::StreamStats>();
    auto stream = endpoint.configure(stats).openStream();
    const std::string packet("\x40\x01\x00\x03"
                             "abc",
                             7);
    for (int i = 0; i < 2; ++i)
        if (stream->enqueue(packet.data(), packet.size()) != 7)
            throw std::runtime_error("queueing TURN ChannelData");
    auto until = std::chrono::steady_clock::now() + 5s;
    std::array<char, 128> buffer{};
    while (std::chrono::steady_clock::now() < until) {
        auto n = stream->receive(buffer.data(), buffer.size());
        if (n < 0) {
            if (mode == "untrusted" &&
                stats->certificate_error != X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY)
                throw std::runtime_error("expected an untrusted issuer");
            if (failure && stats->failed && stats->written == 0 && stats->dropped == 2)
                return 0;
            throw std::runtime_error("unexpected TURN stream failure");
        }
        if (n > 0) {
            if (failure || std::string_view(buffer.data(), n) != packet)
                throw std::runtime_error("unexpected TURN data");
            if (stats->received == 2 && stats->written == 2 && !stats->dropped && !stats->failed)
                return 0;
        }
        std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("TURN stream timed out");
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
