// SPDX-License-Identifier: MPL-2.0
#include "signal_link.hpp"
#include <thread>
#include <system_error>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <iostream>

namespace arc::sim {
namespace {
void system_check(int result, const char *operation) {
    if (result < 0)
        throw std::system_error(errno, std::generic_category(), operation);
}
struct Socket {
    int value;
    ~Socket() {
        if (value >= 0)
            close(value);
    }
};
} // namespace
SignalLink::SignalLink(std::string address, bool server) {
    auto sep = address.rfind(':');
    if (sep == std::string::npos)
        throw std::invalid_argument("expected host:port");
    auto host = address.substr(0, sep), port = address.substr(sep + 1);
    if (host.starts_with('[') && host.ends_with(']'))
        host = host.substr(1, host.size() - 2);
    addrinfo hints{}, *list = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    auto status = getaddrinfo(host.c_str(), port.c_str(), &hints, &list);
    if (status)
        throw std::runtime_error(gai_strerror(status));
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(list, freeaddrinfo);
    int enabled = 1;
    auto deadline = Clock::now() + 20s;
    Socket connected{-1};
    while (connected.value < 0) {
        for (auto *a = list; a; a = a->ai_next) {
            Socket s{socket(a->ai_family, a->ai_socktype, a->ai_protocol)};
            if (s.value < 0)
                continue;
            if (server) {
                system_check(setsockopt(s.value, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof enabled),
                             "reuse");
                if (bind(s.value, a->ai_addr, a->ai_addrlen) < 0)
                    continue;
                system_check(listen(s.value, 1), "listen");
                connected.value = accept(s.value, nullptr, nullptr);
                system_check(connected.value, "accept");
            } else if (connect(s.value, a->ai_addr, a->ai_addrlen) == 0)
                connected.value = std::exchange(s.value, -1);
            if (connected.value >= 0)
                break;
        }
        if (connected.value >= 0)
            break;
        if (server || Clock::now() >= deadline)
            throw std::runtime_error("cannot open " + address);
        std::this_thread::sleep_for(200ms);
    }
    system_check(setsockopt(connected.value, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof enabled), "nodelay");
    fd = std::exchange(connected.value, -1);
}
SignalLink::~SignalLink() {
    close(fd);
}
void SignalLink::send(const Json &msg) {
    auto line = msg.dump() + '\n';
    size_t pos = 0;
    while (pos < line.size()) {
        auto n = ::send(fd, line.data() + pos, line.size() - pos, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        system_check(n, "send");
        pos += n;
    }
}
void SignalLink::finish_writing() {
    system_check(shutdown(fd, SHUT_WR), "signaling shutdown");
}
std::optional<Json> SignalLink::read(int wait_ms, bool finishing) {
    if (closed)
        return {};
    auto newline = buffer.find('\n');
    if (newline == std::string::npos) {
        pollfd event{fd, POLLIN, 0};
        auto n = ::poll(&event, 1, wait_ms);
        if (n < 0 && errno == EINTR)
            return {};
        system_check(n, "poll");
        if (!n)
            return {};
        char block[16384];
        auto size = recv(fd, block, sizeof block, 0);
        system_check(size, "receive");
        if (!size) {
            if (!finishing || !buffer.empty())
                throw std::runtime_error("signaling closed before message completion");
            closed = true;
            return {};
        }
        buffer.append(block, size);
        if (buffer.size() > max_frame)
            throw std::length_error("signal too long");
        newline = buffer.find('\n');
        if (newline == std::string::npos)
            return {};
    }
    auto msg = Json::parse(buffer.begin(), buffer.begin() + newline);
    buffer.erase(0, newline + 1);
    return msg;
}
} // namespace arc::sim
