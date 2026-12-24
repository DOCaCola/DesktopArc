// SPDX-License-Identifier: MPL-2.0
// Test-only, inside the simulator's Linux network namespace. The runner
// directs its own UDP traffic to queue 0. No firewall rules are installed here.
#include "burst.hpp"
#include "rtp.hpp"
#include <arpa/inet.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nfnetlink.h>
#include <linux/netfilter/nfnetlink_queue.h>
#include <linux/netlink.h>
#include <poll.h>
#include <unistd.h>
#include <cmath>
#include <cstring>
#include <iostream>
#include <system_error>
namespace arc::sim {
using namespace arc::rtp;
namespace {
void check(int n, const char *stage) {
    if (n < 0)
        throw std::system_error(errno, std::generic_category(), stage);
}
struct Message {
    nlmsghdr header{};
    nfgenmsg gen{};
    std::array<unsigned char, 128> fields{};
    explicit Message(int command, bool ack = false) {
        header.nlmsg_type = (NFNL_SUBSYS_QUEUE << 8) | command;
        header.nlmsg_flags = NLM_F_REQUEST | (ack ? NLM_F_ACK : 0);
        header.nlmsg_len = NLMSG_LENGTH(sizeof gen);
        gen.nfgen_family = AF_UNSPEC;
        gen.version = NFNETLINK_V0;
        gen.res_id = htons(0);
    }
    template <class T> void add(unsigned tag, const T &data) {
        nlattr a{uint16_t(sizeof(nlattr) + sizeof(T)), uint16_t(tag)};
        auto pos = reinterpret_cast<unsigned char *>(this) + header.nlmsg_len;
        header.nlmsg_len += NLA_ALIGN(a.nla_len);
        if (header.nlmsg_len > sizeof(*this))
            throw std::length_error("queue configuration");
        std::memcpy(pos, &a, sizeof a);
        std::memcpy(pos + sizeof a, &data, sizeof data);
    }
};
Bytes udp_payload(Bytes ip) {
    size_t pos = ip.empty() ? 0 : 4 * (unsigned(ip[0]) & 15) + 8;
    if (pos >= 28 && ip.size() >= pos && ip[9] == byte{17})
        return ip.subspan(pos);
    return {};
}
class Queue {
    int fd;
    struct Held {
        Time release;
        uint32_t id;
    };
    std::deque<Held> held;
    void transmit(const Message &message) {
        check(send(fd, &message, message.header.nlmsg_len, 0), "queue request");
    }
    void verdict(uint32_t id, bool keep) {
        Message msg(NFQNL_MSG_VERDICT);
        msg.add(NFQA_VERDICT_HDR, nfqnl_msg_verdict_hdr{htonl(keep ? NF_ACCEPT : NF_DROP), id});
        transmit(msg);
    }
    template <class Handler> bool receive(Handler handle, bool configuring = false) {
        alignas(nlmsghdr) std::array<unsigned char, 65536> block;
        int n = recv(fd, block.data(), block.size(), 0);
        check(n, "netfilter receive");
        for (auto p = reinterpret_cast<nlmsghdr *>(block.data()); NLMSG_OK(p, n); p = NLMSG_NEXT(p, n)) {
            if (p->nlmsg_type == NLMSG_ERROR) {
                auto &response = *static_cast<nlmsgerr *>(NLMSG_DATA(p));
                auto command = NFNL_MSG_TYPE(response.msg.nlmsg_type);
                if (response.error) {
                    auto stage = command == NFQNL_MSG_VERDICT ? "packet verdict" : "queue configuration";
                    throw std::system_error(-response.error, std::generic_category(), stage);
                }
                if (configuring && command == NFQNL_MSG_CONFIG)
                    return true;
                continue;
            }
            if (p->nlmsg_type != ((NFNL_SUBSYS_QUEUE << 8) | NFQNL_MSG_PACKET))
                continue;
            Bytes data;
            std::optional<uint32_t> id;
            for (size_t offset = NLMSG_LENGTH(sizeof(nfgenmsg)); offset + sizeof(nlattr) <= p->nlmsg_len;) {
                auto attr =
                    reinterpret_cast<const nlattr *>(reinterpret_cast<const unsigned char *>(p) + offset);
                if (attr->nla_len < sizeof(nlattr) || offset + attr->nla_len > p->nlmsg_len)
                    throw std::runtime_error("queue attribute");
                auto value = reinterpret_cast<const byte *>(attr) + sizeof(nlattr);
                size_t len = attr->nla_len - sizeof(nlattr);
                if (attr->nla_type == NFQA_PACKET_HDR && len >= sizeof(nfqnl_msg_packet_hdr)) {
                    uint32_t number;
                    std::memcpy(&number, value, sizeof number);
                    id = number;
                }
                if (attr->nla_type == NFQA_PAYLOAD)
                    data = Bytes(value, len);
                offset += NLA_ALIGN(attr->nla_len);
            }
            if (id)
                handle(*id, data);
        }
        return false;
    }
    void apply(const Message &config) {
        transmit(config);
        while (!receive(
            [](uint32_t, Bytes) { throw std::runtime_error("unexpected packet during queue configuration"); },
            true)) {
        }
    }

