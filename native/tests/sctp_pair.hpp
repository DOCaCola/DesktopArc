// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <cerrno>
#include <usrsctp.h>
#include <array>
#include <deque>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
struct Route {
    Route *peer;
    sockaddr_conn address{};
    struct socket *sock{};
    void bind(Route &other) {
        peer = &other;
        usrsctp_register_address(this);
        sock = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP, nullptr, nullptr, 0, nullptr);
        require(sock && !usrsctp_set_non_blocking(sock, 1), "open");
        address.sconn_family = AF_CONN;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
        address.sconn_len = sizeof(address);
#endif
        address.sconn_port = htons(5000);
        address.sconn_addr = this;
        require(!usrsctp_bind(sock, reinterpret_cast<sockaddr *>(&address), sizeof(address)), "bind");
    }
};
struct Datagram {
    Route *to;
    std::vector<uint8_t> bytes;
};
std::deque<Datagram> wire;
int output(void *address, void *data, size_t length, uint8_t, uint8_t) {
    auto begin = static_cast<uint8_t *>(data);
    wire.push_back({static_cast<Route *>(address)->peer, {begin, begin + length}});
    return 0;
}
void deliver() {
    for (unsigned n = 0; !wire.empty(); ++n) {
        require(n < 4096, "network did not drain");
        auto packet = std::move(wire.front());
        wire.pop_front();
        usrsctp_conninput(packet.to, packet.bytes.data(), packet.bytes.size(), 0);
    }
}
constexpr unsigned chunk = 65536;
void send_record(struct socket *sock, uint16_t stream, uint8_t value, size_t bytes) {
    std::vector<uint8_t> payload(bytes, value);
    sctp_sndinfo info{};
    info.snd_sid = stream;
    info.snd_ppid = htonl(53);
    info.snd_flags = SCTP_EOR;
    auto sent = usrsctp_sendv(sock, payload.data(), payload.size(), nullptr, 0, &info, sizeof(info),
                              SCTP_SENDV_SNDINFO, 0);
    require(sent == ssize_t(bytes), "send");
}
// The setup runs on both sockets before they connect.
template <class Test, class Setup> void with_pair(Test test, Setup setup) {
    usrsctp_init_nothreads(0, output, nullptr);
    usrsctp_sysctl_set_sctp_recvspace(1024 * 1024);
    usrsctp_sysctl_set_sctp_sendspace(1024 * 1024);
    Route sender{}, listener{};
    sender.bind(listener);
    listener.bind(sender);
    setup(sender.sock);
    setup(listener.sock);
    require(!usrsctp_listen(listener.sock, 1), "listen");
    int rc = usrsctp_connect(sender.sock, reinterpret_cast<sockaddr *>(&sender.address),
                             sizeof(sender.address));
    require(!rc || errno == EINPROGRESS, "connect");
    deliver();
    auto receiver = usrsctp_accept(listener.sock, nullptr, nullptr);
    require(receiver && !usrsctp_set_non_blocking(receiver, 1), "accept");
    int on = 1;
    require(!usrsctp_setsockopt(receiver, IPPROTO_SCTP, SCTP_RECVRCVINFO, &on, sizeof(on)), "stream info");
    require(!usrsctp_setsockopt(sender.sock, IPPROTO_SCTP, SCTP_NODELAY, &on, sizeof(on)), "no delay");
    test(sender.sock, receiver);
    usrsctp_close(listener.sock);
    usrsctp_close(sender.sock);
    deliver();
    usrsctp_close(receiver);
    deliver();
    usrsctp_deregister_address(&sender);
    usrsctp_deregister_address(&listener);
    for (unsigned i = 0; i < 100; ++i) {
        if (!usrsctp_finish()) {
            return;
        }
        usrsctp_handle_timers(10);
        deliver();
    }
    throw std::runtime_error("SCTP cleanup");
}
template <class Test> void with_pair(Test test) {
    with_pair(test, [](struct socket *) {});
}
} // namespace
