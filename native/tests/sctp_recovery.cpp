// SPDX-License-Identifier: MPL-2.0
#include "sctp_pair.hpp"
#include "bulk_share.hpp"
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
    void set_window(uint32_t bytes, bool fixed) {
        apply(bytes, fixed ? SCTP_WINDOW_FIXED : SCTP_WINDOW_THRESHOLD);
    }
    void apply(uint32_t bytes, sctp_window_mode mode) {
        sctp_window value{};
        value.swin_bytes = bytes;
        value.swin_mode = mode;
        require(!usrsctp_setsockopt(sender, IPPROTO_SCTP, SCTP_WINDOW, &value, sizeof(value)), "window");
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
// The application bounds the window. Loss still reduces it and a
// retransmission timeout still starts over with one packet.
void fixed_window(struct socket *sender, struct socket *receiver) {
    Transfer transfer(sender, receiver);
    transfer.stream(260);
    auto window = transfer.window();
    transfer.stream(4, 1);
    require(transfer.window() < window * 6 / 10, "expected a halved window");

    transfer.set_window(200000, true);
    transfer.stream(12);
    auto before = transfer.progress();
    require(before.sprog_fixed == 200000 && transfer.window() == 200000, "window applied");
    require(before.sprog_pending_bytes >= before.sprog_flight && before.sprog_flight, "pending progress");
    require(before.sprog_low_rtt && !transfer.progress().sprog_low_rtt, "lowest round trip cleared on read");
    transfer.stream(2, 1);
    require(transfer.progress().sprog_losses > before.sprog_losses && transfer.window() < 200000,
            "loss below the limit");
    transfer.stream(12, 0, 60);
    auto queued = transfer.progress();
    auto smoothed = before.sprog_srtt;
    for (int i = 0; i < 12; ++i)
        smoothed = (7 * smoothed + 100000) / 8;
    require(queued.sprog_low_rtt == 100000 && queued.sprog_srtt == smoothed && transfer.window() == 200000,
            "queue must not enlarge the window");
    transfer.set_window(40000, true);
    transfer.stream(12);
    require(transfer.window() == 40000 && transfer.progress().sprog_low_rtt == 40000, "shorter path");
    transfer.set_window(200000, true);
    transfer.stream(12);
    transfer.lose_tail();
    transfer.stream(12);
    require(transfer.window() == 200000, "window after a timeout");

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

    transfer.set_window(300000, false);
    require(!transfer.progress().sprog_fixed && transfer.progress().sprog_window == 300000, "handover");
    transfer.stream(10);
    window = transfer.window();
    require(window > 205000, "window growth under SCTP control");
    transfer.stream(4, 1);
    require(transfer.window() < window * 6 / 10, "window under SCTP control");
    transfer.finish();
}
// End a file while a picture limits its window. The next file on the same
// association must be able to grow faster than one packet per round trip.
void next_transfer(struct socket *sender, struct socket *receiver, bool brief) {
    using namespace std::chrono;
    Transfer first(sender, receiver);
    arc::BulkShare share;
    first.progress();
    auto now = arc::Clock::time_point{} + 100s;
    for (unsigned i = 0; i < 12; ++i) {
        first.stream(1, 0, i < 9 ? 0 : 60);
        now += i < 9 ? 40ms : 100ms;
        auto stamp = duration_cast<microseconds>(now.time_since_epoch() + 7s - 20ms).count();
        share.received(stamp, now);
        share.arrived(now - (i < 9 ? 40ms : 100ms), stamp);
        auto p = first.progress();
        share.update({10e6, 0, 0}, {p.sprog_acked_bytes, microseconds(p.sprog_low_rtt), microseconds(p.sprog_srtt),
                                    p.sprog_window, p.sprog_flight, p.sprog_losses}, now);
    }
    auto trial = share.window(now);
    require(trial.mode == arc::BulkWindow::Mode::Probe, "trial at first queue");
    first.apply(trial.bytes, SCTP_WINDOW_PROBE);
    for (int i = 0; i < 8 && share.window(now).mode == arc::BulkWindow::Mode::Probe; ++i) {
        first.stream(1);
        auto clear = first.progress();
        now += 40ms;
        auto stamp = duration_cast<microseconds>(now.time_since_epoch() + 7s - 20ms).count();
        share.received(stamp, now);
        share.arrived(now - 40ms, stamp);
        share.update({10e6, 0, 0}, {clear.sprog_acked_bytes, 40ms, 40ms, clear.sprog_window,
                                    clear.sprog_flight, clear.sprog_losses}, now);
    }
    require(share.window(now).mode == arc::BulkWindow::Mode::Fixed, "measured after drainage");
    share.picture(100000, now);
    auto limited = share.window(now);
    require(limited.limited(), "expected a file window during the picture");
    first.set_window(limited.bytes, true);
    first.finish();
    acknowledge();
    share.finish();
    auto start = share.window(now);
    first.set_window(start.bytes, start.limited());
    tick(1500);
    Transfer second(sender, receiver);
    auto applied = second.progress();
    require(!applied.sprog_fixed && applied.sprog_window == start.bytes, "restart threshold");
    auto initial = second.window();
    second.stream(5);
    require(second.window() > initial + 5 * 1280, "second file missed slow start");
    if (brief) {
        // A short second file ends before it can establish a path rate.
        auto p = second.progress();
        now += 1500ms + 5 * 40ms;
        share.update({}, {p.sprog_acked_bytes, microseconds(p.sprog_low_rtt), microseconds(p.sprog_srtt),
                          p.sprog_window, p.sprog_flight, p.sprog_losses}, now);
        second.finish();
        acknowledge();
        share.finish();
        require(share.window(now) == start, "unmeasured restart lost the previous threshold");
        return;
    }
    // The second transfer crosses a faster path. The old queue is
    // gone and the association can keep more than the old window in flight.
    auto threshold = start;
    now += 1500ms + 5 * 40ms;
    unsigned increases = 0;
    for (unsigned i = 0; i < 40 && increases < 2; ++i) {
        second.stream(1);
        now += 40ms;
        auto p = second.progress();
        share.update({}, {p.sprog_acked_bytes, microseconds(p.sprog_low_rtt), microseconds(p.sprog_srtt),
                          p.sprog_window, p.sprog_flight, p.sprog_losses}, now);
        auto next = share.window(now);
        require(!next.limited(), "no queue on faster path");
        if (next != threshold) {
            require(next.bytes == threshold.bytes + threshold.bytes / 2, "restart step");
            second.set_window(next.bytes, false);
            require(second.progress().sprog_window == next.bytes, "larger threshold applied");
            threshold = next;
            ++increases;
        }
    }
    require(increases == 2 && second.window() > start.bytes, "slow start on faster path");
    second.finish();
    acknowledge();
    // The second file ended without measuring capacity. A third file
    // must inherit its last threshold instead of growing without a bound.
    share.finish();
    auto retained = share.window(now);
    require(retained == threshold, "lost threshold after a queue-free transfer");
    // The request is unchanged, so the writer leaves SCTP alone.
    tick(1500);
    Transfer third(sender, receiver);
    auto progress = third.progress();
    std::cout << "Third file, window " << third.window() << ", threshold " << retained.bytes
              << ", reported " << progress.sprog_window << '\n';
    require(!progress.sprog_fixed && progress.sprog_window == std::max<size_t>(third.window(), retained.bytes),
            "third transfer threshold");
    third.stream(5);
    third.finish();
}
// A standing queue on the way out was already there before the file.
void join_busy_path(struct socket *sender, struct socket *receiver) {
    using namespace std::chrono;
    auto request = [](int short_at, bool reverse) {
        arc::BulkShare share;
        auto now = arc::Clock::time_point{} + 100s;
        for (int i = 0; i <= 3; ++i) {
            now += 1s;
            auto wait = i == 0 ? 0ms : i == short_at ? 39ms : 80ms;
            auto stamp = duration_cast<microseconds>(now.time_since_epoch() + 30s);
            share.received((stamp - 20ms - (reverse ? wait : 0ms)).count(), now);
            share.arrived(now, (stamp + 20ms + (reverse ? 0ms : wait)).count());
        }
        share.update({}, {}, now);
        return share.window(now);
    };
    for (int i = 1; i <= 3; ++i)
        require(request(i, false) == arc::BulkWindow{}, "one short delay rules out a standing queue");
    require(request(-1, true) == arc::BulkWindow{}, "reverse queue cannot release an upload");
    auto join = request(-1, false);
    require(!join.limited() && join.bytes == UINT32_MAX, "competing flow before the transfer");
    Transfer file(sender, receiver);
    file.set_window(12000, true);
    file.set_window(join.bytes, join.limited());
    auto applied = file.progress();
    require(!applied.sprog_fixed && applied.sprog_window == UINT32_MAX, "SCTP must start unrestricted");
    file.stream(6, 0, 80);
    require(file.window() > 12000 && file.progress().sprog_acked_bytes > applied.sprog_acked_bytes,
            "delivery beyond the previous share");
    file.finish();
}
void admission_probe(struct socket *sender, struct socket *receiver) {
    using namespace std::chrono;
    Transfer file(sender, receiver);
    file.set_window(128000, true);
    file.stream(18);
    auto before = file.progress();
    require(before.sprog_cwnd == 128000, "established window");
    file.apply(16000, SCTP_WINDOW_PROBE);
    file.stream(5);
    auto drained = file.progress();
    require(drained.sprog_probe == 16000 && !drained.sprog_fixed && drained.sprog_flight < 18000 &&
            drained.sprog_flight >= 16000 && drained.sprog_acked_bytes > before.sprog_acked_bytes,
            "admission probe must drain flight and still make progress");
    file.apply(0, SCTP_WINDOW_RESUME);
    auto resumed = file.progress();
    require(!resumed.sprog_probe && resumed.sprog_cwnd == before.sprog_cwnd &&
            resumed.sprog_threshold == before.sprog_threshold, "clean resume changed SCTP state");
    file.stream(4);
    require(file.progress().sprog_flight >= before.sprog_cwnd, "could not refill");
    const auto refilled = file.progress().sprog_cwnd;
    file.apply(64000, SCTP_WINDOW_THRESHOLD);
    require(file.progress().sprog_cwnd == refilled && file.progress().sprog_threshold == 64000,
            "threshold changed live window");
    file.apply(16000, SCTP_WINDOW_PROBE);
    file.stream(5);
    auto base = file.progress();
    file.stream(3, 1);
    auto lost = file.progress();
    require(lost.sprog_losses > base.sprog_losses && lost.sprog_cwnd < base.sprog_cwnd,
            "loss while probing");
    file.apply(refilled, SCTP_WINDOW_START);
    auto after = file.progress();
    require(after.sprog_cwnd == lost.sprog_cwnd && after.sprog_threshold == lost.sprog_threshold,
            "resume discarded loss");
    file.finish();
    acknowledge();
    require(wire.empty(), "outstanding ACK before isolated loss");
    file.apply(16000, SCTP_WINDOW_PROBE);
    file.write();
    file.lose_tail();
    file.apply(0, SCTP_WINDOW_RESUME);
    require(file.window() == 1280, "resume discarded timeout");
    file.stream(8);

    // End a transfer during its initial check. No path rate was confirmed.
    arc::BulkShare share;
    auto now = arc::Clock::time_point{} + 100s;
    for (unsigned i = 0; i < 10 && !share.window(now).limited(); ++i) {
        file.stream(1, 0, i < 4 ? 0 : 80);
        auto p = file.progress();
        now += 100ms;
        share.update({}, {p.sprog_acked_bytes, microseconds(p.sprog_low_rtt), microseconds(p.sprog_srtt),
                          p.sprog_window, p.sprog_flight, p.sprog_losses}, now);
    }
    auto probe = share.window(now);
    require(probe.mode == arc::BulkWindow::Mode::Probe, "missing trial");
    file.apply(probe.bytes, SCTP_WINDOW_PROBE);
    file.finish();
    acknowledge();
    require(file.progress().sprog_probe == probe.bytes, "trial ended early");
    share.finish();
    auto request = share.window(now);
    require(request.mode == arc::BulkWindow::Mode::Threshold && request.bytes == UINT32_MAX,
            "trial rate leaked into next transfer");
    file.apply(request.bytes, SCTP_WINDOW_THRESHOLD);
    auto idle = file.progress();
    require(!idle.sprog_fixed && !idle.sprog_probe && idle.sprog_threshold == UINT32_MAX,
            "stale admission cap");
    Transfer next(sender, receiver);
    next.stream(4);
    next.finish();
}
void run(struct socket *sender, struct socket *receiver) {
    rearm_during_expiry(sender, receiver);
    keep_timer(sender, receiver);
    full_interval(sender, receiver);
    restart_timer(sender, receiver);
    std::cout << "Lost records resent after a concurrent write, a clock step, a late timer poll and "
                 "steady traffic\n";
    fixed_window(sender, receiver);
    next_transfer(sender, receiver, false);
    next_transfer(sender, receiver, true);
    join_busy_path(sender, receiver);
    admission_probe(sender, receiver);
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