  public:
    Queue() : fd(socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_NETFILTER)) {
        check(fd, "netfilter queue");
        // Reserve room for a full keyframe burst, including netlink headers.
        int capacity = 4 * 1024 * 1024;
        check(setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &capacity, sizeof capacity),
              "queue receive capacity");
    }
    ~Queue() { close(fd); }
    void configure(bool packets) {
        Message bind(NFQNL_MSG_CONFIG, true);
        bind.add(NFQA_CFG_CMD, nfqnl_msg_config_cmd{NFQNL_CFG_CMD_BIND, 0, htons(AF_INET)});
        apply(bind);
        Message config(NFQNL_MSG_CONFIG, true);
        config.add(NFQA_CFG_PARAMS, nfqnl_msg_config_params{
                                        htonl(128), uint8_t(packets ? NFQNL_COPY_PACKET : NFQNL_COPY_META)});
        config.add(NFQA_CFG_QUEUE_MAXLEN, htonl(4096));
        apply(config);
        std::cout << "ready" << std::endl;
    }
    void powersave(double sleep, double beacon, int finish_fd) {
        if (!std::isfinite(sleep) || !std::isfinite(beacon) || sleep < 0 || beacon <= 0 || beacon > 60000)
            throw std::invalid_argument("invalid radio interval");
        configure(false);
        auto start = Clock::now(), last = start;
        auto elapsed_us = [&] {
            return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
        };
        size_t pending_at_finish = 0;
        auto packet = [&](uint32_t id, Bytes) {
            auto at = Clock::now();
            if (held.empty()) {
                auto ms = [](auto t) { return std::chrono::duration<double, std::milli>(t).count(); };
                if (ms(at - last) >= sleep) {
                    auto next = std::ceil(ms(at - start) / beacon) * beacon;
                    last = start + std::chrono::duration_cast<Clock::duration>(
                                       std::chrono::duration<double, std::milli>(next));
                    std::cout << "wake_ms " << ms(last - at) << ' ' << elapsed_us() << std::endl;
                } else
                    last = at;
            }
            if (last <= at && held.empty())
                verdict(id, true);
            else
                held.push_back({last, id});
        };
        bool finishing = false;
        for (;;) {
            auto now = Clock::now();
            while (!held.empty() && held.front().release <= now) {
                verdict(held.front().id, true);
                held.pop_front();
            }
            if (finishing && held.empty())
                break;
            pollfd ready[]{{fd, POLLIN, 0}, {finish_fd, POLLIN, 0}};
            int wait =
                held.empty()
                    ? -1
                    : int(std::chrono::ceil<std::chrono::milliseconds>(held.front().release - now).count());
            int n = poll(ready, finishing ? 1 : 2, wait);
            if (!n || (n < 0 && errno == EINTR))
                continue;
            check(n, "queue wait");
            if (ready[0].revents)
                receive(packet);
            if (ready[1].revents) {
                char command;
                if (read(finish_fd, &command, 1) != 1 || command != 'D')
                    throw std::runtime_error("missing radio drain request");
                // Both endpoints have exited. A configuration acknowledgement
                // follows any packets already sent to this netlink socket.
                Message barrier(NFQNL_MSG_CONFIG, true);
                barrier.add(NFQA_CFG_QUEUE_MAXLEN, htonl(4096));
                transmit(barrier);
                while (!receive(packet, true)) {
                }
                pending_at_finish = held.size();
                std::cout << "draining " << pending_at_finish << ' ' << elapsed_us() << std::endl;
                finishing = true;
            }
        }
        // The unbind acknowledgement also fences errors from final verdicts.
        // Leave the emulated link up until the runner sees this completion.
        Message unbind(NFQNL_MSG_CONFIG, true);
        unbind.add(NFQA_CFG_CMD, nfqnl_msg_config_cmd{NFQNL_CFG_CMD_UNBIND, 0, htons(AF_INET)});
        apply(unbind);
        std::cout << "drained " << pending_at_finish << ' ' << elapsed_us() << std::endl;
    }
    void burst() {
        configure(true);
        BurstLoss schedule;
        for (;;)
            receive([&](uint32_t id, Bytes ip) {
                auto p = udp_payload(ip);
                if (p.size() >= 12 && (unsigned(p[0]) >> 6) == 2 && (unsigned(p[1]) & 127) == 127) {
                    if (auto drop = schedule.primary(get32(p, 4))) {
                        auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
                        verdict(id, false);
                        std::cout << "drop," << drop->index << ',' << get16(p, 2) << ',' << drop->frame << ','
                                  << drop->ticks << ',' << now << std::endl;
                        return;
                    }
                }
                verdict(id, true);
            });
    }
    void outages() {
        configure(true);
        FixedOutages schedule;
        for (;;)
            receive([&](uint32_t id, Bytes ip) {
                auto p = udp_payload(ip);
                int type = p.size() >= 12 && (unsigned(p[0]) >> 6) == 2 ? int(unsigned(p[1]) & 127) : -1;
                auto action = schedule.observe(std::chrono::steady_clock::now(), type);
                verdict(id, !action.drop);
                if (auto window = action.completed)
                    std::cout << (action.drop ? "no-pass," : "outage,") << window->first_us << ','
                              << window->last_us << ',' << action.elapsed_us << ',' << window->total << ','
                              << window->primary << ',' << window->repair << std::endl;
            });
    }
    void loss(std::string mode) {
        if (mode == "outages")
            return outages();
        if (mode == "burst")
            return burst();
        if (mode != "once" && mode != "retry" && mode != "expire")
            throw std::invalid_argument("loss mode");
        configure(true);
        std::optional<uint16_t> first;
        uint32_t timestamp = 0;
        unsigned repairs = 0;
        bool lost = false, marked = false;
        auto event = [](const char *name) -> std::ostream & {
            return std::cout << std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count()
                             << ' ' << name << ' ';
        };
        std::deque<uint32_t> delayed;
        for (;;)
            receive([&](uint32_t id, Bytes ip) {
                bool keep = true;
                auto p = udp_payload(ip);
                if (p.size() >= 12) {
                    unsigned pt = unsigned(p[1]) & 127;
                    if (lost && rtcp_kind(p) == 0x81cd)
                        event("nack") << std::endl;
                    if (lost && rtcp_kind(p) == 0x81ce)
                        event("pli") << std::endl;
                    if ((unsigned(p[0]) >> 6) == 2 && (pt == 127 || pt == 121)) {
                        auto seq = get16(p, 2);
                        if (!first && pt == 127) {
                            first = seq;
                            timestamp = get32(p, 4);
                        }
                        // Seed 1 starts with a fragmented keyframe. Choose a full fragment
                        // within the last 100 packets tracked by the reference receiver.
                        if (first && get32(p, 4) == timestamp) {
                            if (pt == 127 && seq == uint16_t(*first + 170) && !lost) {
                                lost = true;
                                keep = false;
                                event("drop")
                                    << seq << " twcc=" << Packet::parse(p).value().twcc.value() << std::endl;
                            }
                            if (pt == 127 && (unsigned(p[1]) & 128)) {
                                marked = true;
                                verdict(id, true);
                                event("marker") << seq << std::endl;
                                for (auto repair : delayed) {
                                    verdict(repair, true);
                                    event("released") << std::endl;
                                }
                                delayed.clear();
                                return;
                            }
                            if (pt == 121 && lost && get16(ip, ip.size() - p.size() - 4) > 1000) {
                                ++repairs;
                                keep = mode == "once" || (mode == "retry" && repairs > 1);
                                event("repair")
                                    << repairs << " twcc=" << Packet::parse(p).value().twcc.value()
                                    << " keep=" << keep << " after_marker=" << marked << std::endl;
                                if (keep && !marked) {
                                    delayed.push_back(id);
                                    return;
                                }
                            }
                        }
                    }
                }
                verdict(id, keep);
            });
    }
};
} // namespace
void powersave(double sleep, double beacon, int finish_fd) {
    Queue().powersave(sleep, beacon, finish_fd);
}
void controlled_loss(std::string mode) {
    Queue().loss(mode);
}
} // namespace arc::sim
