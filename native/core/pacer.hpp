// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "feedback.hpp"
#include "repair_totals.hpp"
#include <set>

namespace arc::rtp {
// Each RTP source owns a sequence space and history. The session owns one
// transmission clock and one transport sequence space, including repairs.
class Pacer {
  public:
    struct Transmission {
        uint32_t primary, timestamp;
        size_t payload;
        bool original, last;
        uint16_t repaired;
        Time due, attempted, accepted;
        unsigned blocked = 0;
        bool dropped = false;
        // Only original payload was charged to the capture budget.
        size_t refund_bytes() const { return original && dropped ? payload : 0; }
    };
    struct Credit {
        double payload, discount;
    };
    // A source that needs a keyframe now, and the payload bytes that no longer
    // have to be sent.
    struct Refresh {
        uint32_t primary;
        size_t dropped;
    };

  private:
    struct Pending {
        Transmission info;
        rtc::PendingRtp datagram;
    };
    std::optional<Pending> pending;
    std::optional<std::pair<uint32_t, binary>> prepare(Time now);
    void discard_pending();
    void commit(uint32_t source, bool original, size_t payload, Time now, Credit *);
    struct Source {
        uint32_t repair_ssrc;
        unsigned repair_pt;
        History history;
        std::optional<uint64_t> last_copy;
        // Assigned at release, so waiting packets can be dropped without a gap.
        std::optional<uint16_t> sequence;
        std::deque<binary> waiting;
        size_t waiting_bytes = 0;
        // The newest keyframe. The receiver needs nothing before it.
        uint64_t key_first = 0, key_last = 0;
        size_t key_bytes = 0, repair_bytes = 0;
        // Nothing helps the receiver until the next keyframe.
        bool replacing = false;
    };
    struct Request {
        uint32_t primary;
        uint64_t position;
        size_t bytes;
    };
    std::map<uint32_t, Source> sources;
    std::deque<Request> repairs;
    RepairTotals totals;
    size_t waiting_packets = 0, queued_payload = 0;
    uint32_t next_source() const;
    // Whether a packet of this source waits for the socket.
    bool blocked(uint32_t primary) const {
        return pending && pending->info.original && pending->info.primary == primary;
    }
    void release_front(Source &, uint64_t copy);
    void repeat(uint32_t primary, Source &, uint64_t position);
    void remove_request(const Request &);
    void discard_repairs(uint32_t primary);
    size_t discard_waiting(uint32_t primary);
    std::set<std::pair<uint32_t, uint64_t>> requested;
    // When the last packet left, and which source it belongs to.
    Time release, last;
    std::optional<uint32_t> last_primary;
    double debt_bytes = 0, prior_bytes_per_second = 0;
    // Waiting media compared with a queue served at a steady rate. Positive
    // when less media has left than that queue would have sent.
    double behind_bytes = 0, prior_service = 0;
    bool media_waiting = false;
    // Bytes a late wake may add to the next train, and late time left over
    // that shortens the wait after it.
    double late_bytes = 0, unused_bytes = 0;

  public:
    // Pace and estimate against one origin, including in deterministic replays.
    explicit Pacer(Time start = Clock::now()) : release(start), last(start), feedback_log(start) {}
    Feedback feedback_log;
    void add(uint32_t primary, uint32_t repair, unsigned repair_pt);
    // Hide an idle track until its next keyframe. Preserve RTP numbering.
    size_t suspend(uint32_t primary, Time now);
    // The number of the next original packet, once the source had one.
    std::optional<uint16_t> next_sequence(uint32_t primary) const { return sources.at(primary).sequence; }
    // Retire one track without resetting the connection's send clock or
    // transport feedback. Return the unsent original payload for a refund.
    size_t retire(uint32_t primary, Time now);
    // The source with the least waiting data goes first. A small picture then
    // does not wait behind a large one of another display.
    void enqueue(binary packet);
    // Queues the repairs that the receiver asks for. When a keyframe costs the
    // path less, everything that waits is dropped and the source is returned.
    std::optional<Refresh> nack(Bytes request, Time now, std::chrono::milliseconds rtt);
    // The receiver asks for a keyframe. Nothing is returned when one is already
    // on its way, because the receiver wrote the request before it arrived.
    std::optional<Refresh> keyframe_requested(uint32_t primary);
    // Call before the packets of a keyframe are queued. Everything older that
    // still waits is dropped. Returns its payload bytes.
    size_t keyframe(uint32_t primary, std::span<const binary> packets);
    // Pictures before the next keyframe cannot be shown.
    bool replacing(uint32_t primary) const { return sources.at(primary).replacing; }
    // Reports have stopped coming. More pictures would wait behind the packets
    // that are stuck, and be old when they arrive. Capture pauses until the
    // next report.
    bool stalled(Time now) const { return last_primary && now > feedback_log.overdue(); }
    // Call before each wait. During a stall this repeats the last packet. The
    // report about it covers everything before it, and it shows the receiver
    // what is missing. Returns when to call again if nothing else happens.
    Time probe(Time now);
    size_t available_packets() const { return 4000 - waiting_packets; }
    bool waiting_for_socket() const { return pending && release == Time::max(); }
    bool sending_original() const { return pending && pending->info.original; }
    size_t queued_bytes() const { return queued_payload; }
    RepairTotals repair_totals() const { return totals; }
    bool empty() const { return !waiting_packets && repairs.empty(); }
    // When the last packet reached the receiver, apart from the constant delay
    // of the path.
    Time quiet_since() const { return last + feedback_log.queueing(); }
    // Check again after every wake. Media may continue once enough debt has
    // drained, even while a timer is still set for the rest of it.
    bool ready(Time now) const;
    // When to wake if nothing else happens. All debt has drained by then.
    Time due() const { return release; }
    void writable(Time now) {
        if (pending)
            release = now;
    }
    // A single owner services the due queue, feedback and capture. A blocked
    // datagram keeps its place until the next deadline. Destroying the
    // session cancels it. Only successful writes advance transport history.
    using Resolve = std::function<rtc::Track &(uint32_t)>;
    std::optional<Transmission> send(Time now, const Resolve &, Credit *credit = nullptr);
    // Immediate acceptance for deterministic replays and packet tests.
    // A due queue containing only over-budget repairs can drain without a send.
    std::optional<std::pair<uint32_t, binary>> take(Time now, Credit *credit = nullptr);
};
} // namespace arc::rtp
