// SPDX-License-Identifier: MPL-2.0
#include "host_channels.hpp"
#include "channels.hpp"
#include "audio.hpp"
#include "rtp.hpp"
#include <bitset>
#include <deque>
#include <map>
#include <mutex>
#include <utility>

namespace arc::direct {
namespace pb = desktoparc::v1;
void RemoteChannels::add(std::shared_ptr<rtc::DataChannel> channel, std::shared_ptr<SessionWake> wake) {
    auto entry = std::ranges::find(channels, channel->label(), &Channel::label);
    if (entry == channels.end())
        return wake->fail(std::make_exception_ptr(std::invalid_argument("unknown data channel")));
    auto notify = [wake] { wake->notify(); };
    channel->onAvailable(notify);
    channel->onClosed(notify);
    channel->onOpen(notify);
    channel->onBufferedAmountLow(notify);
    std::lock_guard lock(mutex);
    auto &slot = streams[entry - channels.begin()];
    if (slot)
        return wake->fail(std::make_exception_ptr(std::invalid_argument("duplicate data channel")));
    slot = std::move(channel);
    notify();
}
std::optional<arc::Channels> RemoteChannels::ready() {
    std::lock_guard lock(mutex);
    if (std::ranges::all_of(streams, [](const auto &stream) { return stream && stream->isOpen(); }))
        return streams;
    return {};
}
std::shared_ptr<rtc::DataChannel> RemoteChannels::get(std::string_view label) {
    std::lock_guard lock(mutex);
    auto entry = std::ranges::find(channels, label, &Channel::label);
    if (entry == channels.end())
        throw std::invalid_argument("unknown data channel");
    return streams[entry - channels.begin()];
}
struct HostChannels::Inbox {
    std::mutex mutex;
    struct Control {
        std::string bytes;
        bool layout;
    };
    std::deque<Control> messages;
    std::deque<std::string> clipboard;
    struct File {
        TransportSocket::Files packet;
        bool terminal;
    };
    std::deque<File> files;
    size_t file_bytes = 0;
    size_t clipboard_bytes = 0;
    bool reset_files = false, reset_clipboard = false, reset_presence = false;
    size_t pending_layouts = 0;
    std::optional<TransportSocket::Departure> departure;
    size_t pending = 0;
    bool media_ready = false;
    std::optional<pb::DisplayRequest> reselect;
    std::deque<pb::DisplayStatus> layouts;
    size_t layout_bytes = 0;
    bool showing = false;
    struct Sample {
        Clock::time_point at;
        std::string bytes;
    };
    std::map<uint32_t, Sample> pointers;
    std::optional<pb::CursorMessage> shape;
    // The latest one of each display. The client keeps only the last display.
    std::deque<pb::CursorPosition> positions;
    std::array<std::optional<Sample>, max_gamepads> motors;
    std::bitset<max_gamepads> reset_motors;

    void discard_motors(uint32_t slot) {
        motors.at(slot).reset();
        reset_motors.set(slot);
    }
    void push(std::string bytes) {
        pb::GamepadMessage message;
        if (!message.ParseFromString(bytes) || !message.has_feedback() || message.feedback().index() >= max_gamepads)
            throw std::invalid_argument("invalid controller feedback");
        std::lock_guard lock(mutex);
        motors[message.feedback().index()] = Sample{Clock::now(), std::move(bytes)};
    }

