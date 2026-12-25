// SPDX-License-Identifier: MPL-2.0
// Hold the simulated network until the SCTP congestion window is full.
// Several complete file records and one control record must then compete.
// The control record waits for the first file, unless both sides support
// RFC 8260 and its stream has a higher priority.
#include "sctp_pair.hpp"
#include <optional>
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
        [](auto sock) {
            int level = 2;
            require(!usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_FRAGMENT_INTERLEAVE, &level, sizeof(level)),
                    "interleaving level");
            set(sock, SCTP_INTERLEAVING_SUPPORTED, 1);
            set(sock, SCTP_PLUGGABLE_SS, SCTP_SS_PRIORITY);
        });
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
