// SPDX-License-Identifier: MPL-2.0
#include "sctp_pair.hpp"
#include <ctime>
#include <span>
#include <sys/time.h>
#include <utility>

namespace {
unsigned wall_ms, monotonic_ms;
struct socket *during_expiry;
void (*timeout_handler)(void *);
bool intercept;

// Reproduce a writer taking the association lock between the timer thread
// removing the expired callout and its callback taking that same lock.
void race(void *arg) {
    send_record(during_expiry, 0, 2, 32);
    timeout_handler(arg);
}
void advance(unsigned ms) {
    wall_ms += ms;
    monotonic_ms += ms;
}
void tick(unsigned ms) {
    advance(ms);
    usrsctp_handle_timers(ms);
}
struct sctpstat stats() {
    struct sctpstat value{};
    usrsctp_get_stat(&value);
    return value;
}
sctp_paddrinfo path(struct socket *sock) {
    struct sctp_status s{};
    socklen_t len = sizeof(s);
    require(!usrsctp_getsockopt(sock, IPPROTO_SCTP, SCTP_STATUS, &s, &len), "status");
    return s.sstat_primary;
}
unsigned rto(struct socket *sock) {
    return path(sock).spinfo_rto;
}
ssize_t read(struct socket *sock, std::span<uint8_t> data, int &flags) {
    sctp_rcvinfo info{};
    socklen_t len = sizeof(info);
    unsigned type = 0;
    flags = 0;
    return usrsctp_recvv(sock, data.data(), data.size(), nullptr, nullptr, &info, &len, &type, &flags);
}
void receive(struct socket *sock, unsigned id) {
    std::array<uint8_t, 64> data;
    int flags;
    auto count = read(sock, data, flags);
    require(count == 32 && (flags & MSG_EOR) && data.front() == id, "record delivery");
}
void acknowledge() {
    deliver();
    tick(200);
    deliver();
}
// Rearm the retransmission timer while its expired callback is waiting.
void rearm_during_expiry(struct socket *sender, struct socket *receiver) {
    during_expiry = sender;
    intercept = true;
    send_record(sender, 0, 1, 32);
    require(!intercept && wire.size() == 1, "expected send timer");
    tick(rto(sender) + 2);
    require(wire.size() == 2, "send did not race expiry");
    acknowledge();
    receive(receiver, 1);
    receive(receiver, 2);
}
// A wall clock step makes the lost record look too recent to resend.
// That expiry must still leave a timer running.
void keep_timer(struct socket *sender, struct socket *receiver) {
    auto delay = rto(sender);
    send_record(sender, 0, 3, 32);
    require(wire.size() == 1, "expected isolated input");
    wire.clear();
    auto before = stats();
    wall_ms -= 20;
    tick(delay + 2);
    require(stats().sctps_timodata == before.sctps_timodata + 1 && wire.empty(), "expected empty expiry");
    tick(2 * delay + 2);
    require(stats().sctps_timodata == before.sctps_timodata + 2, "lost retransmission timer");
    require(stats().sctps_sendretransdata == before.sctps_sendretransdata + 1, "missing retransmission");
    acknowledge();
    receive(receiver, 3);
}
// Send between two polls of the timer queue. The first timeout must wait
// the full interval and then resend the record.
void full_interval(struct socket *sender, struct socket *receiver) {
    send_record(sender, 0, 4, 32);
    acknowledge();
    receive(receiver, 4);
    auto delay = rto(sender);
    auto before = stats();
    advance(8);
    send_record(sender, 0, 5, 32);
    require(wire.size() == 1, "expected isolated input");
    wire.clear();
    advance(delay - 8);
    usrsctp_handle_timers(delay);
    require(stats().sctps_timodata == before.sctps_timodata, "early retransmission timeout");
    tick(10);
    require(stats().sctps_timodata == before.sctps_timodata + 1 &&
                stats().sctps_sendretransdata == before.sctps_sendretransdata + 1,
            "first timeout did not resend");
    acknowledge();
    receive(receiver, 5);
}
// A file transfer over a path with a round trip of 40 ms.
class Transfer {
    struct socket *sender, *receiver;
    size_t sent = 0, received = 0;

    static void cross(unsigned losses, unsigned ms) {
        auto packets = std::exchange(wire, {});
        tick(ms);
        for (auto &packet : packets)
            if (losses)
                --losses;
            else
                usrsctp_conninput(packet.to, packet.bytes.data(), packet.bytes.size(), 0);
    }

