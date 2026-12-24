// SPDX-License-Identifier: MPL-2.0
#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace arc::turn {
class Socket {
#ifdef _WIN32
    using Handle = SOCKET;
    static constexpr Handle invalid = INVALID_SOCKET;
    static constexpr int send_flags = 0;
    static void release(Handle value) { closesocket(value); }
    static bool start(Handle value, const addrinfo &address) {
        u_long nonblocking = 1;
        int yes = 1;
        return ioctlsocket(value, FIONBIO, &nonblocking) == 0 &&
               setsockopt(value, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&yes),
                          sizeof yes) == 0 &&
               (::connect(value, address.ai_addr, static_cast<int>(address.ai_addrlen)) == 0 ||
                WSAGetLastError() == WSAEWOULDBLOCK);
    }
#else
    using Handle = int;
    static constexpr Handle invalid = -1;
    static constexpr int send_flags = MSG_NOSIGNAL;
    static void release(Handle value) { close(value); }
    static bool start(Handle value, const addrinfo &address) {
        int yes = 1;
        return fcntl(value, F_SETFL, O_NONBLOCK) == 0 &&
               setsockopt(value, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes) == 0 &&
               (::connect(value, address.ai_addr, address.ai_addrlen) == 0 || errno == EINPROGRESS);
    }
#endif
    Handle fd = invalid;

  public:
    Socket() {
#ifdef _WIN32
        WSADATA version;
        if (auto error = WSAStartup(MAKEWORD(2, 2), &version))
            throw std::system_error(error, std::system_category(), "starting Winsock");
#endif
    }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    ~Socket() {
        if (fd != invalid)
            release(fd);
#ifdef _WIN32
        WSACleanup();
#endif
    }
    void open(const std::string &host, uint16_t port) {
        addrinfo hint{}, *list = nullptr;
        hint.ai_socktype = SOCK_STREAM;
        int code = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hint, &list);
        if (code)
            throw std::runtime_error(std::string("resolving TURN server, error ") + std::to_string(code));
        std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(list, freeaddrinfo);
        for (auto *address = list; address; address = address->ai_next) {
            auto value = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
            if (value == invalid)
                continue;
            if (start(value, *address)) {
                fd = value;
                return;
            }
            release(value);
        }
        throw std::runtime_error("opening TURN stream");
    }
    int tls_fd() const {
#ifdef _WIN32
        // SSL_set_fd takes an int even with a pointer-sized Winsock handle.
        if (!std::in_range<int>(fd))
            throw std::runtime_error("TURN socket does not fit the OpenSSL descriptor");
#endif
        return static_cast<int>(fd);
    }
    int write(const char *data, int count) const {
        return static_cast<int>(send(fd, data, count, send_flags));
    }
    int read(char *data, int count) const { return static_cast<int>(recv(fd, data, count, 0)); }
    static bool retryable() {
#ifdef _WIN32
        int error = WSAGetLastError();
        return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
    }
    void stop() const {
#ifdef _WIN32
        ::shutdown(fd, SD_BOTH);
#else
        ::shutdown(fd, SHUT_RDWR);
#endif
    }

    enum class State { Pending, Connected, Failed };
    State connection() const {
#ifdef _WIN32
        fd_set writable, failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(fd, &writable);
        FD_SET(fd, &failed);
        timeval timeout{};
        int n = select(0, nullptr, &writable, &failed, &timeout);
        if (!n || (n == SOCKET_ERROR && WSAGetLastError() == WSAEINTR))
            return State::Pending;
        return n > 0 && FD_ISSET(fd, &writable) && !FD_ISSET(fd, &failed) ? State::Connected : State::Failed;
#else
        pollfd ready{fd, POLLOUT, 0};
        int n = poll(&ready, 1, 0);
        if (!n || (n < 0 && errno == EINTR))
            return State::Pending;
        int error = 0;
        socklen_t len = sizeof error;
        if (n < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error)
            return State::Failed;
        return State::Connected;
#endif
    }
};
} // namespace arc::turn