    static bool terminal(const TransportSocket::Files &file) {
        if (!file.grant)
            return true;
        pb::FileMessage packet;
        return packet.ParseFromString(file.bytes) && (packet.has_refuse() || packet.has_cancel() ||
               packet.has_complete() || packet.has_unavailable());
    }
    void push(TransportSocket::Update event) {
        std::lock_guard lock(mutex);
        if (auto file = std::get_if<TransportSocket::Files>(&event)) {
            if (file->bytes.empty()) {
                std::erase_if(files, [&](const auto &item) {
                    if (item.terminal)
                        return false;
                    file_bytes -= item.packet.bytes.size();
                    return true;
                });
                reset_files = true;
            } else {
                if (file->bytes.size() > max_channel_message || files.size() >= 1024 ||
                    file_bytes + file->bytes.size() > ChannelWriter::capacity)
                    throw std::length_error("file reply queue full");
                file_bytes += file->bytes.size();
                bool final_reply = terminal(*file);
                files.push_back({std::move(*file), final_reply});
            }
        } else if (auto packet = std::get_if<TransportSocket::Clipboard>(&event)) {
            if (packet->bytes.empty()) {
                reset_clipboard = true;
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
        } else if (auto image = std::get_if<pb::CursorShape>(&event)) {
            *shape.emplace().mutable_shape() = std::move(*image);
        } else if (auto position = std::get_if<pb::CursorPosition>(&event)) {
            std::erase_if(positions, [&](const auto &old) { return old.display() == position->display(); });
            positions.push_back(*position);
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
                showing = !message->display_status().displays().empty();
            } else if (message->has_display_offer() && showing) {
                // A renewed offer retires the whole selection. Suspend its
                // sources in order, even if another status is already queued.
                layouts.emplace_back();
                showing = false;
            }
            if (message->has_input_ownership() && !message->input_ownership().owns_input()) {
                motors = {};
                reset_motors.set();
            }
            if (message->has_gamepad_status())
                discard_motors(message->gamepad_status().index());
            if (message->has_participants()) {
                reset_presence = true;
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
    auto publish = [queue = inbox, wake = std::move(wake)](auto event) {
        try {
            queue->push(std::move(event));
            wake->notify();
        } catch (...) {
            wake->fail(std::current_exception());
        }
    };
    stream.on_session_update(publish);
    stream.on_gamepad_feedback(publish);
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
    if (message.has_clock_probe()) {
        auto &probe = message.clock_probe();
        auto now = Clock::now();
        writer->received(probe.client_send_us(), now);
        auto local = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
        if (probe.host_send_us() && probe.client_receive_us() && probe.host_send_us() <= uint64_t(local))
            writer->arrived(Clock::time_point(std::chrono::duration_cast<Clock::duration>(
                                std::chrono::microseconds(probe.host_send_us()))), probe.client_receive_us());
    }
    stream.forward_control(message);
    if (message.has_gamepad_removed() && message.gamepad_removed().index() < max_gamepads) {
        std::lock_guard lock(inbox->mutex);
        inbox->discard_motors(message.gamepad_removed().index());
    }
}
void HostChannels::send(pb::ControlMessage message) {
    inbox->push(std::move(message));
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
        if (inbox->pending_layouts || writer->dispatched("control") < audio_after)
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
        reset_transfers();
        if (inbox->files.empty())
            return work;
        auto &[next, terminal] = inbox->files.front();
        auto accepted = terminal ? writer->submit_file_result(next.bytes, Clock::now())
                                 : writer->submit("files", next.bytes, Clock::now());
        if (accepted != Admission::Accepted)
            return work;
        inbox->file_bytes -= next.bytes.size();
        packet = std::move(next);
        inbox->files.pop_front();
    }
    if (packet->grant)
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
        reset_transfers();
        if (inbox->clipboard.empty() ||
            writer->submit("clipboard", inbox->clipboard.front(), Clock::now()) != Admission::Accepted)
            return work;
        packet = std::move(inbox->clipboard.front());
        inbox->clipboard.pop_front();
        inbox->clipboard_bytes -= packet.size();
    }
    desktoparc::v1::ClipboardMessage message;
    if (!message.ParseFromString(packet))
        throw std::invalid_argument("invalid host clipboard packet");
    if (message.has_chunk())
        stream.clipboard_consumed();
    return true;
}
bool HostChannels::receive_gamepad(rtc::DataChannel &channel) {
    auto packet = channel.receive();
    if (!packet)
        return false;
    auto &bytes = std::get<rtc::binary>(*packet);
    if (auto failure = stream.gamepad({reinterpret_cast<const char *>(bytes.data()), bytes.size()}))
        send(std::move(*failure));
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
ChannelWriter &HostChannels::attach(rtc::PeerConnection &connection, arc::Channels streams) {
    writer = std::make_unique<ChannelWriter>(connection, std::move(streams));
    return *writer;
}
Clock::time_point HostChannels::no_video(Clock::time_point now) {
    if (now >= next_share) {
        writer->share_path({}, now);
        next_share = now + std::chrono::milliseconds(100);
    }
    return next_share;
}
void HostChannels::reset_transfers() {
    if (std::exchange(inbox->reset_files, false)) {
        pending_files.clear();
        writer->discard_files();
    }
    if (std::exchange(inbox->reset_clipboard, false)) {
        pending_clipboard.clear();
        writer->discard_clipboard();
    }
}
// Requires the inbox lock.
void HostChannels::send_pointer(Clock::time_point now) {
    if (auto &shape = inbox->shape) {
        if (shape->has_shape() && std::ranges::find(shapes, shape->shape().hash()) != shapes.end())
            shape->set_shape_hash(shape->shape().hash());
        if (writer->ready("cursor", shape->ByteSizeLong())) {
            if (shape->has_shape()) {
                shapes.push_back(shape->shape().hash());
                if (shapes.size() > max_shapes)
                    shapes.pop_front();
            }
            writer->submit("cursor", shape->SerializeAsString(), now);
            shape.reset();
        }
    }
    if (!inbox->positions.empty()) {
        const auto bytes = inbox->positions.front().SerializeAsString();
        if (writer->ready("cursor-pos", bytes.size())) {
            writer->submit("cursor-pos", bytes, now);
            inbox->positions.pop_front();
        }
    }
}
bool HostChannels::flush() {
    std::unique_lock lock(inbox->mutex);
    if (inbox->departure) {
        auto bye = std::move(inbox->departure->signal);
        ended = true;
        lock.unlock();
        stream.send(bye);
        return false;
    }
    reset_transfers();
    auto now = Clock::now();
    while (!inbox->messages.empty()) {
        auto &message = inbox->messages.front();
        if (writer->submit("control", message.bytes, now) != Admission::Accepted)
            break;
        ++controls;
        if (message.layout) {
            --inbox->pending_layouts;
            audio_after = controls;
        }
        inbox->pending -= message.bytes.size();
        inbox->messages.pop_front();
    }
    // Only the session thread touches SCTP. A late stop on one controller
    // must not replace another slot's rumble, even during backpressure.
    for (uint32_t slot = 0; slot < max_gamepads; ++slot) {
        if (inbox->reset_motors.test(slot))
            writer->discard_gamepad(slot);
        auto &sample = inbox->motors[slot];
        if (sample) {
            writer->submit_gamepad(slot, sample->bytes, sample->at);
            sample.reset();
        }
    }
    inbox->reset_motors.reset();
    if (std::exchange(inbox->reset_presence, false))
        writer->discard_presence();
    if (writer->presence_open()) {
        for (auto &[peer, point] : inbox->pointers)
            if (now - point.at < ChannelWriter::max_age)
                writer->submit_presence(peer, point.bytes, point.at);
        inbox->pointers.clear();
    }
    send_pointer(now);
    lock.unlock();
    return writer->flush(now) != 0;
}
} // namespace arc::direct