  public:
    Transfer(struct socket *sender, struct socket *receiver) : sender(sender), receiver(receiver) {}
    void write() {
        send_record(sender, 2, 7, chunk);
        sent += chunk;
    }
    void round_trip(unsigned losses = 0, unsigned queue = 0) {
        cross(losses, 20 + queue);
        std::array<uint8_t, chunk> data;
        int flags;
        for (ssize_t n; (n = read(receiver, data, flags)) > 0;)
            received += size_t(n);
        cross(0, 20);
    }
    // Keep more data waiting than the window admits.
    void stream(unsigned round_trips, unsigned losses = 0, unsigned queue = 0) {
        while (round_trips--) {
            while (sent - received < 12 * chunk)
                write();
            round_trip(std::exchange(losses, 0), queue);
        }
    }
    // Lose everything in flight and wait for the timeout.
    void lose_tail() {
        auto delay = rto(sender);
        auto before = stats();
        wire.clear();
        unsigned waited = 0;
        for (; stats().sctps_timodata == before.sctps_timodata; waited += 10) {
            require(waited <= delay + 10 && wire.empty(), "late timeout");
            tick(10);
        }
        require(waited >= delay && wire.size() == 1 && window() == 1280, "burst after a timeout");
    }
    void finish() {
        for (unsigned n = 0; received < sent; ++n) {
            require(n < 100, "transfer did not finish");
            round_trip();
        }
    }
    size_t delivered() const { return received; }
    unsigned window() const { return path(sender).spinfo_cwnd; }
    struct sctp_progress progress() const {
        struct sctp_progress value{};
        socklen_t length = sizeof(value);
        require(!usrsctp_getsockopt(sender, IPPROTO_SCTP, SCTP_PROGRESS, &value, &length), "progress");
        return value;
    }
    void fix_rate(uint32_t rate) {
        sctp_assoc_value value{};
        value.assoc_value = rate;
        require(!usrsctp_setsockopt(sender, IPPROTO_SCTP, SCTP_FIXED_RATE, &value, sizeof(value)), "fixed rate");
    }
};
// Each acknowledgment of the oldest record starts the retransmission timer
// again. It must not expire in steady traffic, and when the last records are
// lost it takes one interval from the last acknowledgment.
void restart_timer(struct socket *sender, struct socket *receiver) {
    Transfer transfer(sender, receiver);
    auto before = stats();
    transfer.stream(100);
    require(stats().sctps_timodata == before.sctps_timodata, "timeout in steady traffic");
    transfer.lose_tail();
    transfer.finish();
    acknowledge();
}
// The window follows a fixed rate and the round trip of 40 ms through losses.
// It has room for one more packet, because the receiver acknowledges every
// second one. A queue adds at most 10 ms. A timeout still tries a single
// packet, and bursts keep their limit.
void fixed_rate(struct socket *sender, struct socket *receiver) {
    Transfer transfer(sender, receiver);
    // The lowest round trip is from the last 5 to 10 s. Outlast the earlier ones.
    transfer.stream(260);
    auto window = transfer.window();
    transfer.stream(4, 1);
    std::cout << "Window " << window << " fell to " << transfer.window() << " bytes after a loss\n";
    require(transfer.window() < window * 6 / 10, "expected a halved window");

    // Round trips measured before this transfer still weigh a little.
    auto near = [&](unsigned expected) {
        expected = std::max(expected, 1280u) + 1280;
        return transfer.window() >= expected && transfer.window() <= expected + expected / 100;
    };
    for (uint32_t rate : {5000000, 1000000, 10000}) {
        transfer.fix_rate(rate);
        transfer.stream(4, 1);
        std::cout << "Window " << transfer.window() << " bytes at " << rate << " bytes per second\n";
        require(near(rate / 25), "window at a fixed rate");
    }
    transfer.fix_rate(5000000);
    transfer.stream(2);
    transfer.stream(1, 0, 5);
    require(transfer.progress().sprog_queue == 5000, "queue");
    transfer.stream(12, 0, 60);
    require(transfer.progress().sprog_queue == 60000 && near(250000), "window with a long queue");
    transfer.stream(40);
    require(!transfer.progress().sprog_queue && near(200000), "window after a queue");

    transfer.lose_tail();
    // The receiver delays the acknowledgment of a single packet by 200 ms.
    transfer.stream(12);
    require(near(200000), "fixed rate after a timeout");

    transfer.finish();
    transfer.round_trip();
    require(wire.empty(), "expected an idle path");
    transfer.write();
    // Four packets by default, and the partial one that still fits.
    std::cout << "A record left in a burst of " << wire.size() << " packets\n";
    require(wire.size() <= 5, "burst limit");
    transfer.finish();
    acknowledge();

    // Progress counts data chunks with their headers, once each.
    auto acknowledged = transfer.progress().sprog_acked_bytes;
    auto delivered = transfer.delivered();
    transfer.stream(4, 1);
    transfer.finish();
    acknowledge();
    acknowledged = transfer.progress().sprog_acked_bytes - acknowledged;
    delivered = transfer.delivered() - delivered;
    std::cout << acknowledged << " bytes acknowledged for " << delivered << " bytes of data\n";
    require(acknowledged > delivered && acknowledged < delivered + delivered / 50, "progress");

    transfer.fix_rate(0);
    transfer.stream(10);
    window = transfer.window();
    require(window > 205000, "window growth without a fixed rate");
    transfer.stream(4, 1);
    require(transfer.window() < window * 6 / 10, "window without a fixed rate");
    transfer.finish();
}
void run(struct socket *sender, struct socket *receiver) {
    rearm_during_expiry(sender, receiver);
    keep_timer(sender, receiver);
    full_interval(sender, receiver);
    restart_timer(sender, receiver);
    std::cout << "Lost records resent after a concurrent write, a clock step, a late timer poll and "
                 "steady traffic\n";
    fixed_rate(sender, receiver);
}
} // namespace

extern "C" int __wrap_gettimeofday(timeval *tv, void *) {
    tv->tv_sec = 1700000000 + wall_ms / 1000;
    tv->tv_usec = (wall_ms % 1000) * 1000;
    return 0;
}
extern "C" int __wrap_clock_gettime(clockid_t, timespec *ts) {
    ts->tv_sec = 1000 + monotonic_ms / 1000;
    ts->tv_nsec = (monotonic_ms % 1000) * 1000000;
    return 0;
}
struct sctp_callout;
extern "C" int __real_sctp_os_timer_start(sctp_callout *, uint32_t, void (*)(void *), void *);
extern "C" int __wrap_sctp_os_timer_start(sctp_callout *timer, uint32_t ticks, void (*fn)(void *), void *arg) {
    if (intercept) {
        intercept = false;
        timeout_handler = fn;
        fn = race;
    }
    return __real_sctp_os_timer_start(timer, ticks, fn, arg);
}
int main() try {
    with_pair(run);
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
