// SPDX-License-Identifier: MPL-2.0
#include "socket_trace.h"
#include <sys/socket.h>
#include <unistd.h>
#include <array>
#include <cerrno>
#include <string_view>

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    std::string_view mode(argv[1]);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0)
        return 2;
    auto packet = [&](uint8_t pt, uint8_t stamp, int fd) {
        std::array<uint8_t, 16> p{0x90, pt, 0, 0, 0, 0, 0, stamp};
        auto n = sendto(fd, p.data(), p.size(), 0, nullptr, 0);
        return fd == -1 ? n == -1 && errno == EBADF : n == ssize_t(p.size());
    };
    if (mode == "backpressure") {
        int limit = 4096;
        if (setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &limit, sizeof limit))
            return 2;
        std::array<uint8_t, 1200> payload{};
        for (unsigned n = 0; n < 128; ++n) {
            if (sendto(pair[0], payload.data(), payload.size(), MSG_DONTWAIT, nullptr, 0) < 0) {
                bool full = errno == EAGAIN || errno == EWOULDBLOCK;
                close(pair[0]);
                close(pair[1]);
                return full ? 0 : 1;
            }
        }
        return 1;
    }
    arc_sim_begin_rtp();
    if (!packet(127, 0, -1) || arc_sim_rejected_at() <= 0)
        return 2;
    auto video_failure = arc_sim_rejected_at();
    if (!packet(201, 0, -1) || arc_sim_rejected_at() != video_failure)
        return 2;
    arc_sim_begin_rtp();
    if (arc_sim_rejected_at())
        return 2;
    arc_sim_enqueue(0, 0, 1);
    arc_sim_enqueue(1, 1, 2);
    if (!packet(127, 1, pair[0]) || !packet(255, 1, pair[0]) || !packet(128 | 121, 1, pair[0]) ||
        !packet(127, 2, pair[0]))
        return 2;
    if (mode == "replaced") {
        arc_sim_enqueue(2, 1, 3);
        arc_sim_enqueue(3, 1, 4);
        if (!packet(127, 4, pair[0]) || !packet(255, 4, pair[0]))
            return 2;
    } else if (mode != "missing" &&
               !packet(255, mode == "timestamp" ? 1 : 2, mode == "failed" ? -1 : pair[0]))
        return 2;
    close(pair[0]);
    close(pair[1]);
    return bool(arc_sim_write_trace()) == (mode == "complete" || mode == "replaced") ? 0 : 1;
}
