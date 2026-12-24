// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <rtc/rtc.hpp>
#include <deque>
namespace arc {
enum class Admission { Accepted, Backpressure, Dropped };
using Channels = std::array<std::shared_ptr<rtc::DataChannel>, channels.size()>;
void configure_sctp();
Channels open_channels(rtc::PeerConnection &connection);

// One owner per direction. The producer retains reliable messages that
// receive Backpressure, and retries in order when the session loop drains.
class ChannelWriter {
    struct Pending {
        rtc::binary bytes;
        Clock::time_point created;
        bool owned;
        uint32_t slot;
    };
    Channels streams;
    std::array<std::deque<Pending>, channels.size()> pending;
    std::array<uint64_t, channels.size()> counts{};
    size_t queued = 0, bulk_cursor = 0;
    static size_t index(std::string_view label);
    size_t buffered() const;
    Admission enqueue(std::string_view label, std::string_view bytes, Clock::time_point now, bool owned,
                      uint32_t slot);
    void discard_slot(size_t channel, uint32_t slot);
    void discard(std::string_view label);

  public:
    static constexpr size_t capacity = 1024 * 1024;
    static constexpr size_t interactive_reserve = 64 * 1024;
    static constexpr std::chrono::milliseconds max_age{50};
    explicit ChannelWriter(Channels streams);
    Admission submit(std::string_view label, std::string_view bytes, Clock::time_point now);
    // Controller states share a channel. Replacing an old sample must
    // preserve pending samples for other controllers.
    Admission submit_gamepad(uint32_t slot, std::string_view bytes, Clock::time_point now);
    void discard_gamepad(uint32_t slot);
    // Control records such as SecureAttention share a channel with ordinary
    // session messages. Only the former expire when ownership changes.
    Admission submit_owned_control(std::string_view bytes, Clock::time_point now);
    // Retract records not yet handed to SCTP on loss of control.
    void discard_input();
    bool presence_open() const { return streams[index("presence")]->isOpen(); }
    void discard_presence() { discard("presence"); }
    void discard_transfers();
    bool pending_transfer(std::string_view label) const { return !pending[index(label)].empty(); }
    size_t backlog() const { return queued + buffered(); }
    size_t bulk_room() const {
        auto limit = capacity - interactive_reserve;
        return limit - std::min(limit, backlog());
    }
    uint64_t dispatched(std::string_view label) const { return counts[index(label)]; }
    // One session-loop turn. Return to input processing between bulk messages.
    size_t flush(Clock::time_point now);
};
} // namespace arc
