// SPDX-License-Identifier: MPL-2.0
// Hold the simulated network until the SCTP congestion window is full.
// Several complete file records and one control record must then compete.
// The control record waits for the first file, unless both sides support
// RFC 8260 and its stream has a higher priority.
#include "sctp_pair.hpp"
#include <chrono>
#include <optional>
#include <thread>
#include <utility>

namespace {
void run(struct socket *sender, struct socket *receiver, unsigned expected) {
    for (unsigned id = 1; id <= 4; ++id)
        send_record(sender, 2, uint8_t(id), chunk);
    send_record(sender, 0, 99, 32);
    unsigned files = 0, controls = 0, preceding = 0;
    for (unsigned turn = 0; turn < 1000 && files + controls < 5; ++turn) {
        deliver();
        usrsctp_handle_timers(10);
        std::array<uint8_t, chunk> payload;
        sctp_rcvinfo info{};
        socklen_t length = sizeof(info);
        unsigned type = 0;
        int flags = 0;
        auto count = usrsctp_recvv(receiver, payload.data(), payload.size(), nullptr, nullptr, &info, &length,
                                   &type, &flags);
        if (count < 0 && (errno == EWOULDBLOCK || errno == EAGAIN))
            continue;
        require(count > 0 && (flags & MSG_EOR) && type == SCTP_RECVV_RCVINFO, "incomplete record");
        if (info.rcv_sid == 0) {
            require(count == 32 && controls == 0, "control record");
            ++controls;
            preceding = files;
        } else {
            require(info.rcv_sid == 2 && count == chunk && files < 4, "file record");
            ++files;
        }
        for (ssize_t i = 0; i < count; ++i)
            require(payload[i] == (info.rcv_sid == 0 ? 99 : files), "order or payload corruption");
    }
    require(files == 4 && controls == 1, "incomplete delivery");
    std::cout << "Control delivered after " << preceding << " of 4 files\n";
    require(preceding == expected, "control waited too long");
}
// A packet can bring a message together with an acknowledgment that lets more
// of a file leave. The application must be able to read the message first.
std::optional<size_t> sent_before_reading;
void on_event(struct socket *sock, void *, int) {
    if (!sent_before_reading && (usrsctp_get_events(sock) & SCTP_EVENT_READ))
        sent_before_reading = wire.size();
}
void read_first(struct socket *host, struct socket *client) {
    for (unsigned id = 1; id <= 4; ++id)
        send_record(host, 2, uint8_t(id), chunk);
    // Every second packet is acknowledged at once. Stop where one still waits.
    auto packets = std::exchange(wire, {});
    do {
        require(!packets.empty(), "no delayed acknowledgment");
        wire.clear();
        auto &packet = packets.front();
        usrsctp_conninput(packet.to, packet.bytes.data(), packet.bytes.size(), 0);
        packets.pop_front();
    } while (!wire.empty() || packets.size() > 1);
    send_record(client, 0, 99, 32);
    require(wire.size() == 1, "one packet for the message");
    auto packet = std::move(wire.front());
    wire.clear();
    require(packet.bytes.at(12) == SCTP_SELECTIVE_ACK, "acknowledgment with the message");

    usrsctp_set_upcall(host, on_event, nullptr);
    usrsctp_conninput(packet.to, packet.bytes.data(), packet.bytes.size(), 0);
    usrsctp_set_upcall(host, nullptr, nullptr);
    require(sent_before_reading.has_value() && !wire.empty(), "a message and room for the file");
    std::cout << *sent_before_reading << " of " << wire.size() << " packets left before the message\n";
    require(!*sent_before_reading, "files left before the message");
}
void set(struct socket *sock, int option, uint32_t value) {
    sctp_assoc_value setting{SCTP_FUTURE_ASSOC, value};
    require(!usrsctp_setsockopt(sock, IPPROTO_SCTP, option, &setting, sizeof(setting)), "socket option");
}
template <typename T> void option(struct socket *sock, int name, T value) {
    require(!usrsctp_setsockopt(sock, IPPROTO_SCTP, name, &value, sizeof(value)), "SCTP socket option");
}
void interleave(struct socket *sock) {
    option(sock, SCTP_FRAGMENT_INTERLEAVE, 2);
    set(sock, SCTP_INTERLEAVING_SUPPORTED, 1);
    set(sock, SCTP_PLUGGABLE_SS, SCTP_SS_PRIORITY);
}
constexpr unsigned mtu = 1172;
void setup(struct socket *sock) {
    interleave(sock);
    option(sock, SCTP_NODELAY, 1);
    sctp_paddrparams path{};
    path.spp_flags = SPP_PMTUD_DISABLE;
    path.spp_pathmtu = mtu;
    option(sock, SCTP_PEER_ADDR_PARAMS, path);
}
void prioritize(struct socket *sock) {
    option(sock, SCTP_SS_VALUE, sctp_stream_value{SCTP_FUTURE_ASSOC, 2, UINT16_MAX});
    option(sock, SCTP_SS_VALUE, sctp_stream_value{SCTP_FUTURE_ASSOC, 0, 1});
}
sctp_progress progress(struct socket *sock) {
    sctp_progress state{};
    socklen_t size = sizeof(state);
    require(!usrsctp_getsockopt(sock, IPPROTO_SCTP, SCTP_PROGRESS, &state, &size), "SCTP progress");
    return state;
}
void read_record(struct socket *sock, uint8_t expected, size_t size) {
    std::array<uint8_t, 1200> payload;
    int flags = 0;
    sctp_rcvinfo info{};
    socklen_t length = sizeof(info);
    unsigned type = 0;
    auto n = usrsctp_recvv(sock, payload.data(), payload.size(), nullptr, nullptr, &info, &length,
                           &type, &flags);
    require(n == ssize_t(size) && (flags & MSG_EOR), "incomplete record");
    for (size_t i = 0; i < size; ++i)
        require(payload[i] == expected, "wrong record or content");
}
// Each test message fits in one I-DATA chunk. The stream ID follows
// the common header, chunk header and TSN.
unsigned stream(const Datagram &packet) {
    const auto &b = packet.bytes;
    require(b.at(12) == 64, "expected I-DATA");
    return b.at(20) * 256u + b.at(21);
}
void forward(Datagram &packet) {
    usrsctp_conninput(packet.to, packet.bytes.data(), packet.bytes.size(), 0);
}
// Leave a hole in the file stream. Selectively acknowledged keys stay
// in the sent queue behind that hole but must stop using the allowance.
void allowance(struct socket *sender, struct socket *receiver, bool acknowledge) {
    prioritize(sender);
    sctp_window limit{};
    limit.swin_mode = SCTP_WINDOW_PROBE;
    limit.swin_bytes = 1000;
    option(sender, SCTP_WINDOW, limit);
    send_record(sender, 2, 99, 1100);
    require(wire.size() == 1 && progress(sender).sprog_flight >= limit.swin_bytes, "file fills probe");
    auto held = std::exchange(wire, {});
    // A 45-byte key uses 65 bytes with its I-DATA header. The last
    // admitted key may cross the four-packet limit.
    constexpr unsigned allowed = (4 * mtu + 64) / 65;
    for (unsigned id = 1; id <= 90; ++id) {
        send_record(sender, 0, uint8_t(id), 45);
        if (!acknowledge && id > allowed) {
            require(wire.empty(), "unconfirmed keys exceeded the allowance");
            continue;
        }
        require(wire.size() == 1 && stream(wire.front()) == 0, "key blocked behind file hole");
        if (!acknowledge) {
            held.push_back(std::move(wire.front()));
            wire.pop_front();
            continue;
        }
        // Pass this key and its gap acknowledgment, withholding file retries.
        while (!wire.empty()) {
            auto packet = std::move(wire.front());
            wire.pop_front();
            if (packet.bytes.at(12) == SCTP_SELECTIVE_ACK || stream(packet) == 0)
                forward(packet);
            else
                held.push_back(std::move(packet));
        }
    }
    if (acknowledge)
        require(held.size() > 1, "expected file retransmission");
    wire = std::move(held);
    deliver();
    usrsctp_handle_timers(250);
    deliver();
    if (!acknowledge)
        read_record(receiver, 99, 1100);
    for (unsigned id = 1; id <= 90; ++id)
        read_record(receiver, uint8_t(id), 45);
    if (acknowledge)
        read_record(receiver, 99, 1100);
}
void timeout_order(struct socket *sender, struct socket *receiver) {
    prioritize(sender);
    set(sender, SCTP_MAX_BURST, 10);
    sctp_rtoinfo timer{};
    timer.srto_min = 160;
    timer.srto_initial = 200;
    timer.srto_max = 800;
    option(sender, SCTP_RTOINFO, timer);
    sctp_sack_info ack{};
    ack.sack_freq = 1;
    ack.sack_delay = 20;
    option(receiver, SCTP_DELAYED_SACK, ack);

    // Grow the congestion window enough to lose the whole flight at once.
    for (int i = 0; i < 80; ++i)
        send_record(sender, 2, 99, 1100);
    deliver();
    for (int i = 0; i < 80; ++i)
        read_record(receiver, 99, 1100);
    deliver();
    require(!progress(sender).sprog_flight && wire.empty(), "warm-up not drained");
    for (int i = 1; i <= 10; ++i)
        send_record(sender, 2, uint8_t(i), 1100);
    send_record(sender, 0, 77, 20);
    require(wire.size() == 11, "incomplete flight");
    for (unsigned i = 0; i < wire.size(); ++i)
        require(stream(wire[i]) == (i == 10 ? 0u : 2u), "initial flight order");
    wire.clear();

    // usrsctp checks elapsed wall time as well as the timer wheel.
    for (int i = 0; i < 200 && wire.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        usrsctp_handle_timers(10);
    }
    require(progress(sender).sprog_cwnd == mtu + 12 && wire.size() == 1, "one packet after timeout");
    require(stream(wire.front()) == 0, "lost key behind file retransmissions");
    auto retry = std::move(wire.front());
    wire.pop_front();
    forward(retry);
    read_record(receiver, 77, 20);
    require(wire.size() == 1 && wire.front().bytes.at(12) == SCTP_SELECTIVE_ACK, "key acknowledgment");
    auto sack = std::move(wire.front());
    wire.pop_front();
    forward(sack);
    require(!wire.empty() && stream(wire.front()) == 2, "file did not resume on first acknowledgment");
    deliver();
    for (int i = 1; i <= 10; ++i)
        read_record(receiver, uint8_t(i), 1100);
    require(!progress(sender).sprog_flight, "file did not recover");
}
} // namespace
int main() try {
    with_pair([](auto sender, auto receiver) { run(sender, receiver, 1); });
    with_pair(read_first);
    with_pair(
        [](auto sender, auto receiver) {
            sctp_stream_value file{SCTP_FUTURE_ASSOC, 2, 1};
            require(!usrsctp_setsockopt(sender, IPPROTO_SCTP, SCTP_SS_VALUE, &file, sizeof(file)), "priority");
            run(sender, receiver, 0);
        },
        interleave);
    for (bool reverse : {false, true}) {
        with_pair([&](auto a, auto b) { allowance(reverse ? b : a, reverse ? a : b, true); }, setup);
        with_pair([&](auto a, auto b) { allowance(reverse ? b : a, reverse ? a : b, false); }, setup);
        with_pair([&](auto a, auto b) { timeout_order(reverse ? b : a, reverse ? a : b); }, setup);
    }
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
