// SPDX-License-Identifier: MPL-2.0
#include "media_tracks.hpp"
#include "track_queue.hpp"
#include "audio_sender.hpp"
#include <mutex>
#include <random>
#include <set>
#include <utility>

namespace arc::client {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;
namespace {
struct WireCodec {
    rtp::VideoCodec codec;
    std::string_view format;
};
WireCodec wire_codec(pb::Codec codec) {
    switch (codec) {
    case pb::CODEC_H264:
        return {rtp::VideoCodec::H264, "H264"};
    case pb::CODEC_HEVC:
        return {rtp::VideoCodec::HEVC, "H265"};
    case pb::CODEC_AV1:
        return {rtp::VideoCodec::AV1, "AV1"};
    default:
        throw std::invalid_argument("unsupported display codec");
    }
}
using Description = rtc::Description::Media;
using Remote = std::shared_ptr<const Description>;
using Direction = rtc::Description::Direction;
struct TrackBuffer {
    std::shared_ptr<rtc::Track> track;
    TrackQueue queue;
    Remote remote;
    bool subscribed = true;
    uint32_t microphone_source = 0;
};
} // namespace
struct MediaTracks::Inbox {
    std::mutex mutex;
    rtp::ArrivalLog arrivals;
    std::map<std::string, TrackBuffer> tracks;
    std::string audio_mid;
    std::set<std::string> retired;
};
struct MediaTracks::Sound {
    std::shared_ptr<rtc::Track> track;
    uint32_t source;
    unsigned pt;
    std::optional<uint16_t> sequence;
    Remote remote;
    std::unique_ptr<rtp::AudioSender> sender;
    uint32_t timestamp = 0;
};
struct MediaTracks::Display {
    uint32_t index; // Consecutive local decoder slot.
    uint32_t number; // Host display number, also used for RTCP.
    pb::Codec codec;
    std::shared_ptr<rtc::Track> track;
    std::unique_ptr<rtp::VideoReceiver> receiver;
    uint32_t primary = 0;
    bool reactivated = false;
    std::optional<rtp::Time> resumed;
    std::optional<int64_t> capture_ticks;
    // The last picture that the decoder took, by its first packet
    std::optional<uint16_t> shown;
    // Where the current stream starts on a track that carried another one
    std::optional<uint16_t> first;
    bool current = false;
    Remote remote;
    Display(uint32_t slot, const pb::StreamedDisplay &stream)
        : index(slot), number(stream.display()), codec(stream.codec()) {}
    void compare() { current |= shown && (!first || int16_t(*shown - *first) >= 0); }
};

MediaTracks::MediaTracks(EncodedSink &media, rtc::PeerConnection &connection,
                         std::shared_ptr<SessionWake> wake)
    : media(media), session(wake), inbox(std::make_shared<Inbox>()) {
    std::weak_ptr<Inbox> weak = inbox;
    connection.onTrack([weak, wake](std::shared_ptr<rtc::Track> track) {
        auto box = weak.lock();
        if (!box)
            return;
        auto type = track->description().type();
        if (type != "video" && type != "audio")
            return;
        auto mid = track->mid();
        {
            std::lock_guard lock(box->mutex);
            if (type == "audio") {
                if (!box->audio_mid.empty() && box->audio_mid != mid)
                    box->tracks.erase(box->audio_mid);
                box->audio_mid = mid;
            }
            box->tracks.insert_or_assign(
                mid, TrackBuffer{track, TrackQueue(type == "video"), {}, !box->retired.contains(mid)});
        }
        track->onOpen([wake] { wake->notify(); });
        track->onClosed([wake] { wake->notify(); });
        track->onMessage([weak, mid, wake, origin = std::weak_ptr(track)](rtc::message_variant message) {
            auto now = Clock::now();
            auto box = weak.lock();
            if (!box)
                return;
            auto &packet = std::get<rtc::binary>(message);
            std::lock_guard lock(box->mutex);
            auto it = box->tracks.find(mid);
            if (it == box->tracks.end() || it->second.track != origin.lock())
                return;
            // Transport numbers span tracks. Record them before any layout
            // change, queue overflow or pause can discard the payload.
            bool idle = !box->arrivals.size();
            if (packet.size() >= 2 && (unsigned(packet[1]) < 192 || unsigned(packet[1]) > 223)) {
                if (auto parsed = rtp::Packet::parse(packet); parsed && parsed->twcc)
                    box->arrivals.add(*parsed->twcc, now);
            }
            if (!it->second.subscribed) {
                if (idle && box->arrivals.size())
                    wake->notify();
                return;
            }
            auto &queue = it->second.queue;
            const auto had_work = queue.ready();
            queue.push(now, std::move(packet));
            if (!had_work && queue.ready())
                wake->notify();
        });
    });
}

MediaTracks::~MediaTracks() = default;

void MediaTracks::negotiate(rtc::Description offer) {
    std::set<uint32_t> occupied;
    for (int i = 0; i < offer.mediaCount(); ++i) {
        auto section = offer.media(i);
        if (auto media = std::get_if<Description *>(&section))
            for (auto source : (*media)->getSSRCs())
                occupied.insert(source);
    }
    std::lock_guard lock(inbox->mutex);
    for (int i = 0; i < offer.mediaCount(); ++i) {
        auto section = offer.media(i);
        auto entry = std::get_if<Description *>(&section);
        if (!entry)
            continue;
        const auto &remote = **entry;
        auto found = inbox->tracks.find(remote.mid());
        if (found == inbox->tracks.end())
            continue;
        auto &buffer = found->second;
        if (buffer.remote && (!buffer.microphone_source || !occupied.contains(buffer.microphone_source)) &&
            buffer.remote->generateSdp() == remote.generateSdp())
            continue;
        buffer.queue = TrackQueue(remote.type() == "video");
        buffer.microphone_source = 0;
        auto local = remote.reciprocate();
        if (remote.isRemoved() || remote.direction() == Direction::Inactive) {
            buffer.track->setDescription(std::move(local));
            buffer.remote.reset();
            continue;
        }
        if (remote.type() == "audio" && local.direction() == Direction::SendRecv) {
            std::random_device random;
            uint32_t source;
            do {
                source = random();
            } while (!source || occupied.contains(source));
            buffer.microphone_source = source;
            local.addSSRC(source, "microphone", "microphone", "microphone");
        }
        buffer.track->setDescription(std::move(local));
        buffer.remote = std::make_shared<Description>(remote);
    }
}

void MediaTracks::update(const pb::DisplayStatus &status) {
    std::map<std::string, std::unique_ptr<Display>> next;
    for (int i = 0; i < status.displays_size(); ++i) {
        const auto &stream = status.displays(i);
        wire_codec(stream.codec());
        if (stream.display() >= max_displays || (i && status.displays(i - 1).display() >= stream.display()) ||
            stream.mid().empty() || next.contains(stream.mid()))
            throw std::invalid_argument("invalid display track mapping");
        next.emplace(stream.mid(), std::make_unique<Display>(i, stream));
    }
    for (auto &[mid, prior] : displays) {
        auto found = next.find(mid);
        if (found != next.end()) {
            auto &current = found->second;
            if (prior->index == current->index && prior->number == current->number &&
                prior->codec == current->codec) {
                current = std::move(prior);
                continue;
            }
            // A surviving track can move to a new decoder slot without
            // restarting capture. Ask for the keyframe that decoder needs.
            current->reactivated = true;
            if (!prior->current)
                current->first = prior->first;
        }
        media.loss(prior->index);
    }
    // A host can retain an idle track and reactivate the same MID later
    // without another offer. Keep the track but retire its packet queue.
    std::lock_guard lock(inbox->mutex);
    for (auto &[mid, prior] : displays) {
        if (next.contains(mid))
            continue;
        inbox->retired.insert(mid);
        auto it = inbox->tracks.find(mid);
        if (it != inbox->tracks.end()) {
            it->second.subscribed = false;
            it->second.queue = TrackQueue(true);
        }
    }
    for (auto &[mid, active] : next) {
        if (inbox->retired.erase(mid))
            active->reactivated = true;
        if (auto it = inbox->tracks.find(mid); it != inbox->tracks.end())
            it->second.subscribed = true;
    }
    displays.swap(next);
    if (stream != status.stream_id()) {
        stream = status.stream_id();
        started = false;
        for (auto &[mid, display] : displays) {
            display->current = false;
            display->first.reset();
        }
    }
    for (auto i = displays.size(); i < paused.size(); ++i)
        paused.reset(i);
}

void MediaTracks::start(const pb::VideoStart &start) {
    if (stream != start.stream_id())
        return; // A later layout has replaced it.
    started = true;
    for (auto &[mid, display] : displays) {
        for (auto &track : start.tracks())
            if (track.display() == display->number)
                display->first = uint16_t(track.first_sequence());
        // A picture can arrive before this message.
        display->compare();
    }
}
std::bitset<max_displays> MediaTracks::current() const {
    std::bitset<max_displays> result;
    for (auto &[mid, display] : displays)
        result.set(display->index, display->current);
    return result;
}

void MediaTracks::send_feedback(Display &display, rtc::binary packet) {
    auto kind = rtp::rtcp_kind(packet);
    if (kind == 0x81ce)
        reception.keyframe(display.index, Clock::now());
    auto now = Clock::now();
    display.receiver->queue_feedback(std::move(packet), now);
    if (!blocked)
        blocked = !display.receiver->flush_feedback(*display.track, now);
}

void MediaTracks::bind(Display &display, const rtc::Description::Media &description,
                       std::shared_ptr<rtc::Track> track) {
    auto codec = wire_codec(display.codec);
    auto types = description.payloadTypes();
    auto pt = std::ranges::find_if(types, [&](int value) {
        auto *entry = description.rtpMap(value);
        return entry && entry->format == codec.format && entry->clockRate == 90000;
    });
    if (pt == types.end())
        throw std::invalid_argument("display codec absent from remote description");
    auto sources = description.getSSRCs();
    auto primary =
        std::ranges::find_if(sources, [&](uint32_t id) { return !description.getSsrcForRtxSsrc(id); });
    if (primary == sources.end())
        throw std::invalid_argument("video track without a primary SSRC");
    rtp::VideoRoute route{*primary, unsigned(*pt), {}};
    auto repair = description.getRtxSsrcForSsrc(*primary);
    auto repair_pt = description.getRtxPayloadType(*pt);
    if (repair && repair_pt)
        route.rtx = rtp::VideoRoute::Repair{*repair, unsigned(*repair_pt)};
    media.loss(display.index);
    display.track = std::move(track);
    display.primary = *primary;
    display.capture_ticks.reset();
    display.receiver = std::make_unique<rtp::VideoReceiver>(
        route, codec.codec, 999 + display.number, inbox->arrivals, Clock::now(),
        [this, &display](rtc::binary packet) { send_feedback(display, std::move(packet)); },
        [this, &display](rtp::Frame frame) {
            auto &ticks = display.capture_ticks;
            if (ticks)
                *ticks += int32_t(frame.timestamp - uint32_t(*ticks));
            else
                ticks = frame.timestamp;
            auto data = reinterpret_cast<const uint8_t *>(frame.data.data());
            reception.picture(display.index, frame.timestamp, frame.data.size(), Clock::now());
            if (media.video(display.index, display.codec, frame.key, uint64_t(*ticks) * 100 / 9,
                            {data, frame.data.size()})) {
                display.shown = frame.sequence;
                if (started)
                    display.compare();
            }
        });
    display.receiver->feedback_result = [this](unsigned kind, bool sent) { media.feedback.record(kind, sent); };
    display.receiver->lost = [this, &display] { media.loss(display.index); };
}

void MediaTracks::poll_audio() {
    TrackQueue::Batch pending;
    std::shared_ptr<rtc::Track> track;
    Remote remote;
    uint32_t microphone_source;
    {
        std::lock_guard lock(inbox->mutex);
        if (inbox->audio_mid.empty())
            return;
        auto &buffer = inbox->tracks.at(inbox->audio_mid);
        track = buffer.track;
        remote = buffer.remote;
        microphone_source = buffer.microphone_source;
        if (!remote || !track->isOpen()) {
            sound.reset();
            return;
        }
        if (sound && sound->remote == remote && !buffer.queue.ready())
            return;
        pending = buffer.queue.take();
    }
    overruns += pending.overruns;
    if (!sound || sound->remote != remote) {
        auto sources = remote->getSSRCs();
        auto types = remote->payloadTypes();
        auto pt = std::ranges::find_if(types, [&](int value) {
            auto entry = remote->rtpMap(value);
            return entry && (entry->format == "opus" || entry->format == "OPUS") && entry->clockRate == 48000;
        });
        if (pt == types.end() || sources.size() != 1)
            throw std::runtime_error("missing remote Opus track");
        sound = std::make_unique<Sound>(Sound{track, sources.front(), unsigned(*pt), {}, remote, {}});
        if (remote->direction() == Direction::SendRecv) {
            sound->sender = std::make_unique<rtp::AudioSender>(microphone_source, "microphone", *pt);
        }
    }
    for (auto &item : pending.packets) {
        auto p = rtp::Packet::parse(item.packet);
        if (!p || p->ssrc != sound->source || p->pt != sound->pt)
            continue;
        last_media = std::max(last_media, item.arrived);
        if (p->payload.empty())
            continue;
        auto &sequence = sound->sequence;
        if (sequence && int16_t(p->sequence - *sequence) <= 0)
            continue;
        bool contiguous = !pending.overruns && (!sequence || uint16_t(p->sequence - *sequence) == 1);
        pending.overruns = 0;
        sequence = p->sequence;
        media.receive(contiguous, {reinterpret_cast<const uint8_t *>(p->payload.data()), p->payload.size()});
    }
}

bool MediaTracks::microphone_ready() const {
    if (!sound || sound->remote->direction() != Direction::SendRecv || !sound->track->isOpen())
        return false;
    std::lock_guard lock(inbox->mutex);
    return inbox->tracks.at(inbox->audio_mid).remote == sound->remote;
}
void MediaTracks::resume_writes() {
    if (!blocked || !session->take_writable())
        return;
    auto now = Clock::now();
    if (sound && sound->sender && !sound->sender->flush(*sound->track, now))
        return;
    for (auto &[mid, state] : displays)
        if (state->receiver && state->track->isOpen() && !state->receiver->flush_feedback(*state->track, now))
            return;
    blocked = false;
}
void MediaTracks::service_microphone(bool enabled) {
    if (!enabled && sound && sound->sender)
        sound->sender->discard();
    resume_writes();
}
void MediaTracks::send_microphone(std::span<const uint8_t> packet) {
    auto bytes = std::as_bytes(packet);
    auto now = Clock::now();
    auto &sender = *sound->sender;
    sender.enqueue({bytes.begin(), bytes.end()}, sound->timestamp, now);
    if (!blocked)
        blocked = !sender.flush(*sound->track, now);
    sound->timestamp += audio::frame_samples;
}

rtp::Time MediaTracks::poll() {
    auto due = rtp::Time::max();
    poll_audio();
    Display *feedback = nullptr;
    for (auto &[mid, state] : displays) {
        auto &display = *state;
        TrackQueue::Batch pending;
        std::shared_ptr<rtc::Track> track;
        Remote remote;
        {
            std::lock_guard lock(inbox->mutex);
            auto it = inbox->tracks.find(mid);
            if (it == inbox->tracks.end())
                continue;
            auto &buffer = it->second;
            track = buffer.track;
            remote = buffer.remote;
            if (!remote || !track->isOpen())
                continue;
            pending = buffer.queue.take();
        }
        overruns += pending.overruns;
        if (pending.overruns || remote != display.remote) {
            if (remote->type() != "video")
                throw std::runtime_error("missing remote display track");
            bind(display, *remote, track);
            display.remote = remote;
            // The first picture may already have arrived while the layout
            // message was in flight and this track was still retired.
            if (display.resumed)
                display.receiver->expect_keyframe(*display.resumed);
            else if (!paused.test(display.index) && (display.reactivated || pending.overruns))
                display.receiver->request_keyframe(Clock::now());
            display.reactivated = false;
        }
        for (auto &item : pending.packets) {
            auto &p = item.packet;
            if (p.size() >= 2 && unsigned(p[1]) >= 192 && unsigned(p[1]) <= 223)
                display.receiver->control(p, item.arrived);
            else if (auto packet = rtp::Packet::parse(p)) {
                last_media = std::max(last_media, item.arrived);
                if (paused.test(display.index) || (display.resumed && item.arrived < *display.resumed))
                    continue;
                // The inbox already recorded this packet under its lock.
                packet->twcc.reset();
                display.receiver->receive(*packet, item.arrived);
            }
        }
        display.resumed.reset();
        if (!feedback)
            feedback = &display;
        if (paused.test(display.index))
            continue;
        display.receiver->poll(Clock::now());
        due = std::min(due, display.receiver->due());
    }
    auto now = Clock::now();
    if (feedback) {
        std::vector<rtc::binary> reports;
        {
            std::lock_guard lock(inbox->mutex);
            auto &arrivals = inbox->arrivals;
            if (now >= next_report && arrivals.size()) {
                while (arrivals.size())
                    reports.push_back(arrivals.report(feedback->primary));
                next_report = now + 50ms;
            } else if (arrivals.size())
                due = std::min(due, next_report);
        }
        // Never call the transport with the inbox locked.
        for (auto &report : reports)
            send_feedback(*feedback, std::move(report));
    }
    // Pending microphone input must pass the ownership check before retry.
    if (!sound || !sound->sender || !sound->sender->waiting())
        resume_writes();
    return due;
}

void MediaTracks::agent_stopped() {
    // The host keeps the negotiated tracks. Start a new decoding sequence
    // on each without changing which displays the user has paused.
    auto now = Clock::now();
    stream.reset();
    started = false;
    for (auto &[mid, state] : displays) {
        state->remote.reset();
        state->resumed = now;
        state->current = false;
    }
}

void MediaTracks::pause(uint32_t display, bool value) {
    paused.set(display, value);
    if (!value) {
        for (auto &[mid, state] : displays)
            if (state->index == display) {
                // A pause intentionally breaks sequence continuity. Rebind the
                // receiver before feeding it any pictures from the new run.
                state->remote.reset();
                state->resumed = Clock::now();
            }
    }
}

void MediaTracks::request_keyframe(uint32_t display) {
    if (paused.test(display))
        return;
    for (auto &[mid, state] : displays)
        if (state->index == display && state->receiver && state->track->isOpen()) {
            media.loss(display);
            state->receiver->request_keyframe(Clock::now());
        }
}
} // namespace arc::client
