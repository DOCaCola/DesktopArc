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
    };
    struct Credit {
        double payload, discount;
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
    struct RepairWindow {
        struct Sample {
            Time at;
            uint64_t original, repair;
        };
        std::deque<Sample> samples;
        uint64_t original = 0, repair = 0;
        Time next_check{};
        bool limited = false;
        bool blocked(Time now);
        void sent(Time now, size_t bytes, bool retransmission);
    };
    struct Source {
        uint32_t repair_ssrc;
        unsigned repair_pt;
        History history;
        RepairWindow window;
    };
    struct Item {
        uint32_t primary;
        binary packet;
    };
    struct Request {
        uint32_t primary;
        uint16_t sequence;
        size_t bytes;
    };
    std::map<uint32_t, Source> sources;
    std::deque<Item> media;
    std::deque<Request> repairs;
    RepairTotals totals;
    size_t queued_payload = 0;
    void remove_request(const Request &);
    void discard_repairs(uint32_t primary);
    std::set<std::pair<uint32_t, uint16_t>> requested;
    Time release, last;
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
    void enqueue(binary packet);
    void nack(Bytes request, Time now, std::chrono::milliseconds rtt);
    size_t available_packets() const { return 4000 - media.size(); }
    bool waiting_for_socket() const { return pending && release == Time::max(); }
    bool sending_original() const { return pending && pending->info.original; }
    size_t queued_bytes() const { return queued_payload; }
    RepairTotals repair_totals() const { return totals; }
    bool empty() const { return media.empty() && repairs.empty(); }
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
