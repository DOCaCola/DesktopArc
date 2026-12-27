// SPDX-License-Identifier: MPL-2.0
#include "sctp_pair.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <span>
#include <thread>
#include <utility>

namespace {
using namespace std::chrono;

// The two peers exchange actual SCTP datagrams. Only the path and the
// competing video packets are simulated. Time is in 100 microsecond ticks.
constexpr unsigned propagation = 100, room = 200, begin = 150000, end = 250000;
constexpr double service = 625; // 50 Mb/s, bytes per tick
struct Arrival {
    unsigned tick;
    Datagram packet;
};
class Path {
    std::deque<Arrival> forward, reverse;
    double idle = 0;
    size_t video = 0, file_packets = 0, files = 0;
    unsigned now = 0;

    // Drop the tail when the next packet will not fit in the queue.
    bool admit(size_t bytes) {
        double left = std::max(idle, double(now)) + bytes / service;
        if (left > now + room)
            return false;
        idle = left;
        return true;
    }
    void receive(std::deque<Arrival> &queue) {
        while (!queue.empty() && queue.front().tick <= now) {
            auto &packet = queue.front().packet;
            usrsctp_conninput(packet.to, packet.bytes.data(), packet.bytes.size(), 0);
            queue.pop_front();
        }
    }
    void read_files(struct socket *receiver) {
        std::array<uint8_t, chunk> payload;
        for (;;) {
            int flags = 0;
            sctp_rcvinfo info{};
            socklen_t size = sizeof(info);
            unsigned type = 0;
            auto n = usrsctp_recvv(receiver, payload.data(), payload.size(), nullptr, nullptr, &info,
                                   &size, &type, &flags);
            if (n < 0 && (errno == EWOULDBLOCK || errno == EAGAIN))
                return;
            require(n > 0 && type == SCTP_RECVV_RCVINFO && info.rcv_sid == 2, "SCTP file read");
            if (now >= begin)
                files += size_t(n);
        }
    }
    void transmit(struct socket *sender) {
        while (!wire.empty()) {
            auto packet = std::move(wire.front());
            wire.pop_front();
            if (packet.to->sock == sender)
                reverse.push_back({now + propagation, std::move(packet)});
            else {
                auto bytes = packet.bytes.size() + 96; // DTLS, UDP and IPv6
                if (!admit(bytes))
                    continue;
                if (idle + propagation >= begin && idle + propagation < end)
                    file_packets += bytes;
                forward.push_back({unsigned(std::ceil(idle)) + propagation, std::move(packet)});
            }
        }
    }

  public:
    double run(struct socket *sender, struct socket *receiver, std::span<const unsigned> pictures) {
        auto start = steady_clock::now();
        for (; now < end; ++now) {
            // Keep SCTP's internal wall clock and the timers advancing together.
            if (now && now % 10 == 0) {
                std::this_thread::sleep_until(start + microseconds(now * 100));
                usrsctp_handle_timers(1);
            }
            receive(forward);
            receive(reverse);
            read_files(receiver);
            while (!pictures.empty() && pictures.front() == now) {
                if (admit(1240) && idle + propagation >= begin && idle + propagation < end)
                    video += 1240;
                pictures = pictures.subspan(1);
            }
            // Keep a backlogged file on the same socket throughout warm-up and scoring.
            sctp_progress progress{};
            socklen_t len = sizeof(progress);
            require(!usrsctp_getsockopt(sender, IPPROTO_SCTP, SCTP_PROGRESS_PEEK, &progress, &len), "progress");
            if (progress.sprog_pending_bytes < 2 * std::max(progress.sprog_cwnd, progress.sprog_flight))
                send_record(sender, 2, 1, chunk);
            transmit(sender);
        }
        require(pictures.empty(), "video timeline");
        constexpr double mbps = 8. / 1e6 / 10;
        std::cout << "SCTP video " << video * mbps << " file packets " << file_packets * mbps
                  << " (content " << files * mbps << ") total "
                  << (video + file_packets) * mbps << " Mb/s" << std::endl;
        // Deliver any remaining in-flight data before the normal pair shutdown.
        now += room + propagation;
        receive(forward);
        receive(reverse);
        return (video + file_packets) * mbps;
    }
};
void setup(struct socket *sock) {
    usrsctp_sysctl_set_sctp_initial_cwnd(10);
    usrsctp_sysctl_set_sctp_max_burst_default(10);
    usrsctp_sysctl_set_sctp_delayed_sack_time_default(20);
    sctp_rtoinfo rto{};
    rto.srto_min = 300;
    require(!usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_RTOINFO, &rto, sizeof(rto)), "RTO");
    sctp_paddrparams params{};
    params.spp_flags = SPP_PMTUD_DISABLE;
    params.spp_pathmtu = 1280 - 12 - 96;
    require(!usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS, &params, sizeof(params)), "MTU");
}
} // namespace

double sctp_utilization(std::span<const unsigned> video_ticks) {
    double rate = 0;
    with_pair([&](auto sender, auto receiver) { rate = Path{}.run(sender, receiver, video_ticks); }, setup);
    return rate;
}
