// SPDX-License-Identifier: MPL-2.0
#include "channels.hpp"
namespace arc {
namespace {
bool bulk(std::string_view label) {
    return label == "files" || label == "clipboard";
}
bool pointer(std::string_view label) {
    return label == "cursor" || label == "cursor-pos";
}
} // namespace
void configure_sctp() {
    rtc::SctpSettings settings;
    settings.sendBufferSize = ChannelWriter::capacity;
    settings.minRetransmitTimeout = std::chrono::milliseconds(300);
    rtc::SetSctpSettings(settings);
}
Channels open_channels(rtc::PeerConnection &connection) {
    Channels result;
    for (size_t i = 0; i < channels.size(); i++) {
        rtc::DataChannelInit init;
        // Interactive messages pass bulk data that SCTP already holds.
        if (bulk(channels[i].label))
            init.priority = 128;
        if (channels[i].unreliable) {
            init.reliability.unordered = true;
            init.reliability.maxRetransmits = 0;
        }
        result[i] = connection.createDataChannel(std::string(channels[i].label), init);
    }
    return result;
}
ChannelWriter::ChannelWriter(rtc::PeerConnection &connection, Channels values)
    : ChannelWriter(connection, std::move(values), [&connection] { return connection.sctpProgress(); }) {}
ChannelWriter::ChannelWriter(rtc::PeerConnection &connection, Channels values,
                             std::function<rtc::SctpProgress()> progress)
    : connection(connection), streams(std::move(values)), measure(std::move(progress)) {
    for (size_t i = 0; i < channels.size(); ++i)
        if (streams[i]->label() != channels[i].label)
            throw std::invalid_argument("unexpected data channel order");
}
size_t ChannelWriter::buffered() const {
    size_t total = 0;
    for (const auto &stream : streams)
        total += stream->bufferedAmount();
    return total;
}
bool ChannelWriter::bulk_waiting() const {
    size_t bytes = bulk_sent;
    for (size_t i = 0; i < channels.size(); ++i)
        if (bulk(channels[i].label))
            for (const auto &message : pending[i])
                bytes += message.bytes.size();
    return bytes > interactive_reserve;
}
std::optional<double> ChannelWriter::share_path(VideoProgress video, Clock::time_point now) {
    if (!bulk_waiting())
        return {};
    auto path = measure();
    // The rest can be interactive messages.
    if (path.bytesPending <= interactive_reserve)
        bulk_sent = 0;
    share.update(video, {path.bytesAcknowledged, path.lowestRoundTrip, path.roundTrip, path.window, path.flight, path.losses},
                 now);
    return share.video_limit();
}
size_t ChannelWriter::index(std::string_view label) {
    auto entry = std::ranges::find(channels, label, &Channel::label);
    if (entry == channels.end())
        throw std::invalid_argument("unknown data channel");
    return static_cast<size_t>(entry - channels.begin());
}
Admission ChannelWriter::submit(std::string_view label, std::string_view bytes, Clock::time_point now) {
    return enqueue(label, bytes, now, false, 0);
}
Admission ChannelWriter::submit_owned_control(std::string_view bytes, Clock::time_point now) {
    return enqueue("control", bytes, now, true, 0);
}
Admission ChannelWriter::submit_gamepad(uint32_t slot, std::string_view bytes, Clock::time_point now) {
    if (slot >= max_gamepads)
        throw std::invalid_argument("invalid gamepad index");
    return enqueue("gamepad", bytes, now, true, slot);
}
void ChannelWriter::discard_gamepad(uint32_t slot) {
    discard_slot(index("gamepad"), slot);
}
void ChannelWriter::discard_slot(size_t channel, uint32_t slot) {
    auto &queue = pending[channel];
    auto it = std::ranges::find(queue, slot, &Pending::slot);
    if (it != queue.end()) {
        queued -= std::max<size_t>(1, it->bytes.size());
        queue.erase(it);
    }
}
Admission ChannelWriter::enqueue(std::string_view label, std::string_view bytes, Clock::time_point now,
                                 bool owned, uint32_t slot) {
    auto i = index(label);
    if (bytes.size() > streams[i]->maxMessageSize() || bytes.size() > channels[i].max_message)
        throw std::length_error("data channel message too large");
    auto &queue = pending[i];
    // Count empty protocol messages against the byte limit too.
    auto cost = std::max<size_t>(1, bytes.size());
    if (channels[i].unreliable && !queue.empty())
        discard_slot(i, slot);
    if (bulk(label) ? cost > bulk_room() : backlog() + cost > capacity)
        return channels[i].unreliable ? Admission::Dropped : Admission::Backpressure;
    auto raw = std::as_bytes(std::span(bytes));
    queue.push_back({rtc::binary(raw.begin(), raw.end()), now, owned, slot, submitted++});
    queued += cost;
    return Admission::Accepted;
}
bool ChannelWriter::ready(std::string_view label, size_t bytes) {
    // One packet. A path that confirms less than this gets no more.
    constexpr size_t packet = 1200, chunk_header = 20;
    const auto i = index(label);
    if (!pending[i].empty() || streams[i]->bufferedAmount() || bytes > streams[i]->maxMessageSize() ||
        backlog() + bytes > capacity)
        return false;
    auto &sent = unconfirmed[i];
    if (sent.empty())
        return true;
    const auto queue = connection.sctpQueue();
    // A lost position is never confirmed. It leaves this list once SCTP holds
    // nothing, or once later messages were confirmed.
    std::erase_if(sent, [&](const auto &message) {
        return !queue.bytesPending || message.end <= queue.bytesAcknowledged;
    });
    size_t waiting = 0;
    for (const auto &message : sent)
        waiting += message.bytes + chunk_header;
    return waiting < packet;
}
void ChannelWriter::discard_input() {
    std::erase_if(pending[index("control")], [&](const Pending &record) {
        if (record.owned)
            queued -= std::max<size_t>(1, record.bytes.size());
        return record.owned;
    });
    for (auto label : {"input", "pointer", "pen", "gamepad"})
        discard(label);
}
void ChannelWriter::discard_transfers() {
    discard("clipboard");
    discard("files");
}
void ChannelWriter::discard(std::string_view label) {
    auto &queue = pending[index(label)];
    for (auto &entry : queue)
        queued -= std::max<size_t>(1, entry.bytes.size());
    queue.clear();
}
bool ChannelWriter::can_dispatch_bulk(Clock::time_point now) {
    const auto queue = connection.sctpQueue();
    using namespace std::chrono_literals;
    if (!sampled || now - *sampled >= 20ms) {
        if (sampled) {
            const auto delivered = queue.bytesAcknowledged - acknowledged;
            const auto span = std::chrono::duration<double>(now - *sampled).count();
            supply = std::max(supply * 3 / 4, size_t(delivered * 0.010 / span));
        }
        acknowledged = queue.bytesAcknowledged;
        sampled = now;
    }
    // A slow-start threshold may be unlimited. Use the actual window
    // and account for packets already flying when a check starts.
    auto usable = queue.cwnd;
    if (queue.fixed)
        usable = std::min(usable, queue.fixed);
    if (queue.probe)
        usable = std::min(usable, queue.probe);
    const auto limit = std::max(supply, 2 * std::max(usable, queue.flight));
    if (queue.bytesPending < limit)
        return true;
    // An ACK can arrive between inspecting the window and subscribing.
    return connection.sctpQueue(limit).bytesPending < limit;
}

size_t ChannelWriter::flush(Clock::time_point now) {
    if (bulk_waiting())
        bulk_active = now;
    else if (now - bulk_active >= std::chrono::seconds(1))
        share.finish();
    if (auto next = share.window(now); next != window) {
        window = next;
        using Mode = rtc::SctpWindowMode;
        switch (window.mode) {
        case BulkWindow::Mode::Fixed: connection.setSctpWindow(window.bytes, Mode::Fixed); break;
        case BulkWindow::Mode::Threshold: connection.setSctpWindow(window.bytes, Mode::Threshold); break;
        case BulkWindow::Mode::Probe: connection.setSctpWindow(window.bytes, Mode::Probe); break;
        case BulkWindow::Mode::Resume: connection.setSctpWindow(0, Mode::Resume); break;
        case BulkWindow::Mode::Start: connection.setSctpWindow(window.bytes, Mode::Start); break;
        }
    }
    size_t sent = 0;
    auto dispatch = [&](size_t i) {
        auto &queue = pending[i];
        auto message = std::move(queue.front());
        queue.pop_front();
        queued -= std::max<size_t>(1, message.bytes.size());
        if (bulk(channels[i].label))
            bulk_sent += message.bytes.size();
        if (channels[i].unreliable && now - message.created >= max_age)
            return;
        if (!streams[i]->isOpen())
            throw std::runtime_error("data channel closed");
        const auto size = message.bytes.size();
        // Even a false result transfers ownership to libdatachannel.
        streams[i]->send(std::move(message.bytes));
        if (pointer(channels[i].label)) {
            const auto queue = connection.sctpQueue();
            unconfirmed[i].push_back({queue.bytesAcknowledged + queue.bytesPending + buffered(), size});
        }
        ++counts[i];
        ++sent;
    };
    auto oldest = [&] {
        size_t next = channels.size();
        for (size_t i = 0; i < channels.size(); ++i)
            if (!bulk(channels[i].label) && !pending[i].empty() && !streams[i]->bufferedAmount() &&
                (next == channels.size() || pending[i].front().order < pending[next].front().order))
                next = i;
        return next;
    };
    for (size_t i; (i = oldest()) != channels.size();)
        dispatch(i);
    // Offer one bulk record per turn once SCTP took the last one. Alternate
    // active bulk streams to avoid starvation.
    for (size_t n = 0; !buffered() && n < channels.size(); ++n) {
        auto i = (bulk_cursor + n) % channels.size();
        if (bulk(channels[i].label) && !pending[i].empty()) {
            if (!can_dispatch_bulk(now))
                break;
            dispatch(i);
            bulk_cursor = (i + 1) % channels.size();
            break;
        }
    }
    return sent;
}
} // namespace arc
