// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "rtp.hpp"

namespace arc::rtp {
// Sender reports and receiver reference time reports carry an NTP timestamp.
// Match responses to outstanding timestamps and measure elapsed time locally,
// so a wall clock adjustment cannot change a recovery deadline.
class Reports {
    struct Pending {
        uint32_t token;
        Time sent;
    };
    std::deque<Pending> pending;
    uint32_t local;
    uint32_t sent_packets = 0, sent_bytes = 0, last_timestamp = 0;
    Time last_send{};
    std::optional<int64_t> highest;
    int64_t first = 0, prior_expected = 0, received = 0, prior_received = 0;
    std::optional<int64_t> previous_transit;
    double jitter = 0;
    binary reply;
    Time reference_arrival{};
    bool sender_due = false, empty_due = false;
    Time last_report{};
    void stamp(binary &packet, size_t offset, Time now);
    void sample(uint32_t token, uint32_t delay, Time now);

  public:
    explicit Reports(uint32_t id) : local(id) {}
    std::optional<std::chrono::milliseconds> rtt;
    void sent(uint32_t timestamp, size_t size, Time now);
    void arrival(uint16_t sequence, uint32_t timestamp, Time now);
    binary sender_report(Time now);
    binary empty_report() const;
    binary receiver_reference(Time now);
    void refresh_reference(binary &packet, Time now);
    binary process(Bytes packet, Time now, uint32_t primary);
    // Sender side. Keep the latest receiver reference while the socket
    // is full. Stamp reports on admission and include time spent waiting.
    bool handle_feedback(Bytes packet, Time arrival);
    void request_report() { sender_due = true; }
    void suspend() {
        pending.clear();
        reply.clear();
        sender_due = empty_due = false;
        rtt.reset();
    }
    // Call while a picture waits for its turn and nothing else is left to send.
    // A radio that hears nothing for some time may sleep, and then holds the
    // picture until its next beacon. After 20 ms of silence the next flush sends
    // an empty report. Returns when to call again.
    Time keep_awake(Time now, Time quiet_since);
    bool flush(rtc::Track &track, Time now);
};
} // namespace arc::rtp
