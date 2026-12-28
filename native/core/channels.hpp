// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "bulk_share.hpp"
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
        uint64_t order;
    };
    rtc::PeerConnection &connection;
    Channels streams;
    std::function<rtc::SctpProgress()> measure;
    std::array<std::deque<Pending>, channels.size()> pending;
    std::array<uint64_t, channels.size()> counts{};
    // Pointer messages in SCTP. The end counts all bytes that SCTP accepted
    // on this connection up to and including the message.
    struct Unconfirmed {
        uint64_t end;
        size_t bytes;
    };
    std::array<std::deque<Unconfirmed>, channels.size()> unconfirmed;
    size_t queued = 0, bulk_cursor = 0;
    uint64_t submitted = 0;
    BulkShare share;
    BulkWindow window;
    // Handed to SCTP since it was last found almost empty. It holds up to 1 MiB
    // of a transfer after the last message left here.
    size_t bulk_sent = 0;
    // Independent of the rate controller. Keep a small supply for the
    // producer's next turn when acknowledgments arrive in batches.
    size_t supply = 0;
    uint64_t acknowledged = 0;
    std::optional<Clock::time_point> sampled;
    bool can_dispatch_bulk(Clock::time_point now);
    Clock::time_point bulk_active{};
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
    ChannelWriter(rtc::PeerConnection &connection, Channels streams);
    ChannelWriter(rtc::PeerConnection &, Channels, std::function<rtc::SctpProgress()>);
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
    // True if a pointer message of this size would leave at once. SCTP cannot
    // replace a message, so the caller keeps the latest one until then.
    bool ready(std::string_view label, size_t bytes);
    void discard_transfers();
    // Terminal replies survive a change of input owner. Drop only the
    // previous grant's data that has not been handed to SCTP yet.
    Admission submit_file_result(std::string_view bytes, Clock::time_point now) {
        return enqueue("files", bytes, now, false, 1);
    }
    void discard_files() {
        std::erase_if(pending[index("files")], [&](const Pending &record) {
            if (record.slot)
                return false;
            queued -= std::max<size_t>(1, record.bytes.size());
            return true;
        });
    }
    void discard_clipboard() { discard("clipboard"); }
    Admission submit_presence(uint32_t participant, std::string_view bytes, Clock::time_point now) {
        return enqueue("presence", bytes, now, false, participant);
    }
    bool pending_transfer(std::string_view label) const { return !pending[index(label)].empty(); }
    size_t backlog() const { return queued + buffered(); }
    size_t bulk_room() const {
        constexpr auto ceiling = capacity - interactive_reserve;
        const auto room = ceiling - std::min(ceiling, backlog());
        const auto target = std::max<size_t>(supply, 64 * 1024 + 256);
        size_t waiting = 0;
        for (auto label : {"files", "clipboard"}) {
            const auto i = index(label);
            waiting += streams[i]->bufferedAmount();
            for (const auto &msg : pending[i])
                waiting += std::max<size_t>(1, msg.bytes.size());
        }
        // An indivisible offer or clipboard item must fit in an empty queue.
        return std::min(room, waiting ? target - std::min(target, waiting)
                                      : std::max(target, max_channel_message));
    }
    uint64_t dispatched(std::string_view label) const { return counts[index(label)]; }
    // Files and the clipboard, here or in SCTP. Their acknowledgments are too
    // small to fill a path.
    bool bulk_waiting() const;
    // Measures the path while bulk messages wait and keeps its queue short. A
    // host calls this after each feedback report on its video, and both sides
    // call it every 100 ms without one. Returns the highest video estimate in
    // bits per second once the two share a full path.
    std::optional<double> share_path(VideoProgress video, Clock::time_point now);
    // Call for a clock message with the other side's time.
    void received(uint64_t sent_us, Clock::time_point now) { share.received(sent_us, now); }
    // Call when the other side tells when a message from here arrived there.
    void arrived(Clock::time_point sent, uint64_t received_us) { share.arrived(sent, received_us); }
    // Call for each picture with its size.
    void picture(size_t bytes, Clock::time_point now) { share.picture(bytes, now); }
    // One session-loop turn. Interactive messages leave in the order of their
    // submission. Return to input processing between bulk messages.
    size_t flush(Clock::time_point now);
};
} // namespace arc
