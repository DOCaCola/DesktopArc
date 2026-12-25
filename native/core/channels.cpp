// SPDX-License-Identifier: MPL-2.0
#include "channels.hpp"
namespace arc {
namespace {
bool bulk(std::string_view label) {
    return label == "files" || label == "clipboard";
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
ChannelWriter::ChannelWriter(Channels values) : streams(std::move(values)) {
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
    for (size_t i = 0; i < channels.size(); ++i)
        if (bulk(channels[i].label) && !pending[i].empty())
            return true;
    return false;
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
    if (bytes.size() > streams[i]->maxMessageSize() || bytes.size() > max_channel_message)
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
size_t ChannelWriter::flush(Clock::time_point now) {
    if (bulk_waiting())
        bulk_active = now;
    else if (now - bulk_active >= std::chrono::seconds(1))
        share.finish();
    size_t sent = 0;
    auto dispatch = [&](size_t i) {
        auto &queue = pending[i];
        auto message = std::move(queue.front());
        queue.pop_front();
        queued -= std::max<size_t>(1, message.bytes.size());
        if (channels[i].unreliable && now - message.created >= max_age)
            return;
        if (!streams[i]->isOpen())
            throw std::runtime_error("data channel closed");
        // Even a false result transfers ownership to libdatachannel.
        streams[i]->send(std::move(message.bytes));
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
            dispatch(i);
            bulk_cursor = (i + 1) % channels.size();
            break;
        }
    }
    return sent;
}
} // namespace arc
