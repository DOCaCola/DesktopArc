// SPDX-License-Identifier: MPL-2.0
#include "sctp_pair.hpp"
#include <ctime>
#include <sys/time.h>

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
unsigned rto(struct socket *sock) {
    struct sctp_status s{};
    socklen_t len = sizeof(s);
    require(!usrsctp_getsockopt(sock, IPPROTO_SCTP, SCTP_STATUS, &s, &len), "status");
    return s.sstat_primary.spinfo_rto;
}
void receive(struct socket *sock, unsigned id) {
    std::array<uint8_t, 64> data;
    int flags = 0;
    sctp_rcvinfo info{};
    socklen_t len = sizeof(info);
    unsigned type = 0;
    auto count = usrsctp_recvv(sock, data.data(), data.size(), nullptr, nullptr, &info, &len,
                               &type, &flags);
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
void run(struct socket *sender, struct socket *receiver) {
    rearm_during_expiry(sender, receiver);
    keep_timer(sender, receiver);
    full_interval(sender, receiver);
    std::cout << "Lost records resent after a concurrent write, a clock step and a late timer poll\n";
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
