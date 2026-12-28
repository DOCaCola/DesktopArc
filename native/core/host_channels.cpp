// SPDX-License-Identifier: MPL-2.0
#include "host_channels.hpp"
#include "channels.hpp"
#include "audio.hpp"
#include "rtp.hpp"
#include <deque>
#include <map>
#include <mutex>
#include <utility>

namespace arc::direct {
namespace pb = desktoparc::v1;
struct HostChannels::Inbox {
    std::mutex mutex;
    struct Control {
        std::string bytes;
        bool layout;
    };
    std::deque<Control> messages;
    std::deque<std::string> clipboard;
    std::optional<TransportSocket::Files> files;
    size_t clipboard_bytes = 0;
    size_t pending_layouts = 0;
    std::optional<TransportSocket::Departure> departure;
    size_t pending = 0;
    bool media_ready = false;
    std::optional<pb::DisplayRequest> reselect;
    std::deque<pb::DisplayStatus> layouts;
    size_t layout_bytes = 0;
    struct Point {
        Clock::time_point at;
        std::string bytes;
    };
    std::map<uint32_t, Point> pointers;

    void push(TransportSocket::Update event) {
        std::lock_guard lock(mutex);
        if (auto file = std::get_if<TransportSocket::Files>(&event)) {
            if (file->bytes.empty())
                files.reset();
            else if (files || file->bytes.size() > max_channel_message)
                throw std::length_error("unexpected file packet");
            else
                files = std::move(*file);
        } else if (auto packet = std::get_if<TransportSocket::Clipboard>(&event)) {
            if (packet->bytes.empty()) {
                clipboard.clear();
                clipboard_bytes = 0;
            } else {
                if (clipboard_bytes + packet->bytes.size() > ChannelWriter::capacity)
                    throw std::length_error("clipboard channel queue full");
                clipboard_bytes += packet->bytes.size();
                clipboard.push_back(std::move(packet->bytes));
            }
        } else if (auto request = std::get_if<pb::DisplayRequest>(&event)) {
            reselect = std::move(*request);
        } else if (std::holds_alternative<TransportSocket::MediaReady>(event)) {
            media_ready = true;
        } else if (auto end = std::get_if<TransportSocket::Departure>(&event)) {
            departure = std::move(*end);
        } else if (auto message = std::get_if<pb::ControlMessage>(&event)) {
            auto bytes = message->SerializeAsString();
            if (bytes.empty() || bytes.size() > max_channel_message ||
                pending + bytes.size() > ChannelWriter::capacity)
                throw std::length_error("host control queue full");
            if (message->has_display_status()) {
                // A shrink followed immediately by a reactivation must still
                // cancel pictures queued under the previous selection.
                layout_bytes += message->display_status().ByteSizeLong();
                if (layout_bytes > ChannelWriter::capacity)
                    throw std::length_error("host display queue full");
                layouts.push_back(message->display_status());
            }
            if (message->has_participants()) {
                auto &members = message->participants().participants();
                std::erase_if(pointers, [&](auto &entry) {
                    return std::ranges::none_of(
                        members, [&](auto &peer) { return peer.id() == entry.first && !peer.owns_input(); });
                });
            }
            pending += bytes.size();
            messages.push_back({std::move(bytes), message->has_audio_format()});
            pending_layouts += message->has_audio_format();
        } else {
            auto &pointer = std::get<pb::ParticipantPointer>(event);
            pointers[pointer.participant()] = {Clock::now(), pointer.SerializeAsString()};
        }
    }
};

HostChannels::HostChannels(TransportSocket &socket, std::shared_ptr<SessionWake> wake)
    : inbox(std::make_shared<Inbox>()), stream(socket), closing(socket.closed()),
      notify_close(closing, [wake] { wake->notify(); }) {
    stream.on_session_update([queue = inbox, wake = std::move(wake)](auto event) {
        try {
            queue->push(std::move(event));
            wake->notify();
        } catch (...) {
            wake->fail(std::current_exception());
        }
    });
}

std::optional<pb::DisplayStatus> HostChannels::take_layout() {
    std::lock_guard lock(inbox->mutex);
    if (inbox->layouts.empty())
        return {};
    auto layout = std::move(inbox->layouts.front());
    inbox->layouts.pop_front();
    inbox->layout_bytes -= layout.ByteSizeLong();
    return layout;
}
std::optional<pb::DisplayRequest> HostChannels::take_reselection() {
    std::lock_guard lock(inbox->mutex);
    return std::exchange(inbox->reselect, {});
}
bool HostChannels::take_media_ready() {
    std::lock_guard lock(inbox->mutex);
    return std::exchange(inbox->media_ready, false);
}
void HostChannels::forward(const pb::ControlMessage &message) {
    stream.forward_control(message);
}
void HostChannels::negotiate_audio(std::shared_ptr<rtc::Track> track, const rtc::Description &answer) {
    using Direction = rtc::Description::Direction;
    auto local = track->description();
    for (int i = 0; i < answer.mediaCount(); ++i) {
        auto section = answer.media(i);
        auto entry = std::get_if<const rtc::Description::Media *>(&section);
        if (!entry || (*entry)->mid() != local.mid())
            continue;
        const auto &remote = **entry;
        if (remote.isRemoved() ||
            (remote.direction() != Direction::SendRecv && remote.direction() != Direction::RecvOnly) ||
            (local.direction() != Direction::SendRecv && local.direction() != Direction::SendOnly))
            break;
        auto outgoing = local.getSSRCs();
        auto incoming = remote.getSSRCs();
        bool duplex = remote.direction() == Direction::SendRecv && local.direction() == Direction::SendRecv;
        if (remote.type() != "audio" || outgoing.size() != 1 || (duplex && incoming.size() != 1))
            throw std::invalid_argument("invalid audio track");
        for (auto pt : remote.payloadTypes()) {
            auto opus = [](auto codec) {
                return codec && codec->clockRate == audio::sample_rate &&
                       (codec->format == "opus" || codec->format == "OPUS");
            };
            if (!opus(remote.rtpMap(pt)) || !opus(local.rtpMap(pt)))
                continue;
            if (!sound || sound->track != track || sound->source != outgoing.front() ||
                sound->payload_type != pt) {
                sound.emplace(std::move(track), outgoing.front(), pt);
            }
            if (!duplex)
                microphone.reset();
            else if (!microphone || microphone->source != incoming.front() ||
                     microphone->payload_type != unsigned(pt))
                microphone = Microphone{incoming.front(), unsigned(pt), {}};
            return;
        }
        throw std::invalid_argument("missing Opus format");
    }
    sound.reset();
    microphone.reset();
}
void HostChannels::send_audio(const arc::ipc::Frame &frame) {
    if (!sound)
        return;
    if (frame.kind == arc::ipc::Kind::AudioFormat) {
        pb::ControlMessage message;
        if (frame.data.size() > max_channel_message ||
            !message.mutable_audio_format()->ParseFromArray(frame.data.data(), int(frame.data.size())))
            throw std::invalid_argument("invalid host audio layout");
        sound->sender.discard();
        inbox->push(std::move(message));
        return;
    }
    if (frame.kind != arc::ipc::Kind::Audio || frame.data.empty() || frame.data.size() > audio::packet_capacity)
        throw std::invalid_argument("invalid host audio packet");
    auto timestamp = sound->timestamp;
    sound->timestamp += audio::frame_samples;
    {
        // Never send a packet ahead of a layout still queued behind other
        // controls. Do not accumulate stale sound while SCTP is blocked.
        std::lock_guard lock(inbox->mutex);
        if (inbox->pending_layouts)
            return;
    }
    if (sound->track->isOpen()) {
        auto bytes = std::as_bytes(std::span(frame.data));
        auto now = Clock::now();
        bool waiting = sound->sender.waiting();
        sound->sender.enqueue({bytes.begin(), bytes.end()}, timestamp, now);
        if (!waiting)
            sound->sender.flush(*sound->track, now);
    }
}
bool HostChannels::resume_audio() {
    return !sound || sound->sender.flush(*sound->track, Clock::now());
}
bool HostChannels::receive_microphone(rtc::Track &track) {
    auto message = track.receive();
    if (!message)
        return false;
    auto bytes = std::get_if<rtc::binary>(&*message);
    if (!microphone || !bytes)
        return true;
    auto packet = rtp::Packet::parse(*bytes);
    if (!packet || packet->ssrc != microphone->source || packet->pt != microphone->payload_type ||
        packet->payload.empty() || packet->payload.size() > arc::ipc::microphone_packet_limit)
        return true;
    auto &sequence = microphone->sequence;
    if (sequence && int16_t(packet->sequence - *sequence) <= 0)
        return true;
    sequence = packet->sequence;
    // Control and RTP can cross in flight. The service checks each packet
    // against current input ownership and the live microphone grant.
    stream.microphone(packet->payload);
    return true;
}
bool HostChannels::files(rtc::DataChannel &channel) {
    if (pending_files.empty())
        if (auto next = channel.receive()) {
            auto bytes = std::get_if<rtc::binary>(&*next);
            if (!bytes || bytes->empty() || bytes->size() > max_channel_message)
                throw std::invalid_argument("invalid file packet");
            pending_files.assign(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        }
    bool work = false;
    if (!pending_files.empty() && stream.files(pending_files)) {
        pending_files.clear();
        work = true;
    }
    std::optional<TransportSocket::Files> packet;
    {
        std::lock_guard lock(inbox->mutex);
        if (!inbox->files || channel.bufferedAmount() > 128 * 1024)
            return work;
        packet = std::exchange(inbox->files, {});
    }
    channel.sendBuffer(packet->bytes);
    stream.files_consumed(packet->grant);
    return true;
}
bool HostChannels::clipboard(rtc::DataChannel &channel) {
    if (pending_clipboard.empty())
        if (auto next = channel.receive()) {
            auto bytes = std::get_if<rtc::binary>(&*next);
            if (!bytes || bytes->empty() || bytes->size() > 65536 + 512)
                throw std::invalid_argument("invalid clipboard packet");
            pending_clipboard.assign(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        }
    bool work = false;
    if (!pending_clipboard.empty() && stream.clipboard(pending_clipboard)) {
        pending_clipboard.clear();
        work = true;
    }
    std::string packet;
    {
        std::lock_guard lock(inbox->mutex);
        if (inbox->clipboard.empty() || channel.bufferedAmount() > 128 * 1024)
            return work;
        packet = std::move(inbox->clipboard.front());
        inbox->clipboard.pop_front();
        inbox->clipboard_bytes -= packet.size();
    }
    desktoparc::v1::ClipboardMessage message;
    if (!message.ParseFromString(packet))
        throw std::invalid_argument("invalid host clipboard packet");
    channel.sendBuffer(packet);
    if (message.has_chunk())
        stream.clipboard_consumed();
    return true;
}
bool HostChannels::receive_presence(rtc::DataChannel &channel) {
    auto packet = channel.receive();
    if (!packet)
        return false;
    pb::PresencePointer point;
    auto bytes = std::get_if<rtc::binary>(&*packet);
    if (!bytes || bytes->size() > 64 * 1024 || !point.ParseFromArray(bytes->data(), int(bytes->size())))
        throw std::invalid_argument("invalid pointer presence");
    stream.presence(point);
    return true;
}
bool HostChannels::flush(rtc::DataChannel &control, rtc::DataChannel *presence) {
    std::unique_lock lock(inbox->mutex);
    if (inbox->departure) {
        auto bye = std::move(inbox->departure->signal);
        ended = true;
        lock.unlock();
        stream.send(bye);
        return false;
    }
    if (!inbox->messages.empty()) {
        if (control.bufferedAmount())
            return false;
        auto message = std::move(inbox->messages.front());
        inbox->messages.pop_front();
        inbox->pending -= message.bytes.size();
        inbox->pending_layouts -= message.layout;
        lock.unlock();
        control.sendBuffer(message.bytes);
        return true;
    }
    if (inbox->pointers.empty() || !presence || !presence->isOpen() || presence->bufferedAmount())
        return false;
    auto point = inbox->pointers.extract(inbox->pointers.begin());
    lock.unlock();
    if (Clock::now() - point.mapped().at < ChannelWriter::max_age)
        presence->sendBuffer(point.mapped().bytes);
    return true;
}
} // namespace arc::direct
